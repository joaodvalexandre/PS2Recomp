#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "runtime/ee_scheduler.h"
#include "Syscalls/System.h" // MKSM: configureGsCrt

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace ps2_syscalls;

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_EVF_COND = -421;

    constexpr uint32_t WEF_OR = 1u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;

    struct Ps2EventFlagInfo
    {
        uint32_t attr;
        uint32_t option;
        uint32_t initBits;
        uint32_t currBits;
        int32_t numThreads;
        int32_t reserved1;
        int32_t reserved2;
    };

    static_assert(sizeof(Ps2EventFlagInfo) == 28u, "Unexpected Ps2EventFlagInfo layout.");

    struct TestEnv
    {
        std::vector<uint8_t> rdram;
        PS2Runtime runtime;

        TestEnv() : rdram(PS2_RAM_SIZE, 0u)
        {
        }
    };

    std::atomic<uint32_t> g_lastIntcArg{0u};
    constexpr uint32_t kIdleVSyncWaitPc = 0x00160000u;
    constexpr uint32_t kVSyncWaitPc = 0x00160100u;
    constexpr uint32_t kVSyncResumePc = 0x00160110u;
    constexpr uint32_t kIrqWaitPc = 0x00160200u;
    constexpr uint32_t kIrqResumePc = 0x00160210u;
    constexpr uint32_t kIntcHandlerPc = 0x00160220u;
    constexpr uint32_t kIrqStackWaitPc = 0x00160230u;
    constexpr uint32_t kIrqStackResumePc = 0x00160240u;
    constexpr uint32_t kIrqStackHandlerPc = 0x00160250u;
    constexpr uint32_t kIrqRegistrationSp = 0x001E0000u;
    constexpr uint32_t kIrqRegistrationGuardAddr = kIrqRegistrationSp - 16u;
    constexpr uint32_t kISemaWaitPc = 0x00160300u;
    constexpr uint32_t kISemaResumePc = 0x00160310u;
    constexpr uint32_t kISemaDriverPc = 0x00160320u;
    constexpr uint32_t kISemaHandlerPc = 0x00160330u;
    constexpr uint32_t kEventWaitPc = 0x00160400u;
    constexpr uint32_t kEventResumePc = 0x00160410u;
    constexpr uint32_t kEventProducerPc = 0x00160420u;
    constexpr uint32_t kTimer2WaitPc = 0x00160500u;
    constexpr uint32_t kTimer2ResumePc = 0x00160510u;
    constexpr uint32_t kTimer2HandlerPc = 0x00160520u;
    constexpr uint32_t kInvocationQueuePc = 0x00160530u;
    constexpr uint32_t kInvocationQueueResumePc = 0x00160540u;
    constexpr uint32_t kInvocationQueueHandlerPc = 0x00160550u;
    // MKSM: an interrupt waits for EI
    constexpr uint32_t kDiQueuePc = 0x00160560u;
    constexpr uint32_t kDiCheckPc = 0x00160570u;
    constexpr uint32_t kDiAfterEiPc = 0x00160580u;
    constexpr uint32_t kDiHandlerPc = 0x00160590u;
    // MKSM: no time-slice switch while interrupts are disabled
    constexpr uint32_t kSliceMainPc = 0x001605A0u;
    constexpr uint32_t kSliceLoopPc = 0x001605B0u;
    constexpr uint32_t kSlicePeerPc = 0x001605C0u;
    constexpr uint32_t kWakeMainPc = 0x001605D0u;
    constexpr uint32_t kWakeWaiterPc = 0x001605E0u;
    constexpr uint32_t kWakeSpinPc = 0x001605F0u;
    constexpr uint32_t kWakeDonePc = 0x00160600u;

    constexpr uint32_t kTimer2Count = 0x10001000u;
    constexpr uint32_t kTimer2Mode = 0x10001010u;
    constexpr uint32_t kTimer2Compare = 0x10001020u;
    constexpr uint32_t kTimerModeBusClockDiv256 = 2u;
    constexpr uint32_t kTimerModeCue = 1u << 7u;
    constexpr uint32_t kTimerModeCmpe = 1u << 8u;
    constexpr uint32_t kTimerModeEquf = 1u << 10u;

    constexpr uint32_t kVSyncFlagAddr = 0x1800u;
    constexpr uint32_t kVSyncTickAddr = 0x1810u;
    constexpr uint32_t kEventResultAddr = 0x1820u;

    std::vector<int> g_dispatchTrace;
    int g_testSemaphoreId = 0;
    int g_testEventFlagId = 0;
    int32_t g_resumedResult = 0;
    uint32_t g_vsyncFlag = 0;
    uint64_t g_vsyncTick = 0;
    uint64_t g_vsyncCsr = 0;
    std::atomic<bool> g_timer2Resumed{false};
    uint32_t g_irqObservedSp = 0u;
    uint32_t g_invocationQueueRuns = 0u;
    uint32_t g_diHandlerRuns = 0u;
    uint32_t g_diRunsBeforeEi = 0u;
    uint32_t g_diRunsAfterEi = 0u;
    uint32_t g_slicePeerRuns = 0u;
    uint32_t g_slicePeerRunsDuringDi = 0u;
    uint32_t g_slicePeerRunsAfterEi = 0u;
    uint32_t g_sliceIterations = 0u;
    uint32_t g_invocationQueueSp = 0u;
    bool g_invocationQueueSpChanged = false;

    void setTraceWaits(bool on) // MKSM: PS2X_TRACE_WAITS
    {
#ifdef _WIN32
        _putenv_s("PS2X_TRACE_WAITS", on ? "1" : "");
#else
        if (on)
            setenv("PS2X_TRACE_WAITS", "1", 1);
        else
            unsetenv("PS2X_TRACE_WAITS");
#endif
    }

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context &ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(&ctx, reg));
    }

    bool callSyscall(uint32_t syscallNumber, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        return dispatchNumericSyscall(syscallNumber, rdram, ctx, runtime);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    uint64_t readGuestU64(const uint8_t *rdram, uint32_t addr)
    {
        uint64_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    template <typename Predicate>
    bool waitUntil(Predicate pred, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return pred();
    }

    void cleanupRuntime(TestEnv &env)
    {
        env.runtime.requestStop();
    }

    void idleVSyncWait(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        WaitVSyncTick(rdram, ctx, runtime, -1);
    }

    void schedulerVSyncWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.setVSyncFlag(kVSyncFlagAddr, kVSyncTickAddr);
        ctx->pc = kVSyncResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerVSyncResume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_vsyncFlag = readGuestU32(rdram, kVSyncFlagAddr);
        g_vsyncTick = readGuestU64(rdram, kVSyncTickAddr);
        g_vsyncCsr = runtime->memory().gs().csr.load(std::memory_order_acquire);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    // MKSM: a wrapped function that suspends at a call and is resumed through its resume entry
    constexpr uint32_t kWrapStartPc = 0x00160600u;
    constexpr uint32_t kWrapResumePc = 0x00160610u;
    constexpr uint32_t kWrapEndPc = 0x00160620u;
    PS2Runtime::RecompiledFunction g_wrapOriginal = nullptr;
    int g_wrapOriginalStarts = 0;
    int g_wrapOriginalResumes = 0;
    int g_wrapperCalls = 0;
    int g_wrapperAfter = 0;

    void wrapOriginalFunction(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kWrapStartPc)
        {
            ++g_wrapOriginalStarts;
            ctx->pc = kWrapResumePc;
            EeScheduler &scheduler = runtime->eeScheduler();
            scheduler.waitVSync(scheduler.currentVSyncTick());
            return;
        }
        ++g_wrapOriginalResumes;
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void wrapNeighborFunction(uint8_t *, R5900Context *, PS2Runtime *)
    {
    }

    void wrapperFunction(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_wrapperCalls;
        g_wrapOriginal(rdram, ctx, runtime);
        if (ctx->pc == 0u)
        {
            ++g_wrapperAfter;
        }
    }

    // MKSM: hookFunction. A function that suspends at a call and is resumed through its resume entry, hooked.
    constexpr uint32_t kHookStartPc = 0x00160800u;
    constexpr uint32_t kHookResumePc = 0x00160810u;
    constexpr uint32_t kHookEndPc = 0x00160820u;
    constexpr uint32_t kHookReturnPc = 0x00160900u;
    constexpr uint32_t kHookFirstWord = 0x27BDFFE0u;
    int g_hookOriginalStarts = 0;
    int g_hookOriginalResumes = 0;
    int g_hookBefore = 0;
    int g_hookAfter = 0;

    void hookOriginalFunction(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kHookStartPc)
        {
            ++g_hookOriginalStarts;
            ctx->pc = kHookResumePc;
            EeScheduler &scheduler = runtime->eeScheduler();
            scheduler.waitVSync(scheduler.currentVSyncTick());
            return;
        }
        ++g_hookOriginalResumes;
        ctx->pc = getRegU32(ctx, 31);
    }

    void hookNeighborFunction(uint8_t *, R5900Context *, PS2Runtime *)
    {
    }

    void hookReturnFunction(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void hookBefore(uint8_t *, R5900Context *)
    {
        ++g_hookBefore;
    }

    void hookAfter(uint8_t *, R5900Context *ctx)
    {
        // the call has returned: the pc is the caller's address
        if (ctx->pc == kHookReturnPc)
        {
            ++g_hookAfter;
        }
    }

    constexpr uint32_t kSpinningGuestPc = 0x00160300u;
    std::atomic<bool> g_spinSawVSync{false};
    std::chrono::steady_clock::time_point g_spinStart{};

    // MKSM: a guest loop that spends host time in each iteration but accounts only the generated checkpoint
    // cycles, like a game polling a status under a lock. It stops at the first VBlank, or after three host seconds.
    void spinningGuest(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kSpinningGuestPc;
        for (int i = 0; i < 4; ++i)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(250));
            const bool sawVSync = runtime->eeScheduler().currentVSyncTick() >= 1u;
            if (sawVSync || std::chrono::steady_clock::now() - g_spinStart > std::chrono::seconds(3))
            {
                g_spinSawVSync = sawVSync;
                ctx->pc = 0u;
                runtime->requestStop();
                return;
            }
            if (runtime->eeCheckpointDue())
            {
                return;
            }
        }
    }

    void schedulerIntcHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_dispatchTrace.push_back(2);
        g_lastIntcArg.store(getRegU32(ctx, 5), std::memory_order_relaxed);
        ctx->pc = 0u;
    }

    void schedulerIrqWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.addIrqHandler(false, 2u, kIntcHandlerPc, true, 0xCAFEu, 0u, 0u);
        ctx->pc = kIrqResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerIrqResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerIrqStackHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        g_irqObservedSp = getRegU32(ctx, 29);
        const uint64_t clobber = 0u;
        std::memcpy(rdram + g_irqObservedSp - sizeof(clobber), &clobber, sizeof(clobber));
        ctx->pc = 0u;
    }

    void schedulerIrqStackWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.addIrqHandler(false,
                                2u,
                                kIrqStackHandlerPc,
                                true,
                                0u,
                                0u,
                                kIrqRegistrationSp);
        ctx->pc = kIrqStackResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerIrqStackResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerISemaHandler(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
        g_dispatchTrace.push_back(4);
        ctx->pc = 0u;
    }

    void schedulerISemaDriver(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        ctx->pc = 0u;
        runtime->eeScheduler().dispatchIrq(true, 5u);
    }

    void schedulerISemaWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
        scheduler.addIrqHandler(true, 5u, kISemaHandlerPc, true, 0u, 0u, 0u);

        EeThreadCreateParams driver{};
        driver.entry = kISemaDriverPc;
        driver.stack = 0x1C000u;
        driver.stackSize = 0x1000u;
        driver.priority = 10;
        const int driverId = scheduler.createThread(driver);
        scheduler.startThread(driverId, 0u, *ctx, false);

        ctx->pc = kISemaResumePc;
        scheduler.waitSemaphore(g_testSemaphoreId);
    }

    void schedulerISemaResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(5);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerEventProducer(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        ctx->pc = 0u;
        runtime->eeScheduler().setEventFlag(g_testEventFlagId, 0x6u, false);
        runtime->eeScheduler().transferIfRequested(false);
    }

    void schedulerEventWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testEventFlagId = scheduler.createEventFlag(0u, 0u, 0u);

        EeThreadCreateParams producer{};
        producer.entry = kEventProducerPc;
        producer.stack = 0x1D000u;
        producer.stackSize = 0x1000u;
        producer.priority = 10;
        const int producerId = scheduler.createThread(producer);
        scheduler.startThread(producerId, 0u, *ctx, false);

        ctx->pc = kEventResumePc;
        scheduler.waitEventFlag(g_testEventFlagId, 0x2u, WEF_OR | WEF_CLEAR, kEventResultAddr);
    }

    void schedulerEventResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerTimer2Handler(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        PS2Memory &memory = runtime->memory();
        memory.writeIORegister(kTimer2Mode, memory.readIORegister(kTimer2Mode) | kTimerModeEquf);
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
        ctx->pc = 0u;
    }

    void schedulerTimer2Wait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
        scheduler.addIrqHandler(false, 11u, kTimer2HandlerPc, true, 0u, 0u, 0u);

        PS2Memory &memory = runtime->memory();
        memory.writeIORegister(kTimer2Count, 0u);
        memory.writeIORegister(kTimer2Compare, 8u);
        memory.writeIORegister(kTimer2Mode,
                               kTimerModeBusClockDiv256 | kTimerModeCue | kTimerModeCmpe | kTimerModeEquf);

        ctx->pc = kTimer2ResumePc;
        scheduler.waitSemaphore(g_testSemaphoreId);
    }

    void schedulerTimer2Resume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        g_resumedResult = getRegS32(*ctx, 2);
        g_timer2Resumed.store(true, std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerInvocationQueueHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t sp = getRegU32(ctx, 29);
        if (g_invocationQueueSp == 0u)
        {
            g_invocationQueueSp = sp;
        }
        else if (g_invocationQueueSp != sp)
        {
            g_invocationQueueSpChanged = true;
        }
        ++g_invocationQueueRuns;
        ctx->pc = 0u;
    }

    void schedulerQueueManyInvocations(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kInvocationCount = 96u;
        EeScheduler &scheduler = runtime->eeScheduler();
        for (uint32_t i = 0u; i < kInvocationCount; ++i)
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::Interrupt;
            invocation.tag = i;
            invocation.context.pc = kInvocationQueueHandlerPc;
            setRegU32(invocation.context, 31, 0u);
            scheduler.queueInvocation(std::move(invocation));
        }
        ctx->pc = kInvocationQueueResumePc;
    }

    // MKSM: DI, then an interrupt is raised; the next function still runs before it, and EI lets it in.
    void schedulerDiQueue(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->cop0_status &= ~0x10000u; // DI
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = kDiHandlerPc;
        setRegU32(invocation.context, 31, 0u);
        runtime->eeScheduler().queueInvocation(std::move(invocation));
        ctx->pc = kDiCheckPc;
    }

    void schedulerDiCheck(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_diRunsBeforeEi = g_diHandlerRuns;
        ctx->cop0_status |= 0x10000u; // EI
        ctx->pc = kDiAfterEiPc;
    }

    void schedulerDiAfterEi(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_diRunsAfterEi = g_diHandlerRuns;
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerDiHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        ++g_diHandlerRuns;
        ctx->pc = 0u;
    }

    // MKSM: the main thread (priority 10) starts a peer of the same priority, disables interrupts and runs for
    // four time slices, giving the scheduler a chance at every checkpoint that asks for one; then enables them
    // and runs for four more. The peer only counts its runs.
    void schedulerSliceMain(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        int oldPriority = 0;
        (void)scheduler.changePriority(0, 10, false, oldPriority);
        EeThreadCreateParams peer{};
        peer.entry = kSlicePeerPc;
        peer.stack = 0x1E000u;
        peer.stackSize = 0x1000u;
        peer.priority = 10;
        const int peerId = scheduler.createThread(peer);
        scheduler.startThread(peerId, 0u, *ctx, false);
        ctx->cop0_status &= ~0x10000u; // DI
        ctx->pc = kSliceLoopPc;
    }

    void schedulerSliceLoop(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kIterations = 4u * static_cast<uint32_t>(EeScheduler::kDefaultTimeSliceCycles / 4096u);
        while (true)
        {
            if (++g_sliceIterations == kIterations)
            {
                g_slicePeerRunsDuringDi = g_slicePeerRuns;
                ctx->cop0_status |= 0x10000u; // EI
            }
            else if (g_sliceIterations == 2u * kIterations)
            {
                g_slicePeerRunsAfterEi = g_slicePeerRuns;
                ctx->pc = 0u;
                runtime->requestStop();
                return;
            }
            if (runtime->eeScheduler().checkpointDue(4096u))
            {
                ctx->pc = kSliceLoopPc;
                return;
            }
        }
    }

    // MKSM: an event posted while a thread keeps returning to the dispatcher is processed at the next return
    uint32_t g_wakeSpins = 0u;
    uint32_t g_wakeSeenAt = 0u;

    void schedulerWakeMain(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        int oldPriority = 0;
        (void)scheduler.changePriority(0, 20, false, oldPriority);
        ctx->cop0_status |= 0x10000u; // EI
        ctx->pc = kWakeSpinPc;
        EeThreadCreateParams waiter{};
        waiter.entry = kWakeWaiterPc;
        waiter.stack = 0x1E000u;
        waiter.stackSize = 0x1000u;
        waiter.priority = 10;
        const int waiterId = scheduler.createThread(waiter);
        scheduler.startThread(waiterId, 0u, *ctx, false);
    }

    void schedulerWakeWaiter(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->cop0_status |= 0x10000u;
        ctx->pc = kWakeDonePc;
        runtime->eeScheduler().waitExternal(EeWaitReason::External, 0x77u, 0x1234u);
    }

    void schedulerWakeSpin(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_wakeSpins;
        if (g_wakeSpins == 100u)
            runtime->eeScheduler().postEvent(EeEvent{EeEventType::ExternalWake, 0x77u, 0x1234u});
        if (g_wakeSpins >= 100000u)
        {
            ctx->pc = 0u;
            runtime->requestStop();
            return;
        }
        ctx->pc = kWakeSpinPc;
    }

    void schedulerWakeDone(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_wakeSeenAt = g_wakeSpins;
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerSlicePeer(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        ++g_slicePeerRuns;
        ctx->pc = 0u;
    }

    void schedulerInvocationQueueResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }
}

