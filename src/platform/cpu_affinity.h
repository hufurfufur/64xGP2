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
    int primary_core = -1;
    int secondary_core = -1;
};

// Detects all CPU cores belonging to the highest-frequency ("big" / Cortex-A75+) cluster.
// On Realme C55 (Helio G88), returns {6, 7} @ 2000 MHz (excluding cpu0..5 Cortex-A55 @ 1800 MHz).
inline std::vector<int> DetectBigCores(int* out_max_freq_khz = nullptr, int* out_total_cpus = nullptr) {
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

    if (out_max_freq_khz) *out_max_freq_khz = max_freq;
    if (out_total_cpus) *out_total_cpus = valid_cpus;

    std::vector<int> big;
    if (valid_cpus < 2 || max_freq <= 0) {
        return big;
    }
    for (int cpu = 0; cpu < kMaxCpus; ++cpu) {
        if (freqs[cpu] > 0 && freqs[cpu] >= max_freq - 50000) {
            big.push_back(cpu);
        }
    }
    return big;
}

inline bool PinCurrentThreadToCore(int cpu_id) {
    if (cpu_id < 0 || cpu_id >= CPU_SETSIZE) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu_id, &set);
    return sched_setaffinity(0, sizeof(set), &set) == 0;
}

// Automatically detects the highest-frequency ("big" / Cortex-A75+) CPU cores via sysfs
// and pins the calling thread (main game/recomp thread) to them using sched_setaffinity.
// Safe no-op fallback on platforms where cpufreq sysfs is unavailable.
inline AffinityResult PinCurrentThreadToBigCores() {
    AffinityResult res{};
    int max_freq = 0;
    int valid_cpus = 0;
    const auto big = DetectBigCores(&max_freq, &valid_cpus);
    if (big.empty() || static_cast<int>(big.size()) >= valid_cpus) {
        return res;
    }

    cpu_set_t set;
    CPU_ZERO(&set);
    uint32_t mask = 0;
    for (int cpu : big) {
        CPU_SET(cpu, &set);
        if (cpu >= 0 && cpu < 32) mask |= (1u << cpu);
    }
    if (sched_setaffinity(0, sizeof(set), &set) == 0) {
        res.pinned_count = static_cast<int>(big.size());
        res.max_freq_khz = max_freq;
        res.core_mask = mask;
        res.primary_core = big[0];
        res.secondary_core = (big.size() >= 2) ? big[1] : -1;
    }
    return res;
}

// Pins the calling thread to a specific big-core slot (0 = primary A75 for recomp,
// 1 = secondary A75 for async Present & parallel raster worker). Falls back safely.
inline AffinityResult PinCurrentThreadToBigCoreSlot(int slot) {
    AffinityResult res{};
    int max_freq = 0;
    int valid_cpus = 0;
    const auto big = DetectBigCores(&max_freq, &valid_cpus);
    if (big.empty()) {
        return res;
    }
    const int idx = (slot >= 0 && static_cast<size_t>(slot) < big.size()) ? slot : 0;
    if (PinCurrentThreadToCore(big[idx])) {
        res.pinned_count = static_cast<int>(big.size());
        res.max_freq_khz = max_freq;
        res.core_mask = (big[idx] >= 0 && big[idx] < 32) ? (1u << big[idx]) : 0u;
        res.primary_core = big[0];
        res.secondary_core = (big.size() >= 2) ? big[1] : -1;
    }
    return res;
}

inline int GetCurrentCpuCore() {
    int c = sched_getcpu();
    return (c >= 0) ? c : -1;
}

} // namespace gp2::platform
