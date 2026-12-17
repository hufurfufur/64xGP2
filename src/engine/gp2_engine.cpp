#include "gp2_engine.h"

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
    last_present_time_ = std::chrono::steady_clock::now();
    last_fps_sample_time_ = last_present_time_;
    measured_fps_.store(0.0f, std::memory_order_relaxed);
    measured_frame_ms_.store(0u, std::memory_order_relaxed);
    return true;
}

bool GP2Engine::StepFrame(SDL_Renderer* renderer, int render_w, int render_h) {
    if (!initialized_ || runtime_.cpu().halted) {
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

    // Smart non-blocking presentation: only swap when GP2 actually produced new pixels
    // (or 60ms keepalive for static menus), avoiding mid-frame GPU stalls during 640x480 rendering!
    const bool keepalive_due =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_present_time_).count() >= 60;
    if (renderer && (video_.is_dirty() || keepalive_due)) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        video_.Present(renderer, render_w, render_h);
        SDL_RenderPresent(renderer);
        last_present_time_ = now;
    }
    return !runtime_.cpu().halted;
}

bool GP2Engine::is_in_race_mode() const {
    if (!initialized_ || !seen_menu_mode_) return false;
    return hal_.IsInGp2RaceMode(runtime_.cpu());
}

void GP2Engine::OnRenderDeviceReset() {
    if (initialized_) {
        video_.InvalidateTexture();
    }
}

void GP2Engine::Shutdown() {
    if (!initialized_) return;
    hal_.Shutdown();
    audio_.Shutdown();
    video_.Shutdown();
    image_ = gp2::recomp::LELoadedImage{};
    initialized_ = false;
}

} // namespace gp2::engine
