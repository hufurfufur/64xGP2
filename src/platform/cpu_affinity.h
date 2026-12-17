#pragma once

#include <cstdio>
#include <cstdlib>
#include <sched.h>
#include <unistd.h>
#include <vector>

namespace gp2::platform {

struct AffinityResult {
    int pinned_count = 0;
    int max_freq_khz = 0;
    uint32_t core_mask = 0;
};

// Automatically detects the highest-frequency ("big" / Cortex-A75+) CPU cores via sysfs
// and pins the calling thread (main game/recomp thread) to them using sched_setaffinity.
// Safe no-op fallback on platforms where cpufreq sysfs is unavailable.
inline AffinityResult PinCurrentThreadToBigCores() {
    AffinityResult res{};
    constexpr int kMaxCpus = 32;
    int freqs[kMaxCpus]{};
    int valid_cpus = 0;
    int max_freq = 0;

    for (int cpu = 0; cpu < kMaxCpus; ++cpu) {
        char path[96];
        std::snprintf(path, sizeof(path),
                      "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        FILE* f = std::fopen(path, "r");
        if (!f) continue;
        int khz = 0;
        if (std::fscanf(f, "%d", &khz) == 1 && khz > 0) {
            freqs[cpu] = khz;
            valid_cpus++;
            if (khz > max_freq) max_freq = khz;
        }
        std::fclose(f);
    }

    if (valid_cpus < 2 || max_freq <= 0) {
        return res;
    }

    // Select all cores in the top performance cluster (within 50 MHz of max_freq;
    // on Helio G88 this picks cpu6 & cpu7 @ 2000 MHz Cortex-A75 and excludes cpu0..5 Cortex-A55).
    cpu_set_t set;
    CPU_ZERO(&set);
    int selected = 0;
    uint32_t mask = 0;
    for (int cpu = 0; cpu < kMaxCpus; ++cpu) {
        if (freqs[cpu] > 0 && freqs[cpu] >= max_freq - 50000) {
            CPU_SET(cpu, &set);
            selected++;
            mask |= (1u << cpu);
        }
    }

    if (selected > 0 && selected < valid_cpus) {
        if (sched_setaffinity(0, sizeof(set), &set) == 0) {
            res.pinned_count = selected;
            res.max_freq_khz = max_freq;
            res.core_mask = mask;
        }
    }
    return res;
}

inline int GetCurrentCpuCore() {
    int c = sched_getcpu();
    return (c >= 0) ? c : -1;
}

} // namespace gp2::platform
