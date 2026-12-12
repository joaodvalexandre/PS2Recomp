// MKSM: unit tests of the native SPU2 core (src/emulator/core/iop_spu2.*).
#include "emulator/core/iop_memory.h"
#include "emulator/core/iop_spu2.h"
#include "iop_compat_test_support.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace
{
    using ps2x::iop::detail::IopMemory;
    using ps2x::iop::detail::IopSpu2;
    using iop_test::require;

    constexpr uint64_t kFrame = IopSpu2::CyclesPerFrame;

    // libsd ids
    constexpr uint32_t kVolL = 0x00u, kVolR = 0x01u, kPitch = 0x02u, kAdsr1 = 0x03u, kAdsr2 = 0x04u, kEnvx = 0x05u;
    constexpr uint32_t kMmix = 0x08u, kMvolL = 0x09u, kMvolR = 0x0Au, kBvolL = 0x0Fu, kBvolR = 0x10u;
    constexpr uint32_t kKon = 0x15u, kKoff = 0x16u, kEndx = 0x17u, kVmixL = 0x18u, kVmixR = 0x1Au;
    constexpr uint32_t kSsa = 0x20u, kNax = 0x22u;

    uint32_t voiceEntry(uint32_t id, uint32_t core, uint32_t voice) { return (id << 8u) | (voice << 1u) | core; }
    uint32_t coreEntry(uint32_t id, uint32_t core) { return (id << 8u) | 0x80u | core; }

    // a 16-byte ADPCM block: header (shift, filter, flags) and up to 28 nibbles
    void writeBlock(IopSpu2 &spu, uint32_t byteAddress, uint8_t shift, uint8_t filter, uint8_t flags,
                    const std::vector<uint8_t> &nibbles)
    {
        uint8_t bytes[16] = {};
        bytes[0] = static_cast<uint8_t>(shift | (filter << 4u));
        bytes[1] = flags;
        for (size_t i = 0; i < nibbles.size() && i < 28u; ++i)
            bytes[2u + i / 2u] |= static_cast<uint8_t>((nibbles[i] & 0xFu) << ((i & 1u) * 4u));
        spu.writeSampleRam(byteAddress, bytes, sizeof(bytes));
    }

    // fastest attack (sustain level 0xF), sustain rising at rate 0 (stays at the maximum), fastest linear release
    void setupVoice(IopSpu2 &spu, uint32_t core, uint32_t voice, uint32_t ssa, uint16_t pitch)
    {
        spu.setAddr(voiceEntry(kSsa, core, voice), ssa);
        spu.setParam(voiceEntry(kPitch, core, voice), pitch);
        spu.setParam(voiceEntry(kAdsr1, core, voice), 0x000Fu);
        spu.setParam(voiceEntry(kAdsr2, core, voice), 0x0000u);
        spu.setParam(voiceEntry(kVolL, core, voice), 0x3FFFu);
        spu.setParam(voiceEntry(kVolR, core, voice), 0x3FFFu);
    }

    void setMasters(IopSpu2 &spu, uint16_t core0, uint16_t core1)
    {
        spu.setParam(coreEntry(kMvolL, 0u), core0);
        spu.setParam(coreEntry(kMvolR, 0u), core0);
        spu.setParam(coreEntry(kMvolL, 1u), core1);
        spu.setParam(coreEntry(kMvolR, 1u), core1);
    }

    int16_t lastFrame(const IopSpu2 &spu, uint32_t side)
    {
        const std::vector<int16_t> &out = spu.output();
        require(out.size() >= 2u, "no frame was made");
        return out[out.size() - 2u + side];
    }

    // an input sample through BVOL 0x7FFF and both master volumes at 0x3FFF, as IopSpu2 mixes it
    int32_t throughInputAndMasters(int32_t sample)
    {
        const int32_t input = (sample * 0x3FFF) >> 14;
        const int32_t core0 = (input * 0x3FFF) >> 14;
        return (core0 * 0x3FFF) >> 14;
    }

    void fillInputBlock(IopMemory &memory, uint32_t address, int16_t left, int16_t right)
    {
        std::vector<int16_t> block(512u);
        std::fill(block.begin(), block.begin() + 256, left);
        std::fill(block.begin() + 256, block.end(), right);
        require(memory.writeRam(address, block.data(), block.size() * sizeof(int16_t)), "input block outside IOP RAM");
    }

    void routeInput(IopSpu2 &spu, uint32_t core)
    {
        spu.setParam(coreEntry(kMmix, core), 0x00C0u); // input dry left and right
        spu.setParam(coreEntry(kBvolL, core), 0x7FFFu);
        spu.setParam(coreEntry(kBvolR, core), 0x7FFFu);
        setMasters(spu, 0x3FFFu, 0x3FFFu);
    }

    void adpcmDecodesShiftAndFilters()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        writeBlock(spu, 0x2000u, 12u, 0u, 0u, {1u, 2u, 3u, 0xFu});
        const std::vector<uint8_t> second = {1u, 0u, 0u, 2u, 0xFu, 7u, 0u, 0u, 8u};
        writeBlock(spu, 0x2010u, 0u, 1u, 0u, second);
        writeBlock(spu, 0x2020u, 13u, 0u, 0x03u, {1u});
        setupVoice(spu, 0u, 0u, 0x2000u, 0x1000u);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
        spu.advanceTo(kFrame);
        const IopSpu2::Voice &v = spu.voice(0u, 0u);
        require(v.decoded[0] == 1 && v.decoded[1] == 2 && v.decoded[2] == 3, "shift 12 should keep the nibble value");
        require(v.decoded[3] == -1, "nibbles are signed");
        require(v.decoded[4] == 0 && v.decoded[27] == 0, "filter 0 adds nothing to a zero nibble");

        spu.advanceTo(29u * kFrame); // the 29th sample is the first of the second block
        int32_t h1 = 0;
        for (size_t i = 0; i < 28u; ++i)
        {
            const int32_t nibble = i < second.size() ? second[i] : 0;
            const int32_t raw = static_cast<int16_t>(nibble << 12) >> 0;
            const int32_t expected = std::clamp(raw + ((h1 * 60 + 32) >> 6), -32768, 32767);
            require(spu.voice(0u, 0u).decoded[i] == expected, "filter 1 should add (h1 * 60 + 32) >> 6 to each nibble");
            h1 = expected;
        }

        spu.advanceTo(57u * kFrame); // the third block: a shift above 12 decodes as 9
        require(spu.voice(0u, 0u).decoded[0] == ((1 << 12) >> 9), "a shift above 12 should decode as shift 9");
    }

    void loopEndFlags()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        writeBlock(spu, 0x4000u, 0u, 0u, 0x01u, {1u}); // end without repeat
        writeBlock(spu, 0x6000u, 0u, 0u, 0x07u, {1u}); // loop start + end + repeat
        setupVoice(spu, 0u, 0u, 0x4000u, 0x1000u);
        setupVoice(spu, 0u, 1u, 0x6000u, 0x1000u);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 0x3u);
        spu.advanceTo(28u * kFrame);
        require(spu.getSwitch(voiceEntry(kEndx, 0u, 0u)) == 0u, "ENDX is not set before the flagged block has played");
        spu.advanceTo(40u * kFrame);
        require(!spu.voice(0u, 0u).active, "a block ending without repeat should stop the voice");
        require(spu.voice(0u, 1u).active, "a repeating block should keep the voice playing");
        require(spu.voice(0u, 1u).playBlock == 0x3000u, "the repeating voice should jump back to its loop start");
        require(spu.getSwitch(voiceEntry(kEndx, 0u, 0u)) == 0x3u, "both voices should report the end flag in ENDX");
        spu.setSwitch(voiceEntry(kEndx, 0u, 0u), 0u);
        require(spu.getSwitch(voiceEntry(kEndx, 0u, 0u)) == 0u, "writing ENDX should clear it");
        spu.advanceTo(70u * kFrame);
        require(spu.getSwitch(voiceEntry(kEndx, 0u, 0u)) == 0x2u, "the looping voice should set ENDX again");
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 0x2u);
        require(spu.getSwitch(voiceEntry(kEndx, 0u, 0u)) == 0u, "KON should clear the voice's ENDX bit");
    }

    void adsrAttackAndRelease()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        writeBlock(spu, 0x8000u, 0u, 0u, 0x03u, {7u, 7u, 7u, 7u});
        setupVoice(spu, 0u, 0u, 0x8000u, 0x1000u);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
        spu.advanceTo(2u * kFrame);
        require(spu.getParam(voiceEntry(kEnvx, 0u, 0u)) == 0x7000u, "attack rate 0 should add 0x3800 per frame");
        spu.advanceTo(3u * kFrame);
        require(spu.getParam(voiceEntry(kEnvx, 0u, 0u)) == 0x7FFFu, "ENVX should reach the maximum on the third frame");
        spu.setSwitch(voiceEntry(kKoff, 0u, 0u), 1u);
        spu.advanceTo(19u * kFrame);
        require(spu.getParam(voiceEntry(kEnvx, 0u, 0u)) == 0u, "ENVX should reach zero after the release");
        require(!spu.voice(0u, 0u).active, "the voice should be off after its release");
        require(spu.activeVoices() == 0u, "no voice should be counted as active");
    }

    void pitchSteps()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        writeBlock(spu, 0xA000u, 0u, 0u, 0x03u, std::vector<uint8_t>(28u, 1u));
        setupVoice(spu, 0u, 0u, 0xA000u, 0x1000u);
        setupVoice(spu, 0u, 1u, 0xA000u, 0x0800u);
        setupVoice(spu, 0u, 2u, 0xA000u, 0xFFFFu);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 0x7u);
        spu.advanceTo(kFrame);
        require(spu.voice(0u, 2u).decodedIndex == 3u, "a pitch above 0x3FFF should be clamped to 0x3FFF");
        spu.advanceTo(20u * kFrame);
        require(spu.voice(0u, 0u).decodedIndex == 20u, "pitch 0x1000 should play one ADPCM sample per frame");
        require(spu.voice(0u, 1u).decodedIndex == 10u, "pitch 0x0800 should play one ADPCM sample per two frames");
    }

    // MKSM: one non-zero sample in silence, played at pitch 0x1000 (counter index 0), comes out as the gaussian
    // table's taps: at most gauss[0x1FF] (0x59B3, 70 %) of it, where a linear interpolation passed it whole; a
    // constant signal keeps its level (the four taps sum to 0x7F80).
    void gaussianInterpolation()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        std::vector<uint8_t> impulse(28u, 0u);
        impulse[10] = 7u; // shift 0, filter 0: sample 10 is 0x7000, the others 0
        writeBlock(spu, 0xA000u, 0u, 0u, 0x01u, impulse);
        writeBlock(spu, 0xB000u, 0u, 0u, 0x03u, std::vector<uint8_t>(28u, 3u)); // 0x3000 throughout
        setupVoice(spu, 0u, 0u, 0xA000u, 0x1000u);
        setupVoice(spu, 0u, 1u, 0xB000u, 0x1000u);
        spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u);
        spu.setSwitch(voiceEntry(kVmixR, 0u, 0u), 2u);
        setMasters(spu, 0x3FFFu, 0x3FFFu);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 3u);
        spu.advanceTo(24u * kFrame);
        const std::vector<int16_t> &out = spu.output();
        int32_t peak = 0;
        size_t nonZero = 0;
        for (size_t frame = 0; frame * 2u < out.size(); ++frame)
        {
            peak = std::max<int32_t>(peak, out[frame * 2u]);
            nonZero += out[frame * 2u] != 0 ? 1u : 0u;
        }
        require(peak >= 0x7000 * 0x59B3 / 0x8000 - 16 && peak <= 0x7000 * 0x59B3 / 0x8000,
                "an impulse should peak at the gaussian table's largest tap");
        require(nonZero >= 3u, "an impulse should spread over the taps of neighbouring frames");
        const int32_t level = out[out.size() - 1u];
        require(level >= 0x3000 * 0x7F7F / 0x8000 - 16 && level <= 0x3000, "a constant signal should keep its level");
    }

    void voiceReachesOutput()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        writeBlock(spu, 0xC000u, 0u, 0u, 0x03u, std::vector<uint8_t>(28u, 3u));
        setupVoice(spu, 0u, 0u, 0xC000u, 0x1000u);
        spu.setParam(voiceEntry(kVolR, 0u, 0u), 0x4000u); // -1.0
        spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u);
        spu.setSwitch(voiceEntry(kVmixR, 0u, 0u), 1u);
        setMasters(spu, 0x3FFFu, 0x3FFFu);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
        spu.advanceTo(64u * kFrame);
        require(lastFrame(spu, 0u) > 0, "the left output should follow the positive samples");
        require(lastFrame(spu, 1u) < 0, "the right output should follow the negative voice volume");

        setMasters(spu, 0u, 0x3FFFu);
        spu.advanceTo(65u * kFrame);
        require(lastFrame(spu, 0u) == 0 && lastFrame(spu, 1u) == 0, "core 0 should reach the output through its MVOL");
        setMasters(spu, 0x3FFFu, 0u);
        spu.advanceTo(66u * kFrame);
        require(lastFrame(spu, 0u) == 0 && lastFrame(spu, 1u) == 0, "core 0 should reach the output through core 1");
        setMasters(spu, 0x3FFFu, 0x3FFFu);
        spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 0u);
        spu.advanceTo(67u * kFrame);
        require(lastFrame(spu, 0u) == 0 && lastFrame(spu, 1u) < 0, "VMIXL should gate the left side only");

        // a core 1 voice goes through core 1's master volume only
        spu.setSwitch(voiceEntry(kKoff, 0u, 0u), 1u);
        writeBlock(spu, 0xD000u, 0u, 0u, 0x03u, std::vector<uint8_t>(28u, 3u));
        setupVoice(spu, 1u, 5u, 0xD000u, 0x1000u);
        spu.setSwitch(voiceEntry(kVmixL, 1u, 0u), 1u << 5u);
        spu.setSwitch(voiceEntry(kVmixR, 1u, 0u), 1u << 5u);
        setMasters(spu, 0u, 0x3FFFu);
        spu.setSwitch(voiceEntry(kKon, 1u, 0u), 1u << 5u);
        spu.advanceTo(100u * kFrame);
        require(lastFrame(spu, 0u) > 0 && lastFrame(spu, 1u) > 0, "a core 1 voice should not need core 0's MVOL");
    }

    void oneFramePer768Cycles()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        spu.advanceTo(64u * kFrame);
        require(spu.pendingFrames() == 64u, "64 x 768 cycles should make 64 frames");
        spu.advanceTo(65u * kFrame - 1u);
        require(spu.pendingFrames() == 64u, "a partial frame should not be made");
        spu.advanceTo(65u * kFrame);
        require(spu.pendingFrames() == 65u && spu.framesProduced() == 65u, "the 65th frame ends at 65 x 768 cycles");
        require(spu.frameCycle() == 65u * kFrame, "the frame clock should stop at the last frame boundary");
        spu.advanceTo(10u * kFrame);
        require(spu.pendingFrames() == 65u, "time does not run backwards");
        spu.clearOutput();
        require(spu.pendingFrames() == 0u && spu.framesProduced() == 65u, "the owner takes the frames");
    }

    void inputReadsAhead()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        constexpr uint32_t ring = 0x40000u;
        const int16_t left[4] = {0x1000, 0x2000, 0x3000, 0x4000};
        for (uint32_t block = 0; block < 4u; ++block)
            fillInputBlock(memory, ring + block * 0x400u, left[block], static_cast<int16_t>(-left[block]));
        routeInput(spu, 0u);
        require(spu.startInput(0u, ring, 0x1000u, true), "the ring should start");
        require(spu.blocksFetched() == 2u, "the empty FIFO takes the first two blocks at once");
        spu.advanceTo(256u * kFrame);
        require(spu.blocksFetched() == 3u, "block 2 is fetched when block 0 has played");
        fillInputBlock(memory, ring + 2u * 0x400u, 0x7000, -0x7000); // already fetched: not heard
        fillInputBlock(memory, ring + 3u * 0x400u, 0x6000, -0x6000); // not fetched yet: heard
        spu.advanceTo(1024u * kFrame);
        const std::vector<int16_t> &out = spu.output();
        require(out.size() == 2u * 1024u, "1024 frames");
        const auto frameAt = [&](size_t frame, uint32_t side) { return static_cast<int32_t>(out[frame * 2u + side]); };
        for (size_t frame : {size_t{0}, size_t{255}})
            require(frameAt(frame, 0u) == throughInputAndMasters(0x1000) &&
                        frameAt(frame, 1u) == throughInputAndMasters(-0x1000),
                    "frames 0-255 play block 0");
        for (size_t frame : {size_t{256}, size_t{511}})
            require(frameAt(frame, 0u) == throughInputAndMasters(0x2000), "frames 256-511 play block 1");
        for (size_t frame : {size_t{512}, size_t{767}})
            require(frameAt(frame, 0u) == throughInputAndMasters(0x3000) &&
                        frameAt(frame, 1u) == throughInputAndMasters(-0x3000),
                    "a block rewritten after its fetch should still play its old data");
        for (size_t frame : {size_t{768}, size_t{1023}})
            require(frameAt(frame, 0u) == throughInputAndMasters(0x6000) &&
                        frameAt(frame, 1u) == throughInputAndMasters(-0x6000),
                    "a block rewritten before its fetch should play the new data");

        spu.setParam(coreEntry(kMmix, 0u), 0x0080u);
        spu.advanceTo(1025u * kFrame);
        require(lastFrame(spu, 0u) != 0 && lastFrame(spu, 1u) == 0, "MMIX 0x40 gates the right input");
    }

    void halfCompletesAtLastFetch()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        constexpr uint32_t base = 0x40000u;
        for (uint32_t block = 0; block < 4u; ++block)
            fillInputBlock(memory, base + block * 0x400u, static_cast<int16_t>(0x100 * (block + 1u)), 0x55);
        require(spu.nextEventCycle() == UINT64_MAX, "no event without an input");
        require(spu.startInput(0u, base, 0x1000u, true), "the ring should start");
        const auto half = [&] { return spu.inputStatus(0u) >> 24u; };
        const auto madr = [&] { return spu.inputStatus(0u) & 0xFFFFFFu; };
        require(spu.inputInterrupts(0u) == 1u, "the first half is fetched at once: interrupt at frame 0");
        require(half() == 1u && madr() == base + 0x800u, "the DMA moves on to the second half");
        require(spu.nextEventCycle() == 256u * kFrame, "the next fetch is at the end of block 0");

        spu.advanceTo(256u * kFrame);
        require(spu.inputInterrupts(0u) == 1u && madr() == base + 0xC00u, "block 2 is fetched at frame 256");
        require(spu.nextEventCycle() == 512u * kFrame, "the next fetch is at the end of block 1");
        spu.advanceTo(512u * kFrame - 1u);
        require(spu.inputInterrupts(0u) == 1u, "no interrupt before the last block of the half is fetched");
        spu.advanceTo(512u * kFrame);
        require(spu.inputInterrupts(0u) == 2u, "the second half completes at frame 512");
        require(half() == 0u && madr() == base, "the DMA starts over with the first half");
        require(spu.nextEventCycle() == 768u * kFrame, "the next fetch is 256 frames later");
        spu.advanceTo(768u * kFrame);
        require(spu.inputInterrupts(0u) == 2u && madr() == base + 0x400u, "block 0 again at frame 768");
        spu.advanceTo(1024u * kFrame);
        require(spu.inputInterrupts(0u) == 3u && half() == 1u && madr() == base + 0x800u,
                "the first half completes again at frame 1024");
        require(spu.nextEventCycle() == 1280u * kFrame, "nextEventCycle follows the block fetches");
        require(spu.repeatedBlocks() == 4u, "blocks 0 and 1 came back unchanged: 2 left and 2 right halves");

        spu.stopInput(0u);
        require(spu.inputStatus(0u) == 0u && spu.nextEventCycle() == UINT64_MAX, "a stopped input has no status");

        // one-shot: one interrupt when the last block is fetched, then the input stops after it has played
        require(spu.startInput(0u, base, 0x1000u, false), "the buffer should start");
        const uint64_t start = spu.frameCycle();
        require(spu.inputInterrupts(0u) == 3u, "a one-shot buffer completes only when its last block is fetched");
        require(spu.inputBusy(0u) && spu.inputStatus(0u) == base + 0x800u, "a one-shot transfer reports its address");
        spu.advanceTo(start + 512u * kFrame);
        require(spu.inputInterrupts(0u) == 4u, "the buffer is complete when block 3 is fetched");
        require(!spu.inputBusy(0u) && spu.inputStatus(0u) == 0u, "a completed one-shot transfer has no status");
        spu.advanceTo(start + 1024u * kFrame - 1u);
        require(spu.inputActive(0u), "the last block is still playing");
        spu.advanceTo(start + 1024u * kFrame);
        require(!spu.inputActive(0u) && spu.inputInterrupts(0u) == 4u, "the input stops after its last block");

        // "write from": the DMA starts at the block holding the start address, here in the second half
        require(spu.startInput(1u, base, 0x1000u, true, 0xC10u), "a start inside the buffer should be accepted");
        require(spu.inputInterrupts(1u) == 1u, "the second half completes with its only fetched block, block 3");
        require(spu.inputStatus(1u) == base + 0x400u, "then the DMA wraps to block 0: half 0, MADR after block 0");
        require(!spu.startInput(1u, base, 0x1000u, true, 0x1000u), "a start past the buffer is refused");
        require(!spu.startInput(1u, 0x1FFC00u, 0x1000u, true), "a buffer past the end of IOP RAM is refused");
        require(!spu.startInput(1u, base, 0x3FFu, true), "a buffer shorter than one block is refused");
    }

    void naxInsidePlayedBlock()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        writeBlock(spu, 0xA000u, 0u, 0u, 0x00u, {1u});
        writeBlock(spu, 0xA010u, 0u, 0u, 0x03u, {1u});
        setupVoice(spu, 0u, 0u, 0xA000u, 0x1000u);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
        const uint32_t nax = voiceEntry(kNax, 0u, 0u);
        require(spu.getAddr(nax) == 0xA002u, "before the first block is decoded NAX reads SSA + 2");
        for (uint32_t frame = 1; frame <= 28u; ++frame)
        {
            spu.advanceTo(frame * kFrame);
            const uint32_t value = spu.getAddr(nax);
            require(value > 0xA000u && value < 0xA010u, "NAX should stay inside the first block while it plays");
        }
        spu.advanceTo(29u * kFrame);
        const uint32_t value = spu.getAddr(nax);
        require(value > 0xA010u && value < 0xA020u, "NAX should move into the second block once it plays");
        spu.setAddr(nax, 0xA000u);
        require(spu.getAddr(nax) == 0xA002u, "a NAX set by the driver reads back inside that block");
    }

    // MKSM (patches/0085): a constant voice (every sample 0x3000, shift 0), routed dry to both sides, for the sweep and wet tests
    void constantVoice(IopSpu2 &spu, uint32_t voice, uint32_t ssa)
    {
        writeBlock(spu, ssa, 0u, 0u, 0x03u, std::vector<uint8_t>(28u, 3u));
        setupVoice(spu, 0u, voice, ssa, 0x1000u);
        setMasters(spu, 0x3FFFu, 0x3FFFu);
    }

    void volumeSweeps()
    {
        // a decreasing sweep (bit 13) at shift 6, step 0: -8 << 5 = -256 a frame, from the fixed level it starts at
        {
            IopMemory memory;
            IopSpu2 spu(memory);
            spu.setSweepsEnabled(true); // not the environment's PS2X_SPU2_SWEEP
            spu.setWetAsDry(false);
            constantVoice(spu, 0u, 0xC000u);
            spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u);
            spu.setSwitch(voiceEntry(kVmixR, 0u, 0u), 1u);
            spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
            spu.advanceTo(40u * kFrame);
            const int16_t full = lastFrame(spu, 0u);
            require(full > 0, "the fixed volume should be heard");
            spu.setParam(voiceEntry(kVolL, 0u, 0u), 0xA000u | (6u << 2u)); // sweep, decrease, shift 6
            require(spu.getParam(voiceEntry(0x06u, 0u, 0u)) == 0x7FFEu, "VOLXL should keep the level a sweep starts from");
            spu.advanceTo(40u * kFrame + 40u * kFrame);
            const int16_t half = lastFrame(spu, 0u);
            require(half > 0 && half < full, "a decreasing sweep should lower the volume step by step, not at once");
            require(lastFrame(spu, 1u) == full || lastFrame(spu, 1u) > half, "the other side has no sweep");
            spu.advanceTo(40u * kFrame + 200u * kFrame);
            require(lastFrame(spu, 0u) == 0, "the sweep should reach silence");
            require(spu.getParam(voiceEntry(0x06u, 0u, 0u)) == 0u, "VOLXL should read the level the sweep has reached");
        }
        // an increasing sweep from silence: step 7 << 11 a frame reaches the top in a few frames
        {
            IopMemory memory;
            IopSpu2 spu(memory);
            spu.setSweepsEnabled(true); // not the environment's PS2X_SPU2_SWEEP
            spu.setWetAsDry(false);
            constantVoice(spu, 0u, 0xC000u);
            spu.setParam(voiceEntry(kVolL, 0u, 0u), 0u);
            spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u);
            spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
            spu.advanceTo(30u * kFrame);
            require(lastFrame(spu, 0u) == 0, "a zero volume is silent");
            spu.setParam(voiceEntry(kVolL, 0u, 0u), 0x8000u); // sweep, increase, shift 0 step 0
            spu.advanceTo(31u * kFrame);
            const int16_t first = lastFrame(spu, 0u);
            require(first > 0, "an increasing sweep should be heard from its first frame");
            spu.advanceTo(40u * kFrame);
            require(spu.getParam(voiceEntry(0x06u, 0u, 0u)) == 0x7FFFu, "the sweep should end at the maximum level");
            require(lastFrame(spu, 0u) > first, "the volume should have grown");
        }
        // negative phase (bit 12): the swept magnitude is heard with the opposite sign
        {
            IopMemory memory;
            IopSpu2 spu(memory);
            spu.setSweepsEnabled(true); // not the environment's PS2X_SPU2_SWEEP
            spu.setWetAsDry(false);
            constantVoice(spu, 0u, 0xC000u);
            spu.setParam(voiceEntry(kVolL, 0u, 0u), 0u);
            spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u);
            spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
            spu.setParam(voiceEntry(kVolL, 0u, 0u), 0x9000u); // sweep, increase, negative phase
            spu.advanceTo(30u * kFrame);
            require(lastFrame(spu, 0u) < 0, "a negative-phase sweep should invert the voice");
        }
        // an exponential decrease (bit 14) rounds its step down, as PCSX2, so the level reaches 0 and does not stall
        {
            IopMemory memory;
            IopSpu2 spu(memory);
            spu.setSweepsEnabled(true);
            spu.setWetAsDry(false);
            constantVoice(spu, 0u, 0xC000u);
            spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u);
            spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
            spu.advanceTo(10u * kFrame);
            spu.setParam(voiceEntry(kVolL, 0u, 0u), 0xE000u | (6u << 2u)); // sweep, exponential, decrease, shift 6 (about 840 frames)
            spu.advanceTo(10u * kFrame + 4000u * kFrame);
            require(spu.getParam(voiceEntry(0x06u, 0u, 0u)) == 0u, "an exponential decrease should end at 0");
            require(lastFrame(spu, 0u) == 0, "and be silent");
        }
        // the old behaviour is one switch away: the target applies at once (increase = full, decrease = silent)
        {
            IopMemory memory;
            IopSpu2 spu(memory);
            spu.setSweepsEnabled(true); // not the environment's PS2X_SPU2_SWEEP
            spu.setWetAsDry(false);
            spu.setSweepsEnabled(false);
            constantVoice(spu, 0u, 0xC000u);
            spu.setParam(voiceEntry(kVolL, 0u, 0u), 0xA000u | (6u << 2u));
            spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u);
            spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
            spu.advanceTo(30u * kFrame);
            require(lastFrame(spu, 0u) == 0, "with sweeps off a decreasing sweep is silent at once");
        }
    }

    void wetOnlyVoice()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        spu.setSweepsEnabled(true); // not the environment's PS2X_SPU2_SWEEP
        spu.setWetAsDry(false);
        constantVoice(spu, 0u, 0xC000u);
        spu.setSwitch(voiceEntry(0x19u, 0u, 0u), 1u); // VMIXEL
        spu.setSwitch(voiceEntry(0x1Bu, 0u, 0u), 1u); // VMIXER
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u);
        spu.advanceTo(40u * kFrame);
        require(lastFrame(spu, 0u) == 0 && lastFrame(spu, 1u) == 0,
                "a voice sent to the effect bus only is silent: no reverb is made");
        spu.setWetAsDry(true);
        spu.advanceTo(41u * kFrame);
        require(lastFrame(spu, 0u) > 0 && lastFrame(spu, 1u) > 0, "the diagnostic should play it through the dry mix");
    }

    void voiceTrace()
    {
        IopMemory memory;
        IopSpu2 spu(memory);
        std::vector<std::string> lines;
        spu.setTrace([&lines](const std::string &line) { lines.push_back(line); });
        // a voice that never reaches a mix bit, and ends: logged at the key-on and as unheard when it stops
        writeBlock(spu, 0xC000u, 0u, 0u, 0x01u, std::vector<uint8_t>(28u, 3u)); // end, no repeat
        setupVoice(spu, 0u, 3u, 0xC000u, 0x1000u);
        setMasters(spu, 0x3FFFu, 0x3FFFu);
        spu.setSwitch(0x19u << 8u, 1u << 3u); // wet only on the left
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u << 3u);
        spu.advanceTo(80u * kFrame);
        require(!spu.voice(0u, 3u).active, "the voice should have ended");
        bool keyOn = false, unheard = false;
        for (const std::string &line : lines)
        {
            keyOn = keyOn || (line.find("KON c0 v3 ssa=0x") != std::string::npos && line.find("wet=L-") != std::string::npos);
            unheard = unheard || (line.find("UNHEARD c0 v3") != std::string::npos &&
                                  line.find("wet only yes") != std::string::npos && line.find("non-zero") != std::string::npos);
        }
        require(keyOn, "a key-on should be logged with the voice's registers and mix bits");
        require(unheard, "a voice that ended with its sound never mixed should be logged as unheard, wet only");

        // a heard voice is not reported
        lines.clear();
        writeBlock(spu, 0xD000u, 0u, 0u, 0x01u, std::vector<uint8_t>(28u, 3u));
        setupVoice(spu, 0u, 4u, 0xD000u, 0x1000u);
        spu.setSwitch(voiceEntry(kVmixL, 0u, 0u), 1u << 4u);
        spu.setSwitch(voiceEntry(kKon, 0u, 0u), 1u << 4u);
        spu.advanceTo(160u * kFrame);
        for (const std::string &line : lines)
            require(line.find("UNHEARD c0 v4") == std::string::npos, "a voice that reached the output is not unheard");
    }
}

int main()
{
    const iop_test::Test tests[] = {
        {"ADPCM decodes shift and prediction filters", adpcmDecodesShiftAndFilters},
        {"loop end flags stop or repeat the voice and set ENDX", loopEndFlags},
        {"ADSR attacks to full level and releases to silence after KOFF", adsrAttackAndRelease},
        {"pitch 0x1000 plays one ADPCM sample per frame, 0x0800 one per two frames", pitchSteps},
        {"voices are resampled with the hardware's 4-point gaussian interpolation", gaussianInterpolation},
        {"a voice reaches the output through VMIX and MVOL, core 0 through core 1", voiceReachesOutput},
        {"one stereo frame per 768 IOP cycles", oneFramePer768Cycles},
        {"the ADMA input copies a block one block ahead and keeps it", inputReadsAhead},
        {"a half completes when its last block is fetched", halfCompletesAtLastFetch},
        {"NAX reads back inside the block being played", naxInsidePlayedBlock},
        {"voice volume sweeps slide toward their target", volumeSweeps},
        {"a voice sent to the effect bus only is silent without reverb", wetOnlyVoice},
        {"the voice trace logs key-ons and voices that ended unheard", voiceTrace},
    };
    return iop_test::run(tests);
}
