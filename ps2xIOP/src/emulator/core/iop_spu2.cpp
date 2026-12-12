#include "iop_spu2.h"

#include "iop_memory.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

// MKSM: native SPU2 core (see iop_spu2.h). The DSP (ADPCM, ADSR, pitch, mixing) follows psx-spx and PCSX2's SPU2.
namespace ps2x::iop::detail
{
    namespace
    {
        constexpr int32_t kAdpcmFilters[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

        // MKSM: the SPU's 4-point gaussian interpolation table (psx-spx, "4-Point Gaussian Interpolation"); each set of
        // four taps sums to 0x7F7F-0x7F81
        constexpr int16_t kGaussTable[512] = {
            -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
            0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 3, 3,
            3, 4, 4, 5, 5, 6, 7, 7, 8, 9, 9, 10, 11, 12, 13, 14,
            15, 16, 17, 18, 19, 21, 22, 24, 25, 27, 28, 30, 32, 33, 35, 37,
            39, 41, 44, 46, 48, 51, 53, 56, 58, 61, 64, 67, 70, 73, 77, 80,
            84, 87, 91, 95, 99, 103, 107, 111, 116, 120, 125, 130, 135, 140, 145, 150,
            156, 161, 167, 173, 179, 186, 192, 199, 205, 212, 219, 227, 234, 242, 250, 257,
            266, 274, 283, 291, 300, 309, 319, 328, 338, 348, 358, 369, 379, 390, 401, 412,
            424, 436, 448, 460, 473, 485, 498, 512, 525, 539, 553, 567, 582, 597, 612, 627,
            643, 659, 675, 692, 708, 726, 743, 761, 779, 797, 816, 835, 854, 874, 894, 914,
            935, 956, 977, 999, 1020, 1043, 1066, 1089, 1112, 1136, 1160, 1184, 1209, 1234, 1260, 1286,
            1312, 1339, 1366, 1394, 1422, 1450, 1479, 1508, 1537, 1567, 1598, 1628, 1660, 1691, 1723, 1756,
            1789, 1822, 1856, 1890, 1924, 1959, 1995, 2031, 2067, 2104, 2141, 2179, 2217, 2256, 2295, 2334,
            2374, 2415, 2456, 2497, 2539, 2582, 2624, 2668, 2712, 2756, 2801, 2846, 2892, 2938, 2985, 3032,
            3079, 3128, 3176, 3225, 3275, 3325, 3376, 3427, 3479, 3531, 3584, 3637, 3691, 3745, 3799, 3855,
            3910, 3967, 4023, 4081, 4138, 4197, 4255, 4315, 4374, 4435, 4495, 4557, 4619, 4681, 4744, 4807,
            4871, 4935, 5000, 5065, 5131, 5197, 5264, 5332, 5399, 5468, 5536, 5606, 5676, 5746, 5817, 5888,
            5959, 6032, 6104, 6177, 6251, 6325, 6400, 6475, 6550, 6626, 6702, 6779, 6856, 6934, 7012, 7091,
            7170, 7249, 7329, 7409, 7490, 7571, 7653, 7735, 7817, 7900, 7983, 8066, 8150, 8234, 8319, 8404,
            8489, 8575, 8661, 8748, 8834, 8922, 9009, 9097, 9185, 9273, 9362, 9451, 9541, 9630, 9720, 9811,
            9901, 9992, 10083, 10174, 10266, 10358, 10450, 10542, 10635, 10727, 10820, 10913, 11007, 11100, 11194, 11288,
            11382, 11476, 11571, 11665, 11760, 11855, 11950, 12045, 12140, 12236, 12331, 12427, 12522, 12618, 12714, 12809,
            12905, 13001, 13097, 13193, 13289, 13385, 13481, 13577, 13673, 13769, 13865, 13961, 14056, 14152, 14248, 14343,
            14439, 14534, 14630, 14725, 14820, 14915, 15010, 15104, 15199, 15293, 15387, 15481, 15575, 15669, 15762, 15855,
            15948, 16041, 16133, 16226, 16317, 16409, 16500, 16592, 16682, 16773, 16863, 16953, 17042, 17131, 17220, 17308,
            17396, 17484, 17571, 17658, 17744, 17830, 17916, 18001, 18086, 18170, 18254, 18337, 18420, 18502, 18584, 18665,
            18746, 18826, 18905, 18985, 19063, 19141, 19219, 19295, 19372, 19447, 19522, 19597, 19671, 19744, 19816, 19888,
            19959, 20030, 20100, 20169, 20238, 20306, 20373, 20439, 20505, 20570, 20634, 20698, 20760, 20822, 20884, 20944,
            21004, 21063, 21121, 21178, 21235, 21290, 21345, 21399, 21452, 21505, 21556, 21607, 21657, 21706, 21754, 21801,
            21848, 21893, 21938, 21982, 22025, 22066, 22107, 22148, 22187, 22225, 22262, 22299, 22334, 22369, 22402, 22435,
            22467, 22498, 22527, 22556, 22584, 22611, 22637, 22662, 22686, 22709, 22731, 22752, 22772, 22791, 22809, 22826,
            22842, 22857, 22872, 22885, 22897, 22908, 22918, 22927, 22935, 22942, 22948, 22953, 22957, 22960, 22962, 22963,
        };

        // libsd ids (entry >> 8), in the order of LIBSD's register table
        enum : uint32_t
        {
            IdVolL = 0x00, IdVolR = 0x01, IdPitch = 0x02, IdAdsr1 = 0x03, IdAdsr2 = 0x04, IdEnvx = 0x05, IdVolXL = 0x06,
            IdVolXR = 0x07, IdMmix = 0x08, IdMvolL = 0x09, IdMvolR = 0x0A, IdEvolL = 0x0B, IdEvolR = 0x0C, IdAvolL = 0x0D,
            IdAvolR = 0x0E, IdBvolL = 0x0F, IdBvolR = 0x10, IdMvolXL = 0x11, IdMvolXR = 0x12,
            IdPmon = 0x13, IdNon = 0x14, IdKon = 0x15, IdKoff = 0x16, IdEndx = 0x17, IdVmixL = 0x18, IdVmixEL = 0x19,
            IdVmixR = 0x1A, IdVmixER = 0x1B,
            IdEsa = 0x1C, IdEea = 0x1D, IdTsa = 0x1E, IdIrqa = 0x1F, IdSsa = 0x20, IdLsa = 0x21, IdNax = 0x22,
        };

        int16_t clamp16(int32_t value) noexcept
        {
            return static_cast<int16_t>(std::clamp(value, -32768, 32767));
        }

        int16_t clamp16(int64_t value) noexcept
        {
            return static_cast<int16_t>(std::clamp<int64_t>(value, -32768, 32767));
        }

        // voice / core volume: fixed mode (bit 15 = 0) = 15-bit signed; sweep mode applies its target at once
        int32_t volumeOf(uint16_t value) noexcept
        {
            if ((value & 0x8000u) == 0u)
                return static_cast<int16_t>(value << 1u) >> 1; // -0x4000..0x3FFF
            return (value & 0x2000u) != 0u ? 0 : 0x3FFF;
        }

        // MKSM: a fixed volume as a level (0x7FFF = 1.0); a sweep register read as the old "applied at once" value
        int32_t levelOfFixed(uint16_t value) noexcept
        {
            return std::clamp(volumeOf(value) * 2, -0x8000, 0x7FFF); // SignExtend16(value << 1), as PCSX2
        }

        bool envFlag(const char *name, bool fallback) noexcept
        {
            const char *text = std::getenv(name);
            return text && *text ? *text != '0' : fallback;
        }

        uint32_t idOf(uint32_t entry) noexcept { return (entry >> 8u) & 0xFFu; }
        uint32_t coreOf(uint32_t entry) noexcept { return entry & 1u; }
        uint32_t voiceOf(uint32_t entry) noexcept { return (entry >> 1u) & 0x1Fu; }

        uint64_t hashBytes(const uint8_t *bytes, size_t size) noexcept // FNV-1a
        {
            uint64_t hash = 0xCBF29CE484222325ull;
            for (size_t i = 0; i < size; ++i)
                hash = (hash ^ bytes[i]) * 0x100000001B3ull;
            return hash;
        }
    }

