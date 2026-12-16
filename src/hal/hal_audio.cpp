#include "hal_audio.h"

#include <algorithm>
#include <cstring>

namespace gp2::hal {

bool HALAudio::Initialize(const gp2::byoa::BYOALoader& byoa) {
    byoa_ = &byoa;
    byoa.ReadAssetFile("sound\\sound.cfg", sound_cfg_);
    byoa.ReadAssetFile("sound\\sample.cat", sample_cat_);
    hmi_initialized_ = !sample_cat_.empty();

    stream_ring_.assign(static_cast<size_t>(RING_FRAMES) * 2u, 0);
    ring_read_ = 0;
    ring_write_ = 0;
    resample_pos_ = 0.0;
    streamed_frames_ = 0;
    non_silent_frames_ = 0;

    SDL_AudioSpec want{};
    want.freq = OUTPUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = &HALAudio::AudioCallback;
    want.userdata = this;

    SDL_AudioSpec have{};
    dev_id_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (dev_id_ != 0) {
        SDL_PauseAudioDevice(dev_id_, 0);
    }
    return dev_id_ != 0;
}

void HALAudio::Shutdown() {
    if (dev_id_ != 0) {
        SDL_CloseAudioDevice(dev_id_);
        dev_id_ = 0;
    }
}

int HALAudio::PlayPcm8(const uint8_t* data, uint32_t len, uint32_t sample_rate, bool loop, float vol) {
    if (!data || len == 0 || sample_rate == 0) return -1;
    std::lock_guard<std::mutex> lk(mutex_);
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (!voices_[i].active) {
            voices_[i].pcm_mono.resize(len);
            for (uint32_t s = 0; s < len; ++s) {
                voices_[i].pcm_mono[s] = static_cast<int16_t>((static_cast<int>(data[s]) - 128) * 256);
            }
            voices_[i].position = 0.0;
            voices_[i].step = static_cast<double>(sample_rate) / static_cast<double>(OUTPUT_RATE);
            voices_[i].looping = loop;
            voices_[i].volume_l = vol;
            voices_[i].volume_r = vol;
            voices_[i].active = true;
            return i;
        }
    }
    return -1;
}

int HALAudio::PlayWavAsset(const std::string& dos_path, bool loop, float vol) {
    if (!byoa_) return -1;
    std::vector<uint8_t> wav;
    if (!byoa_->ReadAssetFile(dos_path, wav) || wav.size() < 44) {
        return -1;
    }
    if (std::memcmp(wav.data(), "RIFF", 4) != 0) {
        return -1;
    }
    uint32_t sample_rate = 22050;
    std::memcpy(&sample_rate, &wav[24], 4);
    uint16_t bits = 8;
    std::memcpy(&bits, &wav[34], 2);

    // Find 'data' chunk
    size_t pos = 12;
    while (pos + 8 <= wav.size()) {
        uint32_t chunk_sz = 0;
        std::memcpy(&chunk_sz, &wav[pos + 4], 4);
        if (std::memcmp(&wav[pos], "data", 4) == 0) {
            size_t avail = std::min<size_t>(chunk_sz, wav.size() - (pos + 8));
            if (bits == 8) {
                return PlayPcm8(&wav[pos + 8], static_cast<uint32_t>(avail), sample_rate, loop, vol);
            }
            break;
        }
        pos += 8 + chunk_sz + (chunk_sz & 1u);
    }
    return -1;
}

void HALAudio::StopVoice(int voice_id) {
    if (voice_id < 0 || voice_id >= MAX_VOICES) return;
    std::lock_guard<std::mutex> lk(mutex_);
    voices_[voice_id].active = false;
}

void HALAudio::StopAll() {
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto& v : voices_) {
        v.active = false;
    }
    ring_read_ = ring_write_;
}

