#pragma once

#include "../byoa/byoa_loader.h"
#include "../hal/hal_audio.h"
#include "../hal/hal_dos_dpmi.h"
#include "../hal/hal_video.h"
#include "../recomp/le_loader.h"
#include "../recomp/recomp_runtime.h"

#include <SDL.h>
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
    void OnRenderDeviceReset();
    void Shutdown();

    bool is_running() const { return initialized_ && !runtime_.cpu().halted; }
    bool is_in_race_mode() const;

    gp2::hal::HALDosDpmi& hal() { return hal_; }
    gp2::hal::HALVideo& video() { return video_; }
    const gp2::hal::HALVideo& video() const { return video_; }
    const gp2::hal::HALAudio& audio() const { return audio_; }
    gp2::byoa::BYOALoader& byoa() { return byoa_; }
    const gp2::recomp::LELoadedImage& image() const { return image_; }
    const gp2::recomp::RecompRuntime& runtime() const { return runtime_; }

private:
    bool initialized_ = false;
    bool seen_menu_mode_ = false;
    EngineConfig config_;
    gp2::byoa::BYOALoader byoa_;
    gp2::recomp::LELoadedImage image_;
    gp2::hal::HALVideo video_;
    gp2::hal::HALAudio audio_;
    gp2::hal::HALDosDpmi hal_;
    gp2::recomp::RecompRuntime runtime_;
};

} // namespace gp2::engine
