#include "hal_video.h"

#include <algorithm>
#include <cstring>

namespace gp2::hal {

bool HALVideo::Initialize(SDL_Renderer* renderer) {
    for (auto& p : planes_) {
        p.assign(65536, 0);
    }
    vesa_lfb_.assign(2u * 1024u * 1024u, 0);
    seq_regs_[2] = 0x0F; // Map mask: all 4 planes enabled
    InitDefaultPalette();
    SetMode(0x101); // Prepare 640x480 texture
    SetMode(0x13);
    RebuildTexture(renderer, width_, height_);
    return true;
}

void HALVideo::Shutdown() {
    InvalidateTexture();
}

void HALVideo::InvalidateTexture() {
    if (texture_) {
        SDL_DestroyTexture(texture_);
        texture_ = nullptr;
    }
    dirty_ = true;
}

void HALVideo::InitDefaultPalette() {
    static const uint8_t kEga16[16][3] = {
        {0, 0, 0},       {0, 0, 42},      {0, 42, 0},      {0, 42, 42},
        {42, 0, 0},      {42, 0, 42},     {42, 21, 0},     {42, 42, 42},
        {21, 21, 21},    {21, 21, 63},    {21, 63, 21},    {21, 63, 63},
        {63, 21, 21},    {63, 21, 63},    {63, 63, 21},    {63, 63, 63},
    };
    for (int i = 0; i < 256; ++i) {
        uint8_t r6 = (i < 16) ? kEga16[i][0] : static_cast<uint8_t>((i * 63) / 255);
        uint8_t g6 = (i < 16) ? kEga16[i][1] : static_cast<uint8_t>((i * 63) / 255);
        uint8_t b6 = (i < 16) ? kEga16[i][2] : static_cast<uint8_t>((i * 63) / 255);
        dac_raw_6bit_[i * 3 + 0] = r6;
        dac_raw_6bit_[i * 3 + 1] = g6;
        dac_raw_6bit_[i * 3 + 2] = b6;
        uint8_t r8 = static_cast<uint8_t>((r6 << 2) | (r6 >> 4));
        uint8_t g8 = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
        uint8_t b8 = static_cast<uint8_t>((b6 << 2) | (b6 >> 4));
        palette_rgba_[i] = (0xFFu << 24) | (static_cast<uint32_t>(b8) << 16) |
                           (static_cast<uint32_t>(g8) << 8) | r8;
    }
}

void HALVideo::RebuildTexture(SDL_Renderer* renderer, int w, int h) {
    if (!renderer) return;
    if (texture_) {
        SDL_DestroyTexture(texture_);
        texture_ = nullptr;
    }
    SDL_SetHint("SDL_RENDER_SCALE_QUALITY", "0");
    texture_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, w, h);
    if (texture_) {
        SDL_SetTextureScaleMode(texture_, SDL_ScaleModeNearest);
    }
    const size_t px_count = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (indexed_fb_.size() != px_count) {
        indexed_fb_.assign(px_count, 0);
    }
    if (rgba_fb_.size() != px_count) {
        rgba_fb_.assign(px_count, 0xFF000000u);
    }
    dirty_ = true;
}

void HALVideo::SetMode(uint16_t mode) {
    const bool keep_mem = (mode & 0x8000u) != 0;
    current_mode_ = mode & 0x3FFFu;
    if (current_mode_ == 0x12) {
        mode_kind_ = VideoModeKind::VgaMode12h;
        width_ = 640;
        height_ = 480;
    } else if (current_mode_ == 0x13) {
        mode_kind_ = VideoModeKind::VgaMode13h;
        width_ = 320;
        height_ = 200;
    } else if (current_mode_ == 0x101 || current_mode_ == 0x100) {
        mode_kind_ = VideoModeKind::Vesa640x480;
        width_ = 640;
        height_ = (current_mode_ == 0x100) ? 400 : 480;
    } else if (current_mode_ == 0x103) {
        mode_kind_ = VideoModeKind::Vesa800x600;
        width_ = 800;
        height_ = 600;
    } else {
        mode_kind_ = VideoModeKind::Text03h;
        width_ = 640;
        height_ = 400;
    }
    vesa_bank_ = 0;
    pan_x_ = 0;
    pan_y_ = 0;
    if (!keep_mem) {
        indexed_fb_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_), 0);
        std::fill(vesa_lfb_.begin(), vesa_lfb_.end(), 0);
        for (auto& p : planes_) {
            std::fill(p.begin(), p.end(), 0);
        }
    } else if (indexed_fb_.size() != static_cast<size_t>(width_) * static_cast<size_t>(height_)) {
        indexed_fb_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_), 0);
    }
    rgba_fb_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_), 0xFF000000u);
    dirty_ = true;
}

