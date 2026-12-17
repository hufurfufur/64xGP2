#pragma once

#include "le_loader.h"
#include "parallel_raster.h"
#include "x86_cpu.h"
#include "../hal/hal_interface.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <unordered_map>

namespace gp2::recomp {

class RecompRuntime;
using LiftedFn = void (*)(X86CPUState&);

// Helpers called by statically lifted C++ code
void recomp_pushad(X86CPUState& cpu);
void recomp_popad(X86CPUState& cpu);
void recomp_call(X86CPUState& cpu, uint32_t target_eip);
void recomp_exec_at(X86CPUState& cpu, uint32_t insn_eip);

class RecompRuntime {
public:
    bool Initialize(LELoadedImage& image, gp2::hal::HALInterface* hal);

    void RegisterLiftedFunction(uint32_t entry_eip, LiftedFn fn);

    // Execute up to max_steps instructions/lifted calls; returns false when halted or exited
    bool RunSlice(uint32_t max_steps, bool call_frame_tick = true);

    // Execute a single x86-32 instruction at cpu.eip
    bool StepOne();

    X86CPUState& cpu() { return cpu_; }
    const X86CPUState& cpu() const { return cpu_; }
    void SetLastFrameMs(uint32_t ms) { mirror_cache_.last_frame_ms = ms; }
    void RequestMirrorCacheReset() { mirror_cache_.reset_pending.store(true, std::memory_order_release); }
    void SetParallelRasterEnabled(bool on) { parallel_raster_.SetEnabled(on); }
    bool is_parallel_raster_enabled() const { return parallel_raster_.is_enabled(); }
    int big_core_count() const { return parallel_raster_.big_core_count(); }
    void Shutdown() { parallel_raster_.Shutdown(); }

    static RecompRuntime* Current() { return s_current_; }

private:
    bool RunFastFlat32(uint32_t max_steps);

    struct MirrorCache {
        static constexpr uint32_t kMaxMirrorBytes = 128u * 80u;
        uint32_t frame_ctr = 0;
        uint8_t capture_pending = 0; // 0=none, 1=Left, 2=Right
        uint32_t smoke_px_frame = 0;
        uint32_t prev_smoke_px_frame = 0;
        uint32_t last_frame_ms = 0;
        std::atomic<bool> reset_pending{false};
        bool valid[2] = {false, false};
        uint32_t w[2] = {0, 0};
        uint32_t h[2] = {0, 0};
        uint32_t stride[2] = {0, 0};
        uint32_t off[2] = {0, 0};
        uint8_t pixels[2][kMaxMirrorBytes];
        void Reset() {
            frame_ctr = 0;
            capture_pending = 0;
            smoke_px_frame = 0;
            prev_smoke_px_frame = 0;
            last_frame_ms = 0;
            reset_pending.store(false, std::memory_order_relaxed);
            valid[0] = valid[1] = false;
            w[0] = w[1] = h[0] = h[1] = stride[0] = stride[1] = off[0] = off[1] = 0;
        }
    };

    X86CPUState cpu_;
    std::unordered_map<uint32_t, LiftedFn> lifted_funcs_;
    MirrorCache mirror_cache_;
    ParallelRasterEngine parallel_raster_;
    static thread_local RecompRuntime* s_current_;
};

} // namespace gp2::recomp
