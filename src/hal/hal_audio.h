#pragma once

#include "../byoa/byoa_loader.h"

#include <SDL.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace gp2::hal {

struct HmiVoice {
    bool active = false;
    bool looping = false;
    std::vector<int16_t> pcm_mono;
    double position = 0.0;
    double step = 1.0; // sample_rate / output_rate
    float volume_l = 1.0f;
    float volume_r = 1.0f;
};

class HALAudio {
public:
    static constexpr int OUTPUT_RATE = 22050;
    static constexpr int MAX_VOICES = 16;

    bool Initialize(const gp2::byoa::BYOALoader& byoa);
    void Shutdown();

    // Play a WAV asset from BYOA SOUND/ directory or a raw 8-bit unsigned PCM buffer
    int PlayPcm8(const uint8_t* data, uint32_t len, uint32_t sample_rate, bool loop, float vol);
    int PlayWavAsset(const std::string& dos_path, bool loop, float vol);
    void StopVoice(int voice_id);
    void StopAll();

    // Parse HMI SOUND.CFG & SAMPLE.CAT index
    bool hmi_initialized() const { return hmi_initialized_; }
    uint32_t sample_cat_size() const { return static_cast<uint32_t>(sample_cat_.size()); }

private:
    static void SDLCALL AudioCallback(void* userdata, Uint8* stream, int len);
    void MixAudio(int16_t* out_stereo, int frames);

    SDL_AudioDeviceID dev_id_ = 0;
    std::mutex mutex_;
    HmiVoice voices_[MAX_VOICES]{};
    bool hmi_initialized_ = false;
    std::vector<uint8_t> sound_cfg_;
    std::vector<uint8_t> sample_cat_;
    const gp2::byoa::BYOALoader* byoa_ = nullptr;
};

} // namespace gp2::hal