    IopSpu2::IopSpu2(const IopMemory &memory) : m_memory(memory), m_ram(RamHalfwords)
    {
        m_sweeps = envFlag("PS2X_SPU2_SWEEP", true);
        m_wetAsDry = envFlag("PS2X_SPU2_WET_AS_DRY", false);
        m_output.reserve(2u * 4096u);
        reset();
    }

    void IopSpu2::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        m_cores = {};
        m_inputs = {};
        m_output.clear();
        m_lastCycle = 0;
        m_framesProduced = 0;
        m_blocksFetched = 0;
        m_repeatedBlocks = 0;
        m_traceLines = 0;
    }

    void IopSpu2::initCore(uint32_t core)
    {
        m_cores[core & 1u] = Core{};
        stopInput(core);
    }

    // ---- parameters ----------------------------------------------------------------------------------------------

    void IopSpu2::setParam(uint32_t entry, uint16_t value)
    {
        Core &c = m_cores[coreOf(entry)];
        const uint32_t voice = voiceOf(entry);
        switch (idOf(entry))
        {
        case IdVolL:
            if (voice < VoicesPerCore)
            {
                Voice &v = c.voices[voice];
                v.volL = value;
                if ((value & 0x8000u) == 0u || !m_sweeps)
                    v.slideL.level = levelOfFixed(value); // a sweep starts from where the volume is
            }
            break;
        case IdVolR:
            if (voice < VoicesPerCore)
            {
                Voice &v = c.voices[voice];
                v.volR = value;
                if ((value & 0x8000u) == 0u || !m_sweeps)
                    v.slideR.level = levelOfFixed(value);
            }
            break;
        case IdPitch: if (voice < VoicesPerCore) c.voices[voice].pitch = value; break;
        case IdAdsr1: if (voice < VoicesPerCore) c.voices[voice].adsr1 = value; break;
        case IdAdsr2: if (voice < VoicesPerCore) c.voices[voice].adsr2 = value; break;
        case IdMmix: c.mmix = value; break;
        case IdMvolL: c.mvolL = value; break;
        case IdMvolR: c.mvolR = value; break;
        case IdEvolL: c.evolL = value; break;
        case IdEvolR: c.evolR = value; break;
        case IdAvolL: c.avolL = value; break;
        case IdAvolR: c.avolR = value; break;
        case IdBvolL: c.bvolL = value; break;
        case IdBvolR: c.bvolR = value; break;
        default: break; // ENVX / VOLX / MVOLX are read-only
        }
    }

