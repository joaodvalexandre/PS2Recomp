#include "MiniTest.h"
#include "runtime/ps2_load_turbo.h"

// MKSM: PS2X_LOAD_TURBO (runtime/ps2_load_turbo.h).
void register_ps2_load_turbo_tests()
{
    MiniTest::Case("PS2LoadTurbo", [](TestCase &tc)
    {
        tc.Run("the setting's values", [](TestCase &t)
        {
            t.IsTrue(!ps2_load_turbo::configFromValue(nullptr).enabled, "unset is off");
            t.IsTrue(!ps2_load_turbo::configFromValue("").enabled, "empty is off");
            t.IsTrue(!ps2_load_turbo::configFromValue("0").enabled, "0 is off");
            const auto on = ps2_load_turbo::configFromValue("1");
            t.IsTrue(on.enabled, "1 is on");
            t.Equals(on.speed, 16u, "1 keeps the default speed");
            t.Equals(ps2_load_turbo::configFromValue("8").speed, 8u, "a number is the speed");
            t.Equals(ps2_load_turbo::configFromValue("100").speed, 16u, "a speed out of range keeps the default");
            t.IsTrue(ps2_load_turbo::configFromValue("100").enabled, "but turns it on");
        });

        tc.Run("it starts after the still vertical blanks and stops at the next frame", [](TestCase &t)
        {
            ps2_load_turbo::Config config;
            config.enabled = true;
            config.stillVblanks = 3;
            ps2_load_turbo::Rule rule(config);
            t.IsTrue(!rule.onVBlank(10), "the first vertical blank primes it");
            t.IsTrue(!rule.onVBlank(11), "a new frame");
            t.IsTrue(!rule.onVBlank(11), "still 1");
            t.IsTrue(!rule.onVBlank(11), "still 2");
            t.IsTrue(rule.onVBlank(11), "still 3: on");
            t.IsTrue(rule.onVBlank(11), "stays on");
            t.Equals(rule.turbos(), 1ull, "started once");
            t.IsTrue(!rule.onVBlank(12), "a new frame stops it at once");
            t.IsTrue(!rule.active(), "off");
            t.Equals(rule.fastVblanks(), 2ull, "two fast vertical blanks");
        });

        tc.Run("playing at any rate never starts it", [](TestCase &t)
        {
            ps2_load_turbo::Config config;
            config.enabled = true;
            ps2_load_turbo::Rule rule(config);
            uint64_t frames = 0;
            bool any = false;
            for (int v = 0; v < 600; ++v)
            {
                if (v % 4 == 0)
                    ++frames; // 15 frames a second, a slow scene
                any = rule.onVBlank(frames) || any;
            }
            t.IsTrue(!any, "a frame every 4 vertical blanks is play");
        });

        tc.Run("off unless enabled", [](TestCase &t)
        {
            ps2_load_turbo::Rule rule;
            bool any = false;
            for (int v = 0; v < 100; ++v)
                any = rule.onVBlank(5) || any;
            t.IsTrue(!any, "the default config is off");
        });

        tc.Run("a still picture longer than the cap stops it until the next frame", [](TestCase &t)
        {
            ps2_load_turbo::Config config;
            config.enabled = true;
            config.stillVblanks = 2;
            config.maxVblanks = 3;
            ps2_load_turbo::Rule rule(config);
            rule.onVBlank(1);
            rule.onVBlank(1);
            t.IsTrue(rule.onVBlank(1), "on at 2");
            t.IsTrue(rule.onVBlank(1), "3");
            t.IsTrue(rule.onVBlank(1), "4");
            t.IsTrue(!rule.onVBlank(1), "the cap: off");
            t.IsTrue(!rule.onVBlank(1), "stays off on the same picture");
            rule.onVBlank(2);
            rule.onVBlank(2);
            t.IsTrue(rule.onVBlank(2), "a new frame then a still one starts it again");
            t.Equals(rule.turbos(), 2ull, "started twice");
        });
    });
}
