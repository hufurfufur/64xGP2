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
    ring_read_.store(0, std::memory_order_relaxed);
    ring_write_.store(0, std::memory_order_relaxed);
    ring_clear_req_.store(false, std::memory_order_relaxed);
    resample_frac_ = 0;
    prev_in_l_ = 0;
    prev_in_r_ = 0;
    last_out_l_ = 0.0f;
    last_out_r_ = 0.0f;
    rebuffering_ = true;
    streamed_frames_.store(0, std::memory_order_relaxed);
    non_silent_frames_.store(0, std::memory_order_relaxed);
    overrun_drops_.store(0, std::memory_order_relaxed);
    underrun_events_.store(0, std::memory_order_relaxed);
    active_voice_mask_.store(0, std::memory_order_relaxed);

    SDL_AudioSpec want{};
    want.freq = OUTPUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024; // ~46.4ms hardware callback period for glitch-free Android audio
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
    std::lock_guard<std::mutex> lk(voice_mutex_);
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
            active_voice_mask_.fetch_or(1u << i, std::memory_order_release);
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
    std::lock_guard<std::mutex> lk(voice_mutex_);
    voices_[voice_id].active = false;
    active_voice_mask_.fetch_and(~(1u << voice_id), std::memory_order_release);
}

void HALAudio::StopAll() {
    {
        std::lock_guard<std::mutex> lk(voice_mutex_);
        for (auto& v : voices_) {
            v.active = false;
        }
        active_voice_mask_.store(0, std::memory_order_release);
    }
    ring_clear_req_.store(true, std::memory_order_release);
}

