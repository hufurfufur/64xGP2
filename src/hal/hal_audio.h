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

    // Non-blocking Sound Blaster DMA PCM stream feed (8-bit unsigned or 16-bit signed, mono/stereo)
    void PushDmaPcm(const uint8_t* data, uint32_t byte_len, uint32_t sample_rate,
                    bool stereo, bool is_16bit_signed);
    uint64_t streamed_frames() const { return streamed_frames_; }
    uint32_t non_silent_frames() const { return non_silent_frames_; }

    // Parse HMI SOUND.CFG & SAMPLE.CAT index
    bool hmi_initialized() const { return hmi_initialized_; }
    uint32_t sample_cat_size() const { return static_cast<uint32_t>(sample_cat_.size()); }

private:
    static void SDLCALL AudioCallback(void* userdata, Uint8* stream, int len);
    void MixAudio(int16_t* out_stereo, int frames);

    static constexpr uint32_t RING_FRAMES = 32768; // ~1.5s stereo ring buffer at 22050 Hz
    static constexpr uint32_t RING_MASK = RING_FRAMES - 1;

    SDL_AudioDeviceID dev_id_ = 0;
    std::mutex mutex_;
    HmiVoice voices_[MAX_VOICES]{};
    std::vector<int16_t> stream_ring_;
    uint32_t ring_read_ = 0;
    uint32_t ring_write_ = 0;
    double resample_pos_ = 0.0;
    uint64_t streamed_frames_ = 0;
    uint32_t non_silent_frames_ = 0;
    bool hmi_initialized_ = false;
    std::vector<uint8_t> sound_cfg_;
    std::vector<uint8_t> sample_cat_;
    const gp2::byoa::BYOALoader* byoa_ = nullptr;
};

} // namespace gp2::hal
