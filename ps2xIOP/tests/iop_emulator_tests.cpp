#include "ps2x/iop/iop_subsystem.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    using namespace ps2x::iop;

    constexpr uint32_t kBenchAccumulator = 0x55f87f27u;   // MKSM: filled in from the first run
    constexpr uint64_t kBenchInstructions = 2000000u;

    class TestHost final : public IopHost
    {
    public:
        explicit TestHost(size_t guestBytes = 4096u)
            : guest(guestBytes, 0u)
        {
        }

        bool readGuest(uint32_t address, void *destination, size_t size) const override
        {
            if ((!destination && size != 0u) || address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(destination, guest.data() + address, size);
            return true;
        }

        bool writeGuest(uint32_t address, const void *source, size_t size) override
        {
            if ((!source && size != 0u) || address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(guest.data() + address, source, size);
            return true;
        }

        bool zeroGuest(uint32_t address, size_t size) override
        {
            if (address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memset(guest.data() + address, 0, size);
            return true;
        }

        bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const override
        {
            normalized = address;
            return address <= guest.size();
        }

        uint32_t allocateIopHandle(IopHandleKind) override { return 1u; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0u; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, GuestBuffer, GuestBuffer) override {}
        std::string hostPath(HostPathKind kind) const override
        {
            return kind == HostPathKind::CdRoot ? cdRoot : std::string{};
        }
        std::string translateGuestPath(std::string_view path) const override { return std::string(path); }
        uint64_t openHostFile(std::string_view) override { return 0u; }
        bool hostFileSize(uint64_t, uint64_t &) const override { return false; }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &) override { return false; }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const MemoryCardRequest &) override { return 0; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override { return false; }
        void log(LogLevel, std::string_view message) override { logs.emplace_back(message); }

        std::vector<uint8_t> guest;
        std::vector<std::string> logs;
        std::string cdRoot;
    };

#pragma pack(push, 1)
    struct ElfHeader
    {
        uint8_t ident[16];
        uint16_t type;
        uint16_t machine;
        uint32_t version;
        uint32_t entry;
        uint32_t phoff;
        uint32_t shoff;
        uint32_t flags;
        uint16_t ehsize;
        uint16_t phentsize;
        uint16_t phnum;
        uint16_t shentsize;
        uint16_t shnum;
        uint16_t shstrndx;
    };

    struct ProgramHeader
    {
        uint32_t type;
        uint32_t offset;
        uint32_t vaddr;
        uint32_t paddr;
        uint32_t filesz;
        uint32_t memsz;
        uint32_t flags;
        uint32_t align;
    };

    struct SectionHeader
    {
        uint32_t name;
        uint32_t type;
        uint32_t flags;
        uint32_t address;
        uint32_t offset;
        uint32_t size;
        uint32_t link;
        uint32_t info;
        uint32_t alignment;
        uint32_t entrySize;
    };

    struct Relocation
    {
        uint32_t offset;
        uint32_t info;
    };
#pragma pack(pop)

    static_assert(sizeof(ElfHeader) == 52u);
    static_assert(sizeof(ProgramHeader) == 32u);
    static_assert(sizeof(SectionHeader) == 40u);
    static_assert(sizeof(Relocation) == 8u);

    void writeMinimalIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu;
        header.ident[1] = 'E';
        header.ident[2] = 'L';
        header.ident[3] = 'F';
        header.ident[4] = 1u;
        header.ident[5] = 1u;
        header.ident[6] = 1u;
        header.type = 2u;
        header.machine = 8u;
        header.version = 1u;
        header.entry = loadAddress;
        header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader);
        header.phentsize = sizeof(ProgramHeader);
        header.phnum = 1u;

        // Branch is deliberately included so the test checks that its delay slot runs.
        const uint32_t code[] = {
            0x24080001u, // addiu t0, zero, 1
            0x11080002u, // beq   t0, t0, +2
            0x24020007u, // addiu v0, zero, 7   (delay slot)
            0x24020063u, // addiu v0, zero, 99  (must be skipped)
            0x03E00008u, // jr    ra
            0x00000000u, // nop
        };

        ProgramHeader program{};
        program.type = 1u;
        program.offset = codeOffset;
        program.vaddr = loadAddress;
        program.paddr = loadAddress;
        program.filesz = sizeof(code);
        program.memsz = sizeof(code);
        program.flags = 5u;
        program.align = 4u;

        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
    }

    void writeRpcServerIrx(TestHost &host,
                           uint32_t address,
                           uint32_t sid = 0xF00DCAFEu)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableOffset = 0x60u;
        constexpr uint32_t importStubAddress = loadAddress + importTableOffset + 20u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu;
        header.ident[1] = 'E';
        header.ident[2] = 'L';
        header.ident[3] = 'F';
        header.ident[4] = 1u;
        header.ident[5] = 1u;
        header.ident[6] = 1u;
        header.type = 2u;
        header.machine = 8u;
        header.version = 1u;
        header.entry = loadAddress;
        header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader);
        header.phentsize = sizeof(ProgramHeader);
        header.phnum = 1u;

        const uint32_t code[] = {
            0x27BDFFE0u, // addiu sp, sp, -0x20
            0xAFBF001Cu, // sw    ra, 0x1c(sp)
            0x3C040001u, // lui   a0, 1
            0x34840200u, // ori   a0, a0, 0x200 (server data)
            0x3C050000u | ((sid >> 16u) & 0xFFFFu), // lui a1, SID upper
            0x34A50000u | (sid & 0xFFFFu),          // ori a1, a1, SID lower
            0x3C060001u, // lui   a2, 1
            0x34C60300u, // ori   a2, a2, 0x300 (server function)
            0x3C070001u, // lui   a3, 1
            0x34E70400u, // ori   a3, a3, 0x400 (server buffer)
            0xAFA00010u, // sw    zero, 0x10(sp)
            0xAFA00014u, // sw    zero, 0x14(sp)
            0xAFA00018u, // sw    zero, 0x18(sp)
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), // jal sceSifRegisterRpc
            0x00000000u, // nop
            0x8FBF001Cu, // lw    ra, 0x1c(sp)
            0x00001021u, // addu  v0, zero, zero
            0x27BD0020u, // addiu sp, sp, 0x20
            0x03E00008u, // jr    ra
            0x00000000u, // nop
        };
        const uint32_t importTable[] = {
            0x41E00000u, // IRX import magic
            0x00000000u,
            0x00000101u,
            0x63666973u, // "sifc"
            0x0000646Du, // "md"
            0x03E00008u, // jr ra
            0x24000011u, // addiu zero, zero, 17 (sceSifRegisterRpc)
            0x00000000u,
            0x00000000u,
        };

        ProgramHeader program{};
        program.type = 1u;
        program.offset = codeOffset;
        program.vaddr = loadAddress;
        program.paddr = loadAddress;
        program.filesz = 0xA0u;
        program.memsz = 0x500u;
        program.flags = 7u;
        program.align = 4u;

        std::fill(host.guest.begin() + address, host.guest.end(), 0u);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + importTableOffset,
                    importTable, sizeof(importTable));
    }

    void writeRelocatableRpcServerIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t entryAddress = 0x20u;
        constexpr uint32_t importTableAddress = 0x80u;
        constexpr uint32_t importStubAddress = importTableAddress + 20u;
        constexpr uint32_t handlerAddress = 0xC0u;
        constexpr uint32_t gpAddress = 0xD0u;
        constexpr uint32_t iopModFileOffset = 0xE0u;
        constexpr uint32_t relocationFileOffset = 0x200u;
        constexpr uint32_t sectionTableOffset = 0x240u;
        constexpr uint32_t rpcSid = 0xA11CE001u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu;
        header.ident[1] = 'E';
        header.ident[2] = 'L';
        header.ident[3] = 'F';
        header.ident[4] = 1u;
        header.ident[5] = 1u;
        header.ident[6] = 1u;
        header.type = 0xFF80u; // ET_SCE_IOPRELEXEC
        header.machine = 8u;
        header.version = 1u;
        header.entry = entryAddress;
        header.phoff = sizeof(ElfHeader);
        header.shoff = sectionTableOffset;
        header.ehsize = sizeof(ElfHeader);
        header.phentsize = sizeof(ProgramHeader);
        header.phnum = 2u;
        header.shentsize = sizeof(SectionHeader);
        header.shnum = 3u;

        const uint32_t code[] = {
            0x27BDFFE0u, // addiu sp, sp, -0x20
            0xAFBF001Cu, // sw    ra, 0x1c(sp)
            0x00002021u, // addu  a0, zero, zero
            0x3C05A11Cu, // lui   a1, 0xa11c
            0x34A5E001u, // ori   a1, a1, 0xe001
            0x3C060000u, // lui   a2, 0 (HI16 handler address)
            0x24C600C0u, // addiu a2, a2, 0xc0 (LO16 handler address)
            0x00003821u, // addu  a3, zero, zero
            0xAFA00010u, // sw    zero, 0x10(sp)
            0xAFA00014u, // sw    zero, 0x14(sp)
            0xAFA00018u, // sw    zero, 0x18(sp)
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), // jal sceSifRegisterRpc
            0x00000000u, // nop
            0x8FBF001Cu, // lw    ra, 0x1c(sp)
            0x00001021u, // addu  v0, zero, zero
            0x27BD0020u, // addiu sp, sp, 0x20
            0x03E00008u, // jr    ra
            0x00000000u, // nop
        };
        const uint32_t importTable[] = {
            0x41E00000u,
            0x00000000u,
            0x00000101u,
            0x63666973u, // "sifc"
            0x0000646Du, // "md"
            0x03E00008u,
            0x24000011u, // sceSifRegisterRpc
            0x00000000u,
        };
        const uint32_t handler[] = {
            0x03E00008u, // jr ra
            0x03801021u, // addu v0, gp, zero
        };
        constexpr uint32_t gpData = 0x47505250u; // "GPRP"
        const uint32_t iopModuleHeader[] = {
            0u,
            entryAddress,
            gpAddress,
        };

        ProgramHeader iopModule{};
        iopModule.type = 0x70000080u; // PT_SCE_IOPMOD
        iopModule.offset = iopModFileOffset;
        iopModule.filesz = sizeof(iopModuleHeader);
        iopModule.memsz = sizeof(iopModuleHeader);
        iopModule.align = 4u;

        ProgramHeader program{};
        program.type = 1u;
        program.offset = codeOffset;
        program.vaddr = 0u;
        program.paddr = 0u;
        program.filesz = gpAddress + sizeof(gpData);
        program.memsz = 0x500u;
        program.flags = 7u;
        program.align = 4u;

        SectionHeader text{};
        text.type = 1u; // SHT_PROGBITS
        text.flags = 0x6u; // SHF_ALLOC | SHF_EXECINSTR
        text.address = entryAddress;
        text.offset = codeOffset + entryAddress;
        text.size = 0xB0u;
        text.alignment = 4u;

        SectionHeader relocations{};
        relocations.type = 9u; // SHT_REL
        relocations.offset = relocationFileOffset;
        relocations.size = 3u * sizeof(Relocation);
        relocations.info = 1u; // target .text
        relocations.alignment = 4u;
        relocations.entrySize = sizeof(Relocation);

        const Relocation relocationData[] = {
            {entryAddress + 5u * sizeof(uint32_t), 5u},  // symbol 0, R_MIPS_HI16
            {entryAddress + 6u * sizeof(uint32_t), 6u},  // symbol 0, R_MIPS_LO16
            {entryAddress + 11u * sizeof(uint32_t), 4u}, // symbol 0, R_MIPS_26
        };

        std::fill(host.guest.begin() + address, host.guest.end(), 0u);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &iopModule, sizeof(iopModule));
        std::memcpy(host.guest.data() + address + sizeof(header) + sizeof(iopModule), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + iopModFileOffset,
                    iopModuleHeader, sizeof(iopModuleHeader));
        std::memcpy(host.guest.data() + address + codeOffset + entryAddress, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + importTableAddress,
                    importTable, sizeof(importTable));
        std::memcpy(host.guest.data() + address + codeOffset + handlerAddress,
                    handler, sizeof(handler));
        std::memcpy(host.guest.data() + address + codeOffset + gpAddress,
                    &gpData, sizeof(gpData));
        std::memcpy(host.guest.data() + address + relocationFileOffset,
                    relocationData, sizeof(relocationData));
        std::memcpy(host.guest.data() + address + sectionTableOffset + sizeof(SectionHeader),
                    &text, sizeof(text));
        std::memcpy(host.guest.data() + address + sectionTableOffset + 2u * sizeof(SectionHeader),
                    &relocations, sizeof(relocations));
    }

    void writeExportProviderIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t targetAddress = loadAddress + 0x60u;
        constexpr uint32_t exportTableAddress = loadAddress + 0x80u;
        constexpr uint32_t importTableAddress = loadAddress + 0xC0u;
        constexpr uint32_t importStubAddress = importTableAddress + 20u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0xF0u; program.memsz = 0xF0u; program.flags = 7u; program.align = 4u;

        const uint32_t code[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840080u,
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), 0x00000000u,
            0x8FBF001Cu, 0x00001021u,
            0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t target[] = {0x03E00008u, 0x24020042u};
        const uint32_t exportTable[] = {
            0x41C00000u, 0u, 0x00000101u,
            0x6C747374u, 0x00006269u, // "tstlib"
            loadAddress, loadAddress, loadAddress, targetAddress, 0u,
        };
        const uint32_t importTable[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64616F6Cu, 0x65726F63u, // "loadcore"
            0x03E00008u, 0x24000006u, 0u, 0u,
        };

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + 0x60u, target, sizeof(target));
        std::memcpy(host.guest.data() + address + codeOffset + 0x80u, exportTable, sizeof(exportTable));
        std::memcpy(host.guest.data() + address + codeOffset + 0xC0u, importTable, sizeof(importTable));
    }

    void writeExportConsumerIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00011000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x40u;
        constexpr uint32_t importStubAddress = importTableAddress + 20u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x80u; program.memsz = 0x80u; program.flags = 7u; program.align = 4u;

        const uint32_t code[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), 0x00000000u,
            0x8FBF000Cu, 0x27BD0010u,
            0x03E00008u, 0x00000000u,
        };
        const uint32_t importTable[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x6C747374u, 0x00006269u, // "tstlib"
            0x03E00008u, 0x24000003u, 0u, 0u,
        };

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + 0x40u, importTable, sizeof(importTable));
    }

    void writeVblankSchedulingIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t highThreadAddress = loadAddress + 0x100u;
        constexpr uint32_t lowThreadAddress = loadAddress + 0x140u;
        constexpr uint32_t thbaseTableAddress = loadAddress + 0x180u;
        constexpr uint32_t createThreadStub = thbaseTableAddress + 20u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u;
        constexpr uint32_t vblankTableAddress = loadAddress + 0x1C0u;
        constexpr uint32_t waitVblankEndStub = vblankTableAddress + 20u;
        constexpr uint32_t highThreadDescriptor = loadAddress + 0x300u;
        constexpr uint32_t lowThreadDescriptor = loadAddress + 0x320u;
        constexpr uint32_t lowThreadMarker = loadAddress + 0x400u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x500u; program.memsz = 0x500u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840300u, jal(createThreadStub), 0x00000000u,
            0x00408021u, // move s0, v0
            0x3C040001u, 0x34840320u, jal(createThreadStub), 0x00000000u,
            0x00408821u, // move s1, v0
            0x02002021u, 0x00002821u, jal(startThreadStub), 0x00000000u,
            0x02202021u, 0x00002821u, jal(startThreadStub), 0x00000000u,
            0x8FBF001Cu, 0x00001021u, 0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t highThread[] = {
            jal(waitVblankEndStub), 0x00000000u,
            jump(highThreadAddress), 0x00000000u,
        };
        const uint32_t lowThread[] = {
            0x3C080001u, 0x35080400u,
            0x24090001u, 0xAD090000u,
            0x03E00008u, 0x00000000u,
        };
        const uint32_t thbaseImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x61626874u, 0x00006573u, // "thbase"
            0x03E00008u, 0x24000004u, // CreateThread
            0x03E00008u, 0x24000006u, // StartThread
            0u, 0u,
        };
        const uint32_t vblankImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x616C6276u, 0x00006B6Eu, // "vblank"
            0x03E00008u, 0x24000005u, // WaitVblankEnd
            0u, 0u,
        };
        const uint32_t highDescriptor[] = {0u, 0u, highThreadAddress, 0x400u, 10u};
        const uint32_t lowDescriptor[] = {0u, 0u, lowThreadAddress, 0x400u, 20u};

        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t offset, const void *data, size_t size)
        {
            std::memcpy(segment.data() + offset, data, size);
        };
        put(0u, entry, sizeof(entry));
        put(0x100u, highThread, sizeof(highThread));
        put(0x140u, lowThread, sizeof(lowThread));
        put(0x180u, thbaseImports, sizeof(thbaseImports));
        put(0x1C0u, vblankImports, sizeof(vblankImports));
        put(0x300u, highDescriptor, sizeof(highDescriptor));
        put(0x320u, lowDescriptor, sizeof(lowDescriptor));

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    // MKSM: a module whose only thread spins forever, to exercise the IOP emulation budget.
    void writeSpinningThreadIrx(TestHost &host, uint32_t address, const std::vector<uint32_t> *threadCode = nullptr)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t spinThreadAddress = loadAddress + 0x100u;
        constexpr uint32_t thbaseTableAddress = loadAddress + 0x180u;
        constexpr uint32_t createThreadStub = thbaseTableAddress + 20u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u;
        constexpr uint32_t threadDescriptor = loadAddress + 0x300u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x500u; program.memsz = 0x500u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840300u, jal(createThreadStub), 0x00000000u,
            0x00402021u, 0x00002821u, jal(startThreadStub), 0x00000000u, // StartThread(v0, 0)
            0x8FBF001Cu, 0x00001021u, 0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t spinThread[] = {
            jump(spinThreadAddress), 0x00000000u,
        };
        const uint32_t thbaseImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x61626874u, 0x00006573u, // "thbase"
            0x03E00008u, 0x24000004u, // CreateThread
            0x03E00008u, 0x24000006u, // StartThread
            0u, 0u,
        };
        const uint32_t descriptor[] = {0u, 0u, spinThreadAddress, 0x400u, 10u};

        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t offset, const void *data, size_t size)
        {
            std::memcpy(segment.data() + offset, data, size);
        };
        put(0u, entry, sizeof(entry));
        if (threadCode)
            put(0x100u, threadCode->data(), threadCode->size() * sizeof(uint32_t));
        else
            put(0x100u, spinThread, sizeof(spinThread));
        put(0x180u, thbaseImports, sizeof(thbaseImports));
        put(0x300u, descriptor, sizeof(descriptor));

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    // MKSM: thread B (priority 5) sleeps 100 us; thread A (priority 10) suspends interrupts, sets [0x10400] = 1,
    // spins for about 6000 instructions (longer than B's delay and many slices), sets it to 2 and resumes them.
    // B then copies [0x10400] to [0x10404]: 2 when B waited for the end of A's section, as on the IOP (the timer
    // interrupt that ends B's delay is masked), 1 when B ran inside it.
    // MKSM: the same with options: without the critical section, and with B at A's priority (B, created first, has
    // the lower id). On the IOP B then waits until A sleeps: equal priorities do not preempt, and there is no time
    // slicing.
    void writeCriticalSectionIrx(TestHost &host, uint32_t address, bool suspendInterrupts = true, uint32_t priorityB = 5u)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t threadA = loadAddress + 0x100u;
        constexpr uint32_t threadB = loadAddress + 0x180u;
        constexpr uint32_t createThreadStub = loadAddress + 0x214u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u;
        constexpr uint32_t sleepThreadStub = createThreadStub + 16u;
        constexpr uint32_t delayThreadStub = createThreadStub + 24u;
        constexpr uint32_t suspendIntrStub = loadAddress + 0x254u;
        constexpr uint32_t resumeIntrStub = suspendIntrStub + 8u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x500u; program.memsz = 0x500u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840300u, jal(createThreadStub), 0x00000000u, // CreateThread(B)
            0x00402021u, 0x00002821u, jal(startThreadStub), 0x00000000u,  // StartThread(B, 0)
            0x3C040001u, 0x34840320u, jal(createThreadStub), 0x00000000u, // CreateThread(A)
            0x00402021u, 0x00002821u, jal(startThreadStub), 0x00000000u,  // StartThread(A, 0)
            0x8FBF001Cu, 0x00001021u, 0x03E00008u, 0x27BD0020u,
        };
        const uint32_t codeA[] = {
            0x3C040001u, 0x34840408u, suspendInterrupts ? jal(suspendIntrStub) : 0u, 0x00000000u, // CpuSuspendIntr(&state)
            0x3C080001u, 0x24090001u, 0xAD090400u,                         // [0x10400] = 1
            0x240A0800u, 0x254AFFFFu, 0x1540FFFEu, 0x00000000u,            // 2048 turns of a loop
            0x24090002u, 0xAD090400u,                                      // [0x10400] = 2
            0x3C040001u, 0x8C840408u, suspendInterrupts ? jal(resumeIntrStub) : 0u, 0x00000000u, // CpuResumeIntr(state)
            jump(threadA + 0x44u), 0x00000000u,
        };
        const uint32_t codeB[] = {
            0x24040064u, jal(delayThreadStub), 0x00000000u, // DelayThread(100)
            0x3C080001u, 0x8D090400u, 0x00000000u, 0xAD090404u, // [0x10404] = [0x10400] (load delay slot)
            jal(sleepThreadStub), 0x00000000u,
            jump(threadB + 0x24u), 0x00000000u,
        };
        const uint32_t thbaseImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x61626874u, 0x00006573u, // "thbase"
            0x03E00008u, 0x24000004u, // CreateThread
            0x03E00008u, 0x24000006u, // StartThread
            0x03E00008u, 0x24000018u, // SleepThread
            0x03E00008u, 0x24000021u, // DelayThread
            0u, 0u,
        };
        const uint32_t intrmanImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x72746E69u, 0x006E616Du, // "intrman"
            0x03E00008u, 0x24000011u, // CpuSuspendIntr
            0x03E00008u, 0x24000012u, // CpuResumeIntr
            0u, 0u,
        };
        const uint32_t descriptorB[] = {0u, 0u, threadB, 0x400u, priorityB};
        const uint32_t descriptorA[] = {0u, 0u, threadA, 0x400u, 10u};

        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t offset, const void *data, size_t size)
        {
            std::memcpy(segment.data() + offset, data, size);
        };
        put(0u, entry, sizeof(entry));
        put(0x100u, codeA, sizeof(codeA));
        put(0x180u, codeB, sizeof(codeB));
        put(0x200u, thbaseImports, sizeof(thbaseImports));
        put(0x240u, intrmanImports, sizeof(intrmanImports));
        put(0x300u, descriptorB, sizeof(descriptorB));
        put(0x320u, descriptorA, sizeof(descriptorA));

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeSifDmaIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t setDmaStub = importTableAddress + 20u;
        constexpr uint32_t dmaStatStub = setDmaStub + 8u;
        constexpr uint32_t descriptorAddress = loadAddress + 0x180u;
        constexpr uint32_t payloadAddress = loadAddress + 0x1A0u;
        constexpr uint32_t eeDestination = 0xC00u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x200u; program.memsz = 0x200u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x3C040001u, 0x34840180u, 0x24050001u,
            jal(setDmaStub), 0x00000000u,
            0x00402021u, // move a0, v0
            jal(dmaStatStub), 0x00000000u,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x6D666973u, 0x00006E61u, // "sifman"
            0x03E00008u, 0x24000007u, // sceSifSetDma
            0x03E00008u, 0x24000008u, // sceSifDmaStat
            0u, 0u,
        };
        const uint32_t descriptor[] = {
            payloadAddress, eeDestination, sizeof(uint32_t), 0u,
        };
        constexpr uint32_t payload = 0x53494621u; // "SIF!"

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memcpy(segment.data() + 0x180u, descriptor, sizeof(descriptor));
        std::memcpy(segment.data() + 0x1A0u, &payload, sizeof(payload));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeMcmanRegistrationIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t initAddress = loadAddress + 0x100u;
        constexpr uint32_t deinitAddress = loadAddress + 0x120u;
        constexpr uint32_t callbackAddress = loadAddress + 0x140u;
        constexpr uint32_t deviceAddress = loadAddress + 0x200u;
        constexpr uint32_t operationsAddress = loadAddress + 0x220u;
        constexpr uint32_t nameAddress = loadAddress + 0x280u;
        constexpr uint32_t markerAddress = loadAddress + 0x290u;
        constexpr uint32_t secrmanTableAddress = loadAddress + 0x300u;
        constexpr uint32_t secrCommandStub = secrmanTableAddress + 20u;
        constexpr uint32_t secrDeviceIdStub = secrCommandStub + 8u;
        constexpr uint32_t modloadTableAddress = loadAddress + 0x340u;
        constexpr uint32_t setKelfCallbackStub = modloadTableAddress + 20u;
        constexpr uint32_t iomanTableAddress = loadAddress + 0x380u;
        constexpr uint32_t deleteMissingDriverStub = iomanTableAddress + 20u;
        constexpr uint32_t addDriverStub = deleteMissingDriverStub + 8u;
        constexpr uint32_t deleteDriverStub = addDriverStub + 8u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x400u; program.memsz = 0x400u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        constexpr uint32_t epilogueAddress = loadAddress + 35u * sizeof(uint32_t);
        const uint32_t entry[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840140u, jal(secrCommandStub), 0x00000000u,
            0x3C040001u, 0x34840140u, jal(secrDeviceIdStub), 0x00000000u,
            0x3C040001u, 0x34840140u, jal(setKelfCallbackStub), 0x00000000u,
            0x3C040001u, 0x34840280u, jal(deleteMissingDriverStub), 0x00000000u,
            0x3C040001u, 0x34840200u, jal(addDriverStub), 0x00000000u,
            0x1440000Bu, 0x00000000u, // bnez v0, failure
            0x3C040001u, 0x34840280u, jal(deleteDriverStub), 0x00000000u,
            0x14400005u, 0x00000000u, // bnez v0, failure
            0x3C080001u, 0x8D020290u, jump(epilogueAddress), 0x00000000u,
            0x2402FFFFu, // failure: return -1
            0x8FBF001Cu, 0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t init[] = {
            0x3C080001u, 0x35080290u, 0x24090001u, 0xAD090000u,
            0x03E00008u, 0x00001021u,
        };
        const uint32_t deinit[] = {
            0x3C080001u, 0x35080290u, 0x8D090000u, 0x00000000u,
            0x25290001u, 0xAD090000u, 0x03E00008u, 0x00001021u,
        };
        const uint32_t callback[] = {0x03E00008u, 0x00001021u};
        const uint32_t device[] = {nameAddress, 0u, 0u, 0u, operationsAddress};
        uint32_t operations[17]{};
        operations[0] = initAddress;
        operations[1] = deinitAddress;
        const char name[] = "mc";
        const uint32_t secrmanImports[] = {
            0x41E00000u, 0u, 0x00000104u,
            0x72636573u, 0x006E616Du, // "secrman"
            0x03E00008u, 0x24000004u,
            0x03E00008u, 0x24000005u,
            0u, 0u,
        };
        const uint32_t modloadImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x6C646F6Du, 0x0064616Fu, // "modload"
            0x03E00008u, 0x2400000Du,
            0u, 0u,
        };
        const uint32_t iomanImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x616D6F69u, 0x0000006Eu, // "ioman"
            0x03E00008u, 0x24000015u, // DelDrv
            0x03E00008u, 0x24000014u, // AddDrv
            0x03E00008u, 0x24000015u, // DelDrv
            0u, 0u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t offset, const void *data, size_t size)
        {
            std::memcpy(segment.data() + offset, data, size);
        };
        put(0x000u, entry, sizeof(entry));
        put(0x100u, init, sizeof(init));
        put(0x120u, deinit, sizeof(deinit));
        put(0x140u, callback, sizeof(callback));
        put(0x200u, device, sizeof(device));
        put(0x220u, operations, sizeof(operations));
        put(0x280u, name, sizeof(name));
        put(0x300u, secrmanImports, sizeof(secrmanImports));
        put(0x340u, modloadImports, sizeof(modloadImports));
        put(0x380u, iomanImports, sizeof(iomanImports));

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeCdvdLifecycleIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t initStub = importTableAddress + 20u;
        constexpr uint32_t callbackStub = initStub + 8u;
        constexpr uint32_t epilogueAddress = loadAddress + 26u * sizeof(uint32_t);

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x140u; program.memsz = 0x140u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x00002021u, jal(initStub), 0x00000000u,
            0x24080001u, 0x14480012u, 0x00000000u,
            0x3C041234u, 0x34845678u, jal(callbackStub), 0x00000000u,
            0x1440000Cu, 0x00000000u,
            0x3C0489ABu, 0x3484CDEFu, jal(callbackStub), 0x00000000u,
            0x3C081234u, 0x35085678u, 0x14480004u, 0x00000000u,
            0x00001021u, jump(epilogueAddress), 0x00000000u,
            0x2402FFFFu,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64766463u, 0x006E616Du, // "cdvdman"
            0x03E00008u, 0x24000004u, // sceCdInit
            0x03E00008u, 0x24000025u, // sceCdCallback
            0u, 0u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeCdvdPvdReadIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t readBuffer = loadAddress + 0x800u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t callbackStub = importTableAddress + 20u;
        constexpr uint32_t readStub = callbackStub + 8u;
        constexpr uint32_t callbackFunction = loadAddress + 0x180u;
        constexpr uint32_t epilogueAddress = loadAddress + 26u * sizeof(uint32_t);

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x200u; program.memsz = 0x1000u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x3C040001u, 0x34840180u, jal(callbackStub), 0x00000000u,
            0x24040010u, 0x24050001u,
            0x3C060001u, 0x34C60800u, jal(readStub), 0x00000000u,
            0x1040000Cu, 0x00000000u,
            0x90C80000u, 0x24090001u, 0x15090008u, 0x00000000u,
            0x90C80001u, 0x24090043u, 0x15090004u, 0x00000000u,
            0x00001021u, jump(epilogueAddress), 0x00000000u,
            0x2402FFFFu,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64766463u, 0x006E616Du, // "cdvdman"
            0x03E00008u, 0x24000025u, // sceCdCallback
            0x03E00008u, 0x24000006u, // sceCdRead
            0u, 0u,
        };
        const uint32_t callback[] = {
            0x3C080001u, 0x350801C0u, 0xAD040000u,
            0x03E00008u, 0x00000000u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memcpy(segment.data() + (callbackFunction - loadAddress), callback, sizeof(callback));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeCdvdSeekIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t initStub = importTableAddress + 20u;
        constexpr uint32_t callbackStub = initStub + 8u;
        constexpr uint32_t seekStub = callbackStub + 8u;
        constexpr uint32_t callbackFunction = loadAddress + 0x180u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x200u; program.memsz = 0x200u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x00002021u, jal(initStub), 0x00000000u,
            0x3C040001u, 0x34840180u, jal(callbackStub), 0x00000000u,
            0x24041234u, jal(seekStub), 0x00000000u,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64766463u, 0x006E616Du, // "cdvdman"
            0x03E00008u, 0x24000004u, // sceCdInit
            0x03E00008u, 0x24000025u, // sceCdCallback
            0x03E00008u, 0x24000007u, // sceCdSeek
            0u, 0u,
        };
        const uint32_t callback[] = {
            0x3C080001u, 0x350801C0u, 0xAD040000u,
            0x03E00008u, 0x00001021u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memcpy(segment.data() + (callbackFunction - loadAddress), callback, sizeof(callback));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    bool expect(bool value, const char *message)
    {
        if (!value)
            std::cerr << "FAIL: " << message << '\n';
        return value;
    }

    // ---- MKSM: the native libsd (src/emulator/imports/iop_libsd.cpp) ---------------------------------------------
    // The sound tests drive libsd the way the IRX sound drivers do: synthetic modules call its imports by ordinal,
    // with no LIBSD.IRX loaded. The expected results are the ones of LIBSD.IRX's own functions.

    constexpr uint64_t kSoundFrame = 768u;           // IOP cycles per 48 kHz frame
    constexpr uint32_t kSoundRing = 0x00040000u;     // the stream driver's 4 KB ring: 4 blocks of 256 stereo samples
    constexpr uint32_t kSoundHandler = 0x000100C0u;  // the stream driver's transfer handler
    constexpr uint32_t kSoundState = 0x00010200u;    // +0 handler calls, +4 its a0, +8 its a1, +0xC.. start results
    constexpr uint32_t kSoundSource = 0x00030000u;   // IOP RAM the tests fill
    constexpr uint32_t kSoundCopy = 0x00030400u;     // IOP RAM a transfer reads sound RAM back into
    constexpr uint32_t kSoundError = static_cast<uint32_t>(-100);
    constexpr uint32_t kSoundBusy = static_cast<uint32_t>(-210);

    // MIPS I encodings
    constexpr uint32_t kZero = 0u, kV0 = 2u, kA0 = 4u, kA1 = 5u, kA2 = 6u, kA3 = 7u, kT0 = 8u, kT1 = 9u, kSp = 29u, kRa = 31u;
    constexpr uint32_t kNop = 0u;
    constexpr uint32_t kJrRa = 0x03E00008u;
    constexpr uint32_t mipsLui(uint32_t rt, uint32_t value) { return 0x3C000000u | (rt << 16u) | (value & 0xFFFFu); }
    constexpr uint32_t mipsOri(uint32_t rt, uint32_t rs, uint32_t value)
    {
        return 0x34000000u | (rs << 21u) | (rt << 16u) | (value & 0xFFFFu);
    }
    constexpr uint32_t mipsAddiu(uint32_t rt, uint32_t rs, int32_t value)
    {
        return 0x24000000u | (rs << 21u) | (rt << 16u) | (static_cast<uint32_t>(value) & 0xFFFFu);
    }
    constexpr uint32_t mipsSw(uint32_t rt, uint32_t offset, uint32_t base)
    {
        return 0xAC000000u | (base << 21u) | (rt << 16u) | (offset & 0xFFFFu);
    }
    constexpr uint32_t mipsLw(uint32_t rt, uint32_t offset, uint32_t base)
    {
        return 0x8C000000u | (base << 21u) | (rt << 16u) | (offset & 0xFFFFu);
    }
    constexpr uint32_t mipsJal(uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); }

    void putWords(std::vector<uint8_t> &segment, uint32_t offset, std::initializer_list<uint32_t> words)
    {
        for (const uint32_t word : words)
        {
            std::memcpy(segment.data() + offset, &word, sizeof(word));
            offset += sizeof(word);
        }
    }

    // The import table of "libsd" 1.05, as the drivers link it: one stub per ordinal, the first at +20.
    void putLibsdImports(std::vector<uint8_t> &segment, uint32_t offset, std::initializer_list<uint32_t> ordinals)
    {
        putWords(segment, offset, {0x41E00000u, 0u, 0x00000105u, 0x7362696Cu, 0x00000064u});
        offset += 20u;
        for (const uint32_t ordinal : ordinals)
        {
            putWords(segment, offset, {kJrRa, 0x24000000u | ordinal});
            offset += 8u;
        }
    }

    // A one-segment module that loads at its link address.
    void writeSoundIrx(TestHost &host, uint32_t address, uint32_t loadAddress, const std::vector<uint8_t> &segment)
    {
        constexpr uint32_t codeOffset = 0x100u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = static_cast<uint32_t>(segment.size()); program.memsz = program.filesz;
        program.flags = 7u; program.align = 4u;

        std::memset(host.guest.data() + address, 0, codeOffset + segment.size());
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    // Loads a module whose start function makes one libsd call and returns what the call returned: a second module
    // calling into the sound state another one set up.
    uint32_t callLibsd(TestHost &host, IopSubsystem &iop, uint32_t ordinal, uint32_t a0 = 0u, uint32_t a1 = 0u,
                       uint32_t a2 = 0u, uint32_t a3 = 0u, uint32_t fifth = 0u)
    {
        constexpr uint32_t imageAddress = 0x1000u;
        constexpr uint32_t loadAddress = 0x00011000u;
        constexpr uint32_t importTable = 0x80u;

        std::vector<uint8_t> segment(0x100u, 0u);
        putWords(segment, 0u, {
            mipsAddiu(kSp, kSp, -0x20), mipsSw(kRa, 0x1Cu, kSp),
            mipsLui(kT0, fifth >> 16u), mipsOri(kT0, kT0, fifth), mipsSw(kT0, 0x10u, kSp), // the fifth argument
            mipsLui(kA0, a0 >> 16u), mipsOri(kA0, kA0, a0),
            mipsLui(kA1, a1 >> 16u), mipsOri(kA1, kA1, a1),
            mipsLui(kA2, a2 >> 16u), mipsOri(kA2, kA2, a2),
            mipsLui(kA3, a3 >> 16u), mipsOri(kA3, kA3, a3),
            mipsJal(loadAddress + importTable + 20u), kNop,
            mipsLw(kRa, 0x1Cu, kSp), kNop,
            kJrRa, mipsAddiu(kSp, kSp, 0x20), // returns the call's v0
        });
        putLibsdImports(segment, importTable, {ordinal});
        writeSoundIrx(host, imageAddress, loadAddress, segment);
        const ModuleLoadResult loaded = iop.loadModuleBuffer(imageAddress);
        (void)expect(loaded.handled && loaded.moduleId > 0, "a synthetic libsd caller did not load");
        return static_cast<uint32_t>(loaded.startResult);
    }

    // The driver side of a streamed sound, as CRI ADX does it: the module sets its transfer handler on channel 0 with
    // the argument 0x1234 (#26) and starts a looping block transfer of its ring (#18), then tries to start a second
    // one. The handler counts its calls and keeps its two arguments.
    void writeStreamDriverIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTable = 0x100u;
        constexpr uint32_t setHandlerStub = loadAddress + importTable + 20u;
        constexpr uint32_t blockTransStub = setHandlerStub + 8u;

        std::vector<uint8_t> segment(0x300u, 0u);
        putWords(segment, 0u, {
            mipsAddiu(kSp, kSp, -0x20), mipsSw(kRa, 0x1Cu, kSp),
            mipsOri(kA0, kZero, 0u),                                              // channel 0
            mipsLui(kA1, kSoundHandler >> 16u), mipsOri(kA1, kA1, kSoundHandler), // handler
            mipsOri(kA2, kZero, 0x1234u),                                         // its argument
            mipsJal(setHandlerStub), kNop,                                        // sceSdSetTransIntrHandler
            mipsLui(kT0, kSoundState >> 16u), mipsOri(kT0, kT0, kSoundState),
            mipsSw(kV0, 0x0Cu, kT0),
            mipsOri(kA0, kZero, 0u), mipsOri(kA1, kZero, 0x10u),                  // channel 0, write | loop
            mipsLui(kA2, kSoundRing >> 16u), mipsOri(kA3, kZero, 0x1000u),        // the ring and its size
            mipsSw(kZero, 0x10u, kSp),
            mipsJal(blockTransStub), kNop,                                        // sceSdBlockTrans
            mipsLui(kT0, kSoundState >> 16u), mipsOri(kT0, kT0, kSoundState),
            mipsSw(kV0, 0x10u, kT0),
            mipsOri(kA0, kZero, 0u), mipsOri(kA1, kZero, 0x10u),
            mipsLui(kA2, kSoundRing >> 16u), mipsOri(kA3, kZero, 0x1000u),
            mipsJal(blockTransStub), kNop,                                        // again, while the first runs
            mipsLui(kT0, kSoundState >> 16u), mipsOri(kT0, kT0, kSoundState),
            mipsSw(kV0, 0x14u, kT0),
            mipsLw(kRa, 0x1Cu, kSp), mipsOri(kV0, kZero, 0u),
            kJrRa, mipsAddiu(kSp, kSp, 0x20),
        });
        putWords(segment, kSoundHandler - loadAddress, {
            mipsLui(kT0, kSoundState >> 16u), mipsOri(kT0, kT0, kSoundState),
            mipsLw(kT1, 0u, kT0), kNop,
            mipsAddiu(kT1, kT1, 1), mipsSw(kT1, 0u, kT0),                         // one more call
            mipsSw(kA0, 4u, kT0), mipsSw(kA1, 8u, kT0),                           // (channel, argument)
            kJrRa, kNop,
        });
        putLibsdImports(segment, importTable, {26u, 18u});
        writeSoundIrx(host, address, loadAddress, segment);
    }

    // A module standing for LIBSD.IRX: it registers a "libsd" export table whose functions return a marker each.
    void writeLibsdExportsIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t loadAddress = 0x00012000u;
        constexpr uint32_t exportTable = 0x100u;
        constexpr uint32_t importTable = 0x200u;
        constexpr uint32_t otherExport = loadAddress + 0x50u;
        constexpr uint32_t ownGetParam = loadAddress + 0x60u;
        constexpr uint32_t ownNote2Pitch = loadAddress + 0x70u;

        std::vector<uint8_t> segment(0x300u, 0u);
        putWords(segment, 0u, {
            mipsAddiu(kSp, kSp, -0x20), mipsSw(kRa, 0x1Cu, kSp),
            mipsLui(kA0, (loadAddress + exportTable) >> 16u), mipsOri(kA0, kA0, loadAddress + exportTable),
            mipsJal(loadAddress + importTable + 20u), kNop,                       // RegisterLibraryEntries
            mipsLw(kRa, 0x1Cu, kSp), mipsOri(kV0, kZero, 0u),
            kJrRa, mipsAddiu(kSp, kSp, 0x20),
        });
        putWords(segment, otherExport - loadAddress, {kJrRa, mipsOri(kV0, kZero, 0x11u)});
        putWords(segment, ownGetParam - loadAddress, {kJrRa, mipsOri(kV0, kZero, 0x99u)});
        putWords(segment, ownNote2Pitch - loadAddress, {kJrRa, mipsOri(kV0, kZero, 0x42u)});
        putWords(segment, exportTable, {0x41C00000u, 0u, 0x00000105u, 0x7362696Cu, 0x00000064u});
        for (uint32_t ordinal = 0; ordinal <= 13u; ++ordinal)
        {
            const uint32_t function = ordinal == 6u ? ownGetParam : ordinal == 13u ? ownNote2Pitch : otherExport;
            putWords(segment, exportTable + 20u + ordinal * 4u, {function});
        }
        putWords(segment, importTable, {0x41E00000u, 0u, 0x00000101u, 0x64616F6Cu, 0x65726F63u, // "loadcore"
                                        kJrRa, 0x24000006u});
        writeSoundIrx(host, address, loadAddress, segment);
    }

    uint32_t iopWord(const IopSubsystem &iop, uint32_t address)
    {
        uint32_t value = 0xDEADBEEFu;
        (void)iop.readMemory(address, &value, sizeof(value));
        return value;
    }

    // A counter of the 'spu2' debug row.
    uint64_t soundMetric(const IopSubsystem &iop, std::string_view name)
    {
        for (const DebugService &service : iop.debugSnapshot().services)
        {
            if (service.name != "spu2")
                continue;
            for (const DebugMetric &metric : service.metrics)
            {
                if (metric.name == name)
                    return metric.value;
            }
        }
        return UINT64_MAX;
    }

    uint64_t iopCycles(const IopSubsystem &iop)
    {
        return iop.debugSnapshot().emulatorCycles;
    }

    // Runs the IOP up to a cycle of its clock, in steps small enough to bypass the emulation budget.
    void runIopUntil(IopSubsystem &iop, uint64_t cycle)
    {
        for (uint64_t now = iopCycles(iop); now < cycle; now = iopCycles(iop))
            iop.runEeCycles(std::min<uint64_t>(cycle - now, 255u) * 8u);
    }

    size_t countLogs(const TestHost &host, std::string_view text)
    {
        return static_cast<size_t>(std::count_if(host.logs.begin(), host.logs.end(), [&](const std::string &message)
                                                 { return message.find(text) != std::string::npos; }));
    }

    bool loopingBlockTransferCallsHandler(TestHost &host, IopSubsystem &iop)
    {
        writeStreamDriverIrx(host, 0x100u);
        const ModuleLoadResult driver = iop.loadModuleBuffer(0x100u);
        if (!expect(driver.handled && driver.startResult == 0, "the stream driver did not start")) return false;
        if (!expect(iopWord(iop, kSoundState + 0x0Cu) == 0u,
                    "sceSdSetTransIntrHandler should return no previous handler the first time")) return false;
        if (!expect(iopWord(iop, kSoundState + 0x10u) == 0x800u,
                    "sceSdBlockTrans in loop mode should return the size of one half")) return false;
        if (!expect(iopWord(iop, kSoundState + 0x14u) == kSoundBusy,
                    "a block transfer on a channel that is transferring should be refused with -210")) return false;

        // the DMA fills the SPU2's two-block input at once, which completes the first half of the 4-block ring
        if (!expect(iopWord(iop, kSoundState) == 1u,
                    "the handler should be called once the first half has been fetched")) return false;
        if (!expect(iopWord(iop, kSoundState + 4u) == 0u && iopWord(iop, kSoundState + 8u) == 0x1234u,
                    "the transfer handler should be called with (channel, argument)")) return false;
        if (!expect(callLibsd(host, iop, 20u) == (0x01000000u | (kSoundRing + 0x800u)),
                    "sceSdBlockTransStatus should be (half 1 << 24) | DMA address")) return false;
        if (!expect(callLibsd(host, iop, 28u) == 0x1234u,
                    "sceSdGetTransIntrHandlerArgument should return the handler's argument")) return false;

        // the second half is complete when its last block is fetched: when two blocks have played
        runIopUntil(iop, 512u * kSoundFrame - 1u);
        if (!expect(iopWord(iop, kSoundState) == 1u,
                    "no interrupt should come before the last block of the second half is fetched")) return false;
        runIopUntil(iop, 512u * kSoundFrame);
        if (!expect(iopWord(iop, kSoundState) == 2u,
                    "the handler should be called at the cycle the second half is complete")) return false;
        if (!expect(soundMetric(iop, "frames") == 512u && soundMetric(iop, "blocks_fetched") == 4u &&
                        soundMetric(iop, "input_interrupts") == 2u,
                    "the spu2 debug row should count the frames, the block fetches and the interrupts")) return false;
        if (!expect(callLibsd(host, iop, 20u) == kSoundRing,
                    "the status should be half 0 and the start of the ring when the DMA starts over")) return false;
        runIopUntil(iop, 1024u * kSoundFrame);
        if (!expect(iopWord(iop, kSoundState) == 3u, "the first half should complete again one ring later")) return false;
        if (!expect(soundMetric(iop, "outside_run_cycles") != 0u && soundMetric(iop, "outside_run_cycles") < 4096u,
                    "only the module starts should count as IOP time outside the EE's cycle grants")) return false;

        // stopping returns the status of the interrupted transfer; then the address reads 0 and the half stays
        if (!expect(callLibsd(host, iop, 18u, 0u, 2u) == (0x01000000u | (kSoundRing + 0x800u)),
                    "stopping a block transfer should return its status")) return false;
        if (!expect(callLibsd(host, iop, 20u) == 0x01000000u,
                    "a stopped transfer should read address 0 and keep LIBSD's half")) return false;
        runIopUntil(iop, 2048u * kSoundFrame);
        if (!expect(iopWord(iop, kSoundState) == 3u, "a stopped transfer should raise no interrupt")) return false;
        if (!expect(callLibsd(host, iop, 26u, 0u, 0u, 0u) == kSoundHandler,
                    "sceSdSetTransIntrHandler should return the previous handler")) return false;

        // the channel is free again; "write from" (mode 3) starts at the block holding the fifth argument
        if (!expect(callLibsd(host, iop, 18u, 0u, 0x13u, kSoundRing, 0x1000u, kSoundRing + 0xC10u) == 0x800u,
                    "a stopped channel should accept a new transfer")) return false;
        if (!expect(callLibsd(host, iop, 20u) == kSoundRing + 0x400u,
                    "a transfer from the last block should wrap to the first half at once")) return false;
        if (!expect(iopWord(iop, kSoundState) == 3u, "no handler should be called once it is removed")) return false;
        if (!expect(callLibsd(host, iop, 30u) == kSoundRing + 0x400u,
                    "sceSdStopTrans should return the status of the transfer it stopped")) return false;
        if (!expect(callLibsd(host, iop, 18u, 0u, 0x13u, kSoundRing, 0x1000u, kSoundRing + 0x1000u) == kSoundError,
                    "a start address outside the buffer should be refused with -100")) return false;
        if (!expect(callLibsd(host, iop, 18u, 0u, 0x10u, 0x001FFC00u, 0x1000u) == kSoundError,
                    "a buffer outside IOP RAM should be refused with -100")) return false;
        if (!expect(callLibsd(host, iop, 18u, 0u, 0x10u, kSoundRing, 0u) == kSoundError,
                    "an empty buffer should be refused with -100")) return false;
        if (!expect(callLibsd(host, iop, 18u, 0u, 1u, kSoundRing, 0x1000u) == kSoundError &&
                        countLogs(host, "sceSdBlockTrans read mode is not supported") == 1u,
                    "a block transfer in read mode should be refused with a warning")) return false;
        return expect(countLogs(host, "unhandled import") == 0u, "the libsd imports should be handled natively");
    }

    bool voiceTransCopies(TestHost &host, IopSubsystem &iop)
    {
        constexpr uint32_t sound = 0x00020000u;
        uint8_t pattern[0x70];
        for (size_t i = 0; i < sizeof(pattern); ++i)
            pattern[i] = static_cast<uint8_t>(0x41u + i * 3u);
        if (!expect(iop.writeMemory(kSoundSource, pattern, sizeof(pattern)), "could not fill IOP RAM")) return false;

        // a write by DMA, then a read back into another buffer
        if (!expect(callLibsd(host, iop, 17u, 0u, 0u, kSoundSource, sound, sizeof(pattern)) == 0x80u,
                    "sceSdVoiceTrans should return the size rounded up to 64 bytes")) return false;
        if (!expect(callLibsd(host, iop, 17u, 0u, 1u, kSoundCopy, sound, sizeof(pattern)) == 0x80u,
                    "sceSdVoiceTrans should read sound RAM back")) return false;
        uint8_t copy[sizeof(pattern)]{};
        if (!expect(iop.readMemory(kSoundCopy, copy, sizeof(copy)) && std::memcmp(copy, pattern, sizeof(pattern)) == 0,
                    "the bytes read from sound RAM should be the bytes written to it")) return false;
        if (!expect(callLibsd(host, iop, 19u, 0u, 0u) == 1u,
                    "sceSdVoiceTransStatus should report the transfer complete")) return false;

        // by I/O (mode bit 3) on the other channel; LIBSD's transfer address drops the low 4 bits of the sound address
        if (!expect(callLibsd(host, iop, 17u, 1u, 8u, kSoundSource, sound + 0x1008u, 0x40u) == 0x40u,
                    "sceSdVoiceTrans by I/O should return the size")) return false;
        if (!expect(callLibsd(host, iop, 17u, 1u, 1u, kSoundCopy + 0x100u, sound + 0x1000u, 0x40u) == 0x40u,
                    "sceSdVoiceTrans should read on channel 1")) return false;
        if (!expect(iop.readMemory(kSoundCopy + 0x100u, copy, 0x40u) && std::memcmp(copy, pattern, 0x40u) == 0,
                    "a transfer should start at the sound address rounded down to 16 bytes")) return false;

        if (!expect(callLibsd(host, iop, 17u, 0u, 0u, kSoundSource, sound, 0u) == kSoundError,
                    "an empty voice transfer should be refused with -100")) return false;
        if (!expect(callLibsd(host, iop, 17u, 0u, 2u, kSoundSource, sound, 0x40u) == kSoundError,
                    "a voice transfer mode other than write or read should be refused with -100")) return false;
        if (!expect(callLibsd(host, iop, 17u, 0u, 0u, 0x001FFFF0u, sound, 0x40u) == kSoundError,
                    "a voice transfer from outside IOP RAM should be refused with -100")) return false;
        if (!expect(soundMetric(iop, "voice_transfers") == 4u, "the spu2 debug row should count the transfers")) return false;
        return expect(countLogs(host, "unhandled import") == 0u, "the libsd imports should be handled natively");
    }

    bool voiceTransInterrupt(TestHost &host, IopSubsystem &iop)
    {
        constexpr uint32_t sound = 0x00020000u;
        writeStreamDriverIrx(host, 0x100u);
        const ModuleLoadResult driver = iop.loadModuleBuffer(0x100u);
        if (!expect(driver.handled && driver.startResult == 0, "the stream driver did not start")) return false;
        (void)callLibsd(host, iop, 18u, 0u, 2u); // stop its stream: the handler stays on channel 0
        if (!expect(iopWord(iop, kSoundState) == 1u, "the stream's first half should have called the handler")) return false;

        // by DMA: the transfer interrupt comes 512 cycles after the call
        if (!expect(callLibsd(host, iop, 17u, 0u, 0u, kSoundSource, sound, 0x40u) == 0x40u,
                    "the voice transfer should be accepted")) return false;
        const uint64_t called = iopCycles(iop);
        runIopUntil(iop, called + 400u);
        if (!expect(iopWord(iop, kSoundState) == 1u, "the interrupt should not come with the call")) return false;
        runIopUntil(iop, called + 512u);
        if (!expect(iopWord(iop, kSoundState) == 2u, "the handler should be called when the transfer is complete")) return false;
        if (!expect(iopWord(iop, kSoundState + 4u) == 0u && iopWord(iop, kSoundState + 8u) == 0x1234u,
                    "the transfer handler should be called with (channel, argument)")) return false;

        // by I/O there is no interrupt, and channel 1 has no handler
        (void)callLibsd(host, iop, 17u, 0u, 8u, kSoundSource, sound, 0x40u);
        (void)callLibsd(host, iop, 17u, 1u, 0u, kSoundSource, sound, 0x40u);
        runIopUntil(iop, iopCycles(iop) + 2048u);
        if (!expect(iopWord(iop, kSoundState) == 2u,
                    "a transfer by I/O or on a channel without a handler should call nothing")) return false;

        // sceSdVoiceTransStatus with flag 1 waits for the transfer: its interrupt comes before the call returns
        (void)callLibsd(host, iop, 17u, 0u, 0u, kSoundSource, sound, 0x40u);
        if (!expect(callLibsd(host, iop, 19u, 0u, 1u) == 1u, "the waited transfer should be complete")) return false;
        if (!expect(iopWord(iop, kSoundState) == 3u,
                    "waiting for a transfer should deliver its interrupt at once")) return false;

        // stopping the channel drops a completion that is still to come
        (void)callLibsd(host, iop, 17u, 0u, 0u, kSoundSource, sound, 0x40u);
        if (!expect(callLibsd(host, iop, 30u) == 0u, "sceSdStopTrans with no block transfer should return 0")) return false;
        runIopUntil(iop, iopCycles(iop) + 2048u);
        if (!expect(iopWord(iop, kSoundState) == 3u, "a stopped transfer should raise no interrupt")) return false;
        return expect(soundMetric(iop, "voice_completions") == 2u,
                      "the spu2 debug row should count the completions delivered to a handler");
    }

    bool keyedOnVoiceRaisesEnvx(TestHost &host, IopSubsystem &iop)
    {
        constexpr uint32_t sound = 0x00020000u;
        // one ADPCM block that loops on itself: shift 12, filter 0; loop start + loop end + repeat
        const uint8_t block[16] = {0x0C, 0x07, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11};
        if (!expect(iop.writeMemory(kSoundSource, block, sizeof(block)), "could not fill IOP RAM")) return false;
        (void)callLibsd(host, iop, 17u, 0u, 8u, kSoundSource, sound, sizeof(block)); // upload
        (void)callLibsd(host, iop, 9u, 0x2000u, sound);   // SSA of voice 0 on core 0
        (void)callLibsd(host, iop, 5u, 0x0300u, 0x000Fu); // ADSR1: fastest attack
        (void)callLibsd(host, iop, 5u, 0x0400u, 0x0000u); // ADSR2: fastest release
        (void)callLibsd(host, iop, 5u, 0x0200u, 0x1000u); // PITCH: 48 kHz
        (void)callLibsd(host, iop, 7u, 0x1500u, 1u);      // KON
        if (!expect(callLibsd(host, iop, 6u, 0x0500u) == 0u, "ENVX should read 0 until a frame has been made")) return false;

        // 100 frames later: fewer than the batch the idle SPU2 is advanced in, so the read itself must advance it
        runIopUntil(iop, iopCycles(iop) + 100u * kSoundFrame);
        if (!expect(callLibsd(host, iop, 6u, 0x0500u) > 0u, "a keyed-on voice should raise ENVX")) return false;
        if (!expect(soundMetric(iop, "frames") >= 100u, "a libsd call should bring the SPU2 to its cycle")) return false;
        if (!expect(callLibsd(host, iop, 6u, 0x0502u) == 0u, "a voice that is not keyed on should read ENVX 0")) return false;
        if (!expect(soundMetric(iop, "active_voices") == 1u, "one voice should be playing")) return false;

        (void)callLibsd(host, iop, 7u, 0x1600u, 1u);      // KOFF
        runIopUntil(iop, iopCycles(iop) + 100u * kSoundFrame);
        if (!expect(callLibsd(host, iop, 6u, 0x0500u) == 0u, "a released voice should fall back to ENVX 0")) return false;
        return expect(soundMetric(iop, "active_voices") == 0u, "no voice should be playing after the release");
    }

    bool initLeavesLibsdState(TestHost &host, IopSubsystem &iop)
    {
        // a master volume and a running stream with its handler, then a hot init
        (void)callLibsd(host, iop, 5u, 0x0980u, 0x3FFFu); // MVOLL of core 0
        writeStreamDriverIrx(host, 0x100u);
        const ModuleLoadResult driver = iop.loadModuleBuffer(0x100u);
        if (!expect(driver.handled && iopWord(iop, kSoundState) == 1u, "the stream driver did not start")) return false;
        if (!expect(callLibsd(host, iop, 4u, 1u) == 0u, "sceSdInit should return 0")) return false;
        if (!expect((callLibsd(host, iop, 20u) & 0x00FFFFFFu) == 0u, "sceSdInit should end the block transfers")) return false;
        if (!expect(callLibsd(host, iop, 26u, 0u, 0u, 0u) == 0u, "sceSdInit should forget the transfer handlers")) return false;
        if (!expect(callLibsd(host, iop, 6u, 0x0980u) == 0x3FFFu, "a hot init should keep the master volume")) return false;
        if (!expect(callLibsd(host, iop, 12u, 2u) == 1u, "a hot init should leave the effects enabled")) return false;
        if (!expect(callLibsd(host, iop, 6u, 0x0800u) == 0x0FF0u && callLibsd(host, iop, 6u, 0x0801u) == 0x0FFCu,
                    "MMIX should be 0xFF0 on core 0 and 0xFFC on core 1")) return false;
        if (!expect(callLibsd(host, iop, 6u, 0x0D81u) == 0x7FFFu && callLibsd(host, iop, 6u, 0x0E81u) == 0x7FFFu &&
                        callLibsd(host, iop, 6u, 0x0D80u) == 0u,
                    "AVOL should let core 0 through core 1 only")) return false;
        if (!expect(callLibsd(host, iop, 8u, 0x1800u) == 0x00FFFFFFu && callLibsd(host, iop, 8u, 0x1B01u) == 0x00FFFFFFu,
                    "VMIX should route every voice")) return false;
        if (!expect(callLibsd(host, iop, 6u, 0x0200u | (23u << 1u) | 1u) == 0x3FFFu,
                    "every voice should have PITCH 0x3FFF")) return false;
        if (!expect(callLibsd(host, iop, 10u, 0x2000u | (23u << 1u) | 1u) == 0x5000u,
                    "every voice should start at the silent loop")) return false;
        const uint8_t silentLoop[16] = {0x00, 0x07};
        uint8_t copy[16];
        std::memset(copy, 0xEE, sizeof(copy));
        (void)callLibsd(host, iop, 17u, 0u, 1u, kSoundCopy, 0x5000u, sizeof(copy));
        if (!expect(iop.readMemory(kSoundCopy, copy, sizeof(copy)) && std::memcmp(copy, silentLoop, sizeof(copy)) == 0,
                    "sound RAM 0x5000 should hold LIBSD's silent looping block")) return false;

        // a cold init resets the sound unit
        if (!expect(callLibsd(host, iop, 4u, 0u) == 0u, "sceSdInit should return 0")) return false;
        if (!expect(callLibsd(host, iop, 6u, 0x0980u) == 0u, "a cold init should clear the master volume")) return false;
        if (!expect(callLibsd(host, iop, 12u, 2u) == 0u, "a cold init should leave the effects disabled")) return false;
        if (!expect(callLibsd(host, iop, 10u, 0x1D00u) == 0x001DFFFFu && callLibsd(host, iop, 10u, 0x1D01u) == 0x001FFFFFu,
                    "a cold init should end the effect areas at 0x1DFFFF and 0x1FFFFF")) return false;
        if (!expect(callLibsd(host, iop, 10u, 0x1C00u) == 0x001DFFF0u && callLibsd(host, iop, 10u, 0x1C01u) == 0x001FFFF0u,
                    "a cold init should leave the effect areas of the type 'off'")) return false;
        runIopUntil(iop, iopCycles(iop) + 2u * kSoundFrame);
        (void)callLibsd(host, iop, 6u, 0x0500u);
        if (!expect(soundMetric(iop, "active_voices") == 0u, "sceSdInit should leave no voice playing")) return false;

        // sceSdSetEffectAttr: the type places the work area below EEA, the depths are EVOL
        const struct
        {
            uint32_t core, mode;
            uint16_t depthLeft, depthRight;
            uint32_t delay, feedback;
        } attributes = {1u, 0x0105u, 0x1111u, 0x2222u, 0u, 0u};
        if (!expect(iop.writeMemory(kSoundSource, &attributes, sizeof(attributes)), "could not fill IOP RAM")) return false;
        if (!expect(callLibsd(host, iop, 23u, 1u, kSoundSource) == 0u, "sceSdSetEffectAttr should return 0")) return false;
        if (!expect(callLibsd(host, iop, 6u, 0x0B81u) == 0x1111u && callLibsd(host, iop, 6u, 0x0C81u) == 0x2222u,
                    "the effect depths should be read as 16-bit values at +8 and +0xA")) return false;
        if (!expect(callLibsd(host, iop, 10u, 0x1C01u) == 0x001FFFFFu - 0x15BCu * 8u + 1u,
                    "the effect type should place the work area below EEA")) return false;
        const uint32_t badMode = 10u;
        if (!expect(iop.writeMemory(kSoundSource + 4u, &badMode, sizeof(badMode)) &&
                        callLibsd(host, iop, 23u, 1u, kSoundSource) == kSoundError,
                    "an unknown effect type should be refused with -100")) return false;

        // sceSdCleanEffectWorkArea clears the work area of a type and nothing below it
        constexpr uint32_t areaStart = 0x001DFFFFu - 0x4D8u * 8u + 1u; // type 1 on core 0
        uint8_t area[0x20];
        std::memset(area, 0x5A, sizeof(area));
        if (!expect(iop.writeMemory(kSoundSource, area, sizeof(area)), "could not fill IOP RAM")) return false;
        (void)callLibsd(host, iop, 17u, 0u, 8u, kSoundSource, areaStart - 0x10u, sizeof(area));
        if (!expect(callLibsd(host, iop, 31u, 0u, 0u, 1u) == 0u, "sceSdCleanEffectWorkArea should return 0")) return false;
        (void)callLibsd(host, iop, 17u, 0u, 1u, kSoundCopy, areaStart - 0x10u, sizeof(area));
        if (!expect(iop.readMemory(kSoundCopy, area, sizeof(area)) &&
                        std::all_of(area, area + 0x10u, [](uint8_t value) { return value == 0x5Au; }) &&
                        std::all_of(area + 0x10u, area + 0x20u, [](uint8_t value) { return value == 0u; }),
                    "the work area should be cleared from its first byte on, and nothing below it")) return false;
        return expect(callLibsd(host, iop, 25u, 0u, 0u, 10u) == kSoundError,
                      "sceSdClearEffectWorkArea should refuse an unknown effect type with -100");
    }

    bool fallbackRunsModuleExport(TestHost &host, IopSubsystem &iop)
    {
        // with no LIBSD module an ordinal without a native form is an unhandled import
        if (!expect(callLibsd(host, iop, 13u) == 0u && countLogs(host, "unhandled import libsd:13") == 1u,
                    "an ordinal with no native form and no LIBSD module should be an unhandled import")) return false;

        writeLibsdExportsIrx(host, 0x100u);
        const ModuleLoadResult module = iop.loadModuleBuffer(0x100u);
        if (!expect(module.handled && module.startResult == 0, "the libsd export module did not start")) return false;
        if (!expect(callLibsd(host, iop, 13u) == 0x42u && callLibsd(host, iop, 13u) == 0x42u,
                    "an ordinal with no native form should run the module's own export")) return false;
        if (!expect(countLogs(host, "libsd #13 (sceSdNote2Pitch) has no native form") == 1u,
                    "each ordinal that falls back should be logged once")) return false;
        (void)callLibsd(host, iop, 5u, 0x0200u, 0x1234u);
        if (!expect(callLibsd(host, iop, 6u, 0x0200u) == 0x1234u,
                    "an ordinal with a native form should not reach the module's export")) return false;
        return expect(soundMetric(iop, "libsd_fallbacks") == 1u,
                      "the spu2 debug row should count the ordinals that fell back");
    }

    // ---- MKSM: the SPU2 paced by a sound sink (ps2x/iop/iop_sound_sink.h) ----------------------------------------
    // With a sink the SPU2 makes the frames the sink asks for instead of one every 768 IOP cycles. The tests use a
    // sink that wants what they tell it to and keeps what it is given.

    struct TestSoundSink final : IopSoundSink
    {
        size_t framesWanted() noexcept override { return wanted; }
        void writeFrames(const int16_t *stereo, size_t frames) noexcept override
        {
            samples.insert(samples.end(), stereo, stereo + frames * 2u);
            wanted -= std::min(wanted, frames);
        }
        [[nodiscard]] size_t frames() const noexcept { return samples.size() / 2u; }

        size_t wanted = 0u;
        std::vector<int16_t> samples; // interleaved left, right
    };

    // Takes the sink away when a test ends: the subsystem does not own it.
    struct SoundSinkScope
    {
        SoundSinkScope(IopSubsystem &subsystem, IopSoundSink &sink) : iop(subsystem) { iop.setSoundSink(&sink); }
        ~SoundSinkScope() { iop.setSoundSink(nullptr); }
        IopSubsystem &iop;
    };

    constexpr uint32_t kT2 = 10u, kT3 = 11u, kT4 = 12u, kT5 = 13u, kT6 = 14u;
    constexpr uint32_t mipsSh(uint32_t rt, uint32_t offset, uint32_t base)
    {
        return 0xA4000000u | (base << 21u) | (rt << 16u) | (offset & 0xFFFFu);
    }
    constexpr uint32_t mipsXori(uint32_t rt, uint32_t rs, uint32_t value)
    {
        return 0x38000000u | (rs << 21u) | (rt << 16u) | (value & 0xFFFFu);
    }
    constexpr uint32_t mipsSll(uint32_t rd, uint32_t rt, uint32_t shift) { return (rt << 16u) | (rd << 11u) | (shift << 6u); }
    constexpr uint32_t mipsSrl(uint32_t rd, uint32_t rt, uint32_t shift) { return mipsSll(rd, rt, shift) | 2u; }
    constexpr uint32_t mipsAddu(uint32_t rd, uint32_t rs, uint32_t rt)
    {
        return (rs << 21u) | (rt << 16u) | (rd << 11u) | 0x21u;
    }
    constexpr uint32_t mipsBne(uint32_t rs, uint32_t rt, int32_t instructions) // relative to the delay slot
    {
        return 0x14000000u | (rs << 21u) | (rt << 16u) | (static_cast<uint32_t>(instructions) & 0xFFFFu);
    }
    constexpr uint32_t mipsJ(uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); }

    // A streamed sound refilled the way CRI's ADX driver does it: the transfer handler only signals a semaphore
    // (handed to it through its argument), and a thread waiting on it writes the half the DMA has just finished,
    // which it learns from sceSdBlockTransStatus. The 4 KB ring (two halves of two 256-frame blocks) starts out
    // holding the samples 0..1023 on both sides, and every refill goes on counting: whatever plays a block twice or
    // skips one shows in the output. With 'spinner' a second thread of lower priority never waits, so the IOP is
    // never idle. State at kSoundState: +0 handler calls, +0xC the semaphore, +0x10 the next sample, +0x14 the
    // thread, +0x18 refills, +0x1C what sceSdBlockTrans returned.
    void writeRefillStreamDriverIrx(TestHost &host, uint32_t address, bool spinner)
    {
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t handlerEntry = loadAddress + 0x140u;
        constexpr uint32_t threadEntry = loadAddress + 0x380u;
        constexpr uint32_t spinnerEntry = loadAddress + 0x420u;
        constexpr uint32_t threadDescriptor = loadAddress + 0x240u;
        constexpr uint32_t spinnerDescriptor = loadAddress + 0x260u;
        constexpr uint32_t semaphoreDescriptor = loadAddress + 0x280u;
        constexpr uint32_t libsdTable = 0x2A0u;
        constexpr uint32_t thbaseTable = 0x2E0u;
        constexpr uint32_t thsemapTable = 0x320u;
        constexpr uint32_t setHandlerStub = loadAddress + libsdTable + 20u;
        constexpr uint32_t blockTransStub = setHandlerStub + 8u;
        constexpr uint32_t blockStatusStub = setHandlerStub + 16u;
        constexpr uint32_t createThreadStub = loadAddress + thbaseTable + 20u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u;
        constexpr uint32_t createSemaStub = loadAddress + thsemapTable + 20u;
        constexpr uint32_t signalSemaStub = createSemaStub + 8u;
        constexpr uint32_t waitSemaStub = createSemaStub + 16u;
        const auto stateInto = [](uint32_t reg) { return std::array<uint32_t, 2>{mipsLui(reg, kSoundState >> 16u), mipsOri(reg, reg, kSoundState)}; };

        // t1 = the first byte of 'blocks' blocks, t2 = the first sample: each block is 256 left then 256 right samples
        const auto fillBlocks = [](std::vector<uint32_t> &code, uint32_t blocks)
        {
            const std::initializer_list<uint32_t> words = {
                mipsAddiu(kT5, kZero, static_cast<int32_t>(blocks)),
                mipsAddiu(kT3, kZero, 256),                               // a block
                mipsSh(kT2, 0u, kT1), mipsSh(kT2, 0x200u, kT1),           // a sample, left and right
                mipsAddiu(kT2, kT2, 1), mipsAddiu(kT3, kT3, -1),
                mipsBne(kT3, kZero, -5), mipsAddiu(kT1, kT1, 2),
                mipsAddiu(kT5, kT5, -1),
                mipsBne(kT5, kZero, -9), mipsAddiu(kT1, kT1, 0x200),      // over the right samples to the next block
            };
            code.insert(code.end(), words);
        };
        const auto append = [](std::vector<uint32_t> &code, std::initializer_list<uint32_t> words)
        {
            code.insert(code.end(), words);
        };

        std::vector<uint32_t> start;
        append(start, {mipsAddiu(kSp, kSp, -0x20), mipsSw(kRa, 0x1Cu, kSp),
                       mipsLui(kT1, kSoundRing >> 16u), mipsOri(kT2, kZero, 0u)});
        fillBlocks(start, 4u);                                            // the ring holds 0..1023
        append(start, {stateInto(kT0)[0], stateInto(kT0)[1], mipsSw(kT2, 0x10u, kT0),
                       mipsLui(kA0, semaphoreDescriptor >> 16u), mipsOri(kA0, kA0, semaphoreDescriptor),
                       mipsJal(createSemaStub), kNop,
                       stateInto(kT0)[0], stateInto(kT0)[1], mipsSw(kV0, 0x0Cu, kT0),
                       mipsLui(kA0, threadDescriptor >> 16u), mipsOri(kA0, kA0, threadDescriptor),
                       mipsJal(createThreadStub), kNop,
                       stateInto(kT0)[0], stateInto(kT0)[1], mipsSw(kV0, 0x14u, kT0),
                       mipsAddu(kA0, kV0, kZero), mipsOri(kA1, kZero, 0u),
                       mipsJal(startThreadStub), kNop});
        if (spinner)
        {
            append(start, {mipsLui(kA0, spinnerDescriptor >> 16u), mipsOri(kA0, kA0, spinnerDescriptor),
                           mipsJal(createThreadStub), kNop,
                           mipsAddu(kA0, kV0, kZero), mipsOri(kA1, kZero, 0u),
                           mipsJal(startThreadStub), kNop});
        }
        append(start, {mipsOri(kA0, kZero, 0u),                                              // channel 0
                       mipsLui(kA1, handlerEntry >> 16u), mipsOri(kA1, kA1, handlerEntry),
                       mipsLui(kA2, (kSoundState + 0x0Cu) >> 16u), mipsOri(kA2, kA2, kSoundState + 0x0Cu),
                       mipsJal(setHandlerStub), kNop,                                        // sceSdSetTransIntrHandler
                       mipsOri(kA0, kZero, 0u), mipsOri(kA1, kZero, 0x10u),                  // channel 0, write | loop
                       mipsLui(kA2, kSoundRing >> 16u), mipsOri(kA3, kZero, 0x1000u),
                       mipsSw(kZero, 0x10u, kSp),
                       mipsJal(blockTransStub), kNop,                                        // sceSdBlockTrans
                       stateInto(kT0)[0], stateInto(kT0)[1], mipsSw(kV0, 0x1Cu, kT0),
                       mipsLw(kRa, 0x1Cu, kSp), mipsOri(kV0, kZero, 0u),
                       kJrRa, mipsAddiu(kSp, kSp, 0x20)});

        // the handler: one more call, and the semaphore its argument points at is signalled
        const std::vector<uint32_t> handler = {
            stateInto(kT0)[0], stateInto(kT0)[1],
            mipsLw(kT1, 0u, kT0), kNop, mipsAddiu(kT1, kT1, 1), mipsSw(kT1, 0u, kT0),
            mipsAddiu(kSp, kSp, -0x18), mipsSw(kRa, 0x10u, kSp),
            mipsLw(kA0, 0u, kA1), kNop,
            mipsJal(signalSemaStub), kNop,                                // iSignalSema
            mipsLw(kRa, 0x10u, kSp), kNop,
            kJrRa, mipsAddiu(kSp, kSp, 0x18),
        };

        // the thread: waits for the handler, then refills the half the DMA has left
        std::vector<uint32_t> thread;
        append(thread, {stateInto(kT0)[0], stateInto(kT0)[1],
                        mipsLw(kA0, 0x0Cu, kT0), kNop,
                        mipsJal(waitSemaStub), kNop,                      // WaitSema
                        mipsOri(kA0, kZero, 0u), mipsOri(kA1, kZero, 0u),
                        mipsJal(blockStatusStub), kNop,                   // sceSdBlockTransStatus
                        mipsSrl(kT0, kV0, 24u),                           // the half the DMA is on
                        mipsXori(kT0, kT0, 1u),                           // the half it has finished
                        mipsSll(kT0, kT0, 11u),                           // 0x800 bytes a half
                        mipsLui(kT1, kSoundRing >> 16u), mipsAddu(kT1, kT1, kT0),
                        stateInto(kT4)[0], stateInto(kT4)[1],
                        mipsLw(kT2, 0x10u, kT4), kNop});
        fillBlocks(thread, 2u);
        append(thread, {mipsSw(kT2, 0x10u, kT4),
                        mipsLw(kT6, 0x18u, kT4), kNop, mipsAddiu(kT6, kT6, 1), mipsSw(kT6, 0x18u, kT4),
                        mipsJ(threadEntry), kNop});

        // 0x000 start, 0x140 handler, 0x200 state, 0x240.. descriptors and import tables, 0x380 thread, 0x420 spinner
        std::vector<uint8_t> segment(0x480u, 0u);
        const auto place = [&](uint32_t offset, const std::vector<uint32_t> &words)
        {
            std::memcpy(segment.data() + offset, words.data(), words.size() * sizeof(uint32_t));
        };
        (void)expect(start.size() * 4u <= handlerEntry - loadAddress && handler.size() * 4u <= 0xC0u &&
                         thread.size() * 4u <= spinnerEntry - threadEntry,
                     "the refilling stream driver does not fit its layout");
        place(0u, start);
        place(handlerEntry - loadAddress, handler);
        place(threadEntry - loadAddress, thread);
        putWords(segment, spinnerEntry - loadAddress, {mipsJ(spinnerEntry), kNop});
        putWords(segment, threadDescriptor - loadAddress, {0x02000000u, 0u, threadEntry, 0x400u, 0x20u});
        putWords(segment, spinnerDescriptor - loadAddress, {0x02000000u, 0u, spinnerEntry, 0x400u, 0x60u});
        putWords(segment, semaphoreDescriptor - loadAddress, {0u, 0u, 0u, 1u});
        putLibsdImports(segment, libsdTable, {26u, 18u, 20u});
        putWords(segment, thbaseTable, {0x41E00000u, 0u, 0x00000101u, 0x61626874u, 0x00006573u, // "thbase"
                                        kJrRa, 0x24000004u, kJrRa, 0x24000006u});
        putWords(segment, thsemapTable, {0x41E00000u, 0u, 0x00000101u, 0x65736874u, 0x0070616Du, // "thsemap"
                                         kJrRa, 0x24000004u, kJrRa, 0x24000007u, kJrRa, 0x24000008u});
        writeSoundIrx(host, address, loadAddress, segment);
    }

    // The ring's samples reach the output at close to full scale: the sound input of core 0 at full volume, and both
    // master volumes.
    void routeSoundInputToOutput(TestHost &host, IopSubsystem &iop)
    {
        (void)callLibsd(host, iop, 5u, 0x0800u, 0x00C0u); // MMIX of core 0: the input, left and right
        (void)callLibsd(host, iop, 5u, 0x0F80u, 0x7FFFu); // BVOLL
        (void)callLibsd(host, iop, 5u, 0x1080u, 0x7FFFu); // BVOLR
        for (const uint32_t entry : {0x0980u, 0x0A80u, 0x0981u, 0x0A81u}) // MVOLL and MVOLR of both cores
            (void)callLibsd(host, iop, 5u, entry, 0x3FFFu);
    }

    // The counting stream comes out in order: both sides equal, never a step back, and no step larger than the
    // rounding of the three volumes allows.
    bool streamIsContinuous(const TestSoundSink &sink)
    {
        for (size_t frame = 0; frame < sink.frames(); ++frame)
        {
            const int left = sink.samples[frame * 2u], right = sink.samples[frame * 2u + 1u];
            if (left != right)
                return false;
            if (frame != 0u && (left < sink.samples[(frame - 1u) * 2u] || left > sink.samples[(frame - 1u) * 2u] + 2))
                return false;
        }
        return true;
    }

    // Runs the IOP in small steps until the sink has the frames or the IOP has run 'limit' cycles.
    void runIopForFrames(IopSubsystem &iop, const TestSoundSink &sink, size_t frames, uint64_t limit)
    {
        const uint64_t end = iopCycles(iop) + limit;
        while (sink.frames() < frames && iopCycles(iop) < end)
            runIopUntil(iop, iopCycles(iop) + 255u);
    }

    bool pacedSpu2FollowsSink(TestHost &host, IopSubsystem &iop)
    {
        TestSoundSink sink;
        const SoundSinkScope scope(iop, sink);
        if (!expect(soundMetric(iop, "paced") == 1u, "the spu2 debug row should say the SPU2 is paced")) return false;

        // 20 ms of the IOP's clock while the output wants nothing: the sound unit stands still
        runIopUntil(iop, iopCycles(iop) + 20u * 36864u);
        if (!expect(soundMetric(iop, "frames") == 0u && sink.frames() == 0u,
                    "a paced SPU2 should make no frame the output did not ask for")) return false;

        // the output is 480 frames short: it gets exactly those, at once
        sink.wanted = 480u;
        runIopUntil(iop, iopCycles(iop) + 4096u);
        if (!expect(sink.frames() == 480u && sink.wanted == 0u && soundMetric(iop, "frames") == 480u,
                    "a paced SPU2 should make the frames the output is short of")) return false;
        if (!expect(std::all_of(sink.samples.begin(), sink.samples.end(), [](int16_t sample) { return sample == 0; }),
                    "an idle sound unit should give silence")) return false;

        // a voice keyed on now is in the very next frames the output asks for
        const uint8_t block[16] = {0x00, 0x07, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11};
        if (!expect(iop.writeMemory(kSoundSource, block, sizeof(block)), "could not fill IOP RAM")) return false;
        (void)callLibsd(host, iop, 17u, 0u, 8u, kSoundSource, 0x00020000u, sizeof(block)); // upload
        (void)callLibsd(host, iop, 9u, 0x2000u, 0x00020000u); // SSA of voice 0 on core 0
        (void)callLibsd(host, iop, 5u, 0x0000u, 0x3FFFu);     // VOLL
        (void)callLibsd(host, iop, 5u, 0x0100u, 0x3FFFu);     // VOLR
        (void)callLibsd(host, iop, 5u, 0x0200u, 0x1000u);     // PITCH: 48 kHz
        (void)callLibsd(host, iop, 5u, 0x0300u, 0x000Fu);     // ADSR1: fastest attack
        (void)callLibsd(host, iop, 7u, 0x1800u, 1u);          // VMIXL
        (void)callLibsd(host, iop, 7u, 0x1A00u, 1u);          // VMIXR
        for (const uint32_t entry : {0x0980u, 0x0A80u, 0x0981u, 0x0A81u})
            (void)callLibsd(host, iop, 5u, entry, 0x3FFFu);   // the master volumes
        sink.samples.clear();
        (void)callLibsd(host, iop, 7u, 0x1500u, 1u);          // KON
        sink.wanted = 256u;
        runIopUntil(iop, iopCycles(iop) + 4096u);
        if (!expect(sink.frames() == 256u, "the output should get the frames it asked for after the key-on")) return false;
        return expect(sink.samples[2u * 255u] > 3000 && sink.samples[2u * 255u + 1u] > 3000,
                      "the keyed-on voice should be heard in the frames the output asked for");
    }

    bool pacedSpu2WaitsForRefill(TestHost &host, IopSubsystem &iop)
    {
        TestSoundSink sink;
        const SoundSinkScope scope(iop, sink);
        routeSoundInputToOutput(host, iop);
        writeRefillStreamDriverIrx(host, 0x100u, false);
        const ModuleLoadResult driver = iop.loadModuleBuffer(0x100u);
        if (!expect(driver.handled && driver.startResult == 0 && iopWord(iop, kSoundState + 0x1Cu) == 0x800u,
                    "the refilling stream driver did not start")) return false;
        if (!expect(iopWord(iop, kSoundState) == 1u,
                    "the first half should call the handler when the transfer starts")) return false;

        // The output is short of twelve times what the ring holds. Each half is refilled by a thread after its
        // interrupt, and the SPU2 must not read on before that thread has run: the stream comes out in order.
        constexpr size_t frames = 12000u;
        sink.wanted = frames;
        runIopForFrames(iop, sink, frames, 4'000'000u);
        if (!expect(sink.frames() == frames, "the output should get all the frames it asked for")) return false;
        if (!expect(streamIsContinuous(sink), "no block should be played twice or skipped")) return false;
        if (!expect(sink.samples[2u * (frames - 1u)] > 11900 && sink.samples[2u * (frames - 1u)] < 12000,
                    "the last frame should be the stream's twelve-thousandth sample")) return false;
        if (!expect(soundMetric(iop, "repeated_blocks") == 0u, "no block should be fetched twice unchanged")) return false;
        const uint32_t interrupts = iopWord(iop, kSoundState), refills = iopWord(iop, kSoundState + 0x18u);
        if (!expect(interrupts >= frames / 512u && (refills == interrupts || refills + 1u == interrupts),
                    "every half should have been refilled once, after its interrupt")) return false;
        return expect(soundMetric(iop, "holds") == interrupts && soundMetric(iop, "hold_timeouts") == 0u,
                      "every transfer interrupt should hold the SPU2 until the IOP is idle again");
    }

    bool pacedHoldIsBounded(TestHost &host, IopSubsystem &iop)
    {
        TestSoundSink sink;
        const SoundSinkScope scope(iop, sink);
        routeSoundInputToOutput(host, iop);
        writeRefillStreamDriverIrx(host, 0x100u, true); // with a thread that never waits: the IOP is never idle
        const ModuleLoadResult driver = iop.loadModuleBuffer(0x100u);
        if (!expect(driver.handled && driver.startResult == 0, "the refilling stream driver did not start")) return false;

        // the hold after the first interrupt lasts 3 ms of IOP time (110,592 cycles), not for ever
        sink.wanted = 2048u;
        runIopUntil(iop, iopCycles(iop) + 100'000u);
        if (!expect(sink.frames() == 0u, "the SPU2 should hold while the driver may still be refilling")) return false;
        runIopForFrames(iop, sink, 2048u, 2'000'000u);
        if (!expect(sink.frames() == 2048u, "a busy IOP should not stop the sound for ever")) return false;
        if (!expect(soundMetric(iop, "hold_timeouts") >= 3u, "the holds should have ended on their bound")) return false;
        return expect(streamIsContinuous(sink) && soundMetric(iop, "repeated_blocks") == 0u,
                      "the refill thread outranks the busy one: the stream should still come out in order");
    }
}