void HALVideo::SetVesaBank(uint16_t bank) {
    vesa_bank_ = bank;
}

void HALVideo::SyncVesaBankToGuest(uint8_t* guest_mem, uint32_t mem_size) const {
    if (!guest_mem || mem_size < 0xB0000u) return;
    if (mode_kind_ != VideoModeKind::Vesa640x480 && mode_kind_ != VideoModeKind::Vesa800x600) return;
    const uint32_t lfb_off = static_cast<uint32_t>(vesa_bank_) * 65536u;
    if (lfb_off + 65536u <= vesa_lfb_.size()) {
        std::memcpy(&guest_mem[0xA0000u], &vesa_lfb_[lfb_off], 65536u);
    }
}

void HALVideo::SetDisplayStart(uint16_t x, uint16_t y) {
    pan_x_ = x;
    pan_y_ = y;
    dirty_ = true;
}

void HALVideo::WriteVgaMemory(uint32_t guest_addr, const uint8_t* guest_mem, uint32_t size) {
    if (guest_addr < 0xA0000u || guest_addr >= 0xC0000u) return;
    uint32_t off = guest_addr - 0xA0000u;

    if (mode_kind_ == VideoModeKind::Vesa640x480 || mode_kind_ == VideoModeKind::Vesa800x600) {
        uint32_t lfb_off = static_cast<uint32_t>(vesa_bank_) * 65536u + off;
        if (lfb_off + size <= vesa_lfb_.size()) {
            std::memcpy(&vesa_lfb_[lfb_off], &guest_mem[guest_addr], size);
        }
        dirty_ = true;
        return;
    }

    if (mode_kind_ == VideoModeKind::VgaMode12h && off < 65536u) {
        uint8_t map_mask = seq_regs_[2] & 0x0Fu;
        uint8_t bit_mask = (gc_index_ == 8 || gc_regs_[8] != 0) ? gc_regs_[8] : 0xFFu;
        if (gc_regs_[5] == 0 && bit_mask == 0) bit_mask = 0xFFu;

        for (uint32_t i = 0; i < size && (off + i) < 65536u; ++i) {
            uint8_t v = guest_mem[guest_addr + i];
            for (int p = 0; p < 4; ++p) {
                if (map_mask & (1u << p)) {
                    uint8_t old_v = planes_[p][off + i];
                    planes_[p][off + i] = static_cast<uint8_t>((old_v & ~bit_mask) | (v & bit_mask));
                }
            }
        }
        dirty_ = true;
        return;
    }

    if (mode_kind_ == VideoModeKind::VgaMode13h) {
        uint32_t max_copy = std::min<uint32_t>(size, static_cast<uint32_t>(indexed_fb_.size()) > off
                                                       ? static_cast<uint32_t>(indexed_fb_.size()) - off
                                                       : 0u);
        if (max_copy > 0) {
            std::memcpy(&indexed_fb_[off], &guest_mem[guest_addr], max_copy);
            dirty_ = true;
        }
    }
}

void HALVideo::WriteLfbMemory(uint32_t /*offset*/, uint32_t /*size*/) {
    dirty_ = true;
}