void HALAudio::PushDmaPcm(const uint8_t* data, uint32_t byte_len, uint32_t sample_rate,
                          bool stereo, bool is_16bit_signed) {
    if (!data || byte_len == 0 || sample_rate == 0 || stream_ring_.empty()) return;

    const uint32_t bytes_per_sample = is_16bit_signed ? 2u : 1u;
    const uint32_t channels = stereo ? 2u : 1u;
    const uint32_t frame_bytes = bytes_per_sample * channels;
    const uint32_t in_frames = byte_len / frame_bytes;
    if (in_frames == 0) return;

    // 16.16 fixed-point resampling step (completely lock-free on CPU thread)
    const uint64_t step64 = (static_cast<uint64_t>(sample_rate) << 16) / static_cast<uint64_t>(OUTPUT_RATE);
    const uint32_t step_fp = static_cast<uint32_t>(std::clamp<uint64_t>(step64, 1u, 16u << 16));

    // Read current SPSC consumer index once with acquire semantics; producer ONLY updates ring_write_
    const uint32_t r = ring_read_.load(std::memory_order_acquire);
    uint32_t w = ring_write_.load(std::memory_order_relaxed);
    const uint32_t queued = (w - r) & RING_MASK;

    // Keep latency bounded without EVER touching ring_read_ or blocking CPU thread
    if (queued >= MAX_QUEUED_FRAMES) {
        overrun_drops_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    uint32_t budget = MAX_QUEUED_FRAMES - queued;
    // Also ensure we never catch up to ring_read_ (leave 1 slot empty for SPSC full detection)
    const uint32_t free_slots = (RING_FRAMES - 1u) - queued;
    if (budget > free_slots) budget = free_slots;
    if (budget == 0) {
        overrun_drops_.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    auto decode_frame = [&](uint32_t idx, int16_t& out_l, int16_t& out_r) {
        const uint32_t off = idx * frame_bytes;
        if (is_16bit_signed) {
            std::memcpy(&out_l, data + off, 2);
            if (stereo) {
                std::memcpy(&out_r, data + off + 2u, 2);
            } else {
                out_r = out_l;
            }
        } else {
            out_l = static_cast<int16_t>((static_cast<int>(data[off]) - 128) * 256);
            out_r = stereo ? static_cast<int16_t>((static_cast<int>(data[off + 1u]) - 128) * 256) : out_l;
        }
    };

    const uint32_t limit_fp = in_frames << 16;
    uint32_t pos_fp = resample_frac_;
    uint64_t pushed = 0;
    uint32_t non_silent = 0;
    int16_t* __restrict ring = stream_ring_.data();

    while (pos_fp < limit_fp && budget > 0) {
        const uint32_t idx = pos_fp >> 16;
        const uint32_t frac = pos_fp & 0xFFFFu;

        int16_t s0_l, s0_r, s1_l, s1_r;
        decode_frame(idx, s0_l, s0_r);
        if (idx + 1u < in_frames) {
            decode_frame(idx + 1u, s1_l, s1_r);
        } else {
            s1_l = s0_l;
            s1_r = s0_r;
        }

        // Linear interpolation between s0 and s1 (64-bit intermediate prevents int32 overflow on full-scale swings)
        const int32_t l = s0_l + static_cast<int32_t>((static_cast<int64_t>(s1_l - s0_l) * static_cast<int64_t>(frac)) >> 16);
        const int32_t r_ch = s0_r + static_cast<int32_t>((static_cast<int64_t>(s1_r - s0_r) * static_cast<int64_t>(frac)) >> 16);

        ring[w * 2u + 0u] = static_cast<int16_t>(l);
        ring[w * 2u + 1u] = static_cast<int16_t>(r_ch);
        w = (w + 1u) & RING_MASK;
        budget--;
        pushed++;
        if (l != 0 || r_ch != 0) {
            non_silent++;
        }
        pos_fp += step_fp;
    }

    // Commit all produced stereo frames atomically with release semantics
    ring_write_.store(w, std::memory_order_release);

    if (pos_fp >= limit_fp) {
        resample_frac_ = pos_fp - limit_fp;
    } else {
        // Budget exhausted mid-chunk: drop remainder cleanly and reset fractional phase
        resample_frac_ = 0;
        overrun_drops_.fetch_add(1u, std::memory_order_relaxed);
    }
    decode_frame(in_frames - 1u, prev_in_l_, prev_in_r_);

    if (pushed > 0) {
        streamed_frames_.fetch_add(pushed, std::memory_order_relaxed);
    }
    if (non_silent > 0) {
        non_silent_frames_.fetch_add(non_silent, std::memory_order_relaxed);
    }
}

void SDLCALL HALAudio::AudioCallback(void* userdata, Uint8* stream, int len) {
    auto* self = static_cast<HALAudio*>(userdata);
    int frames = len / (2 * static_cast<int>(sizeof(int16_t)));
    self->MixAudio(reinterpret_cast<int16_t*>(stream), frames);
}

void HALAudio::MixAudio(int16_t* out_stereo, int frames) {
    if (frames <= 0) return;

    const uint32_t w = ring_write_.load(std::memory_order_acquire);
    uint32_t r = ring_read_.load(std::memory_order_relaxed);

    if (ring_clear_req_.exchange(false, std::memory_order_acq_rel)) {
        r = w;
        ring_read_.store(r, std::memory_order_release);
        rebuffering_ = true;
    }

    uint32_t avail = (w - r) & RING_MASK;
    if (rebuffering_) {
        if (avail >= REBUFFER_PREFILL_FRAMES) {
            rebuffering_ = false;
        }
    }

    const int16_t* __restrict ring = stream_ring_.data();
    float last_l = last_out_l_;
    float last_r = last_out_r_;
    bool hit_underrun = false;

    const uint32_t vmask = active_voice_mask_.load(std::memory_order_acquire);
    if (vmask == 0) {
        // Ultra-fast completely lock-free DMA stream path (99.9% of runtime)
        if (!rebuffering_ && !stream_ring_.empty()) {
            for (int f = 0; f < frames; ++f) {
                if (avail > 0) {
                    const int16_t l = ring[r * 2u + 0u];
                    const int16_t rc = ring[r * 2u + 1u];
                    r = (r + 1u) & RING_MASK;
                    avail--;
                    last_l = static_cast<float>(l);
                    last_r = static_cast<float>(rc);
                    out_stereo[f * 2 + 0] = l;
                    out_stereo[f * 2 + 1] = rc;
                } else {
                    // Smooth exponential fade-out on underrun (eliminates harsh clicks/crackles!)
                    hit_underrun = true;
                    last_l *= 0.94f;
                    last_r *= 0.94f;
                    out_stereo[f * 2 + 0] = static_cast<int16_t>(last_l);
                    out_stereo[f * 2 + 1] = static_cast<int16_t>(last_r);
                }
            }
            ring_read_.store(r, std::memory_order_release);
        } else {
            // Rebuffering / idle: gently decay any residual DC offset to zero
            for (int f = 0; f < frames; ++f) {
                last_l *= 0.94f;
                last_r *= 0.94f;
                out_stereo[f * 2 + 0] = static_cast<int16_t>(last_l);
                out_stereo[f * 2 + 1] = static_cast<int16_t>(last_r);
            }
        }
    } else {
        // Optional WAV voices mixed alongside DMA stream using non-blocking try_lock
        std::unique_lock<std::mutex> lk(voice_mutex_, std::try_to_lock);
        const bool have_voices = lk.owns_lock();

        for (int f = 0; f < frames; ++f) {
            float mix_l = 0.0f;
            float mix_r = 0.0f;

            if (!rebuffering_ && !stream_ring_.empty() && avail > 0) {
                last_l = static_cast<float>(ring[r * 2u + 0u]);
                last_r = static_cast<float>(ring[r * 2u + 1u]);
                r = (r + 1u) & RING_MASK;
                avail--;
                mix_l = last_l;
                mix_r = last_r;
            } else {
                if (!rebuffering_) hit_underrun = true;
                last_l *= 0.94f;
                last_r *= 0.94f;
                mix_l = last_l;
                mix_r = last_r;
            }

            if (have_voices) {
                for (int v = 0; v < MAX_VOICES; ++v) {
                    if (!(vmask & (1u << v))) continue;
                    auto& vc = voices_[v];
                    if (!vc.active || vc.pcm_mono.empty()) continue;

                    size_t idx = static_cast<size_t>(vc.position);
                    if (idx >= vc.pcm_mono.size()) {
                        if (vc.looping) {
                            vc.position = 0.0;
                            idx = 0;
                        } else {
                            vc.active = false;
                            active_voice_mask_.fetch_and(~(1u << v), std::memory_order_release);
                            continue;
                        }
                    }
                    float sample = static_cast<float>(vc.pcm_mono[idx]);
                    mix_l += sample * vc.volume_l;
                    mix_r += sample * vc.volume_r;
                    vc.position += vc.step;
                }
            }
            out_stereo[f * 2 + 0] = static_cast<int16_t>(std::clamp(mix_l, -32768.0f, 32767.0f));
            out_stereo[f * 2 + 1] = static_cast<int16_t>(std::clamp(mix_r, -32768.0f, 32767.0f));
        }
        ring_read_.store(r, std::memory_order_release);
    }

    if (hit_underrun) {
        rebuffering_ = true;
        underrun_events_.fetch_add(1u, std::memory_order_relaxed);
    }
    last_out_l_ = last_l;
    last_out_r_ = last_r;
}

} // namespace gp2::hal