    uint16_t IopSpu2::getParam(uint32_t entry) const
    {
        const Core &c = m_cores[coreOf(entry)];
        const uint32_t voice = std::min(voiceOf(entry), VoicesPerCore - 1u);
        const Voice &v = c.voices[voice];
        switch (idOf(entry))
        {
        case IdVolL: return v.volL;
        case IdVolR: return v.volR;
        case IdPitch: return v.pitch;
        case IdAdsr1: return v.adsr1;
        case IdAdsr2: return v.adsr2;
        case IdEnvx: return static_cast<uint16_t>(v.envelope);
        case IdVolXL: return static_cast<uint16_t>(v.slideL.level);
        case IdVolXR: return static_cast<uint16_t>(v.slideR.level);
        case IdMmix: return c.mmix;
        case IdMvolL: return c.mvolL;
        case IdMvolR: return c.mvolR;
        case IdEvolL: return c.evolL;
        case IdEvolR: return c.evolR;
        case IdAvolL: return c.avolL;
        case IdAvolR: return c.avolR;
        case IdBvolL: return c.bvolL;
        case IdBvolR: return c.bvolR;
        case IdMvolXL: return static_cast<uint16_t>(volumeOf(c.mvolL) << 1);
        case IdMvolXR: return static_cast<uint16_t>(volumeOf(c.mvolR) << 1);
        default: return 0;
        }
    }

    // ---- switches (24-bit voice masks) ---------------------------------------------------------------------------

    void IopSpu2::setSwitch(uint32_t entry, uint32_t mask)
    {
        Core &c = m_cores[coreOf(entry)];
        mask &= 0xFFFFFFu;
        switch (idOf(entry))
        {
        case IdPmon: c.pmon = mask; break;
        case IdNon: c.non = mask; break;
        case IdKon: keyOn(c, mask); break;
        case IdKoff: keyOff(c, mask); break;
        case IdEndx: c.endx = 0; break; // writing ENDX clears it
        case IdVmixL: c.vmixL = mask; break;
        case IdVmixEL: c.vmixEL = mask; break;
        case IdVmixR: c.vmixR = mask; break;
        case IdVmixER: c.vmixER = mask; break;
        default: break;
        }
    }

    uint32_t IopSpu2::getSwitch(uint32_t entry) const
    {
        const Core &c = m_cores[coreOf(entry)];
        switch (idOf(entry))
        {
        case IdPmon: return c.pmon;
        case IdNon: return c.non;
        case IdEndx: return c.endx;
        case IdVmixL: return c.vmixL;
        case IdVmixEL: return c.vmixEL;
        case IdVmixR: return c.vmixR;
        case IdVmixER: return c.vmixER;
        default: return 0; // KON / KOFF read back as 0
        }
    }

    // ---- addresses (libsd: byte addresses, 16-byte aligned; stored as halfwords) ---------------------------------

    void IopSpu2::setAddr(uint32_t entry, uint32_t byteAddress)
    {
        Core &c = m_cores[coreOf(entry)];
        const uint32_t halfwords = (byteAddress >> 1u) & (RamHalfwords - 1u) & ~7u;
        const uint32_t voice = voiceOf(entry);
        switch (idOf(entry))
        {
        case IdEsa: c.esa = halfwords; break;
        case IdEea: c.eea = halfwords; break;
        case IdTsa: c.tsa = halfwords; break;
        case IdIrqa: c.irqa = halfwords; break;
        case IdSsa:
            if (voice < VoicesPerCore)
                c.voices[voice].ssa = halfwords;
            break;
        case IdLsa:
            if (voice < VoicesPerCore)
            {
                c.voices[voice].lsa = halfwords;
                c.voices[voice].lsaFromDriver = true; // the driver's loop start wins over block flags
            }
            break;
        case IdNax:
            if (voice < VoicesPerCore)
            {
                Voice &v = c.voices[voice];
                v.nax = halfwords;
                v.playBlock = halfwords; // reads back as written until the next block is decoded
                v.playStarted = false;
            }
            break;
        default: break;
        }
    }

    uint32_t IopSpu2::getAddr(uint32_t entry) const
    {
        const Core &c = m_cores[coreOf(entry)];
        const Voice &v = c.voices[std::min(voiceOf(entry), VoicesPerCore - 1u)];
        uint32_t halfwords = 0;
        switch (idOf(entry))
        {
        case IdEsa: halfwords = c.esa; break;
        case IdEea: halfwords = c.eea; break;
        case IdTsa: halfwords = c.tsa; break;
        case IdIrqa: halfwords = c.irqa; break;
        case IdSsa: halfwords = v.ssa; break;
        case IdLsa: halfwords = v.lsa; break;
        case IdNax: halfwords = naxOf(v); break;
        default: break;
        }
        return halfwords << 1u;
    }

