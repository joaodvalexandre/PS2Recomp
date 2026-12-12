#pragma once

#include "ps2x/iop/iop_types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps2x::iop
{
    class IopHost;
    class IopSoundSink;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopMemory;
    class IopSpu2;

    // MKSM: Sony's libsd answered natively by export ordinal. The IRX sound drivers (CRI ADX, SNDF, SDRDRV) import
    // libsd from LIBSD.IRX; its export table is the same in every build, so each "libsd" call is handed here before
    // the import resolves into the module, and lands in the native SPU2 core (core/iop_spu2.h). LIBSD.IRX still
    // loads, and the ordinals with no native form (Note2Pitch, ProcBatch, the effect modes...) run its own export.
    // Arguments, results and error codes are the ones of LIBSD.IRX's own functions.
    // Transfer interrupts call the handler set with sceSdSetTransIntrHandler with (channel, argument), as LIBSD's
    // DMA interrupt does, at the IOP cycle the transfer completes: a block transfer when the last block of a half
    // (loop mode) or of the buffer (one-shot) has been fetched, a voice transfer 512 cycles after the call or when
    // the driver waits for it.
    // The SPU2's clock: IOP cycles (768 a frame) on its own; with a sound sink (ps2x/iop/iop_sound_sink.h) the
    // frames the sink asks for. The emulated IOP gets its cycles in bursts and loses some when it is busy, so its
    // clock cannot feed an audio device; the sink is the device's buffer, and the SPU2 follows it. A block transfer
    // interrupt is still raised at its frame, and after one the SPU2 holds until the IOP has run what the handler
    // woke (no thread is ready any more, or kHoldCycles have run): the driver's refill of the half that was
    // transferred lands before the SPU2 reads on, however many frames the sink is waiting for.
    class IopLibsd
    {
    public:
        IopLibsd(IopHost &host, IopMemory &memory, IopSpu2 &spu2);

        void reset();

        // false: the ordinal has no native form and the module's own export runs
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t cycle);
        // delivers the transfer interrupts due at or before cycle, and makes the SPU2's frames up to it
        void serviceDue(uint64_t cycle, IopGuestExecutor &executor);
        // the next transfer completion (an idle IOP must not skip past it)
        [[nodiscard]] uint64_t nextEventCycle(uint64_t fallback) const noexcept;
        // the cycle from which serviceDue has work: cheap enough to test after every instruction
        [[nodiscard]] uint64_t dueCycle() const noexcept { return m_dueCycle; }
        // the output the SPU2 is paced by; null: the SPU2 is clocked by IOP cycles, from 'cycle' on. Not owned.
        void setSink(IopSoundSink *sink, uint64_t cycle) noexcept;
        // no IOP thread is ready: whatever the last transfer interrupt woke has run
        void onIopIdle() noexcept;

        void appendDebugMetrics(std::vector<DebugMetric> &metrics) const;

    private:
        struct Handler
        {
            uint32_t function = 0u;
            uint32_t argument = 0u;
            uint32_t gp = 0u;
        };

        struct Completion
        {
            uint64_t cycle = 0u;
            uint32_t channel = 0u;
        };

        bool dispatch(uint16_t ordinal, IopCpuState &cpu, uint64_t cycle);
        uint32_t init(uint32_t flag);
        uint32_t voiceTrans(uint32_t channel, uint32_t mode, uint32_t iopAddress, uint32_t spuAddress, uint32_t size,
                            uint64_t cycle);
        uint32_t voiceTransStatus(uint32_t channel, uint32_t flag, uint64_t cycle);
        uint32_t blockTrans(uint32_t channel, uint32_t mode, uint32_t iopAddress, uint32_t size, uint32_t start);
        uint32_t blockTransStatus(uint32_t channel);
        uint32_t stopTransfer(uint32_t channel);
        uint32_t setEffectAttr(uint32_t core, uint32_t attributes);
        uint32_t clearEffectWorkArea(uint32_t core, uint32_t mode);
        [[nodiscard]] uint32_t effectEnd(uint32_t core) const;
        bool deliver(uint64_t cycle, IopGuestExecutor &executor);
        void servicePaced(uint64_t cycle, IopGuestExecutor &executor);
        void mixPaced();
        bool callTransferHandler(uint32_t channel, uint64_t cycle, IopGuestExecutor &executor);
        [[nodiscard]] uint64_t nextCompletionCycle() const noexcept;
        [[nodiscard]] bool interruptPending() const noexcept;
        void refreshDue() noexcept;
        void noteFallback(uint16_t ordinal);
        void traceSpu2Writes(uint64_t cycle);
        void trace(uint16_t ordinal, const uint32_t (&arguments)[5], const IopCpuState &cpu, bool handled, uint64_t cycle);
        void traceInterrupt(uint32_t channel, uint32_t function, uint32_t argument, uint64_t cycle);

        IopHost &m_host;
        IopMemory &m_memory;
        IopSpu2 &m_spu2;
        std::array<Handler, 2> m_transferHandlers{};
        Handler m_spu2Handler{};
        std::array<uint64_t, 2> m_delivered{}; // block transfer interrupts consumed, per channel
        std::array<uint32_t, 2> m_half{};       // LIBSD's half variable: kept when the block transfer is over
        std::vector<Completion> m_completions;  // voice transfers by DMA waiting for their completion interrupt
        std::array<uint32_t, 2> m_effectMode{};
        uint64_t m_dueCycle = UINT64_MAX;
        uint64_t m_eventCycle = UINT64_MAX;
        bool m_servicing = false;
        IopSoundSink *m_sink = nullptr; // paced by the output when set
        bool m_hold = false;            // paced: a transfer handler was called; the SPU2 waits for the driver
        uint64_t m_holdCycle = 0u;      // the IOP cycle the hold began at
        uint64_t m_pollCycle = 0u;      // paced: the IOP cycle from which the sink is asked again
        uint64_t m_holds = 0u;
        uint64_t m_holdTimeouts = 0u;

        uint64_t m_interruptsDelivered = 0u;
        uint64_t m_completionsDelivered = 0u;
        uint64_t m_voiceTransfers = 0u;
        uint64_t m_blockTransfers = 0u;
        std::array<bool, 64> m_fellBack{};
        uint32_t m_fallbackOrdinals = 0u;
        bool m_warnedRead = false;

        // MKSM_TRACE_LIBSD=1: the first calls and transfer interrupts, then per-ordinal counts every 5 s of IOP time
        bool m_trace = false;
        bool m_traceVoices = false;            // MKSM_TRACE_SPU2_VOICES: the sound core's voice trace (core/iop_spu2.h)
        uint64_t m_spu2WritesReported = 0u;    // register writes counted when last reported
        uint64_t m_spu2WriteReportCycle = 0u;
        uint32_t m_traceLines = 0u;
        uint32_t m_traceInterruptLines = 0u;
        std::array<uint64_t, 64> m_traceCounts{};
        uint64_t m_traceInterrupts = 0u;
        uint64_t m_traceSummaryCycle = 0u;
    };
}