void register_ps2_runtime_interrupt_tests()
{
    MiniTest::Case("PS2RuntimeInterrupt", [](TestCase &tc)
    {
        tc.Run("negative interrupt-safe EE syscall ids dispatch", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kEventParamAddr = 0x1200u;
            constexpr uint32_t kStatusAddr = 0x1210u;

            const uint32_t eventParam[3] = {
                0u,
                0u,
                0u
            };
            std::memcpy(env.rdram.data() + kEventParamAddr, eventParam, sizeof(eventParam));

            R5900Context createCtx{};
            setRegU32(createCtx, 4, kEventParamAddr);
            CreateEventFlag(env.rdram.data(), &createCtx, &env.runtime);
            const int32_t eid = getRegS32(createCtx, 2);
            t.IsTrue(eid > 0, "CreateEventFlag should return a valid event id");

            R5900Context disableIntcCtx{};
            setRegU32(disableIntcCtx, 4, 2u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1B), env.rdram.data(), &disableIntcCtx, &env.runtime),
                     "negative iDisableIntc syscall id should dispatch");
            t.Equals(getRegS32(disableIntcCtx, 2), KE_OK, "negative iDisableIntc should return KE_OK");

            R5900Context enableIntcCtx{};
            setRegU32(enableIntcCtx, 4, 2u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1A), env.rdram.data(), &enableIntcCtx, &env.runtime),
                     "negative iEnableIntc syscall id should dispatch");
            t.Equals(getRegS32(enableIntcCtx, 2), KE_OK, "negative iEnableIntc should return KE_OK");

            R5900Context disableDmacCtx{};
            setRegU32(disableDmacCtx, 4, 5u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1D), env.rdram.data(), &disableDmacCtx, &env.runtime),
                     "negative iDisableDmac syscall id should dispatch");
            t.Equals(getRegS32(disableDmacCtx, 2), KE_OK, "negative iDisableDmac should return KE_OK");

            R5900Context enableDmacCtx{};
            setRegU32(enableDmacCtx, 4, 5u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1C), env.rdram.data(), &enableDmacCtx, &env.runtime),
                     "negative iEnableDmac syscall id should dispatch");
            t.Equals(getRegS32(enableDmacCtx, 2), KE_OK, "negative iEnableDmac should return KE_OK");

            R5900Context setEventFlagCtx{};
            setRegU32(setEventFlagCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(setEventFlagCtx, 5, 0x6u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x53), env.rdram.data(), &setEventFlagCtx, &env.runtime),
                     "negative iSetEventFlag syscall id should dispatch");
            t.Equals(getRegS32(setEventFlagCtx, 2), KE_OK, "negative iSetEventFlag should return KE_OK");

            R5900Context referCtx{};
            setRegU32(referCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(referCtx, 5, kStatusAddr);
            ReferEventFlagStatus(env.rdram.data(), &referCtx, &env.runtime);
            t.Equals(getRegS32(referCtx, 2), KE_OK, "ReferEventFlagStatus should succeed after iSetEventFlag");
            t.Equals(readGuestU32(env.rdram.data(), kStatusAddr + 12u), 0x6u,
                     "negative iSetEventFlag should publish the requested bits");

            R5900Context deleteCtx{};
            setRegU32(deleteCtx, 4, static_cast<uint32_t>(eid));
            DeleteEventFlag(env.rdram.data(), &deleteCtx, &env.runtime);

            cleanupRuntime(env);
        });

        tc.Run("PollEventFlag WEF_CLEAR clears only matched bits", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kParamAddr = 0x1400u;
            constexpr uint32_t kResBitsAddr = 0x1410u;
            constexpr uint32_t kStatusAddr = 0x1420u;

            const uint32_t eventParam[3] = {
                0u, // attr
                0u, // option
                0x7u // init bits: 0b111
            };
            std::memcpy(env.rdram.data() + kParamAddr, eventParam, sizeof(eventParam));

            R5900Context createCtx{};
            setRegU32(createCtx, 4, kParamAddr);
            CreateEventFlag(env.rdram.data(), &createCtx, &env.runtime);
            const int32_t eid = getRegS32(createCtx, 2);
            t.IsTrue(eid > 0, "CreateEventFlag should return a valid id");

            R5900Context pollCtx{};
            setRegU32(pollCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(pollCtx, 5, 0x1u);
            setRegU32(pollCtx, 6, WEF_OR | WEF_CLEAR);
            setRegU32(pollCtx, 7, kResBitsAddr);
            PollEventFlag(env.rdram.data(), &pollCtx, &env.runtime);
            t.Equals(getRegS32(pollCtx, 2), KE_OK, "PollEventFlag should succeed when condition is met");
            t.Equals(readGuestU32(env.rdram.data(), kResBitsAddr), 0x7u, "PollEventFlag should report bits before clear");

            R5900Context referCtx{};
            setRegU32(referCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(referCtx, 5, kStatusAddr);
            ReferEventFlagStatus(env.rdram.data(), &referCtx, &env.runtime);
            t.Equals(getRegS32(referCtx, 2), KE_OK, "ReferEventFlagStatus should succeed");

            Ps2EventFlagInfo info{};
            std::memcpy(&info, env.rdram.data() + kStatusAddr, sizeof(info));
            t.Equals(info.currBits, 0x6u, "WEF_CLEAR should clear only requested bits, not all bits");

            R5900Context pollMissCtx{};
            setRegU32(pollMissCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(pollMissCtx, 5, 0x1u);
            setRegU32(pollMissCtx, 6, WEF_OR);
            setRegU32(pollMissCtx, 7, 0u);
            PollEventFlag(env.rdram.data(), &pollMissCtx, &env.runtime);
            t.Equals(getRegS32(pollMissCtx, 2), KE_EVF_COND,
                     "after clearing bit 0, polling for bit 0 should fail condition");

            R5900Context deleteCtx{};
            setRegU32(deleteCtx, 4, static_cast<uint32_t>(eid));
            DeleteEventFlag(env.rdram.data(), &deleteCtx, &env.runtime);
            t.Equals(getRegS32(deleteCtx, 2), KE_OK, "DeleteEventFlag should succeed");

            cleanupRuntime(env);
        });

        // MKSM: PS2X_TRACE_WAITS sums the thread's wait for the vertical blank and nothing is summed without it.
        tc.Run("PS2X_TRACE_WAITS sums the wait of a thread blocked for the VBlank", [](TestCase &t)
        {
            for (const bool traced : {true, false})
            {
                setTraceWaits(traced);
                TestEnv env;
                t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
                env.runtime.registerFunction(kVSyncWaitPc, schedulerVSyncWait);
                env.runtime.registerFunction(kVSyncResumePc, schedulerVSyncResume);
                R5900Context mainContext{};
                mainContext.pc = kVSyncWaitPc;
                env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                env.runtime.eeScheduler().run();
                const auto &entries = env.runtime.eeScheduler().waitSums().entries();
                if (traced)
                {
                    bool sawIdle = false;
                    for (const auto &[key, entry] : entries)
                        sawIdle = sawIdle || key.rfind("idle:", 0) == 0;
                    t.IsTrue(sawIdle, "the idle wait for the first VBlank is summed");
                }
                else
                {
                    t.IsTrue(entries.empty(), "nothing is summed without the variable");
                }
            }
            setTraceWaits(false);
        });

        tc.Run("VBlank deadline resumes the waiter and publishes flag tick and FIELD atomically", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kVSyncWaitPc, schedulerVSyncWait);
            env.runtime.registerFunction(kVSyncResumePc, schedulerVSyncResume);

            g_resumedResult = -1;
            g_vsyncFlag = 0u;
            g_vsyncTick = 0u;
            g_vsyncCsr = 0u;
            R5900Context mainContext{};
            mainContext.pc = kVSyncWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.Equals(g_vsyncFlag, 1u, "VBlank start should set the registered guest flag");
            t.Equals(g_vsyncTick, 1ull, "the first centralized VBlank deadline should publish tick one");
            t.Equals(g_resumedResult, 0, "the first VBlank field should return even-field parity");
            t.Equals(g_vsyncCsr & 0x2000ull, 0x2000ull,
                     "the first VBlank should publish GS CSR.FIELD before resuming guest code");
        });

        // MKSM: a guest loop that spends host time in each iteration (syscalls, locks) accounts only a few EE
        // cycles per checkpoint, so the VBlank deadline would be reached minutes of host time late and a game
        // waiting for its vsync callback (which wakes its worker threads) would wait forever. The EE clock catches
        // up with the host clock at checkpoints.
        tc.Run("replaceFunctionWithResumes wraps a suspended function's resume entry too", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kWrapStartPc, wrapOriginalFunction);
            env.runtime.registerFunction(kWrapResumePc, wrapOriginalFunction);
            env.runtime.registerFunction(kWrapEndPc, wrapNeighborFunction);

            PS2Runtime::RecompiledFunction original = nullptr;
            t.Equals(env.runtime.replaceFunctionWithResumes(kWrapStartPc, kWrapEndPc, wrapperFunction, &original),
                     static_cast<size_t>(2), "the start and the resume entry are replaced");
            g_wrapOriginal = original;
            t.IsTrue(original == wrapOriginalFunction, "the original function is reported");
            t.IsTrue(env.runtime.lookupFunction(kWrapResumePc) == wrapperFunction, "the resume entry is wrapped");
            t.IsTrue(env.runtime.lookupFunction(kWrapEndPc) == wrapNeighborFunction, "the next function is untouched");
            t.Equals(env.runtime.replaceFunctionWithResumes(0x00170000u, 0x00170010u, wrapperFunction),
                     static_cast<size_t>(0), "no function, nothing replaced");
            t.Equals(env.runtime.replaceFunctionWithResumes(kWrapStartPc, kWrapStartPc, wrapperFunction),
                     static_cast<size_t>(0), "an empty range replaces nothing");

            g_wrapOriginalStarts = g_wrapOriginalResumes = g_wrapperCalls = g_wrapperAfter = 0;
            R5900Context mainContext{};
            mainContext.pc = kWrapStartPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.Equals(g_wrapOriginalStarts, 1, "the original ran once from its start");
            t.Equals(g_wrapOriginalResumes, 1, "the original was resumed once");
            t.Equals(g_wrapperCalls, 2, "the wrapper ran at the start and again at the resume");
            t.Equals(g_wrapperAfter, 1, "the wrapper's after code ran once, when the function finished");
        });

        tc.Run("hookFunction runs before and after once per outer call, not again at a resume entry", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kHookStartPc, hookOriginalFunction);
            env.runtime.registerFunction(kHookResumePc, hookOriginalFunction);
            env.runtime.registerFunction(kHookEndPc, hookNeighborFunction);
            env.runtime.registerFunction(kHookReturnPc, hookReturnFunction);
            const uint32_t word = kHookFirstWord;
            std::memcpy(env.runtime.memory().getRDRAM() + kHookStartPc, &word, sizeof(word));

            PS2Runtime::FunctionHook hook;
            hook.address = kHookStartPc;
            hook.end = kHookEndPc;
            hook.firstWord = kHookFirstWord;
            hook.name = "test hook";
            hook.before = hookBefore;
            hook.after = hookAfter;
            t.IsTrue(env.runtime.hookFunction(hook), "the hook is installed");
            t.IsTrue(env.runtime.lookupFunction(kHookResumePc) != hookOriginalFunction, "the resume entry is wrapped");
            t.IsTrue(env.runtime.lookupFunction(kHookEndPc) == hookNeighborFunction, "the next function is untouched");

            g_hookOriginalStarts = g_hookOriginalResumes = g_hookBefore = g_hookAfter = 0;
            R5900Context mainContext{};
            mainContext.pc = kHookStartPc;
            mainContext.r[31] = _mm_set_epi64x(0, static_cast<int64_t>(kHookReturnPc));
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.Equals(g_hookOriginalStarts, 1, "the original ran once from its start");
            t.Equals(g_hookOriginalResumes, 1, "the original was resumed once");
            t.Equals(g_hookBefore, 1, "before ran once, at the entry only");
            t.Equals(g_hookAfter, 1, "after ran once, when the call returned");
        });

        tc.Run("hookFunction refuses a wrong first word, a missing function and an address outside RAM", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kHookStartPc + 0x100u, hookOriginalFunction);
            env.runtime.registerFunction(kHookEndPc + 0x100u, hookNeighborFunction);
            const uint32_t word = kHookFirstWord;
            std::memcpy(env.runtime.memory().getRDRAM() + kHookStartPc + 0x100u, &word, sizeof(word));

            PS2Runtime::FunctionHook hook;
            hook.address = kHookStartPc + 0x100u;
            hook.end = kHookEndPc + 0x100u;
            hook.firstWord = kHookFirstWord ^ 1u;
            hook.name = "wrong word";
            t.IsTrue(!env.runtime.hookFunction(hook), "a wrong first word refuses");
            t.IsTrue(env.runtime.lookupFunction(hook.address) == hookOriginalFunction, "nothing was wrapped");

            hook.firstWord = kHookFirstWord;
            hook.address = 0x00170000u;
            hook.end = 0x00170010u;
            hook.name = "no function";
            std::memcpy(env.runtime.memory().getRDRAM() + hook.address, &word, sizeof(word));
            t.IsTrue(!env.runtime.hookFunction(hook), "no generated function at the address refuses");

            hook.address = PS2_RAM_SIZE;
            t.IsTrue(!env.runtime.hookFunction(hook), "an address outside RAM refuses");

            hook.address = kHookStartPc + 0x100u;
            hook.end = kHookEndPc + 0x100u;
            hook.name = "no callbacks";
            t.IsTrue(env.runtime.hookFunction(hook), "a hook without callbacks installs");
        });

        tc.Run("a guest loop that spends host time still receives the VBlank", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kSpinningGuestPc, spinningGuest);
            g_spinSawVSync = false;
            g_spinStart = std::chrono::steady_clock::now();
            R5900Context mainContext{};
            mainContext.pc = kSpinningGuestPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();
            t.IsTrue(g_spinSawVSync, "the VBlank must arrive in host time, not after millions of checkpoints");
            t.IsTrue(std::chrono::steady_clock::now() - g_spinStart < std::chrono::seconds(2),
                     "the VBlank should arrive within a couple of host vblank periods");
        });

        // MKSM: the vertical blank follows the video mode: PAL's 50 Hz once SMODE1 says PAL (SetGsCrt, sceGsResetGraph),
        // NTSC's 60 Hz otherwise. Every game had 60 Hz, so a PAL-only game ran a fifth too fast at full speed.
        tc.Run("the vertical blank comes at the video mode's rate", [](TestCase &t)
        {
            t.Equals(EeScheduler::vblankPeriodMicroseconds(0u), 16667ull, "no mode set yet: 60 Hz, as before");
            t.Equals(EeScheduler::vblankPeriodMicroseconds((2ull << 13) | (32ull << 3)), 16667ull, "NTSC: 60 Hz");
            t.Equals(EeScheduler::vblankPeriodMicroseconds((3ull << 13) | (32ull << 3)), 20000ull, "PAL: 50 Hz");

            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            ps2_syscalls::configureGsCrt(env.runtime.memory().gs(), 1u, 3u, 1u);
            t.Equals(EeScheduler::vblankPeriodMicroseconds(env.runtime.memory().gs().smode1), 20000ull,
                     "SetGsCrt's PAL mode should give the PAL period");
        });

        tc.Run("VBlank IRQ invocation completes before the resumed base context", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIrqWaitPc, schedulerIrqWait);
            env.runtime.registerFunction(kIrqResumePc, schedulerIrqResume);
            env.runtime.registerFunction(kIntcHandlerPc, schedulerIntcHandler);

            g_dispatchTrace.clear();
            g_lastIntcArg.store(0u, std::memory_order_relaxed);
            R5900Context mainContext{};
            mainContext.pc = kIrqWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "the dispatcher should run wait, IRQ frame, then the resumed base context in exact order");
            t.Equals(g_lastIntcArg.load(std::memory_order_relaxed), 0xCAFEu,
                     "the IRQ frame should receive its registered argument");
        });

        tc.Run("IRQ callbacks use an isolated invocation stack", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIrqStackWaitPc, schedulerIrqStackWait);
            env.runtime.registerFunction(kIrqStackResumePc, schedulerIrqStackResume);
            env.runtime.registerFunction(kIrqStackHandlerPc, schedulerIrqStackHandler);

            constexpr uint64_t guard = 0x1122334455667788ull;
            std::memcpy(env.rdram.data() + kIrqRegistrationGuardAddr, &guard, sizeof(guard));
            g_irqObservedSp = 0u;

            R5900Context mainContext{};
            mainContext.pc = kIrqStackWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            uint64_t guardAfter = 0u;
            std::memcpy(&guardAfter,
                        env.rdram.data() + kIrqRegistrationGuardAddr,
                        sizeof(guardAfter));
            t.IsTrue(g_irqObservedSp != 0u && g_irqObservedSp != kIrqRegistrationSp,
                     "IRQ handler must not reuse the transient stack captured at registration");
            t.Equals(guardAfter, guard,
                     "IRQ handler stack writes must not clobber the registering thread's live frame");
            // MKSM: the invocation stacks live between the runtime's guest pools and the main thread's stack at
            // the top of RAM, never inside it.
            t.IsTrue(g_irqObservedSp >= 0x01F40000u && g_irqObservedSp <= 0x01FE0000u,
                     "invocation stacks must sit between the runtime pools and the main thread's stack");
        });

        tc.Run("pending async callbacks execute sequentially on a reusable invocation stack", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kInvocationQueuePc, schedulerQueueManyInvocations);
            env.runtime.registerFunction(kInvocationQueueResumePc, schedulerInvocationQueueResume);
            env.runtime.registerFunction(kInvocationQueueHandlerPc, schedulerInvocationQueueHandler);

            g_invocationQueueRuns = 0u;
            g_invocationQueueSp = 0u;
            g_invocationQueueSpChanged = false;

            R5900Context mainContext{};
            mainContext.pc = kInvocationQueuePc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);

            bool exhausted = false;
            try
            {
                env.runtime.eeScheduler().run();
            }
            catch (const std::runtime_error &error)
            {
                exhausted = std::string_view(error.what()) == "EE invocation stack space exhausted";
            }

            t.IsFalse(exhausted, "queued callbacks must not consume one invocation stack per pending item");
            t.Equals(g_invocationQueueRuns, 96u, "every queued callback should execute exactly once");
            t.IsFalse(g_invocationQueueSpChanged, "sequential callbacks should reuse the same stack depth");
        });

        // MKSM: the EE takes an interrupt only while Status.EIE is set
        tc.Run("an interrupt raised after DI waits for EI", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kDiQueuePc, schedulerDiQueue);
            env.runtime.registerFunction(kDiCheckPc, schedulerDiCheck);
            env.runtime.registerFunction(kDiAfterEiPc, schedulerDiAfterEi);
            env.runtime.registerFunction(kDiHandlerPc, schedulerDiHandler);
            g_diHandlerRuns = 0u;
            g_diRunsBeforeEi = 99u;
            g_diRunsAfterEi = 99u;

            R5900Context mainContext{};
            mainContext.pc = kDiQueuePc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.Equals(g_diRunsBeforeEi, 0u, "the handler must not run while interrupts are disabled");
            t.Equals(g_diRunsAfterEi, 1u, "the handler runs once interrupts are enabled again");
            t.Equals(g_diHandlerRuns, 1u, "the handler runs exactly once");
        });

        // MKSM: the EE kernel switches threads in syscalls and interrupts only
        tc.Run("no time-slice switch while interrupts are disabled", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kSliceMainPc, schedulerSliceMain);
            env.runtime.registerFunction(kSliceLoopPc, schedulerSliceLoop);
            env.runtime.registerFunction(kSlicePeerPc, schedulerSlicePeer);
            g_slicePeerRuns = 0u;
            g_slicePeerRunsDuringDi = 99u;
            g_slicePeerRunsAfterEi = 99u;
            g_sliceIterations = 0u;

            R5900Context mainContext{};
            mainContext.pc = kSliceMainPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.Equals(g_slicePeerRunsDuringDi, 0u, "a thread of the same priority must not run while interrupts are disabled");
            // MKSM: nor after they are enabled: the EE kernel has no time slicing, the peer waits for the main thread to block
            t.Equals(g_slicePeerRunsAfterEi, 0u, "a thread of the same priority must not run at the end of a time slice");
        });

        tc.Run("an event posted between dispatches is processed at the next return", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kWakeMainPc, schedulerWakeMain);
            env.runtime.registerFunction(kWakeWaiterPc, schedulerWakeWaiter);
            env.runtime.registerFunction(kWakeSpinPc, schedulerWakeSpin);
            env.runtime.registerFunction(kWakeDonePc, schedulerWakeDone);
            g_wakeSpins = 0u;
            g_wakeSeenAt = 0u;

            R5900Context mainContext{};
            mainContext.pc = kWakeMainPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.IsTrue(g_wakeSeenAt >= 100u && g_wakeSeenAt <= 101u,
                     "the woken thread of higher priority runs at the next return to the dispatcher");
        });

        tc.Run("iSignalSema defers selection until IRQ return", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kISemaWaitPc, schedulerISemaWait);
            env.runtime.registerFunction(kISemaResumePc, schedulerISemaResume);
            env.runtime.registerFunction(kISemaDriverPc, schedulerISemaDriver);
            env.runtime.registerFunction(kISemaHandlerPc, schedulerISemaHandler);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            R5900Context mainContext{};
            mainContext.pc = kISemaWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3, 4, 5};
            t.IsTrue(g_dispatchTrace == expected,
                     "iSignalSema should make the waiter ready but finish the IRQ frame before selecting it");
            t.Equals(g_resumedResult, g_testSemaphoreId,
                     "the resumed waiter should receive the semaphore id from the direct FIFO handoff");
            const EeSemaphore *semaphore = env.runtime.eeScheduler().semaphore(g_testSemaphoreId);
            t.IsTrue(semaphore != nullptr, "the signaled semaphore should still exist");
            if (semaphore)
            {
                t.Equals(semaphore->count, 0, "direct handoff must not increment the semaphore count");
                t.Equals(static_cast<uint32_t>(semaphore->waiters.size()), 0u,
                         "the awakened waiter must be removed from the semaphore queue");
            }
        });

        tc.Run("event-flag completion writes observed bits before strict-priority resume", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kEventWaitPc, schedulerEventWait);
            env.runtime.registerFunction(kEventResumePc, schedulerEventResume);
            env.runtime.registerFunction(kEventProducerPc, schedulerEventProducer);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            R5900Context mainContext{};
            mainContext.pc = kEventWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "the higher-priority event waiter should resume at the producer scheduling point");
            t.Equals(g_resumedResult, KE_OK, "the resumed event waiter should receive KE_OK");
            t.Equals(readGuestU32(env.rdram.data(), kEventResultAddr), 0x6u,
                     "the event output should contain the bits observed before clear mode is applied");
            const EeEventFlag *flag = env.runtime.eeScheduler().eventFlag(g_testEventFlagId);
            t.IsTrue(flag != nullptr, "the event flag should still exist");
            if (flag)
            {
                t.Equals(flag->bits, 0x4u, "WEF_CLEAR should remove only the requested matched bit");
            }
        });

        tc.Run("EE Timer2 compare IRQ wakes a DelayThread-style semaphore wait", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kTimer2WaitPc, schedulerTimer2Wait);
            env.runtime.registerFunction(kTimer2ResumePc, schedulerTimer2Resume);
            env.runtime.registerFunction(kTimer2HandlerPc, schedulerTimer2Handler);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            g_timer2Resumed.store(false, std::memory_order_release);
            R5900Context mainContext{};
            mainContext.pc = kTimer2WaitPc;
            std::atomic<bool> schedulerThrew{false};
            std::thread gameThread([&]()
            {
                try
                {
                    env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                    env.runtime.eeScheduler().run();
                }
                catch (...)
                {
                    schedulerThrew.store(true, std::memory_order_release);
                }
            });

            const bool resumed = waitUntil([]()
            {
                return g_timer2Resumed.load(std::memory_order_acquire);
            }, std::chrono::milliseconds(150));
            if (!resumed)
            {
                env.runtime.requestStop();
            }
            gameThread.join();

            t.IsTrue(resumed, "Timer2 compare should dispatch INTC_TIM2 and wake the semaphore waiter");
            t.IsFalse(schedulerThrew.load(std::memory_order_acquire), "Timer2 IRQ path should not throw");
            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "Timer2 flow should run wait, interrupt handler, then the resumed thread");
            t.Equals(g_resumedResult, g_testSemaphoreId,
                     "the Timer2 handler should hand the semaphore directly to the waiter");
        });

        tc.Run("scheduler stop wakes an idle VSync wait without a timeout", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIdleVSyncWaitPc, idleVSyncWait);

            R5900Context mainContext{};
            mainContext.pc = kIdleVSyncWaitPc;
            std::atomic<bool> schedulerDone{false};
            std::atomic<bool> schedulerThrew{false};
            std::thread gameThread([&]()
            {
                try
                {
                    env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                    env.runtime.eeScheduler().run();
                }
                catch (...)
                {
                    schedulerThrew.store(true, std::memory_order_release);
                }
                schedulerDone.store(true, std::memory_order_release);
            });

            const bool becameIdle = waitUntil([&]() {
                const EeKernelSnapshot snapshot = env.runtime.eeScheduler().snapshot();
                return snapshot.runningThreadId == 0 &&
                       !snapshot.threads.empty() &&
                       snapshot.threads.front().waitReason == EeWaitReason::VSync;
            }, std::chrono::milliseconds(80));

            env.runtime.requestStop();
            gameThread.join();

            t.IsTrue(becameIdle, "VSync wait should leave the sole guest thread waiting");
            t.IsTrue(schedulerDone.load(std::memory_order_acquire),
                     "requestStop should wake the scheduler's event wait");
            t.IsFalse(schedulerThrew.load(std::memory_order_acquire),
                      "the scheduler stop path should not throw");

            cleanupRuntime(env);
        });
    });
}