    // NAX as PCSX2 reports NextA: always inside the block being played (block + 1 .. block + 7). 'nax' is the next
    // block to decode, which during the last samples of a block already lies past it.
    uint32_t IopSpu2::naxOf(const Voice &v) noexcept
    {
        if (!v.playStarted)
            return (v.playBlock | 1u) & (RamHalfwords - 1u);
        const uint32_t played = std::min<uint32_t>(v.decodedIndex, 27u) / 4u; // 0..6 (4 samples per halfword)
        return (v.playBlock + 1u + played) & (RamHalfwords - 1u);
    }

    // sceSdSetCoreAttr ids (entry & ~1): 2 effect enable, 4 IRQ enable, 6 mute, 8 noise clock, 0xA SPDIF mode
    void IopSpu2::setCoreAttr(uint32_t entry, uint32_t value)
    {
        Core &c = m_cores[coreOf(entry)];
        switch (entry & ~1u)
        {
        case 2: c.attr = static_cast<uint16_t>((c.attr & ~0x0080u) | (value ? 0x0080u : 0u)); break;
        case 4: c.attr = static_cast<uint16_t>((c.attr & ~0x0040u) | (value ? 0x0040u : 0u)); break;
        case 6: c.attr = static_cast<uint16_t>((c.attr & ~0x4000u) | (value ? 0x4000u : 0u)); break;
        case 8: c.attr = static_cast<uint16_t>((c.attr & ~0x3F00u) | ((value & 0x3Fu) << 8u)); break;
        default: break;
        }
    }

    uint32_t IopSpu2::getCoreAttr(uint32_t entry) const
    {
        const Core &c = m_cores[coreOf(entry)];
        switch (entry & ~1u)
        {
        case 2: return (c.attr >> 7u) & 1u;
        case 4: return (c.attr >> 6u) & 1u;
        case 6: return (c.attr >> 14u) & 1u;
        case 8: return (c.attr >> 8u) & 0x3Fu;
        default: return 0u;
        }
    }

    // ---- sound RAM -------------------------------------------------------------------------------------------------

    void IopSpu2::writeSampleRam(uint32_t byteAddress, const uint8_t *source, size_t bytes)
    {
        uint32_t halfword = byteAddress >> 1u;
        for (size_t i = 0; i + 1u < bytes; i += 2u)
            m_ram[halfword++ & (RamHalfwords - 1u)] = static_cast<uint16_t>(source[i] | (source[i + 1u] << 8u));
    }

    void IopSpu2::readSampleRam(uint32_t byteAddress, uint8_t *destination, size_t bytes) const
    {
        uint32_t halfword = byteAddress >> 1u;
        for (size_t i = 0; i + 1u < bytes; i += 2u)
        {
            const uint16_t value = m_ram[halfword++ & (RamHalfwords - 1u)];
            destination[i] = static_cast<uint8_t>(value);
            destination[i + 1u] = static_cast<uint8_t>(value >> 8u);
        }
    }

    void IopSpu2::clearSampleRam(uint32_t byteAddress, size_t bytes)
    {
        uint32_t halfword = byteAddress >> 1u;
        for (size_t i = 0; i + 1u < bytes; i += 2u)
            m_ram[halfword++ & (RamHalfwords - 1u)] = 0u;
    }

    // ---- ADMA core input -------------------------------------------------------------------------------------------
    // The hardware's input FIFO holds two blocks. The DMA fills it at once when the transfer starts, then refills a
    // slot as soon as its block has played, so each block is copied one block ahead of playback and a later write to
    // a block already fetched is not heard. The driver learns that it may rewrite a half from the transfer interrupt
    // raised when the last block of that half has been fetched, and from the half bit of the status.

    bool IopSpu2::startInput(uint32_t core, uint32_t iopAddress, uint32_t bytes, bool loop, uint32_t startOffset)
    {
        Input &in = m_inputs[core & 1u];
        const uint64_t interrupts = in.interrupts;
        in = Input{};
        in.interrupts = interrupts;
        const uint32_t size = bytes & ~(InputBlockBytes - 1u); // whole 1 KB L/R blocks
        const uint32_t physical = IopMemory::physicalAddress(iopAddress);
        if (size == 0u || physical > IopMemory::RamSize || size > IopMemory::RamSize - physical || startOffset >= size)
            return false;
        in.active = true;
        in.loop = loop;
        in.address = iopAddress;
        in.size = size;
        in.offset = startOffset & ~(InputBlockBytes - 1u);       // the DMA starts at the block holding the start
        in.half = loop && in.offset >= size / 2u ? 1u : 0u;      // inside the second half: that half is transferred
        in.hashes.assign((size / InputBlockBytes) * 2u, 0u);
        in.fetched.assign(size / InputBlockBytes, 0u);
        fetchInputBlock(in);
        if (in.loop || in.offset < in.size)
            fetchInputBlock(in);
        return true;
    }

