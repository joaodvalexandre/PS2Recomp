#include "MiniTest.h"
#include "ps2x/iop/ps2_path.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

void register_ps2_iop_tests()
{
    MiniTest::Case("PS2IopSubsystem", [](TestCase &tc)
    {
        tc.Run("PS2 path parsing is shared and normalizes ISO/module names", [](TestCase &t)
        {
            const ps2x::iop::ParsedPs2Path cd = ps2x::iop::parsePs2Path("CDROM0:\\MODULES\\LIBSD.IRX;1");
            t.Equals(cd.device, ps2x::iop::Ps2PathDevice::Cdrom,
                     "device names should be case-insensitive");
            t.Equals(cd.path, std::string("MODULES/LIBSD.IRX"),
                     "separators and ISO version suffixes should normalize once");
            t.Equals(ps2x::iop::ps2PathLeafKey(cd), std::string("libsd"),
                     "module lookup should use a normalized IRX leaf key");

            const ps2x::iop::ParsedPs2Path rom = ps2x::iop::parsePs2Path("rom0:ROMVER");
            t.Equals(rom.device, ps2x::iop::Ps2PathDevice::Rom0,
                     "ROM0 should remain a distinct virtual device");
            t.IsFalse(static_cast<bool>(ps2x::iop::parsePs2Path("unknown0:file.irx")),
                      "unsupported devices must not fall through to cdrom0");
        });

        tc.Run("HLE services activate only after a recognized module load", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "LIBSD RPC must not exist before LIBSD is loaded");

            const ps2x::iop::ModuleLoadResult unknown = subsystem.loadModule("rom0:NOT_A_REAL_MODULE");
            t.IsTrue(unknown.handled, "the module manager should return a real load result");
            t.IsTrue(unknown.moduleId < 0, "unknown ROM modules must fail instead of receiving fake IDs");

            const ps2x::iop::ModuleLoadResult loaded = subsystem.loadModule("rom0:LIBSD");
            t.IsTrue(loaded.moduleId > 0, "a registered no-BIOS HLE module should load");
            t.IsTrue(subsystem.canBindRpc(0x80000701u),
                     "loading LIBSD should activate its HLE RPC endpoint");

            ps2x::iop::RpcRequest request{};
            request.sid = 0x80000701u;
            request.function = 3u;
            t.IsTrue(subsystem.handleRpc(request).handled,
                     "the activated LIBSD service should handle its RPC");
            t.Equals(host.audioCalls, 1u, "the RPC should reach the HLE audio contract");

            int32_t stopResult = -1;
            t.IsTrue(subsystem.stopModule(loaded.moduleId, &stopResult),
                     "an HLE module should have a real stoppable lifecycle");
            t.Equals(stopResult, 0, "stopping an HLE module should report success");
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "stopping LIBSD should deactivate its RPC endpoint");
        });

        tc.Run("unknown SID remains unhandled without a loaded IRX", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);

            ps2x::iop::RpcRequest request{};
            request.sid = 0xDEADC0DEu;
            request.function = 0x99u;
            const ps2x::iop::RpcResult result = subsystem.handleRpc(request);
            t.IsFalse(result.handled, "an unknown SID should not be claimed by the IOP subsystem");
            t.Equals(result.resultAddress, 0u, "an unknown SID should not return a guest result address");
            t.IsFalse(result.signalNowaitCompletion, "an unknown SID should not signal nowait completion");
            t.Equals(result.callbackPolicy, ps2x::iop::CallbackPolicy::RuntimeDefault,
                     "an unknown SID should preserve runtime callback handling");

        });

        // MKSM: the sound drivers (CRI ADX, SNDF, SDRDRV) run from the disc and call LIBSD.IRX through its exports.
        // "libsd" imports reach the native SPU2 by ordinal: a voice pitch set with sceSdSetParam (#5) reads back with
        // sceSdGetParam (#6), with no LIBSD module loaded at all.
        tc.Run("libsd imports drive the sound engine by ordinal", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            iop_test::Irx image;
            image.words(0u, {
                0x27BDFFE0u, 0xAFBF001Cu,               // save ra
                0x34040200u, 0x34051234u,               // a0 = PITCH of voice 0 on core 0, a1 = 0x1234
                0x0C00401Du, 0u,                        // jal 0x10074: sceSdSetParam
                0x34040200u,                            // a0 = PITCH of voice 0 on core 0
                0x0C00401Fu, 0u,                        // jal 0x1007C: sceSdGetParam
                0x8FBF001Cu, 0x03E00008u, 0x27BD0020u, // return what it read
            });
            image.words(0x60u, {0x41E00000u, 0u, 0x0101u, 0x7362696Cu, 0x00000064u, // imports of "libsd"
                                0x03E00008u, 0x24000005u, 0x03E00008u, 0x24000006u, 0u, 0u});
            image.install(host);
            const ps2x::iop::ModuleLoadResult loaded = subsystem.loadModuleBuffer(0x1000u);
            t.IsTrue(loaded.handled, "the synthetic driver should load");
            t.Equals(loaded.startResult, 0x1234, "sceSdGetParam should return what sceSdSetParam stored");
        });

        // MKSM: the IOP kernel's modload starts a module with (argc, argv): argv[0] is the name the module was started
        // under, the others point at the NUL-terminated strings of the argument block, and argv[argc] is null. CRI's
        // ADX driver reads "sdinit=0" and "spucore=2" that way; started with the byte count and the block itself
        // (upstream) it kept its defaults and reset the sound unit the game had already set up.
        tc.Run("a module's start function receives argc and argv", [](TestCase &t)
        {
            // The start function stores argc at 0x10200, argv[0..argc-1] from 0x10204, argv[argc] at 0x1021C and up to
            // 32 bytes of each string from 0x10220 (32 bytes apart), and returns argc.
            iop_test::Irx image;
            image.words(0u, {
                0x3C080001u, 0x35080200u,               // t0 = 0x10200
                0xAD040000u,                            // [t0] = argc
                0x240D0000u,                            // i = 0
                0x01A4702Au, 0x11C00012u, 0x000D7880u,  // 0x10: while (i < argc)        (t7 = i * 4)
                0x00AF4821u, 0x8D290000u,               //   t1 = argv[i]
                0x000D5140u, 0x01485021u, 0x254A0020u,  //   t2 = 0x10220 + i * 32
                0x01E87821u, 0xADE90004u,               //   [0x10204 + i * 4] = t1
                0x240B001Fu,                            //   at most 32 bytes
                0x912C0000u, 0x25290001u, 0xA14C0000u,  // 0x3C: *t2 = *t1++
                0x11800003u, 0x254A0001u,               //   until the terminator
                0x1560FFFAu, 0x256BFFFFu,
                0x1000FFEDu, 0x25AD0001u,               // 0x58: ++i
                0x00047880u, 0x00AF4821u, 0x8D290000u,  // 0x60: t1 = argv[argc]
                0u, 0xAD09001Cu,                        //   [0x1021C] = t1
                0x03E00008u, 0x00801021u,               // return argc
            });
            const char arguments[] = "sdinit=0\0spucore=2"; // 19 bytes with the last terminator, as the game passes them
            const auto word = [](const ps2x::iop::IopSubsystem &iop, uint32_t address)
            {
                uint32_t value = 0xDEADBEEFu;
                (void)iop.readMemory(address, &value, sizeof(value));
                return value;
            };
            const auto text = [](const ps2x::iop::IopSubsystem &iop, uint32_t address)
            {
                char bytes[33]{};
                (void)iop.readMemory(address, bytes, 32u);
                return std::string(bytes);
            };

            {
                iop_test::Host host;
                host.file = image.bytes;
                ps2x::iop::IopSubsystem subsystem(host);
                const ps2x::iop::ModuleLoadResult loaded =
                    subsystem.loadModule("host0:IOP/ARGS.IRX", arguments, static_cast<uint32_t>(sizeof(arguments)));
                t.IsTrue(loaded.handled && loaded.moduleId > 0, "the synthetic module should load from a file");
                t.Equals(loaded.startResult, 3, "argc should count the name and the two options");
                t.Equals(word(subsystem, 0x10200u), 3u, "a0 should be argc, not the byte count of the arguments");
                t.Equals(text(subsystem, 0x10220u), std::string("host0:IOP/ARGS.IRX"),
                         "argv[0] should be the path the module was loaded from");
                t.Equals(text(subsystem, 0x10240u), std::string("sdinit=0"), "argv[1] should be the first option");
                t.Equals(text(subsystem, 0x10260u), std::string("spucore=2"), "argv[2] should be the second option");
                t.Equals(word(subsystem, 0x1021Cu), 0u, "argv[argc] should be a null pointer");
                t.IsTrue(word(subsystem, 0x10208u) > word(subsystem, 0x10204u) &&
                             word(subsystem, 0x1020Cu) == word(subsystem, 0x10208u) + 9u,
                         "the argv pointers should follow the strings of the argument block");
            }
            {
                iop_test::Host host;
                image.install(host);
                ps2x::iop::IopSubsystem subsystem(host);
                const ps2x::iop::ModuleLoadResult loaded =
                    subsystem.loadModuleBuffer(0x1000u, "debug=1", 7u); // no terminator inside the block
                t.Equals(loaded.startResult, 2, "an argument block without its terminator should still be one string");
                t.Equals(text(subsystem, 0x10220u), std::string("LBF"),
                         "a module loaded from a buffer should be started under the name LBF");
                t.Equals(text(subsystem, 0x10240u), std::string("debug=1"), "the open string should be terminated");
            }
            {
                iop_test::Host host;
                image.install(host);
                ps2x::iop::IopSubsystem subsystem(host);
                const ps2x::iop::ModuleLoadResult loaded = subsystem.loadModuleBuffer(0x1000u);
                t.Equals(loaded.startResult, 1, "a module started without arguments should still get its name");
                t.Equals(text(subsystem, 0x10220u), std::string("LBF"), "argv[0] should be the name");
                t.Equals(word(subsystem, 0x1021Cu), 0u, "argv[1] should be the null pointer then");
            }
        });

        // MKSM: sysclib's look_ctype_table (#8) gives the flags of a character in the kernel's ctype table: 0x01 upper,
        // 0x02 lower, 0x04 digit, 0x08 space, 0x10 punctuation, 0x20 control, 0x40 hex letter, 0x80 blank. CRI's ADX
        // driver and SDRDRV ask for the digit flag before they read a number from an option ("sdinit=0"); with 0 for
        // every character (upstream) no option with a number was ever taken.
        tc.Run("look_ctype_table gives the flags of a character", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            iop_test::Irx image;
            image.words(0u, {
                0x27BDFFE0u, 0xAFBF001Cu, 0xAFB00018u,  // save ra and s0
                0x3C100001u, 0x36100200u,               // s0 = 0x10200: eight characters
                0xAFB10014u, 0x24110008u,               // s1 = 8
                0x82040000u,                            // 0x1C: a0 = the character, sign-extended as a char is passed
                0x0C00401Du, 0u,                        // jal 0x10074: look_ctype_table
                0xA2020100u,                            // its flags to 0x10300 + i
                0x2631FFFFu, 0x1620FFFAu, 0x26100001u,  // the next one
                0x8FBF001Cu, 0x8FB00018u, 0x8FB10014u,
                0x00001021u, 0x03E00008u, 0x27BD0020u,  // return 0
            });
            image.words(0x60u, {0x41E00000u, 0u, 0x0101u, 0x63737973u, 0x0062696Cu, // imports of "sysclib"
                                0x03E00008u, 0x24000008u, 0u, 0u});
            image.words(0x200u, {0x47613930u, 0xE93D0A20u}); // '0' '9' 'a' 'G', ' ' newline '=' 0xE9
            image.install(host);
            const ps2x::iop::ModuleLoadResult loaded = subsystem.loadModuleBuffer(0x1000u);
            t.IsTrue(loaded.handled && loaded.startResult == 0, "the synthetic module should run");
            uint8_t flags[8]{};
            t.IsTrue(subsystem.readMemory(0x10300u, flags, sizeof(flags)), "the flags should be readable");
            const uint8_t expected[8] = {0x04u, 0x04u, 0x42u, 0x01u, 0x88u, 0x28u, 0x10u, 0x00u};
            for (size_t i = 0; i < 8u; ++i)
                t.Equals(static_cast<uint32_t>(flags[i]), static_cast<uint32_t>(expected[i]),
                         "character " + std::to_string(i) + " of \"09aG \\n=\\xE9\" should have its ctype flags");
        });

    });
}
