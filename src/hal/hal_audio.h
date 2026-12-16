#pragma once

#include "../byoa/byoa_loader.h"

#include <SDL.h>
#include <atomic>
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

    // Lock-free, wait-free Sound Blaster DMA PCM stream feed (8-bit unsigned or 16-bit signed, mono/stereo).
    // Producer (CPU thread) NEVER blocks waiting on SDL audio callback; overruns drop excess frames cleanly.
    void PushDmaPcm(const uint8_t* data, uint32_t byte_len, uint32_t sample_rate,
                    bool stereo, bool is_16bit_signed);

    uint64_t streamed_frames() const { return streamed_frames_.load(std::memory_order_relaxed); }
    uint32_t non_silent_frames() const { return non_silent_frames_.load(std::memory_order_relaxed); }
    uint32_t overrun_drops() const { return overrun_drops_.load(std::memory_order_relaxed); }
    uint32_t underrun_events() const { return underrun_events_.load(std::memory_order_relaxed); }
    uint32_t queued_frames() const {
        const uint32_t w = ring_write_.load(std::memory_order_acquire);
        const uint32_t r = ring_read_.load(std::memory_order_acquire);
        return (w - r) & RING_MASK;
    }

    // Parse HMI SOUND.CFG & SAMPLE.CAT index
    bool hmi_initialized() const { return hmi_initialized_; }
    uint32_t sample_cat_size() const { return static_cast<uint32_t>(sample_cat_.size()); }

private:
    static void SDLCALL AudioCallback(void* userdata, Uint8* stream, int len);
    void MixAudio(int16_t* out_stereo, int frames);

    static constexpr uint32_t RING_FRAMES = 32768; // ~1.48s stereo ring buffer at 22050 Hz (power of 2)
    static constexpr uint32_t RING_MASK = RING_FRAMES - 1;
    // Bound latency to ~240ms so audio stays in sync without drifting or blocking
    static constexpr uint32_t MAX_QUEUED_FRAMES = 5400;
    // Hysteresis prefill after underrun (~35ms) to eliminate rapid underrun chatter/crackle
    static constexpr uint32_t REBUFFER_PREFILL_FRAMES = 768;

    SDL_AudioDeviceID dev_id_ = 0;

    // Lock-free SPSC ring buffer (only producer updates ring_write_; only consumer updates ring_read_)
    std::vector<int16_t> stream_ring_;
    alignas(64) std::atomic<uint32_t> ring_read_{0};
    alignas(64) std::atomic<uint32_t> ring_write_{0};
    std::atomic<bool> ring_clear_req_{false};

    // Producer-only resampler state (CPU thread only)
    uint32_t resample_frac_ = 0; // 16.16 fixed-point fractional input sample position
    int16_t prev_in_l_ = 0;
    int16_t prev_in_r_ = 0;

    // Consumer-only de-click / underrun smoothing state (SDL audio thread only)
    float last_out_l_ = 0.0f;
    float last_out_r_ = 0.0f;
    bool rebuffering_ = true;

    // Diagnostics (relaxed atomics)
    std::atomic<uint64_t> streamed_frames_{0};
    std::atomic<uint32_t> non_silent_frames_{0};
    std::atomic<uint32_t> overrun_drops_{0};
    std::atomic<uint32_t> underrun_events_{0};

    // Optional one-shot WAV voices (rarely used; skipped completely on audio thread when mask == 0)
    std::mutex voice_mutex_;
    std::atomic<uint32_t> active_voice_mask_{0};
    HmiVoice voices_[MAX_VOICES]{};

    bool hmi_initialized_ = false;
    std::vector<uint8_t> sound_cfg_;
    std::vector<uint8_t> sample_cat_;
    const gp2::byoa::BYOALoader* byoa_ = nullptr;
};

} // namespace gp2::hal