    void IopSpu2::stopInput(uint32_t core)
    {
        Input &in = m_inputs[core & 1u];
        in.active = false;
        in.queued = 0u;
    }

    bool IopSpu2::inputBusy(uint32_t core) const noexcept
    {
        const Input &in = m_inputs[core & 1u];
        return in.active && (in.loop || in.offset < in.size);
    }

    uint32_t IopSpu2::inputStatus(uint32_t core) const noexcept
    {
        const Input &in = m_inputs[core & 1u];
        if (!inputBusy(core))
            return 0u;
        return (in.half << 24u) | ((in.address + in.offset) & 0xFFFFFFu);
    }

    void IopSpu2::fetchInputBlock(Input &in)
    {
        const uint32_t slot = (in.playSlot + in.queued) & 1u;
        const uint32_t block = in.offset / InputBlockBytes;
        uint8_t *bytes = reinterpret_cast<uint8_t *>(in.slots[slot].data());
        if (!m_memory.readRam(in.address + in.offset, bytes, InputBlockBytes))
            std::fill_n(bytes, InputBlockBytes, uint8_t{0});
        for (uint32_t side = 0; side < 2u; ++side)
        {
            const uint8_t *samples = bytes + side * (InputBlockBytes / 2u);
            const bool silent = std::all_of(samples, samples + InputBlockBytes / 2u, [](uint8_t b) { return b == 0u; });
            const uint64_t hash = hashBytes(samples, InputBlockBytes / 2u);
            uint64_t &previous = in.hashes[block * 2u + side];
            if (!silent && in.fetched[block] != 0u && previous == hash)
                ++m_repeatedBlocks;
            previous = hash;
        }
        in.fetched[block] = 1u;
        ++in.queued;
        ++m_blocksFetched;

        const uint32_t before = in.offset;
        const uint32_t halfPoint = in.size / 2u;
        in.offset += InputBlockBytes;
        if (in.loop)
        {
            if (before < halfPoint && in.offset >= halfPoint)
            {
                in.half = 1u; // the first half has been transferred: the DMA moves on to the second
                ++in.interrupts;
            }
            if (in.offset >= in.size)
            {
                in.offset = 0u; // the second half too: the DMA starts over with the first
                in.half = 0u;
                ++in.interrupts;
            }
        }
        else if (in.offset >= in.size)
        {
            ++in.interrupts; // the whole buffer has been transferred
        }
    }

    // One frame of the input: sample n of the block being played, left from the first 512 bytes, right from the next.
    void IopSpu2::inputSample(uint32_t core, int32_t &left, int32_t &right)
    {
        Input &in = m_inputs[core];
        if (!in.active)
            return;
        const auto &slot = in.slots[in.playSlot];
        const int32_t l = slot[in.position], r = slot[InputBlockFrames + in.position];
        const Core &c = m_cores[core];
        // BVOL (sound-data input volume) is a plain 16-bit signed level (0x7FFF = 1.0), not the voice volume format
        // with fixed/sweep modes.
        const auto inputVolume = [](uint16_t v) { return static_cast<int32_t>(static_cast<int16_t>(v)) >> 1; };
        if ((c.mmix & 0x0080u) != 0u) // MMIX sound-input bits: the driver enables them while its stream runs
            left += (l * inputVolume(c.bvolL)) >> 14;
        if ((c.mmix & 0x0040u) != 0u)
            right += (r * inputVolume(c.bvolR)) >> 14;
        if (++in.position < InputBlockFrames)
            return;
        // the block has played: its slot is free, and the DMA refills it with the next block of the buffer
        in.position = 0u;
        in.playSlot ^= 1u;
        --in.queued;
        if (in.loop || in.offset < in.size)
            fetchInputBlock(in);
        if (in.queued == 0u)
            in.active = false; // one-shot: the last block has played
    }

    uint64_t IopSpu2::nextEventCycle() const noexcept
    {
        uint64_t next = UINT64_MAX;
        for (const Input &in : m_inputs)
        {
            if (in.active)
                next = std::min(next, m_lastCycle + static_cast<uint64_t>(InputBlockFrames - in.position) * CyclesPerFrame);
        }
        return next;
    }

    // ---- voices ------------------------------------------------------------------------------------------------------

    void IopSpu2::keyOn(Core &c, uint32_t mask)
    {
        for (uint32_t index = 0; index < VoicesPerCore; ++index)
        {
            if ((mask & (1u << index)) == 0u)
                continue;
            Voice &v = c.voices[index];
            const uint32_t coreIndex = static_cast<uint32_t>(&c - m_cores.data());
            if (m_trace && v.active && !v.heard)
                traceUnheard(coreIndex, index, v, "key-on again before it was heard");
            Voice fresh{};
            fresh.slideL = v.slideL;
            fresh.slideR = v.slideR;
            fresh.volL = v.volL;
            fresh.volR = v.volR;
            fresh.pitch = v.pitch;
            fresh.adsr1 = v.adsr1;
            fresh.adsr2 = v.adsr2;
            fresh.ssa = v.ssa;
            fresh.active = true;
            fresh.nax = v.ssa & ~7u;
            fresh.lsa = v.ssa & ~7u;
            fresh.playBlock = v.ssa & ~7u; // NAX reads SSA | 1 until the first block is decoded (PCSX2 Start())
            fresh.phase = Voice::Phase::Attack;
            v = fresh;
            c.endx &= ~(1u << index);
            if (m_trace)
                traceKeyOn(coreIndex, index, c, v);
        }
    }