void HALVideo::OutPort(uint16_t port, uint8_t val) {
    switch (port) {
        case 0x3C4: seq_index_ = val & 7; break;
        case 0x3C5: seq_regs_[seq_index_] = val; break;
        case 0x3CE: gc_index_ = val & 15; break;
        case 0x3CF: gc_regs_[gc_index_] = val; break;
        case 0x3D4: crtc_index_ = val & 31; break;
        case 0x3D5: crtc_regs_[crtc_index_] = val; break;
        case 0x3C7: dac_read_idx_ = val; dac_read_comp_ = 0; break;
        case 0x3C8: dac_write_idx_ = val; dac_write_comp_ = 0; break;
        case 0x3C9: {
            dac_raw_6bit_[dac_write_idx_ * 3 + dac_write_comp_] = val & 0x3Fu;
            dac_write_comp_++;
            if (dac_write_comp_ == 3) {
                dac_write_comp_ = 0;
                uint8_t r6 = dac_raw_6bit_[dac_write_idx_ * 3 + 0];
                uint8_t g6 = dac_raw_6bit_[dac_write_idx_ * 3 + 1];
                uint8_t b6 = dac_raw_6bit_[dac_write_idx_ * 3 + 2];
                uint8_t r8 = static_cast<uint8_t>((r6 << 2) | (r6 >> 4));
                uint8_t g8 = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
                uint8_t b8 = static_cast<uint8_t>((b6 << 2) | (b6 >> 4));
                palette_rgba_[dac_write_idx_] = (0xFFu << 24) | (static_cast<uint32_t>(b8) << 16) |
                                                (static_cast<uint32_t>(g8) << 8) | r8;
                dac_write_idx_++;
                dirty_ = true;
            }
            break;
        }
        default:
            break;
    }
}

uint8_t HALVideo::InPort(uint16_t port) {
    if (port == 0x3DA) {
        // Toggle vertical retrace & display enable bits for GP2 VSync wait loops
        vtrace_counter_++;
        return (vtrace_counter_ & 1u) ? 0x09u : 0x00u;
    }
    if (port == 0x3C9) {
        uint8_t v = dac_raw_6bit_[dac_read_idx_ * 3 + dac_read_comp_];
        dac_read_comp_++;
        if (dac_read_comp_ == 3) {
            dac_read_comp_ = 0;
            dac_read_idx_++;
        }
        return v;
    }
    if (port == 0x3C5) return seq_regs_[seq_index_];
    if (port == 0x3CF) return gc_regs_[gc_index_];
    if (port == 0x3D5) return crtc_regs_[crtc_index_];
    return 0xFF;
}

