#pragma once

#include "cockpit_wheel_overlay.h"

#include <SDL.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

namespace gp2::hal {

enum class VideoModeKind {
    Text03h,
    VgaMode12h, // 640x480 16-color 4-plane planar
    VgaMode13h, // 320x200 256-color linear/ModeX
    Vesa640x480, // VBE 0x101 (640x480x8 linear/banked)
    Vesa800x600, // VBE 0x103 (800x600x8 linear/banked)
};

class HALVideo {
public:
    bool Initialize(SDL_Renderer* renderer);
    void Shutdown();

    void SetMode(uint16_t bios_or_vesa_mode);
    uint16_t current_mode() const { return current_mode_; }
    VideoModeKind mode_kind() const { return mode_kind_; }

    int width() const { return width_; }
    int height() const { return height_; }

    // VESA linear framebuffer backing store (mapped at 0xE0000000)
    uint8_t* vesa_lfb_ptr() { return vesa_lfb_.data(); }
    uint32_t vesa_lfb_size() const { return static_cast<uint32_t>(vesa_lfb_.size()); }

    void SetVesaBank(uint16_t bank);
    uint16_t vesa_bank() const { return vesa_bank_; }
    void SyncVesaBankToGuest(uint8_t* guest_mem, uint32_t mem_size) const;
    void SetDisplayStart(uint16_t x, uint16_t y);

    // VGA memory & port I/O
    void WriteVgaMemory(uint32_t guest_addr, const uint8_t* guest_mem, uint32_t size);
    void WriteLfbMemory(uint32_t offset, uint32_t size);
    void MarkDirty() { dirty_ = true; }
    bool is_dirty() const { return dirty_; }

    void OutPort(uint16_t port, uint8_t val);
    uint8_t InPort(uint16_t port);

    // Converts active VGA/VESA buffer + DAC palette into RGBA8888 and uploads to SDL_Texture
    void Present(SDL_Renderer* renderer, int dst_w, int dst_h);

    // Lock-free 3-slot Async Present Ring Buffer (Recomp Thread -> 2nd A75 Present/EGL Thread)
    void PublishAsyncFrame();
    bool HasPendingAsyncFrame() const {
        return published_seq_.load(std::memory_order_acquire) != presented_seq_;
    }
    bool PresentLatestAsync(SDL_Renderer* renderer, int dst_w, int dst_h);

    // Optional experimental 2D OpenGL ES rotating cockpit steering wheel overlay (default OFF).
    void SetCockpitWheelEnabled(bool enabled) {
        wheel_enabled_.store(enabled, std::memory_order_release);
    }
    void UpdateCockpitWheelState(bool visible, float angle_deg) {
        wheel_visible_.store(visible, std::memory_order_relaxed);
        wheel_angle_deg_.store(angle_deg, std::memory_order_relaxed);
    }

    // Drops the cached GPU texture (e.g. after SDL_RENDER_DEVICE_RESET on Android resume)
    void InvalidateTexture();

    bool is_gles_active() const {
#ifdef __ANDROID__
        return gl_ready_;
#else
        return false;
#endif
    }

    const char* gles_status_tag() const {
#ifdef __ANDROID__
        return gl_status_tag_;
#else
        return "CPU";
#endif
    }

    const char* gl_info() const {
#ifdef __ANDROID__
        return gl_info_;
#else
        return "";
#endif
    }

private:
    void RebuildTexture(SDL_Renderer* renderer, int w, int h);
    void InitDefaultPalette();
    static SDL_Rect ComputeDstRect(VideoModeKind kind, int src_w, int src_h, int dst_w, int dst_h);
    void PresentBufferCpu(SDL_Renderer* renderer, VideoModeKind kind, int src_w, int src_h,
                          const uint8_t* src_idx, const uint32_t* pal_rgba, const SDL_Rect& dst_rect);

    struct PresentSlot {
        VideoModeKind mode_kind = VideoModeKind::Vesa640x480;
        int width = 640;
        int height = 480;
        std::vector<uint8_t> indexed;
        std::array<uint32_t, 256> palette_rgba{};
    };
    PresentSlot present_ring_[3];
    std::atomic<int> latest_slot_{-1};
    std::atomic<int> reading_slot_{-1};
    std::atomic<uint64_t> published_seq_{0};
    uint64_t presented_seq_ = 0;

    SDL_Texture* texture_ = nullptr;
    uint16_t current_mode_ = 0x03;
    VideoModeKind mode_kind_ = VideoModeKind::Text03h;
    int width_ = 640;
    int height_ = 480;
    uint16_t vesa_bank_ = 0;
    uint16_t pan_x_ = 0;
    uint16_t pan_y_ = 0;
    bool dirty_ = true;
    bool palette_dirty_ = true;

#ifdef __ANDROID__
    bool TryInitGlesPaletteShader(SDL_Renderer* renderer);
    void DestroyGlesResources(bool delete_gl_objects);
    bool PresentGles(SDL_Renderer* renderer, const SDL_Rect& dst_rect, int dst_h);
    bool PresentBufferGles(SDL_Renderer* renderer, int src_w, int src_h,
                           const uint8_t* src_idx, const uint32_t* pal_rgba,
                           bool upload_pixels, bool upload_palette,
                           const SDL_Rect& dst_rect, int dst_h);

    bool gl_checked_ = false;
    bool gl_ready_ = false;
    uint32_t gl_prog_ = 0;
    uint32_t gl_vbo_ = 0;
    uint32_t gl_index_tex_[3] = {0, 0, 0};
    int gl_index_slot_ = 0;
    uint32_t gl_pal_tex_ = 0;
    int gl_tex_w_[3] = {0, 0, 0};
    int gl_tex_h_[3] = {0, 0, 0};
    uint32_t gl_validate_ctr_ = 0;
    int gl_loc_pos_ = -1;
    int gl_loc_uv_ = -1;
    int gl_loc_idx_ = -1;
    int gl_loc_pal_ = -1;
    char gl_status_tag_[24] = "CPU:INIT";
    char gl_info_[256]{};
#endif

    // VGA registers
    uint8_t seq_index_ = 0;
    uint8_t seq_regs_[8]{};
    uint8_t gc_index_ = 0;
    uint8_t gc_regs_[16]{};
    uint8_t crtc_index_ = 0;
    uint8_t crtc_regs_[32]{};
    std::atomic<bool> wheel_enabled_{false};
    std::atomic<bool> wheel_visible_{false};
    std::atomic<float> wheel_angle_deg_{0.0f};
    CockpitWheelOverlay cockpit_wheel_;

    // VGA DAC palette (256 x RGB 8-bit)
    uint8_t dac_write_idx_ = 0;
    uint8_t dac_write_comp_ = 0;
    uint8_t dac_read_idx_ = 0;
    uint8_t dac_read_comp_ = 0;
    std::array<uint32_t, 256> palette_rgba_{};
    std::array<uint8_t, 256 * 3> dac_raw_6bit_{};

    // Mode 12h 4 bitplanes (64 KB per plane)
    std::array<std::vector<uint8_t>, 4> planes_;
    // VESA 8-bit linear framebuffer (up to 2 MB)
    std::vector<uint8_t> vesa_lfb_;
    // Indexed 8-bit staging & RGBA8888 texture buffer
    std::vector<uint8_t> indexed_fb_;
    std::vector<uint32_t> rgba_fb_;
    uint32_t vtrace_counter_ = 0;
};

} // namespace gp2::hal
