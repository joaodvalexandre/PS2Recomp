#ifndef PS2_GS_TEXTURE_RESIDENCY_H
#define PS2_GS_TEXTURE_RESIDENCY_H

// MKSM: which replacement pictures (PS2X_HD_TEXTURES) to release from GPU memory. A picture is made a GPU image when it
// is first drawn or when its scene is entered (gs_parallel_backend.cpp); without releases every picture of a session
// stays in GPU memory to its end. Released, a picture is loaded again (from the pack's cache, in a few milliseconds)
// the next time it is drawn or its scene is entered; the original texture is drawn meanwhile.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace GSTextureResidency
{
    struct Picture
    {
        size_t id = 0;          // the caller's
        uint64_t bytes = 0;     // its GPU memory
        uint64_t lastUsed = 0;  // when it was last drawn or loaded (ms)
        bool inScene = false;   // the scene the game is in used it before (it will likely be drawn again)
    };

    struct Policy
    {
        uint64_t budget = UINT64_MAX; // over it, the pictures idle longest are released ... (no limit by default)
        uint64_t target = UINT64_MAX; // ... down to this
        uint64_t minIdle = 5000;                // a picture drawn in the last minIdle ms is never released
        uint64_t maxIdle = 300000;              // idle this long and not in the scene: released whatever the total (0: never)
    };

    // PS2X_HD_BUDGET_MB=<MB> sets a budget (the target is 7/8 of it; none by default), PS2X_HD_IDLE=<seconds> (300 by
    // default; 0: no release for idleness alone)
    inline Policy policyFromEnvironment()
    {
        Policy p;
        if (const char *v = std::getenv("PS2X_HD_BUDGET_MB"); v && *v)
        {
            const unsigned long long mb = std::strtoull(v, nullptr, 10);
            p.budget = uint64_t(std::max<unsigned long long>(mb, 8)) << 20;
            p.target = p.budget / 8 * 7;
        }
        if (const char *v = std::getenv("PS2X_HD_IDLE"); v && *v)
            p.maxIdle = uint64_t(std::strtoull(v, nullptr, 10)) * 1000;
        return p;
    }

    // The ids of the resident pictures to release now: every picture idle for maxIdle that the scene does not use,
    // then, while the total is over the budget, the pictures idle for minIdle, those the scene does not use first and
    // the longest idle first, until the total is down to the target.
    inline std::vector<size_t> chooseReleases(std::vector<Picture> resident, uint64_t now, const Policy &policy)
    {
        uint64_t total = 0;
        for (const Picture &p : resident)
            total += p.bytes;
        const auto idle = [now](const Picture &p) { return now > p.lastUsed ? now - p.lastUsed : 0; };
        std::vector<Picture> candidates;
        for (const Picture &p : resident)
            if (idle(p) >= policy.minIdle)
                candidates.push_back(p);
        std::sort(candidates.begin(), candidates.end(), [](const Picture &a, const Picture &b) {
            if (a.inScene != b.inScene)
                return !a.inScene;
            return a.lastUsed != b.lastUsed ? a.lastUsed < b.lastUsed : a.id < b.id;
        });
        std::vector<size_t> out;
        std::vector<bool> taken(candidates.size(), false);
        for (size_t i = 0; i < candidates.size(); ++i)
            if (policy.maxIdle && !candidates[i].inScene && idle(candidates[i]) >= policy.maxIdle)
            {
                taken[i] = true;
                total -= candidates[i].bytes;
                out.push_back(candidates[i].id);
            }
        if (total > policy.budget)
            for (size_t i = 0; i < candidates.size() && total > policy.target; ++i)
                if (!taken[i])
                {
                    total -= candidates[i].bytes;
                    out.push_back(candidates[i].id);
                }
        return out;
    }
}

#endif