void HALVideo::Present(SDL_Renderer* renderer, int dst_w, int dst_h) {
    if (!renderer) return;

    int tex_w = 0, tex_h = 0;
    if (!texture_ || SDL_QueryTexture(texture_, nullptr, nullptr, &tex_w, &tex_h) != 0 ||
        tex_w != width_ || tex_h != height_) {
        RebuildTexture(renderer, width_, height_);
    }

    if (dirty_ && texture_) {
        const size_t px_count = static_cast<size_t>(width_) * static_cast<size_t>(height_);
        if (rgba_fb_.size() != px_count) rgba_fb_.resize(px_count);

        if (mode_kind_ == VideoModeKind::VgaMode12h) {
            // Decode 4-plane 640x480 planar VGA memory into 16-color indexed RGBA
            const uint32_t row_bytes = static_cast<uint32_t>(width_) / 8u;
            for (int y = 0; y < height_; ++y) {
                for (uint32_t bx = 0; bx < row_bytes; ++bx) {
                    uint32_t byte_idx = static_cast<uint32_t>(y) * row_bytes + bx;
                    uint8_t p0 = planes_[0][byte_idx];
                    uint8_t p1 = planes_[1][byte_idx];
                    uint8_t p2 = planes_[2][byte_idx];
                    uint8_t p3 = planes_[3][byte_idx];
                    for (int bit = 7; bit >= 0; --bit) {
                        uint8_t c = ((p0 >> bit) & 1u) |
                                    (((p1 >> bit) & 1u) << 1) |
                                    (((p2 >> bit) & 1u) << 2) |
                                    (((p3 >> bit) & 1u) << 3);
                        size_t dst_idx = static_cast<size_t>(y) * static_cast<size_t>(width_) + bx * 8u + (7 - bit);
                        rgba_fb_[dst_idx] = palette_rgba_[c];
                    }
                }
            }
        } else if (mode_kind_ == VideoModeKind::Vesa640x480 || mode_kind_ == VideoModeKind::Vesa800x600) {
            const uint32_t start_off = static_cast<uint32_t>(pan_y_) * static_cast<uint32_t>(width_) + pan_x_;
            const uint32_t* __restrict pal = palette_rgba_.data();
            uint32_t* __restrict dst = rgba_fb_.data();
            if (start_off + px_count <= vesa_lfb_.size()) {
                const uint8_t* __restrict src = vesa_lfb_.data() + start_off;
                size_t i = 0;
                for (; i + 4 <= px_count; i += 4) {
                    dst[i + 0] = pal[src[i + 0]];
                    dst[i + 1] = pal[src[i + 1]];
                    dst[i + 2] = pal[src[i + 2]];
                    dst[i + 3] = pal[src[i + 3]];
                }
                for (; i < px_count; ++i) {
                    dst[i] = pal[src[i]];
                }
            } else {
                for (size_t i = 0; i < px_count; ++i) {
                    uint8_t idx = (start_off + i < vesa_lfb_.size()) ? vesa_lfb_[start_off + i] : 0;
                    dst[i] = pal[idx];
                }
            }
        } else {
            const uint32_t* __restrict pal = palette_rgba_.data();
            const uint8_t* __restrict src = indexed_fb_.data();
            uint32_t* __restrict dst = rgba_fb_.data();
            const size_t n = std::min(px_count, indexed_fb_.size());
            size_t i = 0;
            for (; i + 4 <= n; i += 4) {
                dst[i + 0] = pal[src[i + 0]];
                dst[i + 1] = pal[src[i + 1]];
                dst[i + 2] = pal[src[i + 2]];
                dst[i + 3] = pal[src[i + 3]];
            }
            for (; i < n; ++i) {
                dst[i] = pal[src[i]];
            }
        }

        if (SDL_UpdateTexture(texture_, nullptr, rgba_fb_.data(), width_ * 4) != 0) {
            // Texture may have been invalidated by Android GL context reset; recreate and retry
            RebuildTexture(renderer, width_, height_);
            if (texture_) {
                SDL_UpdateTexture(texture_, nullptr, rgba_fb_.data(), width_ * 4);
            }
        }
        dirty_ = false;
    }

    if (texture_) {
        // Aspect-ratio-preserving 4:3 letterbox inside Android screen (exact match with MapWindowToGameCoords)
        float src_aspect = 4.0f / 3.0f; // Classic CRT 4:3 aspect for GP2
        float dst_aspect = (dst_h > 0) ? (static_cast<float>(dst_w) / static_cast<float>(dst_h)) : src_aspect;
        SDL_Rect dst_rect{0, 0, dst_w, dst_h};
        if (dst_aspect > src_aspect) {
            dst_rect.w = static_cast<int>(dst_h * src_aspect);
            dst_rect.x = (dst_w - dst_rect.w) / 2;
        } else {
            dst_rect.h = static_cast<int>(dst_w / src_aspect);
            dst_rect.y = (dst_h - dst_rect.h) / 2;
        }
        // For 320x200 VGA Mode 13h in 3D race, snap to crisp integer pixel multiples when within CRT 4:3 bounds
        // (e.g. 4x5 = 1280x1000 on 2400x1080 Realme C55 — razor-sharp uniform pixels, zero shimmer).
        // Menu modes (640x480 VESA) keep the exact 4:3 rect for 1:1 touch-mouse alignment.
        if (mode_kind_ == VideoModeKind::VgaMode13h && width_ == 320 && height_ == 200) {
            const int sx = dst_rect.w / 320;
            const int sy = dst_rect.h / 200;
            if (sx >= 1 && sy >= 1) {
                const int iw = sx * 320;
                const int ih = sy * 200;
                const float int_aspect = static_cast<float>(iw) / static_cast<float>(ih);
                if (int_aspect >= 1.20f && int_aspect <= 1.45f) {
                    dst_rect.w = iw;
                    dst_rect.h = ih;
                    dst_rect.x = (dst_w - iw) / 2;
                    dst_rect.y = (dst_h - ih) / 2;
                }
            }
        }
        SDL_RenderCopy(renderer, texture_, nullptr, &dst_rect);
    }
}

} // namespace gp2::hal
