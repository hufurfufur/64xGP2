#include "gp2_engine.h"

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
    return true;
}

bool GP2Engine::StepFrame(SDL_Renderer* renderer, int render_w, int render_h) {
    if (!initialized_ || runtime_.cpu().halted) {
        return false;
    }

    runtime_.RunSlice(config_.cpu_cycles_per_frame);

    if (renderer) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        video_.Present(renderer, render_w, render_h);
        SDL_RenderPresent(renderer);
    }
    return !runtime_.cpu().halted;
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
