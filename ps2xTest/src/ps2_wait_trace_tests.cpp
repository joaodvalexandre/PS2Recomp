#include "MiniTest.h"
#include "runtime/ps2_wait_trace.h"

// MKSM: PS2X_TRACE_WAITS (runtime/ps2_wait_trace.h).
void register_ps2_wait_trace_tests()
{
    MiniTest::Case("PS2WaitTrace", [](TestCase &tc)
    {
        tc.Run("times are sums per key with count and maximum", [](TestCase &t)
        {
            ps2_wait_trace::WaitSums sums;
            sums.add("idle:deadline-vblank", 16'000'000u);
            sums.add("idle:deadline-vblank", 17'000'000u);
            sums.add("idle:event", 100'000u);
            const auto &e = sums.entries().at("idle:deadline-vblank");
            t.Equals(e.totalNs, 33'000'000ull, "the two waits should add up");
            t.Equals(e.count, 2ull, "two waits");
            t.Equals(e.maxNs, 17'000'000ull, "the longest was 17 ms");
        });

        tc.Run("a flush lists the longest total first and clears the window", [](TestCase &t)
        {
            ps2_wait_trace::WaitSums sums;
            sums.start(0u);
            t.IsTrue(!sums.due(999'999'999ull), "not due before a second");
            t.IsTrue(sums.due(1'000'000'000ull), "due after a second");
            sums.add("thread 5 semaphore", 1'000'000u);
            sums.add("idle:event", 50'000'000u);
            const auto lines = sums.flush(1'000'000'000ull);
            t.Equals(lines.size(), size_t(2), "one line per key");
            t.Equals(lines[0], std::string("[ps2x-waits] idle:event total_ms=50.0 n=1 max_ms=50.0"), "longest first");
            t.Equals(lines[1], std::string("[ps2x-waits] thread 5 semaphore total_ms=1.0 n=1 max_ms=1.0"), "then the next");
            t.IsTrue(sums.entries().empty(), "the window is empty after a flush");
            t.IsTrue(!sums.due(1'500'000'000ull), "the next window starts at the flush time");
        });

        tc.Run("milliseconds round to a tenth", [](TestCase &t)
        {
            t.Equals(ps2_wait_trace::WaitSums::format(16'666'666u), std::string("16.7"), "16.67 ms");
            t.Equals(ps2_wait_trace::WaitSums::format(0u), std::string("0.0"), "zero");
            t.Equals(ps2_wait_trace::WaitSums::format(49'999u), std::string("0.0"), "under 0.05 ms");
        });
    });
}
