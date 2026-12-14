#pragma once

// MKSM: a native SPU2 sound core with no register file. The IRX sound drivers reach the sound hardware through Sony's
// libsd, and its calls are answered by export ordinal (imports/iop_libsd.cpp); they land here as typed voice and core
// state, so a register front end can drive the same entry points later.
// - 2 MB of sound RAM; 2 cores x 24 ADPCM voices (psx-spx ADPCM and ADSR, 4.12 pitch with linear interpolation),
//   KON/KOFF/ENDX/NAX, the VMIX dry mix and the master routing.
// - Each core has an ADMA input (sceSdBlockTrans): the DMA copies each 1 KB block (256 left then 256 right samples)
//   of the IOP buffer into a two-block FIFO one block ahead of playback, and a half (loop mode) or the whole buffer
//   (one-shot) is complete when its last block has been fetched, as on the hardware.
// - One stereo frame per 768 IOP cycles (36.864 MHz / 48 kHz). The frames go into a plain buffer the owner takes;
//   nothing in this class is shared between threads.
// Voice volumes in sweep mode slide toward their target as psx-spx describes (MKSM, patches/0085; PS2X_SPU2_SWEEP=0
// applies the target at once as before). Not modelled yet: reverb (its parameters are stored; PS2X_SPU2_WET_AS_DRY=1
// plays a voice sent to the effect bus only through the dry mix, a diagnostic), noise, pitch modulation and IRQA.
// PS2X_TRACE_SPU2_VOICES=1 (read by IopLibsd) logs each key-on and each voice that ends without having been heard.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ps2x::iop::detail
{
    class IopMemory;

    class IopSpu2
    {
    public:
        static constexpr uint32_t RamHalfwords = 1u << 20u; // 2 MB of sound RAM
        static constexpr uint32_t VoicesPerCore = 24u;
        static constexpr uint32_t CyclesPerFrame = 768u;    // IOP 36.864 MHz / 48 kHz
        static constexpr uint32_t InputBlockBytes = 0x400u; // one ADMA block: 256 left samples, then 256 right samples
        static constexpr uint32_t InputBlockFrames = 256u;

        struct Voice
        {
            // parameters (as the driver sets them)
            uint16_t volL = 0, volR = 0, pitch = 0, adsr1 = 0, adsr2 = 0;
            uint32_t ssa = 0;           // start, halfwords
            // playback state
            bool active = false;
            uint32_t nax = 0;           // next ADPCM block to decode (halfwords)
            uint32_t playBlock = 0;     // block being played (NAX reads from it, like PCSX2's NextA)
            bool playStarted = false;
            uint32_t lsa = 0;           // loop start
            bool lsaFromDriver = false; // the driver set LSA: block loop-start flags do not override it
            uint32_t pitchCounter = 0;  // 4.12
            int16_t decoded[28]{};
            uint32_t decodedIndex = 28; // 28 = decode the next block first
            int32_t hist1 = 0, hist2 = 0;
            int16_t prev[4]{}; // the four most recent samples, newest first (gaussian interpolation)
            uint8_t blockFlags = 0;
            enum class Phase : uint8_t { Off, Attack, Decay, Sustain, Release } phase = Phase::Off;
            int32_t envelope = 0;
            uint32_t envelopeCounter = 0;
            // MKSM: the volume as it is now (-0x7FFF..0x7FFF, 0x7FFF = 1.0): the fixed value, or where a sweep has got to
            struct Slide { int32_t level = 0; uint32_t counter = 0; };
            Slide slideL, slideR;
            // diagnostics (PS2X_TRACE_SPU2_VOICES)
            uint32_t lifeFrames = 0;
            bool sawSample = false; // the ADPCM and envelope gave a non-zero sample at some frame
            bool heard = false;     // the sample reached the dry mix with a non-zero volume
            bool wasRoutedDry = false, wasWetOnly = false;
        };

        explicit IopSpu2(const IopMemory &memory);
        void reset();

        // ---- libsd entry points (entry codes as libsd: (id << 8) | (voice << 1) | core; core-level ids have bit 7 set)
        void setParam(uint32_t entry, uint16_t value);          // sceSdSetParam
        [[nodiscard]] uint16_t getParam(uint32_t entry) const;  // sceSdGetParam
        void setSwitch(uint32_t entry, uint32_t mask);          // sceSdSetSwitch (KON, KOFF, VMIX*, NON, PMON, ENDX)
        [[nodiscard]] uint32_t getSwitch(uint32_t entry) const; // sceSdGetSwitch
        void setAddr(uint32_t entry, uint32_t byteAddress);     // sceSdSetAddr (SSA, LSA, NAX, ESA, EEA, ...)
        [[nodiscard]] uint32_t getAddr(uint32_t entry) const;   // sceSdGetAddr (byte address)
        void setCoreAttr(uint32_t entry, uint32_t value);       // sceSdSetCoreAttr
        [[nodiscard]] uint32_t getCoreAttr(uint32_t entry) const;
        void initCore(uint32_t core); // the state sceSdInit starts from: voices and registers cleared, input stopped

        // ---- sound RAM transfers (sceSdVoiceTrans): byte addresses in sound RAM
        void writeSampleRam(uint32_t byteAddress, const uint8_t *source, size_t bytes);
        void readSampleRam(uint32_t byteAddress, uint8_t *destination, size_t bytes) const;
        void clearSampleRam(uint32_t byteAddress, size_t bytes);

        // ---- ADMA core input (sceSdBlockTrans). iopAddress is the driver's buffer, read through IopMemory; bytes is
        // rounded down to whole 1 KB blocks. The DMA starts at the block holding startOffset (the "write from" mode).
        // false: the buffer is outside IOP RAM, shorter than one block, or startOffset lies outside it.
        [[nodiscard]] bool startInput(uint32_t core, uint32_t iopAddress, uint32_t bytes, bool loop, uint32_t startOffset = 0u);
        void stopInput(uint32_t core);
        // playing: the FIFO still holds blocks
        [[nodiscard]] bool inputActive(uint32_t core) const noexcept { return m_inputs[core & 1u].active; }
        // transferring: the DMA still has blocks to fetch (a loop never ends; a one-shot buffer ends at its last block)
        [[nodiscard]] bool inputBusy(uint32_t core) const noexcept;
        // (half << 24) | DMA address, as LIBSD's sceSdBlockTransStatus computes it; 0 when no transfer runs
        [[nodiscard]] uint32_t inputStatus(uint32_t core) const noexcept;
        // completed halves (loop mode) or buffers (one-shot) since reset: one transfer interrupt each
        [[nodiscard]] uint64_t inputInterrupts(uint32_t core) const noexcept { return m_inputs[core & 1u].interrupts; }

        // ---- time: one stereo frame every CyclesPerFrame IOP cycles
        void advanceTo(uint64_t iopCycle);
        // the cycle at which the input block being played ends (the next block fetch); UINT64_MAX with no input
        [[nodiscard]] uint64_t nextEventCycle() const noexcept;
        // the cycle up to which frames have been made
        [[nodiscard]] uint64_t frameCycle() const noexcept { return m_lastCycle; }
        // a new time base, with no frame made: the clock the owner counts the SPU2's cycles on has changed
        void rebase(uint64_t cycle) noexcept { m_lastCycle = cycle; }

        // ---- output: interleaved signed 16-bit stereo at 48 kHz, taken by the owner
        [[nodiscard]] const std::vector<int16_t> &output() const noexcept { return m_output; }
        [[nodiscard]] size_t pendingFrames() const noexcept { return m_output.size() / 2u; }
        void clearOutput() noexcept { m_output.clear(); }
        void trimOutput(size_t maxFrames); // drops the oldest frames beyond maxFrames

        // ---- MKSM: switches (the defaults are the ones of the game; the environment sets them in the constructor)
        void setSweepsEnabled(bool enabled) noexcept { m_sweeps = enabled; }
        void setWetAsDry(bool enabled) noexcept { m_wetAsDry = enabled; }
        // a trace line sink (null: no trace): a key-on and an unheard voice's end are logged through it
        void setTrace(std::function<void(const std::string &)> sink) { m_trace = std::move(sink); }

        // ---- diagnostics
        [[nodiscard]] uint64_t framesProduced() const noexcept { return m_framesProduced; }
        [[nodiscard]] uint64_t blocksFetched() const noexcept { return m_blocksFetched; }
        // non-silent left or right halves fetched with the same content as the previous fetch of that ring block:
        // the driver did not refill them in time
        [[nodiscard]] uint64_t repeatedBlocks() const noexcept { return m_repeatedBlocks; }
        [[nodiscard]] uint32_t activeVoices() const noexcept;
        [[nodiscard]] const Voice &voice(uint32_t core, uint32_t index) const
        {
            return m_cores[core & 1u].voices[index % VoicesPerCore];
        }

    private:
        struct Core
        {
            std::array<Voice, VoicesPerCore> voices{};
            uint32_t vmixL = 0, vmixR = 0, vmixEL = 0, vmixER = 0, non = 0, pmon = 0, endx = 0;
            uint16_t mmix = 0, attr = 0;
            uint16_t mvolL = 0, mvolR = 0, evolL = 0, evolR = 0, avolL = 0, avolR = 0, bvolL = 0, bvolR = 0;
            uint32_t esa = 0, eea = 0, irqa = 0, tsa = 0; // halfwords
        };

        struct Input
        {
            bool active = false;
            bool loop = false;
            uint32_t address = 0;  // the driver's buffer (IOP address as passed)
            uint32_t size = 0;     // bytes, whole blocks
            uint32_t offset = 0;   // DMA offset: the next byte to fetch
            uint32_t half = 0;     // the half the DMA is transferring (loop mode)
            uint32_t queued = 0;   // blocks in the FIFO
            uint32_t playSlot = 0; // FIFO slot being played
            uint32_t position = 0; // frame of the block being played
            std::array<std::array<int16_t, 2u * InputBlockFrames>, 2> slots{}; // 256 left, then 256 right samples
            std::vector<uint64_t> hashes; // per ring block: the left and right hashes of its previous fetch
            std::vector<uint8_t> fetched; // per ring block: fetched before
            uint64_t interrupts = 0;
        };

        void keyOn(Core &core, uint32_t mask);
        void keyOff(Core &core, uint32_t mask);
        void decodeBlock(Core &core, uint32_t index);
        int32_t stepVoice(Core &core, uint32_t index);
        static void stepEnvelope(Voice &v);
        static uint32_t naxOf(const Voice &v) noexcept;
        void fetchInputBlock(Input &input);
        void inputSample(uint32_t core, int32_t &left, int32_t &right);
        void step();
        void traceKeyOn(uint32_t coreIndex, uint32_t index, const Core &core, const Voice &v);
        void traceUnheard(uint32_t coreIndex, uint32_t index, const Voice &v, const char *why);
        static void stepSlide(Voice::Slide &slide, uint16_t reg) noexcept;
        int32_t volumeNow(const Voice::Slide &slide, uint16_t reg) const noexcept;

        const IopMemory &m_memory;
        std::vector<uint16_t> m_ram;
        std::array<Core, 2> m_cores{};
        std::array<Input, 2> m_inputs{};
        std::vector<int16_t> m_output;
        uint64_t m_lastCycle = 0;
        uint64_t m_framesProduced = 0;
        uint64_t m_blocksFetched = 0;
        uint64_t m_repeatedBlocks = 0;
        bool m_sweeps = true;
        bool m_wetAsDry = false;
        std::function<void(const std::string &)> m_trace;
        uint32_t m_traceLines = 0;
    };
}