    void IopSpu2::keyOff(Core &c, uint32_t mask)
    {
        for (uint32_t index = 0; index < VoicesPerCore; ++index)
        {
            Voice &v = c.voices[index];
            if ((mask & (1u << index)) != 0u && v.active)
            {
                v.phase = Voice::Phase::Release;
                v.envelopeCounter = 0;
            }
        }
    }

    void IopSpu2::decodeBlock(Core &c, uint32_t index)
    {
        Voice &v = c.voices[index];
        // end of the previous block: with the end flag jump to LSA; without "repeat" the voice stops
        if ((v.blockFlags & 1u) != 0u)
        {
            c.endx |= 1u << index;
            v.nax = v.lsa;
            if ((v.blockFlags & 2u) == 0u)
            {
                v.active = false;
                v.phase = Voice::Phase::Off;
                v.envelope = 0;
            }
        }
        v.blockFlags = 0;
        if (!v.active)
            return;

        const uint32_t block = v.nax & (RamHalfwords - 1u);
        const uint16_t header = m_ram[block];
        uint32_t shift = header & 0xFu;
        if (shift > 12u)
            shift = 9u;
        const uint32_t filter = std::min<uint32_t>((header >> 4u) & 7u, 4u);
        v.blockFlags = static_cast<uint8_t>(header >> 8u);
        if ((v.blockFlags & 4u) != 0u && !v.lsaFromDriver)
            v.lsa = block;

        for (uint32_t word = 1; word < 8u; ++word)
        {
            const uint16_t packed = m_ram[(block + word) & (RamHalfwords - 1u)];
            for (uint32_t nibble = 0; nibble < 4u; ++nibble)
            {
                const int32_t raw = static_cast<int16_t>(((packed >> (nibble * 4u)) & 0xFu) << 12u) >> shift;
                const int32_t predicted = (v.hist1 * kAdpcmFilters[filter][0] + v.hist2 * kAdpcmFilters[filter][1] + 32) >> 6;
                const int16_t sample = clamp16(raw + predicted);
                v.hist2 = v.hist1;
                v.hist1 = sample;
                v.decoded[(word - 1u) * 4u + nibble] = sample;
            }
        }
        v.decodedIndex = 0;
        v.nax = (block + 8u) & (RamHalfwords - 1u);
        v.playBlock = block;
        v.playStarted = true;
    }

    void IopSpu2::stepEnvelope(Voice &v)
    {
        uint32_t rate = 0;
        bool exponential = false;
        bool increase = false;
        switch (v.phase)
        {
        case Voice::Phase::Attack:
            rate = (v.adsr1 >> 8u) & 0x7Fu;
            exponential = (v.adsr1 & 0x8000u) != 0u;
            increase = true;
            break;
        case Voice::Phase::Decay:
            rate = ((v.adsr1 >> 4u) & 0xFu) * 4u;
            exponential = true;
            break;
        case Voice::Phase::Sustain:
            rate = (v.adsr2 >> 6u) & 0x7Fu;
            exponential = (v.adsr2 & 0x8000u) != 0u;
            increase = (v.adsr2 & 0x4000u) == 0u;
            break;
        case Voice::Phase::Release:
            rate = (v.adsr2 & 0x1Fu) * 4u;
            exponential = (v.adsr2 & 0x20u) != 0u;
            break;
        case Voice::Phase::Off:
            return;
        }

        // psx-spx "SPU ADSR": cycles = 1 << max(0, shift - 11); step = value << max(0, 11 - shift)
        const int32_t shiftValue = static_cast<int32_t>(rate >> 2u);
        const int32_t stepValue = static_cast<int32_t>(rate & 3u);
        int32_t step = increase ? 7 - stepValue : -8 + stepValue;
        uint32_t cycles = 1u << static_cast<uint32_t>(std::max(0, shiftValue - 11));
        step <<= std::max(0, 11 - shiftValue);
        if (exponential && increase && v.envelope > 0x6000)
            cycles *= 4u;
        if (exponential && !increase)
            step = (step * v.envelope) >> 15; // MKSM: rounds down (PCSX2): an exponential release ends

        if (++v.envelopeCounter >= cycles)
        {
            v.envelopeCounter = 0;
            v.envelope = std::clamp(v.envelope + step, 0, 0x7FFF);
        }

        switch (v.phase)
        {
        case Voice::Phase::Attack:
            if (v.envelope >= 0x7FFF)
            {
                v.phase = Voice::Phase::Decay;
                v.envelopeCounter = 0;
            }
            break;
        case Voice::Phase::Decay:
            if (v.envelope <= static_cast<int32_t>(((v.adsr1 & 0xFu) + 1u) * 0x800u))
            {
                v.phase = Voice::Phase::Sustain;
                v.envelopeCounter = 0;
            }
            break;
        case Voice::Phase::Release:
            if (v.envelope <= 0)
            {
                v.envelope = 0;
                v.phase = Voice::Phase::Off;
                v.active = false;
            }
            break;
        default:
            break;
        }
    }

