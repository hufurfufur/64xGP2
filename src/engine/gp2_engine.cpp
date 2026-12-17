#include "gp2_engine.h"

#include <algorithm>
#include <chrono>

namespace gp2::engine {

bool GP2Engine::Boot(const EngineConfig& config, SDL_Renderer* renderer, std::string& out_error) {
    Shutdown();
    config_ = config;

    gp2::byoa::BYOAManifest manifest;
    if (!byoa_.Initialize(config_.byoa_dir, config_.save_dir, manifest)) {
        out_error = manifest.summary;
        return false;
    }

    if (!byoa_.LoadGameExecutable(image_, out_error)) {
        return false;
    }

    video_.Initialize(renderer);
    audio_.Initialize(byoa_);
    hal_.Initialize(byoa_, &video_, &audio_);

    runtime_.Initialize(image_, &hal_);
    runtime_.cpu().vesa_lfb_base = 0xE0000000u;
    runtime_.cpu().vesa_lfb_ptr = video_.vesa_lfb_ptr();
    runtime_.cpu().vesa_lfb_size = video_.vesa_lfb_size();

    initialized_ = true;
    seen_menu_mode_ = false;
    last_rendered_frames_ = 0;
    last_published_game_frame_ = 0;
    last_present_time_ = std::chrono::steady_clock::now();
    last_fps_sample_time_ = last_present_time_;
    running_atomic_.store(true, std::memory_order_release);
    in_race_atomic_.store(false, std::memory_order_release);
    measured_fps_.store(0.0f, std::memory_order_relaxed);
    measured_frame_ms_.store(0u, std::memory_order_relaxed);
    smoothed_wheel_steer_ = 0.0f;
    video_.SetCockpitWheelEnabled(cockpit_wheel_enabled_.load(std::memory_order_acquire));
    video_.UpdateCockpitWheelState(false, 0.0f);
    return true;
}

void GP2Engine::UpdateCockpitWheelOverlay(bool in_race_now) {
    if (!cockpit_wheel_enabled_.load(std::memory_order_relaxed)) {
        return;
    }
    const auto& cpu = runtime_.cpu();
    // Read-only GP2.EXE memory state (verified invariant across High Res & Low Res,
    // straight/left/right/braking, Onboard/Chase/TV, and Pause):
    //   0x002C6758 == 1 : active cockpit view (0 on all external/onboard/chase/TV views)
    //   0x002C40CD == 0 : non-external camera flag (1 on all external views)
    //   0x00363F06 != 0xFFFF : not paused
    //   0x002C3F64 (int32) : live steering wheel input in [-16384 .. +16384]
    const bool mem_ok = (cpu.mem != nullptr && cpu.mem_size > 0x00363F08u);
    const bool in_cockpit = in_race_now && mem_ok &&
                            (cpu.mem[0x002C6758u] == 1u) &&
                            (cpu.mem[0x002C40CDu] == 0u) &&
                            (cpu.read16(0x00363F06u) != 0xFFFFu);
    if (!in_cockpit) {
        smoothed_wheel_steer_ *= 0.6f;
        video_.UpdateCockpitWheelState(false, 0.0f);
        return;
    }
    const int32_t raw_i32 = static_cast<int32_t>(cpu.read32(0x002C3F64u));
    const float target_steer = std::clamp(static_cast<float>(raw_i32) / 16384.0f, -1.0f, 1.0f);
    smoothed_wheel_steer_ += (target_steer - smoothed_wheel_steer_) * 0.35f;
    const float angle_deg = smoothed_wheel_steer_ * gp2::hal::CockpitWheelOverlay::kMaxAngleDeg;
    video_.UpdateCockpitWheelState(true, angle_deg);
}

bool GP2Engine::StepRecompOnly() {
    if (!initialized_ || runtime_.cpu().halted) {
        running_atomic_.store(false, std::memory_order_release);
        return false;
    }

    const auto start = std::chrono::steady_clock::now();
    constexpr uint32_t kChunk = 100000;
    uint32_t executed = 0;
    while (executed < config_.cpu_cycles_per_frame && !runtime_.cpu().halted) {
        uint32_t slice = std::min(kChunk, config_.cpu_cycles_per_frame - executed);
        runtime_.RunSlice(slice, /*call_frame_tick=*/false);
        executed += slice;
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
        if (elapsed_ms >= 12) {
            break;
        }
    }
    hal_.OnFrameTick(runtime_.cpu());

    const auto now = std::chrono::steady_clock::now();
    const uint64_t cur_frames = hal_.rendered_frame_count();
    const auto sample_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_fps_sample_time_).count();
    if (sample_ms >= 500) {
        const uint64_t df = cur_frames - last_rendered_frames_;
        const float fps = (df > 0) ? (static_cast<float>(df) * 1000.0f / static_cast<float>(sample_ms)) : 0.0f;
        const uint32_t fms = (df > 0) ? static_cast<uint32_t>(sample_ms / static_cast<int64_t>(df)) : 0u;
        measured_fps_.store(fps, std::memory_order_relaxed);
        measured_frame_ms_.store(fms, std::memory_order_relaxed);
        runtime_.SetLastFrameMs(fms);
        last_rendered_frames_ = cur_frames;
        last_fps_sample_time_ = now;
    }