void HALAudio::PushDmaPcm(const uint8_t* data, uint32_t byte_len, uint32_t sample_rate,
                          bool stereo, bool is_16bit_signed) {
    if (!data || byte_len == 0 || sample_rate == 0 || stream_ring_.empty()) return;

    const uint32_t bytes_per_sample = is_16bit_signed ? 2u : 1u;
    const uint32_t channels = stereo ? 2u : 1u;
    const uint32_t frame_bytes = bytes_per_sample * channels;
    const uint32_t in_frames = byte_len / frame_bytes;
    if (in_frames == 0) return;

    const double step = static_cast<double>(sample_rate) / static_cast<double>(OUTPUT_RATE);
    std::lock_guard<std::mutex> lk(mutex_);

    // Keep latency bounded (~0.30s max queued) so audio never drifts or blocks
    constexpr uint32_t kMaxQueued = OUTPUT_RATE / 3u;
    uint32_t queued = (ring_write_ - ring_read_) & RING_MASK;
    if (queued > kMaxQueued) {
        ring_read_ = (ring_write_ - (kMaxQueued / 2u)) & RING_MASK;
    }

    auto decode_sample = [&](uint32_t frame_idx, uint32_t ch) -> int16_t {
        const uint32_t off = frame_idx * frame_bytes + ch * bytes_per_sample;
        if (is_16bit_signed) {
            int16_t s = 0;
            std::memcpy(&s, data + off, 2);
            return s;
        }
        return static_cast<int16_t>((static_cast<int>(data[off]) - 128) * 256);
    };

    double pos = resample_pos_;
    while (pos < static_cast<double>(in_frames)) {
        uint32_t idx = static_cast<uint32_t>(pos);
        if (idx >= in_frames) break;
        int16_t l = decode_sample(idx, 0);
        int16_t r = stereo ? decode_sample(idx, 1) : l;

        uint32_t next_write = (ring_write_ + 1u) & RING_MASK;
        if (next_write == ring_read_) {
            ring_read_ = (ring_read_ + 1u) & RING_MASK;
        }
        stream_ring_[ring_write_ * 2u + 0u] = l;
        stream_ring_[ring_write_ * 2u + 1u] = r;
        ring_write_ = next_write;
        streamed_frames_++;
        if (l != 0 || r != 0) {
            non_silent_frames_++;
        }
        pos += step;
    }
    resample_pos_ = pos - static_cast<double>(in_frames);
    if (resample_pos_ < 0.0) resample_pos_ = 0.0;
}

void SDLCALL HALAudio::AudioCallback(void* userdata, Uint8* stream, int len) {
    auto* self = static_cast<HALAudio*>(userdata);
    int frames = len / (2 * static_cast<int>(sizeof(int16_t)));
    self->MixAudio(reinterpret_cast<int16_t*>(stream), frames);
}

void HALAudio::MixAudio(int16_t* out_stereo, int frames) {
    std::lock_guard<std::mutex> lk(mutex_);
    std::memset(out_stereo, 0, static_cast<size_t>(frames) * 2 * sizeof(int16_t));

    for (int f = 0; f < frames; ++f) {
        float mix_l = 0.0f;
        float mix_r = 0.0f;

        if (!stream_ring_.empty() && ring_read_ != ring_write_) {
            mix_l += static_cast<float>(stream_ring_[ring_read_ * 2u + 0u]);
            mix_r += static_cast<float>(stream_ring_[ring_read_ * 2u + 1u]);
            ring_read_ = (ring_read_ + 1u) & RING_MASK;
        }

        for (int v = 0; v < MAX_VOICES; ++v) {
            auto& vc = voices_[v];
            if (!vc.active || vc.pcm_mono.empty()) continue;

            size_t idx = static_cast<size_t>(vc.position);
            if (idx >= vc.pcm_mono.size()) {
                if (vc.looping) {
                    vc.position = 0.0;
                    idx = 0;
                } else {
                    vc.active = false;
                    continue;
                }
            }
            float sample = static_cast<float>(vc.pcm_mono[idx]);
            mix_l += sample * vc.volume_l;
            mix_r += sample * vc.volume_r;
            vc.position += vc.step;
        }
        out_stereo[f * 2 + 0] = static_cast<int16_t>(std::clamp(mix_l, -32768.0f, 32767.0f));
        out_stereo[f * 2 + 1] = static_cast<int16_t>(std::clamp(mix_r, -32768.0f, 32767.0f));
    }
}

} // namespace gp2::hal