    // MKSM: one frame of a volume sweep (psx-spx, "SPU Volume Registers"): the register's bit 14 is exponential, bit 13
    // decrease, bit 12 negative phase, bits 0-6 the rate (shift in bits 2-6, step in bits 0-1), as the ADSR's rates; the
    // magnitude moves toward 0x7FFF (increase) or 0 (decrease) and the phase gives its sign.
    void IopSpu2::stepSlide(Voice::Slide &slide, uint16_t reg) noexcept
    {
        const uint32_t rate = reg & 0x7Fu;
        const bool exponential = (reg & 0x4000u) != 0u;
        const bool decrease = (reg & 0x2000u) != 0u;
        const bool negative = (reg & 0x1000u) != 0u;
        const int32_t shiftValue = static_cast<int32_t>(rate >> 2u);
        const int32_t stepValue = static_cast<int32_t>(rate & 3u);
        int32_t step = decrease ? -8 + stepValue : 7 - stepValue;
        uint32_t cycles = 1u << static_cast<uint32_t>(std::max(0, shiftValue - 11));
        step <<= std::max(0, 11 - shiftValue);
        int32_t magnitude = std::abs(slide.level);
        if (exponential && !decrease && magnitude > 0x6000)
            cycles *= 4u;
        if (exponential && decrease)
            step = (step * magnitude) >> 15; // MKSM: rounds down, as PCSX2: the level reaches 0
        if (++slide.counter >= cycles)
        {
            slide.counter = 0u;
            magnitude = std::clamp(magnitude + step, 0, 0x7FFF);
        }
        slide.level = negative ? -magnitude : magnitude;
    }

    int32_t IopSpu2::volumeNow(const Voice::Slide &slide, uint16_t) const noexcept
    {
        return slide.level >> 1; // the mix's scale: 0x4000 = 1.0
    }

    void IopSpu2::traceKeyOn(uint32_t coreIndex, uint32_t index, const Core &c, const Voice &v)
    {
        if (!m_trace || m_traceLines >= 3000u)
            return;
        ++m_traceLines;
        const uint32_t bit = 1u << index;
        bool empty = true;
        for (uint32_t i = 0; i < 8u; ++i)
            empty = empty && m_ram[(v.ssa + i) & (RamHalfwords - 1u)] == 0u;
        char text[400];
        std::snprintf(text, sizeof(text),
                      "[mksm-spu2] KON c%u v%u ssa=0x%x%s vol=0x%04x/0x%04x%s pitch=0x%x adsr=0x%04x/0x%04x dry=%c%c wet=%c%c "
                      "non=%u pmon=%u mmix=0x%04x mvol=0x%04x/0x%04x",
                      coreIndex, index, v.ssa << 1u, empty ? " (the block there is all zero: bank not loaded?)" : "",
                      v.volL, v.volR, ((v.volL | v.volR) & 0x8000u) != 0u ? " (sweep)" : "", v.pitch, v.adsr1, v.adsr2,
                      (c.vmixL & bit) != 0u ? 'L' : '-', (c.vmixR & bit) != 0u ? 'R' : '-',
                      (c.vmixEL & bit) != 0u ? 'L' : '-', (c.vmixER & bit) != 0u ? 'R' : '-', (c.non & bit) != 0u ? 1u : 0u,
                      (c.pmon & bit) != 0u ? 1u : 0u, c.mmix, c.mvolL, c.mvolR);
        m_trace(text);
    }

    void IopSpu2::traceUnheard(uint32_t coreIndex, uint32_t index, const Voice &v, const char *why)
    {
        if (!m_trace || m_traceLines >= 3000u)
            return;
        ++m_traceLines;
        char text[300];
        std::snprintf(text, sizeof(text),
                      "[mksm-spu2] UNHEARD c%u v%u (%s) after %u frames: sample %s, routed dry %s, wet only %s, "
                      "volume now 0x%04x/0x%04x, envelope 0x%x",
                      coreIndex, index, why, v.lifeFrames, v.sawSample ? "non-zero" : "always zero",
                      v.wasRoutedDry ? "yes" : "no", v.wasWetOnly ? "yes" : "no",
                      static_cast<unsigned>(v.slideL.level & 0xFFFF), static_cast<unsigned>(v.slideR.level & 0xFFFF),
                      static_cast<unsigned>(v.envelope));
        m_trace(text);
    }

