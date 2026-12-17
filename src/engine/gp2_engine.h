#pragma once

#include "../byoa/byoa_loader.h"
#include "../hal/hal_audio.h"
#include "../hal/hal_dos_dpmi.h"
#include "../hal/hal_video.h"
#include "../recomp/le_loader.h"
#include "../recomp/recomp_runtime.h"

#include <SDL.h>
#include <atomic>
#include <chrono>
#include <string>

namespace gp2::engine {

struct EngineConfig {
    std::string byoa_dir;
    std::string save_dir;
    uint32_t cpu_cycles_per_frame = 12000000;
};

class GP2Engine {
public:
    bool Boot(const EngineConfig& config, SDL_Renderer* renderer, std::string& out_error);
    bool StepFrame(SDL_Renderer* renderer, int render_w, int render_h);
    // Dedicated Recomp-thread step: executes CPU + HAL tick and publishes completed frames
    // into the 3-slot lock-free Async Present Ring Buffer without ever touching OpenGL/EGL!
    bool StepRecompOnly();
    void OnRenderDeviceReset();
    void Shutdown();

    bool is_running() const { return running_atomic_.load(std::memory_order_acquire); }
    bool is_in_race_mode() const;
    float measured_fps() const { return measured_fps_.load(std::memory_order_relaxed); }
    uint32_t measured_frame_ms() const { return measured_frame_ms_.load(std::memory_order_relaxed); }
    bool is_parallel_raster_active() const { return runtime_.is_parallel_raster_enabled(); }

    gp2::hal::HALDosDpmi& hal() { return hal_; }
    gp2::hal::HALVideo& video() { return video_; }
    const gp2::hal::HALVideo& video() const { return video_; }
    const gp2::hal::HALAudio& audio() const { return audio_; }
    gp2::byoa::BYOALoader& byoa() { return byoa_; }
    const gp2::recomp::LELoadedImage& image() const { return image_; }
    const gp2::recomp::RecompRuntime& runtime() const { return runtime_; }
    void OnCameraSwitched() { runtime_.RequestMirrorCacheReset(); }
    void SetCockpitWheelEnabled(bool enabled) {
        cockpit_wheel_enabled_.store(enabled, std::memory_order_release);
        video_.SetCockpitWheelEnabled(enabled);
        if (!enabled) video_.UpdateCockpitWheelState(false, 0.0f);
    }

private:
    void UpdateCockpitWheelOverlay(bool in_race_now);
    bool initialized_ = false;
    bool seen_menu_mode_ = false;
    uint64_t last_rendered_frames_ = 0;
    uint64_t last_published_game_frame_ = 0;
    std::chrono::steady_clock::time_point last_present_time_{};
    std::chrono::steady_clock::time_point last_fps_sample_time_{};
    std::atomic<bool> running_atomic_{false};
    std::atomic<bool> in_race_atomic_{false};
    std::atomic<bool> cockpit_wheel_enabled_{false};
    float smoothed_wheel_steer_ = 0.0f;
    std::atomic<float> measured_fps_{0.0f};
    std::atomic<uint32_t> measured_frame_ms_{0};
    EngineConfig config_;
    gp2::byoa::BYOALoader byoa_;
    gp2::recomp::LELoadedImage image_;
    gp2::hal::HALVideo video_;
    gp2::hal::HALAudio audio_;
    gp2::hal::HALDosDpmi hal_;
    gp2::recomp::RecompRuntime runtime_;
};

} // namespace gp2::engine