int main()
{
    TestHost host(0x20000u);
    IopSubsystem iop(host);

    writeMinimalIrx(host, 0x100u);
    const ModuleLoadResult result = iop.loadModuleBuffer(0x100u);
    const DebugSnapshot snapshot = iop.debugSnapshot();

    if (!expect(result.handled, "Emulator must claim IRX loads")) return 1;
    if (!expect(result.moduleId == 1, "First emulated IRX must get module id 1")) return 1;
    if (!expect(result.startResult == 7, "R3000A branch delay slot result mismatch")) return 1;
    if (!expect(snapshot.emulatorLoadedModules == 1u, "Loaded-module debug count mismatch")) return 1;
    if (!expect(snapshot.emulatorInstructions >= 5u, "Instruction counter did not advance")) return 1;

    int32_t stopResult = -1;
    if (!expect(iop.stopModule(result.moduleId, &stopResult), "Emulated module stop failed")) return 1;
    if (!expect(stopResult == 0, "Emulated module stop result mismatch")) return 1;
    if (!expect(iop.debugSnapshot().emulatorLoadedModules == 0u, "Module was not released")) return 1;

    constexpr uint32_t rpcSid = 0xF00DCAFEu;
    writeRpcServerIrx(host, 0x100u);
    const ModuleLoadResult rpcModule = iop.loadModuleBuffer(0x100u);
    if (!expect(rpcModule.handled && rpcModule.startResult == 0,
                "Synthetic RPC server IRX did not start")) return 1;
    if (!expect(iop.debugSnapshot().emulatorRpcServers == 1u,
                "Registered RPC server count mismatch")) return 1;
    if (!expect(iop.canBindRpc(rpcSid),
                "Emulator did not expose the SID registered by the IRX")) return 1;

    iop.reset();
    if (!expect(!iop.canBindRpc(rpcSid),
                "IOP reset did not remove the registered RPC server")) return 1;

    constexpr uint32_t lotrSoundSid = 0x00012345u;
    writeRpcServerIrx(host, 0x100u, lotrSoundSid);
    const ModuleLoadResult physicalSoundModule = iop.loadModuleBuffer(0x100u);
    if (!expect(physicalSoundModule.handled && physicalSoundModule.startResult == 0,
                "Synthetic physical sound RPC server did not start")) return 1;

    const uint32_t soundHandler[] = {
        0x3C020001u, // lui v0, 1
        0x34420400u, // ori v0, v0, 0x400 (registered server buffer)
        0x03E00008u, // jr ra
        0x00000000u, // nop
    };
    if (!expect(iop.writeMemory(0x00010300u, soundHandler, sizeof(soundHandler)),
                "Could not install the physical sound RPC handler")) return 1;
    constexpr uint32_t soundPayload = 0x1234ABCDu;
    std::memcpy(host.guest.data() + 0x800u, &soundPayload, sizeof(soundPayload));
    RpcRequest soundRequest{};
    soundRequest.sid = lotrSoundSid;
    soundRequest.send = {0x800u, sizeof(soundPayload)};
    soundRequest.receive = {0x900u, sizeof(soundPayload)};
    const uint64_t soundInstructionsBefore = iop.debugSnapshot().emulatorInstructions;
    const RpcResult soundResult = iop.handleRpc(soundRequest);
    uint32_t soundResponse = 0u;
    std::memcpy(&soundResponse, host.guest.data() + 0x900u, sizeof(soundResponse));
    if (!expect(soundResult.handled && soundResponse == soundPayload,
                "Physical sound RPC did not return its own payload")) return 1;
    if (!expect(iop.debugSnapshot().emulatorInstructions > soundInstructionsBefore,
                "Sound RPC did not execute the physical IOP handler")) return 1;

    constexpr uint32_t relocatableRpcSid = 0xA11CE001u;
    writeRelocatableRpcServerIrx(host, 0x100u);
    const ModuleLoadResult relocatableRpcModule = iop.loadModuleBuffer(0x100u);
    if (!expect(relocatableRpcModule.handled && relocatableRpcModule.startResult == 0,
                "Relocatable RPC server IRX did not start")) return 1;
    if (!expect(iop.canBindRpc(relocatableRpcSid),
                "R_MIPS_26 did not relocate a symbol-less IRX import call")) return 1;

    RpcRequest relocatableRequest{};
    relocatableRequest.sid = relocatableRpcSid;
    relocatableRequest.receive = {0x800u, sizeof(uint32_t)};
    const uint64_t rpcInstructionsBefore = iop.debugSnapshot().emulatorInstructions;
    const RpcResult relocatableRpcResult = iop.handleRpc(relocatableRequest);
    const uint64_t rpcInstructions = iop.debugSnapshot().emulatorInstructions - rpcInstructionsBefore;
    if (!expect(relocatableRpcResult.handled,
                "Relocatable IRX RPC handler was not dispatched")) return 1;
    if (!expect(rpcInstructions < 100u,
                "R_MIPS_HI16/LO16 did not relocate the IRX RPC handler")) return 1;
    uint32_t relocatedGpData = 0u;
    std::memcpy(&relocatedGpData, host.guest.data() + relocatableRequest.receive.address,
                sizeof(relocatedGpData));
    if (!expect(relocatedGpData == 0x47505250u,
                "Physical RPC callback did not inherit the registering module's GP")) return 1;

    iop.reset();
    writeExportProviderIrx(host, 0x100u);
    const ModuleLoadResult exportProvider = iop.loadModuleBuffer(0x100u);
    if (!expect(exportProvider.handled && exportProvider.startResult == 0,
                "Synthetic export provider did not register")) return 1;
    writeExportConsumerIrx(host, 0x500u);
    const ModuleLoadResult exportConsumer = iop.loadModuleBuffer(0x500u);
    if (!expect(exportConsumer.handled && exportConsumer.startResult == 0x42,
                "IRX export ordinal was shifted by implicit function slots")) return 1;

    iop.reset();
    constexpr uint32_t eeSource = 0x100u;
    constexpr uint32_t iopBuffer = 0x500u;
    constexpr uint32_t eeDestination = 0x900u;
    const uint32_t transferPayload = 0x53494621u; // "SIF!"
    std::memcpy(host.guest.data() + eeSource, &transferPayload, sizeof(transferPayload));
    if (!expect(iop.writeMemory(iopBuffer, &transferPayload, sizeof(transferPayload)),
                "Could not initialize physical IOP memory")) return 1;
    iop.onSifTransfer({
        SifTransferKind::SetDma,
        SifTransferPhase::AfterCopy,
        eeSource,
        iopBuffer,
        sizeof(transferPayload),
    });
    std::memset(host.guest.data() + iopBuffer, 0, sizeof(transferPayload));
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        iopBuffer,
        eeDestination,
        sizeof(transferPayload),
    });
    uint32_t stagedIopPayload = 0u;
    std::memcpy(&stagedIopPayload, host.guest.data() + iopBuffer, sizeof(stagedIopPayload));
    if (!expect(stagedIopPayload == 0u,
                "SIF notification aliased physical IOP memory into EE RAM")) return 1;
    uint32_t physicalIopPayload = 0u;
    if (!expect(iop.readMemory(iopBuffer, &physicalIopPayload, sizeof(physicalIopPayload)) &&
                    physicalIopPayload == transferPayload,
                "SIF notification corrupted physical IOP memory")) return 1;

    iop.reset();
    constexpr uint32_t sifDmaDestination = 0xC00u;
    writeSifDmaIrx(host, 0x100u);
    const ModuleLoadResult sifDmaModule = iop.loadModuleBuffer(0x100u);
    uint32_t sifDmaPayload = 0u;
    std::memcpy(&sifDmaPayload, host.guest.data() + sifDmaDestination,
                sizeof(sifDmaPayload));
    if (!expect(sifDmaModule.handled && sifDmaModule.startResult == -1,
                "sceSifDmaStat did not report the synchronous transfer as complete")) return 1;
    if (!expect(sifDmaPayload == 0x53494621u,
                "IOP sceSifSetDma did not copy the payload into EE memory")) return 1;

    iop.reset();
    writeVblankSchedulingIrx(host, 0x100u);
    const ModuleLoadResult vblankModule = iop.loadModuleBuffer(0x100u);
    if (!expect(vblankModule.handled && vblankModule.startResult == 0,
                "Synthetic VBlank scheduling IRX did not start")) return 1;
    iop.runEeCycles(8u * 4096u);
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        0x00010400u,
        0x1000u,
        sizeof(uint32_t),
    });
    uint32_t lowPriorityMarker = 0u;
    if (!expect(iop.readMemory(0x00010400u, &lowPriorityMarker, sizeof(lowPriorityMarker)),
                "Could not read the IOP scheduling marker")) return 1;
    if (!expect(lowPriorityMarker == 1u,
                "WaitVblankEnd returned immediately and starved a lower-priority IOP thread")) return 1;

    // MKSM: a busy IOP must not stall the EE executor; a large cycle request is served within a host time budget.
    iop.reset();
    writeSpinningThreadIrx(host, 0x100u);
    const ModuleLoadResult spinningModule = iop.loadModuleBuffer(0x100u);
    if (!expect(spinningModule.handled && spinningModule.startResult == 0,
                "Synthetic spinning-thread IRX did not start")) return 1;
    {
        const uint64_t cyclesBefore = iop.debugSnapshot().emulatorCycles;
        const auto start = std::chrono::steady_clock::now();
        iop.runEeCycles(8ull * 36864ull * 500ull); // half a second of IOP time requested at once
        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (!expect(elapsed < std::chrono::milliseconds(250),
                    "a spinning IOP thread stalled the caller for the whole requested time")) return 1;
        if (!expect(iop.debugSnapshot().emulatorCycles - cyclesBefore < 36864ull * 500ull,
                    "the IOP budget should leave part of a large request unrun")) return 1;
    }

    // MKSM: interpreter benchmark and behaviour guard. A thread runs a loop of loads, stores, ALU operations and
    // branches (one memory word accumulates the loop counter); the IOP runs a fixed number of cycles. The word and
    // the instruction count must not change with the speed of the interpreter. PS2X_IOP_BENCH=<million cycles>
    // runs longer and prints instructions per second (not a pass/fail check).
    iop.reset();
    {
        const uint32_t loopStart = 0x10100u + 3u * 4u;
        const std::vector<uint32_t> code = {
            0x3C080001u, 0x35080400u, 0x24090000u,                                          // lui/ori t0,0x10400; addiu t1,zero,0
            0x8D0A0000u, 0x01495021u, 0xAD0A0000u, 0x25290001u,                             // lw t2,0(t0); addu t2,t2,t1; sw t2,0(t0); addiu t1,t1,1
            0x312B00FFu, 0x14000000u | (11u << 21u) | (0xFFFFu & static_cast<uint32_t>(3 - 9)), 0x00000000u, // andi t3,t1,0xFF; bne t3,zero,lw; nop
            0x00094880u, 0x01284826u,                                                       // sll t1,t1,2; xor t1,t1,t0
            0x08000000u | ((loopStart >> 2u) & 0x03FFFFFFu), 0x00000000u,                   // j lw; nop
        };
        writeSpinningThreadIrx(host, 0x100u, &code);
        const ModuleLoadResult module = iop.loadModuleBuffer(0x100u);
        if (!expect(module.handled && module.startResult == 0, "Synthetic benchmark IRX did not start")) return 1;
        uint64_t cycles = 2000000u;
        const char *benchEnv = std::getenv("PS2X_IOP_BENCH");
        if (benchEnv && std::atoi(benchEnv) > 0)
            cycles = static_cast<uint64_t>(std::atoi(benchEnv)) * 1000000u;
        const uint64_t cyclesBefore = iopCycles(iop);
        const uint64_t instructionsBefore = iop.debugSnapshot().emulatorInstructions;
        const auto start = std::chrono::steady_clock::now();
        runIopUntil(iop, cyclesBefore + cycles);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const uint64_t instructions = iop.debugSnapshot().emulatorInstructions - instructionsBefore;
        uint32_t accumulator = 0u;
        iop.readMemory(0x00010400u, &accumulator, sizeof(accumulator));
        std::cout << "IOP bench: " << instructions << " instructions in " << seconds << " s = "
                  << static_cast<double>(instructions) / seconds / 1e6 << " M instructions/s, accumulator 0x"
                  << std::hex << accumulator << std::dec << " cycles " << (iopCycles(iop) - cyclesBefore) << '\n';
        if (!benchEnv)
        {
            if (!expect(accumulator == kBenchAccumulator && instructions == kBenchInstructions,
                        "the benchmark loop's result changed: the interpreter's behaviour differs")) return 1;
        }
    }

    // MKSM: a thread that suspended interrupts is not preempted before it resumes them
    iop.reset();
    writeCriticalSectionIrx(host, 0x100u);
    const ModuleLoadResult criticalModule = iop.loadModuleBuffer(0x100u);
    if (!expect(criticalModule.handled && criticalModule.startResult == 0,
                "Synthetic critical-section IRX did not start")) return 1;
    runIopUntil(iop, iopCycles(iop) + 40000u);
    {
        uint32_t marks[2] = {};
        if (!expect(iop.readMemory(0x00010400u, marks, sizeof(marks)),
                    "Could not read the critical-section markers")) return 1;
        if (marks[0] != 2u || marks[1] != 2u)
            std::cerr << "critical-section markers: " << marks[0] << ' ' << marks[1] << '\n';
        if (!expect(marks[0] == 2u, "the thread with interrupts suspended did not finish its section")) return 1;
        if (!expect(marks[1] == 2u,
                    "a higher-priority thread ran while another had interrupts suspended")) return 1;
    }

    // MKSM: no time slicing between threads of equal priority: B (same priority, lower id) wakes from its delay
    // while A works. A never waits (it ends in a loop), so B never gets the CPU: [0x10404] stays 0. With time
    // slicing B ran at the end of a slice and copied A's 1 (or 2).
    iop.reset();
    writeCriticalSectionIrx(host, 0x100u, false, 10u);
    const ModuleLoadResult equalModule = iop.loadModuleBuffer(0x100u);
    if (!expect(equalModule.handled && equalModule.startResult == 0, "Synthetic equal-priority IRX did not start")) return 1;
    runIopUntil(iop, iopCycles(iop) + 40000u);
    {
        uint32_t marks[2] = {};
        if (!expect(iop.readMemory(0x00010400u, marks, sizeof(marks)),
                    "Could not read the equal-priority markers")) return 1;
        if (marks[0] != 2u || marks[1] != 0u)
            std::cerr << "equal-priority markers: " << marks[0] << ' ' << marks[1] << '\n';
        if (!expect(marks[0] == 2u, "the running thread did not finish its work")) return 1;
        if (!expect(marks[1] == 0u, "a thread of equal priority took the CPU from a running one")) return 1;
    }

    // MKSM: a higher-priority thread still preempts without a critical section (B at priority 5 sees A's 1)
    iop.reset();
    writeCriticalSectionIrx(host, 0x100u, false, 5u);
    const ModuleLoadResult preemptModule = iop.loadModuleBuffer(0x100u);
    if (!expect(preemptModule.handled && preemptModule.startResult == 0, "Synthetic preemption IRX did not start")) return 1;
    runIopUntil(iop, iopCycles(iop) + 40000u);
    {
        uint32_t marks[2] = {};
        if (!expect(iop.readMemory(0x00010400u, marks, sizeof(marks)),
                    "Could not read the preemption markers")) return 1;
        if (!expect(marks[1] == 1u, "a higher-priority thread did not preempt a lower one")) return 1;
    }

    iop.reset();
    host.logs.clear();
    writeMcmanRegistrationIrx(host, 0x100u);
    const ModuleLoadResult mcmanRegistration = iop.loadModuleBuffer(0x100u);
    if (mcmanRegistration.startResult != 2)
    {
        std::cerr << "MCMAN synthetic start result: " << mcmanRegistration.startResult << '\n';
        for (const auto &message : host.logs)
            std::cerr << message << '\n';
    }
    if (!expect(mcmanRegistration.handled && mcmanRegistration.startResult == 2,
                "MCMAN callback registration or IOMAN AddDrv/DelDrv lifecycle failed")) return 1;
    const bool emittedUnhandledImport = std::any_of(
        host.logs.begin(), host.logs.end(),
        [](const std::string &message) { return message.find("unhandled import") != std::string::npos; });
    if (!expect(!emittedUnhandledImport,
                "MCMAN registration still emitted an unhandled IOP import")) return 1;

    iop.reset();
    host.logs.clear();
    writeCdvdLifecycleIrx(host, 0x100u);
    const ModuleLoadResult cdvdLifecycle = iop.loadModuleBuffer(0x100u);
    if (!expect(cdvdLifecycle.handled && cdvdLifecycle.startResult == 0,
                "CDVD init or callback replacement semantics failed")) return 1;
    const bool emittedUnhandledCdvdImport = std::any_of(
        host.logs.begin(), host.logs.end(),
        [](const std::string &message) { return message.find("unhandled import cdvdman") != std::string::npos; });
    if (!expect(!emittedUnhandledCdvdImport,
                "CDVD lifecycle still emitted an unhandled IOP import")) return 1;

    iop.reset();
    writeCdvdLifecycleIrx(host, 0x100u);
    const ModuleLoadResult cdvdAfterReset = iop.loadModuleBuffer(0x100u);
    if (!expect(cdvdAfterReset.handled && cdvdAfterReset.startResult == 0,
                "IOP reset did not clear the CDVD callback")) return 1;

    iop.reset();
    const auto uniqueSuffix = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path virtualCdRoot =
        std::filesystem::temp_directory_path() /
        ("ps2x-iop-cdvd-" + std::to_string(uniqueSuffix));
    std::error_code cdRootError;
    std::filesystem::create_directory(virtualCdRoot, cdRootError);
    if (!expect(!cdRootError, "Could not create the virtual-CD test directory")) return 1;
    host.cdRoot = virtualCdRoot.string();
    writeCdvdPvdReadIrx(host, 0x100u);
    const ModuleLoadResult cdvdPvdRead = iop.loadModuleBuffer(0x100u);
    iop.runEeCycles(4096u);
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        0x000101C0u,
        0x1000u,
        sizeof(uint32_t),
    });
    uint32_t cdvdCallbackReason = 0u;
    if (!expect(iop.readMemory(0x000101C0u, &cdvdCallbackReason, sizeof(cdvdCallbackReason)),
                "Could not read the physical CDVD callback result")) return 1;
    host.cdRoot.clear();
    std::filesystem::remove(virtualCdRoot, cdRootError);
    if (!expect(cdvdPvdRead.handled && cdvdPvdRead.startResult == 0,
                "CDVD did not expose the extracted CD root as an ISO9660 PVD")) return 1;
    if (!expect(cdvdCallbackReason == 1u,
                "CDVD read completion did not invoke the registered guest callback")) return 1;

    iop.reset();
    host.logs.clear();
    writeCdvdSeekIrx(host, 0x100u);
    const ModuleLoadResult cdvdSeek = iop.loadModuleBuffer(0x100u);
    iop.runEeCycles(4096u);
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        0x000101C0u,
        0x1100u,
        sizeof(uint32_t),
    });
    uint32_t cdvdSeekCallbackReason = 0u;
    if (!expect(iop.readMemory(0x000101C0u, &cdvdSeekCallbackReason, sizeof(cdvdSeekCallbackReason)),
                "Could not read the physical CDVD callback result")) return 1;
    if (!expect(cdvdSeek.handled && cdvdSeek.startResult == 1,
                "sceCdSeek did not accept a valid LBN")) return 1;
    if (!expect(cdvdSeekCallbackReason == 4u,
                "sceCdSeek completion did not invoke the registered callback")) return 1;
    const bool emittedUnhandledSeek = std::any_of(
        host.logs.begin(), host.logs.end(),
        [](const std::string &message)
        { return message.find("unhandled import cdvdman:7") != std::string::npos; });
    if (!expect(!emittedUnhandledSeek,
                "sceCdSeek still emitted an unhandled IOP import")) return 1;

    // MKSM: the sound drivers' libsd calls land in the native SPU2 by export ordinal.
    struct SoundTest
    {
        const char *name;
        bool (*run)(TestHost &, IopSubsystem &);
    };
    const SoundTest soundTests[] = {
        {"a looping block transfer calls its handler with (channel, argument) when each half has been fetched",
         loopingBlockTransferCallsHandler},
        {"sceSdVoiceTrans copies IOP RAM into sound RAM and back", voiceTransCopies},
        {"a voice transfer by DMA ends with the transfer interrupt", voiceTransInterrupt},
        {"a keyed-on voice raises ENVX", keyedOnVoiceRaisesEnvx},
        {"sceSdInit leaves the sound unit as LIBSD's own init does", initLeavesLibsdState},
        {"a libsd ordinal with no native form runs the loaded module's export", fallbackRunsModuleExport},
        {"with a sound sink the SPU2 makes the frames the output asks for", pacedSpu2FollowsSink},
        {"a paced SPU2 waits for the driver's refill after a transfer interrupt", pacedSpu2WaitsForRefill},
        {"the wait for a refill ends when the IOP never goes idle", pacedHoldIsBounded},
    };
    for (const SoundTest &test : soundTests)
    {
        iop.reset();
        host.logs.clear();
        if (!test.run(host, iop))
        {
            std::cerr << "FAIL: " << test.name << '\n';
            return 1;
        }
        std::cout << "PASS " << test.name << '\n';
    }

    std::cout << "ps2xIOP emulator smoke tests passed\n";
    return 0;
}