    int32_t IopSpu2::stepVoice(Core &c, uint32_t index)
    {
        Voice &v = c.voices[index];
        if (!v.active)
            return 0;
        // pitch 4.12 (0x1000 = 48 kHz); the hardware's 4-point gaussian interpolation over the last four samples, with
        // bits 4-11 of the counter as the table index (MKSM: was linear between the last two, which left the images of
        // the samples' spectrum in the output: a crunchy sound on pitched instruments and drums)
        v.pitchCounter += std::min<uint32_t>(v.pitch, 0x3FFFu);
        while (v.pitchCounter >= 0x1000u && v.active)
        {
            v.pitchCounter -= 0x1000u;
            if (v.decodedIndex >= 28u)
                decodeBlock(c, index);
            if (!v.active)
                break;
            v.prev[3] = v.prev[2];
            v.prev[2] = v.prev[1];
            v.prev[1] = v.prev[0];
            v.prev[0] = v.decoded[v.decodedIndex++];
        }
        if (!v.active)
            return 0;
        const uint32_t i = (v.pitchCounter >> 4u) & 0xFFu;
        int32_t sample = (kGaussTable[0x0FFu - i] * v.prev[3]) >> 15;
        sample += (kGaussTable[0x1FFu - i] * v.prev[2]) >> 15;
        sample += (kGaussTable[0x100u + i] * v.prev[1]) >> 15;
        sample += (kGaussTable[0x000u + i] * v.prev[0]) >> 15;
        stepEnvelope(v);
        return clamp16((sample * v.envelope) >> 15);
    }

    void IopSpu2::step()
    {
        int32_t coreOut[2][2] = {};
        for (uint32_t core = 0; core < 2u; ++core)
        {
            Core &c = m_cores[core];
            int32_t left = 0, right = 0;
            for (uint32_t index = 0; index < VoicesPerCore; ++index)
            {
                Voice &v = c.voices[index];
                if (m_sweeps)
                {
                    if ((v.volL & 0x8000u) != 0u)
                        stepSlide(v.slideL, v.volL);
                    if ((v.volR & 0x8000u) != 0u)
                        stepSlide(v.slideR, v.volR);
                }
                const bool wasActive = v.active;
                const int32_t sample = stepVoice(c, index);
                if (m_trace && wasActive)
                {
                    ++v.lifeFrames;
                    v.sawSample = v.sawSample || sample != 0;
                    if (!v.active && !v.heard)
                        traceUnheard(core, index, v, "ended");
                }
                if (sample == 0)
                    continue;
                const uint32_t bit = 1u << index;
                bool dryL = (c.vmixL & bit) != 0u, dryR = (c.vmixR & bit) != 0u;
                const bool wetL = (c.vmixEL & bit) != 0u, wetR = (c.vmixER & bit) != 0u;
                if (m_trace)
                {
                    v.wasRoutedDry = v.wasRoutedDry || dryL || dryR;
                    v.wasWetOnly = v.wasWetOnly || (!dryL && !dryR && (wetL || wetR));
                }
                if (m_wetAsDry) // diagnostic: no reverb is made, so a voice sent to the effect bus only is silent
                {
                    dryL = dryL || wetL;
                    dryR = dryR || wetR;
                }
                bool contributed = false;
                if (dryL)
                {
                    const int32_t part = (sample * volumeNow(v.slideL, v.volL)) >> 14;
                    left += part;
                    contributed = contributed || part != 0;
                }
                if (dryR)
                {
                    const int32_t part = (sample * volumeNow(v.slideR, v.volR)) >> 14;
                    right += part;
                    contributed = contributed || part != 0;
                }
                v.heard = v.heard || contributed;
            }
            inputSample(core, left, right);
            coreOut[core][0] = left;
            coreOut[core][1] = right;
        }
        // core 0 through its master volume, added to core 1's dry output, all through core 1's master volume
        // (simplified MMIX routing); 64-bit products, as 24 loud voices overflow 32 bits
        const int64_t master[2][2] = {{volumeOf(m_cores[0].mvolL), volumeOf(m_cores[0].mvolR)},
                                      {volumeOf(m_cores[1].mvolL), volumeOf(m_cores[1].mvolR)}};
        for (uint32_t side = 0; side < 2u; ++side)
        {
            const int64_t core0 = (coreOut[0][side] * master[0][side]) >> 14;
            m_output.push_back(clamp16(((core0 + coreOut[1][side]) * master[1][side]) >> 14));
        }
        ++m_framesProduced;
    }

    void IopSpu2::advanceTo(uint64_t iopCycle)
    {
        if (iopCycle <= m_lastCycle)
            return;
        const uint64_t frames = (iopCycle - m_lastCycle) / CyclesPerFrame;
        for (uint64_t i = 0; i < frames; ++i)
            step();
        m_lastCycle += frames * CyclesPerFrame;
    }

    void IopSpu2::trimOutput(size_t maxFrames)
    {
        if (pendingFrames() > maxFrames)
            m_output.erase(m_output.begin(), m_output.end() - static_cast<std::ptrdiff_t>(maxFrames * 2u));
    }

    uint32_t IopSpu2::activeVoices() const noexcept
    {
        uint32_t count = 0;
        for (const Core &c : m_cores)
            for (const Voice &v : c.voices)
                count += v.active ? 1u : 0u;
        return count;
    }
}
