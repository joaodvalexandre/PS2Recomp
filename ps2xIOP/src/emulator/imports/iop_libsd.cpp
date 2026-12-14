#include "iop_libsd.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../core/iop_spu2.h"
#include "../services/iop_rpc.h"
#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_sound_sink.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>

// MKSM: native libsd (see iop_libsd.h). The handler bodies come from the archived port's LIBSD overrides, checked
// against the code of LIBSD.IRX (libsd 1.05); the offsets in the comments are that module's.
namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kTransferError = static_cast<uint32_t>(-100); // LIBSD's error for a bad argument
        constexpr uint32_t kTransferBusy = static_cast<uint32_t>(-210);  // the channel's DMA is still running
        constexpr uint64_t kTransferCompletionCycles = 512u; // a voice transfer's interrupt comes shortly after the call
        constexpr uint64_t kBatchFrames = 128u;              // with no event due, frames are made in batches
        constexpr uint32_t kMaxEventsPerService = 1024u;
        constexpr uint64_t kMaxInterruptsPerChannel = 4u;    // late interrupts beyond these are dropped
        constexpr uint32_t kHandlerBudget = 100000u;
        // paced by a sink: the sink is asked again after this many IOP cycles (56 us of IOP time), and a hold after
        // a transfer interrupt ends after this many (3 ms: a refill takes a few thousand instructions, and a ring
        // with one block in each half still gets 256 frames per hold, more than a device plays in that time)
        constexpr uint64_t kPacedPollCycles = 2048u;
        constexpr uint64_t kHoldCycles = 110592u;
        constexpr uint32_t kAllVoices = 0xFFFFFFu;
        constexpr uint32_t kSilentLoopAddress = 0x5000u;     // sound RAM right after the two cores' input areas
        // the reverb work area of each effect mode, in units of 8 bytes (LIBSD.IRX 0x4A98)
        constexpr uint32_t kEffectWorkUnits[10] = {0x02, 0x4D8, 0x3E8, 0x908, 0xDFC, 0x15BC, 0x1ED8, 0x3008, 0x3008, 0x780};
        constexpr uint32_t kTraceCalls = 256u;
        constexpr uint32_t kTraceInterrupts = 64u;
        constexpr uint64_t kTraceSummaryCycles = 5ull * 36'864'000ull; // 5 s of IOP time

        // libsd ids (entry >> 8) used here
        enum : uint32_t
        {
            IdVolL = 0x00, IdVolR = 0x01, IdPitch = 0x02, IdAdsr1 = 0x03, IdAdsr2 = 0x04, IdMmix = 0x08,
            IdEvolL = 0x0B, IdEvolR = 0x0C, IdAvolL = 0x0D, IdAvolR = 0x0E, IdBvolL = 0x0F, IdBvolR = 0x10,
            IdKon = 0x15, IdKoff = 0x16, IdEndx = 0x17, IdVmixL = 0x18, IdVmixER = 0x1B,
            IdEsa = 0x1C, IdEea = 0x1D, IdSsa = 0x20,
        };

        // libsd entry codes: a voice's, a core's (switches, addresses, MMIX), and a core volume's (bit 7 set)
        constexpr uint32_t voiceEntry(uint32_t id, uint32_t core, uint32_t voice) { return (id << 8u) | (voice << 1u) | core; }
        constexpr uint32_t coreEntry(uint32_t id, uint32_t core) { return (id << 8u) | core; }
        constexpr uint32_t volumeEntry(uint32_t id, uint32_t core) { return (id << 8u) | 0x80u | core; }

        const char *ordinalName(uint16_t ordinal)
        {
            static constexpr const char *kNames[] = {
                "start", "init", "deinit", "reserved", "sceSdInit", "sceSdSetParam", "sceSdGetParam",
                "sceSdSetSwitch", "sceSdGetSwitch", "sceSdSetAddr", "sceSdGetAddr", "sceSdSetCoreAttr",
                "sceSdGetCoreAttr", "sceSdNote2Pitch", "sceSdPitch2Note", "sceSdProcBatch", "sceSdProcBatchEx",
                "sceSdVoiceTrans", "sceSdBlockTrans", "sceSdVoiceTransStatus", "sceSdBlockTransStatus",
                "sceSdSetTransCallback", "sceSdSetIRQCallback", "sceSdSetEffectAttr", "sceSdGetEffectAttr",
                "sceSdClearEffectWorkArea", "sceSdSetTransIntrHandler", "sceSdSetSpu2IntrHandler",
                "sceSdGetTransIntrHandlerArgument", "sceSdGetSpu2IntrHandlerArgument", "sceSdStopTrans",
                "sceSdCleanEffectWorkArea", "sceSdSetEffectMode", "sceSdSetEffectModeParams",
            };
            return ordinal < std::size(kNames) ? kNames[ordinal] : "?";
        }

        bool voiceTraceEnabled()
        {
            const char *flag = std::getenv("PS2X_TRACE_SPU2_VOICES");
            return flag && *flag && *flag != '0';
        }

        bool traceEnabled()
        {
            const char *flag = std::getenv("PS2X_TRACE_LIBSD");
            return flag && *flag && *flag != '0';
        }
    }

    IopLibsd::IopLibsd(IopHost &host, IopMemory &memory, IopSpu2 &spu2)
        : m_host(host), m_memory(memory), m_spu2(spu2), m_trace(traceEnabled())
    {
        m_traceVoices = voiceTraceEnabled();
        if (m_traceVoices)
            m_spu2.setTrace([&host](const std::string &line) { host.log(LogLevel::Info, line); });
        reset();
    }

    void IopLibsd::reset()
    {
        m_transferHandlers = {};
        m_spu2Handler = {};
        m_delivered = {};
        m_half = {};
        m_completions.clear();
        m_effectMode = {};
        m_servicing = false;
        m_hold = false; // the sink stays: it belongs to the host
        m_holdCycle = 0u;
        m_pollCycle = 0u;
        m_holds = 0u;
        m_holdTimeouts = 0u;
        m_interruptsDelivered = 0u;
        m_completionsDelivered = 0u;
        m_voiceTransfers = 0u;
        m_blockTransfers = 0u;
        m_fellBack = {};
        m_fallbackOrdinals = 0u;
        m_warnedRead = false;
        m_traceLines = 0u;
        m_traceInterruptLines = 0u;
        m_traceCounts = {};
        m_traceInterrupts = 0u;
        m_traceSummaryCycle = kTraceSummaryCycles;
        refreshDue();
    }

    bool IopLibsd::dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t cycle)
    {
        const uint32_t arguments[5] = {cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], cpu.gpr[7],
                                       m_trace ? m_memory.read32(cpu.gpr[29] + 16u) : 0u};
        // every call first brings the SPU2 to its cycle, so that a key-on, a status or an ENVX read lands on its frame
        if (!m_sink)
        {
            m_spu2.advanceTo(cycle);
        }
        else if (!m_servicing && cycle >= m_pollCycle) // paced: to what the output wants now
        {
            mixPaced();
            m_pollCycle = cycle + kPacedPollCycles;
        }
        const bool handled = dispatch(ordinal, cpu, cycle);
        if (!handled)
            noteFallback(ordinal);
        if (m_trace)
            trace(ordinal, arguments, cpu, handled, cycle);
        if (m_traceVoices)
            traceSpu2Writes(cycle);
        refreshDue();
        return handled;
    }

    // PS2X_TRACE_SPU2_VOICES: writes to the SPU2's registers made by IOP code (LIBSD.IRX's exports that have no native
    // form, or a driver that does not use libsd). They never reach the native sound core: whatever they set is lost.
    void IopLibsd::traceSpu2Writes(uint64_t cycle)
    {
        const uint64_t writes = m_memory.spu2RegisterWrites();
        if (writes == m_spu2WritesReported || cycle < m_spu2WriteReportCycle)
            return;
        const bool first = m_spu2WritesReported == 0u;
        m_spu2WritesReported = writes;
        m_spu2WriteReportCycle = cycle + kTraceSummaryCycles;
        std::string line = "[ps2x-spu2] " + std::to_string(writes) +
                           " writes to the SPU2 registers by IOP code (lost: the native sound core has no register file)";
        if (first)
        {
            char entry[48];
            for (const auto &[address, value] : m_memory.spu2RegisterWriteLog())
            {
                std::snprintf(entry, sizeof(entry), " 0x%08x=0x%x", address, value);
                line += entry;
                if (line.size() > 600u)
                    break;
            }
        }
        m_host.log(LogLevel::Info, line);
    }

    bool IopLibsd::dispatch(uint16_t ordinal, IopCpuState &cpu, uint64_t cycle)
    {
        const uint32_t a0 = cpu.gpr[4], a1 = cpu.gpr[5], a2 = cpu.gpr[6], a3 = cpu.gpr[7];
        const uint32_t entry = a0 & 0xFFFFu;
        const uint32_t channel = a0 & 1u;
        const auto fifth = [&] { return m_memory.read32(cpu.gpr[29] + 16u); }; // on the caller's stack
        const auto setV0 = [&](uint32_t value) { cpu.gpr[2] = value; };
        switch (ordinal)
        {
        case 4: // sceSdInit(flag)
            setV0(init(a0));
            return true;
        case 5: // sceSdSetParam(entry, value)
            m_spu2.setParam(entry, static_cast<uint16_t>(a1));
            return true;
        case 6: // sceSdGetParam(entry)
            setV0(m_spu2.getParam(entry));
            return true;
        case 7: // sceSdSetSwitch(entry, mask)
            m_spu2.setSwitch(entry, a1);
            return true;
        case 8: // sceSdGetSwitch(entry)
            setV0(m_spu2.getSwitch(entry));
            return true;
        case 9: // sceSdSetAddr(entry, address)
            m_spu2.setAddr(entry, a1);
            return true;
        case 10: // sceSdGetAddr(entry): EEA holds only the upper address bits, the others read as ones
            setV0(((entry >> 8u) & 0xFFu) == IdEea ? effectEnd(entry & 1u) : m_spu2.getAddr(entry));
            return true;
        case 11: // sceSdSetCoreAttr(entry, value)
            m_spu2.setCoreAttr(entry, a1 & 0xFFFFu);
            return true;
        case 12: // sceSdGetCoreAttr(entry)
            setV0(m_spu2.getCoreAttr(entry));
            return true;
        case 17: // sceSdVoiceTrans(channel, mode, iopAddress, spuAddress, size)
            setV0(voiceTrans(channel, a1 & 0xFFFFu, a2, a3, fifth(), cycle));
            return true;
        case 18: // sceSdBlockTrans(channel, mode, iopAddress, size, startAddress)
            setV0(blockTrans(channel, a1 & 0xFFFFu, a2, a3, fifth()));
            return true;
        case 19: // sceSdVoiceTransStatus(channel, flag)
            setV0(voiceTransStatus(channel, a1 & 0xFFFFu, cycle));
            return true;
        case 20: // sceSdBlockTransStatus(channel, flag)
            setV0(blockTransStatus(channel));
            return true;
        case 23: // sceSdSetEffectAttr(core, attributes)
            setV0(setEffectAttr(a0 & 1u, a1));
            return true;
        case 25: // sceSdClearEffectWorkArea(core, channel, mode)
        case 31: // sceSdCleanEffectWorkArea(core, channel, mode): LIBSD's version that does not wait for the DMA
            setV0(clearEffectWorkArea(a0 & 1u, a2));
            return true;
        case 26: // sceSdSetTransIntrHandler(channel, handler, argument): returns the previous handler (LIBSD.IRX 0x3E5C)
        {
            Handler &handler = m_transferHandlers[channel];
            setV0(handler.function);
            handler = {a1, a2, cpu.gpr[28]};
            return true;
        }
        case 27: // sceSdSetSpu2IntrHandler(handler, argument): stored; no SPU2 interrupt (IRQA) is raised
            setV0(m_spu2Handler.function);
            m_spu2Handler = {a0, a1, cpu.gpr[28]};
            return true;
        case 28: // sceSdGetTransIntrHandlerArgument(channel)
            setV0(m_transferHandlers[channel].argument);
            return true;
        case 29: // sceSdGetSpu2IntrHandlerArgument()
            setV0(m_spu2Handler.argument);
            return true;
        case 30: // sceSdStopTrans(channel)
            setV0(stopTransfer(channel));
            return true;
        default:
            return false;
        }
    }

    // #4 sceSdInit(flag): the state LIBSD's own init leaves the sound unit in (LIBSD.IRX 0x45BC). Every init forgets
    // the handlers, ends the transfers (a hot one drops LIBSD's transfer state, so its DMA is not continued), puts
    // the voices on the silent loop at 0x5000 and sets the mixer. A cold init (flag 0) resets the sound unit first:
    // the master and effect volumes, PMON, NON and the effect area go back to their defaults too.
    uint32_t IopLibsd::init(uint32_t flag)
    {
        const bool cold = (flag & 0xFu) == 0u;
        m_transferHandlers = {};
        m_spu2Handler = {};
        // shift 0 and filter 0; loop start, loop end and repeat; 28 samples of silence
        const uint8_t silentLoop[16] = {0x00, 0x07};
        m_spu2.writeSampleRam(kSilentLoopAddress, silentLoop, sizeof(silentLoop));
        for (uint32_t core = 0; core < 2u; ++core)
        {
            (void)stopTransfer(core);
            if (cold)
            {
                m_spu2.initCore(core); // voices and registers cleared: MVOL, EVOL, PMON and NON are 0
                m_effectMode[core] = 0u;
                const uint32_t end = core == 0u ? 0x1DFFFFu : 0x1FFFFFu; // EEA 0xE and 0xF
                m_spu2.setAddr(coreEntry(IdEea, core), end);
                m_spu2.setAddr(coreEntry(IdEsa, core), end - (kEffectWorkUnits[0] * 8u - 1u));
            }
            for (uint32_t voice = 0; voice < IopSpu2::VoicesPerCore; ++voice)
            {
                for (uint32_t id : {IdVolL, IdVolR, IdAdsr1, IdAdsr2})
                    m_spu2.setParam(voiceEntry(id, core, voice), 0u);
                m_spu2.setParam(voiceEntry(IdPitch, core, voice), 0x3FFFu);
                m_spu2.setAddr(voiceEntry(IdSsa, core, voice), kSilentLoopAddress);
            }
            // every voice is keyed on and off on the silent loop: one that was playing goes quiet at once
            m_spu2.setSwitch(coreEntry(IdKon, core), kAllVoices);
            m_spu2.setSwitch(coreEntry(IdKoff, core), kAllVoices);
            m_spu2.setSwitch(coreEntry(IdEndx, core), 0u);
            // ATTR 0xC000 after a cold init, 0xC080 after a hot one: output on, no IRQ, noise clock 0; effects on (hot)
            m_spu2.setCoreAttr(2u | core, cold ? 0u : 1u);
            m_spu2.setCoreAttr(4u | core, 0u);
            m_spu2.setCoreAttr(6u | core, 1u);
            m_spu2.setCoreAttr(8u | core, 0u);
            for (uint32_t id = IdVmixL; id <= IdVmixER; ++id) // VMIXL, VMIXEL, VMIXR, VMIXER: all voices
                m_spu2.setSwitch(coreEntry(id, core), kAllVoices);
            m_spu2.setParam(coreEntry(IdMmix, core), core == 0u ? 0x0FF0u : 0x0FFCu);
            const uint16_t external = core == 1u ? 0x7FFFu : 0u; // core 1's AVOL lets core 0's output through
            m_spu2.setParam(volumeEntry(IdAvolL, core), external);
            m_spu2.setParam(volumeEntry(IdAvolR, core), external);
            m_spu2.setParam(volumeEntry(IdBvolL, core), 0u);
            m_spu2.setParam(volumeEntry(IdBvolR, core), 0u);
        }
        return 0u;
    }

    // #17 sceSdVoiceTrans: an immediate copy between IOP RAM and sound RAM, at the sound address rounded down to 16
    // bytes as LIBSD sets TSA. Returns the size rounded up to 64 bytes, the length of LIBSD's DMA. A transfer by DMA
    // (a write without mode bit 3, and every read) ends with the channel's transfer interrupt; a write by I/O has
    // none. LIBSD refuses a transfer while the channel's DMA is busy (-210); a copy is never in the way, so it is
    // accepted here.
    uint32_t IopLibsd::voiceTrans(uint32_t channel, uint32_t mode, uint32_t iopAddress, uint32_t spuAddress,
                                  uint32_t size, uint64_t cycle)
    {
        const uint32_t direction = mode & 3u;
        if (size == 0u || direction > 1u || size > IopMemory::RamSize) // LIBSD accepts only write (0) and read (1)
            return kTransferError;
        std::vector<uint8_t> data(size);
        const uint32_t soundAddress = spuAddress & ~0xFu;
        if (direction == 0u) // write
        {
            if (!m_memory.readRam(iopAddress, data.data(), data.size()))
                return kTransferError;
            m_spu2.writeSampleRam(soundAddress, data.data(), data.size());
        }
        else // read
        {
            m_spu2.readSampleRam(soundAddress, data.data(), data.size());
            if (!m_memory.writeRam(iopAddress, data.data(), data.size()))
                return kTransferError;
        }
        ++m_voiceTransfers;
        if (direction == 1u || (mode & 8u) == 0u)
            m_completions.push_back({cycle + kTransferCompletionCycles, channel});
        return (size + 63u) & ~63u;
    }

    // #19 sceSdVoiceTransStatus(channel, flag): voice transfers are copies that complete at once. With flag 1 LIBSD
    // waits for the transfer, so its interrupt comes before the call returns: a pending one is made due now.
    uint32_t IopLibsd::voiceTransStatus(uint32_t channel, uint32_t flag, uint64_t cycle)
    {
        if (flag == 1u)
        {
            for (Completion &completion : m_completions)
            {
                if (completion.channel == channel)
                    completion.cycle = std::min(completion.cycle, cycle);
            }
        }
        return 1u;
    }

    // #18 sceSdBlockTrans: the core input (ADMA). Mode 2 stops it; write (0) and write from the fifth argument (3)
    // start it, looping with SD_BLOCK_LOOP (0x10). Returns what LIBSD returns (0x1C30): the size of each DMA, which
    // is half the buffer in loop mode; -210 while a transfer runs on the channel; -100 for a bad argument.
    uint32_t IopLibsd::blockTrans(uint32_t channel, uint32_t mode, uint32_t iopAddress, uint32_t size, uint32_t start)
    {
        const uint32_t direction = mode & 3u;
        if (direction == 2u)
            return stopTransfer(channel);
        if (size == 0u)
            return kTransferError;
        if (m_spu2.inputBusy(channel))
            return kTransferBusy;
        if (direction == 1u)
        {
            if (!m_warnedRead)
            {
                m_warnedRead = true;
                m_host.log(LogLevel::Warning, "[IOP] libsd: sceSdBlockTrans read mode is not supported");
            }
            return kTransferError;
        }
        const bool loop = (mode & 0x10u) != 0u;
        uint32_t offset = 0u;
        if (direction == 3u && start != 0u)
        {
            offset = start - iopAddress;
            if (start < iopAddress || offset >= size)
                return kTransferError;
        }
        m_half[channel] = 0u;
        m_delivered[channel] = m_spu2.inputInterrupts(channel); // nothing of an earlier transfer is pending
        if (!m_spu2.startInput(channel, iopAddress, size, loop, offset))
            return kTransferError; // the buffer is not in IOP RAM, or holds no whole block
        (void)blockTransStatus(channel); // the half the DMA is on now
        ++m_blockTransfers;
        return loop ? size >> 1u : size;
    }

    // #20 sceSdBlockTransStatus(channel, flag): (half << 24) | DMA address (LIBSD.IRX 0x2BA8). The address reads 0
    // once the transfer is over, while LIBSD's half variable keeps its value until the next transfer starts: the
    // driver compares the half with the last one it saw, also after it stopped the transfer.
    uint32_t IopLibsd::blockTransStatus(uint32_t channel)
    {
        if (!m_spu2.inputBusy(channel))
            return m_half[channel] << 24u;
        const uint32_t status = m_spu2.inputStatus(channel);
        m_half[channel] = status >> 24u;
        return status;
    }

    // sceSdBlockTrans mode 2 and #30 sceSdStopTrans(channel): ends the channel's transfers. Like LIBSD (0x23F4) it
    // returns the status of the block transfer it interrupted, 0 when none ran. Interrupts not delivered yet are
    // dropped.
    uint32_t IopLibsd::stopTransfer(uint32_t channel)
    {
        const uint32_t status = m_spu2.inputBusy(channel) ? blockTransStatus(channel) : 0u;
        m_spu2.stopInput(channel);
        m_delivered[channel] = m_spu2.inputInterrupts(channel);
        m_completions.erase(std::remove_if(m_completions.begin(), m_completions.end(),
                                           [&](const Completion &completion) { return completion.channel == channel; }),
                            m_completions.end());
        return status;
    }

    // the last byte of a core's reverb work area: EEA holds only the upper address bits (LIBSD.IRX 0x1100)
    uint32_t IopLibsd::effectEnd(uint32_t core) const
    {
        return m_spu2.getAddr(coreEntry(IdEea, core)) | 0x1FFFFu;
    }

    // #23 sceSdSetEffectAttr(core, attributes): the effect type in the low byte of the mode at +4 places the work
    // area below EEA; the 16-bit depths at +8 and +0xA are EVOL (LIBSD.IRX 0xC2C). Stored only: the reverb is not
    // mixed yet, so the type's parameters, the delay and feedback at +0xC and +0x10, and the request to clear the
    // work area (mode bit 8) have nothing to act on.
    uint32_t IopLibsd::setEffectAttr(uint32_t core, uint32_t attributes)
    {
        const uint32_t type = m_memory.read32(attributes + 4u) & 0xFFu;
        if (type >= std::size(kEffectWorkUnits))
            return kTransferError;
        m_effectMode[core] = type;
        m_spu2.setAddr(coreEntry(IdEsa, core), effectEnd(core) - (kEffectWorkUnits[type] * 8u - 1u));
        m_spu2.setParam(volumeEntry(IdEvolL, core), m_memory.read16(attributes + 8u));
        m_spu2.setParam(volumeEntry(IdEvolR, core), m_memory.read16(attributes + 0xAu));
        return 0u;
    }

    // #25 and #31: clear the work area an effect type takes below the core's EEA (LIBSD.IRX 0x660, 0x97C)
    uint32_t IopLibsd::clearEffectWorkArea(uint32_t core, uint32_t mode)
    {
        const uint32_t type = mode & 0xFFu;
        if (type >= std::size(kEffectWorkUnits))
            return kTransferError;
        if (type != 0u)
        {
            const uint32_t bytes = kEffectWorkUnits[type] * 8u;
            m_spu2.clearSampleRam(effectEnd(core) - (bytes - 1u), bytes);
        }
        return 0u;
    }

    void IopLibsd::serviceDue(uint64_t cycle, IopGuestExecutor &executor)
    {
        if (cycle < m_dueCycle || m_servicing)
            return;
        m_servicing = true;
        m_dueCycle = UINT64_MAX; // the guest handlers' own instructions do not come back here
        struct ServiceGuard
        {
            IopLibsd &self;
            ~ServiceGuard()
            {
                self.m_servicing = false;
                self.refreshDue();
            }
        } guard{*this};

        if (m_sink)
        {
            servicePaced(cycle, executor);
            return;
        }
        (void)deliver(cycle, executor);
        // each transfer interrupt at its own cycle: advance to the earliest event, deliver, repeat
        for (uint32_t events = 0; events < kMaxEventsPerService; ++events)
        {
            const uint64_t next = std::min(m_spu2.nextEventCycle(), nextCompletionCycle());
            if (next > cycle)
                break;
            m_spu2.advanceTo(next);
            (void)deliver(next, executor);
        }
        if (cycle >= m_spu2.frameCycle() + kBatchFrames * IopSpu2::CyclesPerFrame)
            m_spu2.advanceTo(cycle);
    }

    // Paced by the output: the interrupts a libsd call left pending, then the frames the sink is short of, then the
    // interrupts those raised. A block transfer handler that was called starts a hold (see iop_libsd.h): nothing
    // more is mixed until the IOP has run what the handler woke, so the SPU2 never reads a half before its refill.
    void IopLibsd::servicePaced(uint64_t cycle, IopGuestExecutor &executor)
    {
        if (m_hold && cycle - m_holdCycle >= kHoldCycles)
        {
            m_hold = false; // the IOP has not gone idle for 3 ms of its time: the SPU2 goes on
            ++m_holdTimeouts;
        }
        for (uint32_t pass = 0; pass < 2u; ++pass)
        {
            if (deliver(cycle, executor))
            {
                m_hold = true;
                m_holdCycle = cycle;
                ++m_holds;
            }
            if (pass == 1u)
                break;
            mixPaced();
            if (!interruptPending())
                break;
        }
        m_pollCycle = cycle + kPacedPollCycles;
    }

    // The frames the sink wants, up to the first block fetch that completes a half: its interrupt is delivered
    // before anything else is mixed. Each stretch ends at a block fetch, where the SPU2 can raise one.
    void IopLibsd::mixPaced()
    {
        if (m_hold || interruptPending())
            return;
        for (uint64_t wanted = m_sink->framesWanted(); wanted != 0u;)
        {
            const uint64_t fetch = m_spu2.nextEventCycle();
            const uint64_t toFetch = fetch == UINT64_MAX ? wanted : (fetch - m_spu2.frameCycle()) / IopSpu2::CyclesPerFrame;
            const uint64_t frames = std::min(wanted, std::max<uint64_t>(toFetch, 1u));
            m_spu2.advanceTo(m_spu2.frameCycle() + frames * IopSpu2::CyclesPerFrame);
            m_sink->writeFrames(m_spu2.output().data(), m_spu2.pendingFrames());
            m_spu2.clearOutput();
            wanted -= frames;
            if (interruptPending())
                break;
        }
    }

    void IopLibsd::setSink(IopSoundSink *sink, uint64_t cycle) noexcept
    {
        m_sink = sink;
        m_hold = false;
        m_pollCycle = 0u;
        m_spu2.clearOutput();
        m_spu2.rebase(cycle); // the frames the other clock made or did not make are not caught up with
        refreshDue();
    }

    void IopLibsd::onIopIdle() noexcept
    {
        if (!m_hold)
            return;
        m_hold = false;
        m_pollCycle = 0u; // the frames the hold kept back are mixed at the next service
        refreshDue();
    }

    // One call of the channel's handler per block transfer interrupt the SPU2 raised (a half in loop mode, the
    // buffer in a one-shot transfer) and per voice transfer whose completion is due. They are taken one at a time:
    // a handler that stops the channel drops the ones still pending. True: a block transfer handler was called.
    bool IopLibsd::deliver(uint64_t cycle, IopGuestExecutor &executor)
    {
        bool blockHandlerCalled = false;
        for (uint32_t channel = 0; channel < 2u; ++channel)
        {
            for (uint64_t calls = 0; m_delivered[channel] != m_spu2.inputInterrupts(channel); ++calls)
            {
                if (calls == kMaxInterruptsPerChannel)
                {
                    m_delivered[channel] = m_spu2.inputInterrupts(channel);
                    break;
                }
                ++m_delivered[channel];
                if (callTransferHandler(channel, cycle, executor))
                {
                    ++m_interruptsDelivered;
                    blockHandlerCalled = true;
                }
            }
            for (;;)
            {
                const auto due = std::find_if(m_completions.begin(), m_completions.end(), [&](const Completion &completion)
                                              { return completion.channel == channel && completion.cycle <= cycle; });
                if (due == m_completions.end())
                    break;
                m_completions.erase(due);
                m_completionsDelivered += callTransferHandler(channel, cycle, executor) ? 1u : 0u;
            }
        }
        return blockHandlerCalled;
    }

    // LIBSD's DMA interrupt (0x27E8) calls the handler registered at that moment with (channel, argument). With no
    // handler it only sets the channel's event flag, which nothing waits on here.
    bool IopLibsd::callTransferHandler(uint32_t channel, uint64_t cycle, IopGuestExecutor &executor)
    {
        const Handler handler = m_transferHandlers[channel];
        if (handler.function == 0u)
            return false;
        if (m_trace)
            traceInterrupt(channel, handler.function, handler.argument, cycle);
        (void)executor.executeGuestFunctionWithBudget(handler.function, channel, handler.argument, 0u, 0u, handler.gp,
                                                      kHandlerBudget);
        return true;
    }

    uint64_t IopLibsd::nextCompletionCycle() const noexcept
    {
        uint64_t next = UINT64_MAX;
        for (const Completion &completion : m_completions)
            next = std::min(next, completion.cycle);
        return next;
    }

    bool IopLibsd::interruptPending() const noexcept
    {
        return m_spu2.inputInterrupts(0u) != m_delivered[0] || m_spu2.inputInterrupts(1u) != m_delivered[1];
    }

    uint64_t IopLibsd::nextEventCycle(uint64_t fallback) const noexcept
    {
        return std::min(fallback, interruptPending() ? 0u : m_eventCycle);
    }

    void IopLibsd::refreshDue() noexcept
    {
        // paced by a sink, the SPU2's block fetches are not events of the IOP clock: the sink is polled instead
        m_eventCycle = m_sink ? nextCompletionCycle() : std::min(m_spu2.nextEventCycle(), nextCompletionCycle());
        if (m_servicing)
            m_dueCycle = UINT64_MAX;
        else if (interruptPending())
            m_dueCycle = 0u;
        else if (m_sink)
            m_dueCycle = std::min(m_eventCycle, m_pollCycle);
        else
            m_dueCycle = std::min(m_eventCycle, m_spu2.frameCycle() + kBatchFrames * IopSpu2::CyclesPerFrame);
    }

    void IopLibsd::noteFallback(uint16_t ordinal)
    {
        bool &noted = m_fellBack[std::min<size_t>(ordinal, m_fellBack.size() - 1u)];
        if (noted)
            return;
        noted = true;
        ++m_fallbackOrdinals;
        m_host.log(LogLevel::Warning, std::string("[IOP] libsd #") + std::to_string(ordinal) + " (" +
                                          ordinalName(ordinal) + ") has no native form: LIBSD.IRX's own export runs");
    }

    void IopLibsd::trace(uint16_t ordinal, const uint32_t (&arguments)[5], const IopCpuState &cpu, bool handled,
                         uint64_t cycle)
    {
        if (ordinal < m_traceCounts.size())
            ++m_traceCounts[ordinal];
        if (m_traceLines < kTraceCalls)
        {
            ++m_traceLines;
            char result[16] = "LIBSD.IRX"; // no native form: the result is the module's
            if (handled && (ordinal == 5u || ordinal == 7u || ordinal == 9u || ordinal == 11u))
                std::snprintf(result, sizeof(result), "void");
            else if (handled)
                std::snprintf(result, sizeof(result), "0x%x", cpu.gpr[2]);
            char text[256];
            std::snprintf(text, sizeof(text), "[ps2x-libsd] #%u %s a0=0x%x a1=0x%x a2=0x%x a3=0x%x a4=0x%x -> %s cycle=%llu",
                          ordinal, ordinalName(ordinal), arguments[0], arguments[1], arguments[2], arguments[3],
                          arguments[4], result, static_cast<unsigned long long>(cycle));
            m_host.log(LogLevel::Info, text);
        }
        if (cycle < m_traceSummaryCycle)
            return;
        std::string summary = "[ps2x-libsd] calls in the last 5 s of IOP time:";
        for (size_t i = 0; i < m_traceCounts.size(); ++i)
        {
            if (m_traceCounts[i] != 0u)
                summary += " #" + std::to_string(i) + "x" + std::to_string(m_traceCounts[i]);
        }
        summary += ", transfer interrupts " + std::to_string(m_traceInterrupts) + ", frames " +
                   std::to_string(m_spu2.framesProduced()) + ", repeated blocks " +
                   std::to_string(m_spu2.repeatedBlocks());
        m_host.log(LogLevel::Info, summary);
        m_traceCounts = {};
        m_traceInterrupts = 0u;
        m_traceSummaryCycle = cycle + kTraceSummaryCycles;
    }

    void IopLibsd::traceInterrupt(uint32_t channel, uint32_t function, uint32_t argument, uint64_t cycle)
    {
        ++m_traceInterrupts;
        if (m_traceInterruptLines >= kTraceInterrupts)
            return;
        ++m_traceInterruptLines;
        char text[160];
        std::snprintf(text, sizeof(text),
                      "[ps2x-libsd] transfer interrupt channel=%u handler=0x%x arg=0x%x status=0x%x cycle=%llu", channel,
                      function, argument, blockTransStatus(channel), static_cast<unsigned long long>(cycle));
        m_host.log(LogLevel::Info, text);
    }

    void IopLibsd::appendDebugMetrics(std::vector<DebugMetric> &metrics) const
    {
        metrics.push_back({"frames", m_spu2.framesProduced(), false});
        metrics.push_back({"input_interrupts", m_interruptsDelivered, false});
        metrics.push_back({"voice_completions", m_completionsDelivered, false});
        metrics.push_back({"blocks_fetched", m_spu2.blocksFetched(), false});
        metrics.push_back({"repeated_blocks", m_spu2.repeatedBlocks(), false});
        metrics.push_back({"active_voices", m_spu2.activeVoices(), false});
        metrics.push_back({"voice_transfers", m_voiceTransfers, false});
        metrics.push_back({"block_transfers", m_blockTransfers, false});
        metrics.push_back({"libsd_fallbacks", m_fallbackOrdinals, false});
        metrics.push_back({"paced", m_sink ? 1u : 0u, false});
        metrics.push_back({"holds", m_holds, false});
        metrics.push_back({"hold_timeouts", m_holdTimeouts, false});
    }
}