    if (video_.mode_kind() == gp2::hal::VideoModeKind::Vesa640x480 ||
        video_.mode_kind() == gp2::hal::VideoModeKind::Vesa800x600) {
        seen_menu_mode_ = true;
    }
    const bool in_race_now = seen_menu_mode_ && hal_.IsInGp2RaceMode(runtime_.cpu());
    in_race_atomic_.store(in_race_now, std::memory_order_release);
    UpdateCockpitWheelOverlay(in_race_now);

    // Publish to the 3-slot lock-free Async Present Ring Buffer ONLY when GP2 actually completed
    // a rendered frame (in 3D race) OR on 33ms cadence in 2D menus (zero wasted mid-frame copies!).
    const bool frame_completed = (cur_frames != last_published_game_frame_);
    const int64_t since_pub_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_present_time_).count();
    const bool menu_refresh = (!in_race_now && video_.is_dirty() && since_pub_ms >= 16);
    const bool keepalive_due = (since_pub_ms >= 60);
    if (frame_completed || menu_refresh || keepalive_due) {
        video_.PublishAsyncFrame();
        last_published_game_frame_ = cur_frames;
        last_present_time_ = now;
    }

    const bool alive = !runtime_.cpu().halted;
    if (!alive) {
        running_atomic_.store(false, std::memory_order_release);
    }
    return alive;
}

bool GP2Engine::StepFrame(SDL_Renderer* renderer, int render_w, int render_h) {
    if (!initialized_ || runtime_.cpu().halted) {
        running_atomic_.store(false, std::memory_order_release);
        return false;
    }

    const auto start = std::chrono::steady_clock::now();
    constexpr uint32_t kChunk = 100000;
    uint32_t executed = 0;
    while (executed < config_.cpu_cycles_per_frame && !runtime_.cpu().halted) {
        uint32_t slice = std::min(kChunk, config_.cpu_cycles_per_frame - executed);
        runtime_.RunSlice(slice, /*call_frame_tick=*/false);
        executed += slice;
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
        if (elapsed_ms >= 15) {
            break;
        }
    }
    hal_.OnFrameTick(runtime_.cpu());

    const auto now = std::chrono::steady_clock::now();
    const uint64_t cur_frames = hal_.rendered_frame_count();
    const auto sample_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_fps_sample_time_).count();
    if (sample_ms >= 500) {
        const uint64_t df = cur_frames - last_rendered_frames_;
        const float fps = (df > 0) ? (static_cast<float>(df) * 1000.0f / static_cast<float>(sample_ms)) : 0.0f;
        const uint32_t fms = (df > 0) ? static_cast<uint32_t>(sample_ms / static_cast<int64_t>(df)) : 0u;
        measured_fps_.store(fps, std::memory_order_relaxed);
        measured_frame_ms_.store(fms, std::memory_order_relaxed);
        runtime_.SetLastFrameMs(fms);
        last_rendered_frames_ = cur_frames;
        last_fps_sample_time_ = now;
    }

    if (video_.mode_kind() == gp2::hal::VideoModeKind::Vesa640x480 ||
        video_.mode_kind() == gp2::hal::VideoModeKind::Vesa800x600) {
        seen_menu_mode_ = true;
    }
    const bool in_race_now = seen_menu_mode_ && hal_.IsInGp2RaceMode(runtime_.cpu());
    in_race_atomic_.store(in_race_now, std::memory_order_release);
    UpdateCockpitWheelOverlay(in_race_now);

    const bool keepalive_due =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_present_time_).count() >= 60;
    if (renderer && (video_.is_dirty() || keepalive_due)) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        video_.Present(renderer, render_w, render_h);
        SDL_RenderPresent(renderer);
        last_present_time_ = now;
    }
    const bool alive = !runtime_.cpu().halted;
    if (!alive) running_atomic_.store(false, std::memory_order_release);
    return alive;
}

bool GP2Engine::is_in_race_mode() const {
    return in_race_atomic_.load(std::memory_order_acquire);
}

void GP2Engine::OnRenderDeviceReset() {
    if (initialized_) {
        video_.InvalidateTexture();
    }
}

void GP2Engine::Shutdown() {
    if (!initialized_) return;
    running_atomic_.store(false, std::memory_order_release);
    in_race_atomic_.store(false, std::memory_order_release);
    runtime_.Shutdown();
    hal_.Shutdown();
    audio_.Shutdown();
    video_.Shutdown();
    image_ = gp2::recomp::LELoadedImage{};
    initialized_ = false;
}

} // namespace gp2::engine
