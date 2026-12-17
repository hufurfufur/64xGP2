#include "hal_video.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#ifdef __ANDROID__
#include <GLES2/gl2.h>
#endif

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
    for (auto& slot : present_ring_) {
        slot.indexed.assign(640u * 480u, 0);
        slot.palette_rgba = palette_rgba_;
        slot.mode_kind = mode_kind_;
        slot.width = width_;
        slot.height = height_;
    }
    latest_slot_.store(-1, std::memory_order_relaxed);
    reading_slot_.store(-1, std::memory_order_relaxed);
    published_seq_.store(0u, std::memory_order_relaxed);
    presented_seq_ = 0u;
    RebuildTexture(renderer, width_, height_);
    return true;
}

void HALVideo::Shutdown() {
#ifdef __ANDROID__
    DestroyGlesResources(true);
#endif
    InvalidateTexture();
}

void HALVideo::InvalidateTexture() {
    if (texture_) {
        SDL_DestroyTexture(texture_);
        texture_ = nullptr;
    }
#ifdef __ANDROID__
    DestroyGlesResources(false);
#endif
    dirty_ = true;
    palette_dirty_ = true;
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
    palette_dirty_ = true;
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
                palette_dirty_ = true;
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

#ifdef __ANDROID__
void HALVideo::DestroyGlesResources(bool delete_gl_objects) {
    cockpit_wheel_.DestroyGlesResources(delete_gl_objects);
    if (delete_gl_objects && gl_ready_) {
        if (gl_index_tex_[0]) { GLuint t = gl_index_tex_[0]; glDeleteTextures(1, &t); }
        if (gl_index_tex_[1]) { GLuint t = gl_index_tex_[1]; glDeleteTextures(1, &t); }
        if (gl_index_tex_[2]) { GLuint t = gl_index_tex_[2]; glDeleteTextures(1, &t); }
        if (gl_pal_tex_)      { GLuint t = gl_pal_tex_;      glDeleteTextures(1, &t); }
        if (gl_vbo_)          { GLuint b = gl_vbo_;          glDeleteBuffers(1, &b); }
        if (gl_prog_)         { glDeleteProgram(gl_prog_); }
    }
    gl_checked_ = false;
    gl_ready_ = false;
    gl_prog_ = 0;
    gl_vbo_ = 0;
    gl_index_tex_[0] = 0;
    gl_index_tex_[1] = 0;
    gl_index_tex_[2] = 0;
    gl_index_slot_ = 0;
    gl_pal_tex_ = 0;
    gl_tex_w_[0] = gl_tex_w_[1] = gl_tex_w_[2] = 0;
    gl_tex_h_[0] = gl_tex_h_[1] = gl_tex_h_[2] = 0;
    gl_validate_ctr_ = 0;
    gl_loc_pos_ = -1;
    gl_loc_uv_ = -1;
    gl_loc_idx_ = -1;
    gl_loc_pal_ = -1;
}

bool HALVideo::TryInitGlesPaletteShader(SDL_Renderer* renderer) {
    if (gl_checked_) return gl_ready_;
    gl_checked_ = true;
    gl_ready_ = false;
    if (!renderer) {
        std::snprintf(gl_status_tag_, sizeof(gl_status_tag_), "CPU:NOREN");
        return false;
    }

    SDL_RendererInfo info{};
    if (SDL_GetRendererInfo(renderer, &info) != 0 || !info.name ||
        std::strncmp(info.name, "opengles2", 9) != 0) {
        std::snprintf(gl_status_tag_, sizeof(gl_status_tag_), "CPU:NO_ES2");
        return false;
    }

    // Flush SDL2 command queue so the EGL/GLES2 context is current and ready
    SDL_RenderFlush(renderer);
    while (glGetError() != GL_NO_ERROR) {}
    if (gl_info_[0] == '\0') {
        const char* vend = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
        const char* rend = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const char* vers = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        std::snprintf(gl_info_, sizeof(gl_info_), "%s | %s | %s",
                      vend ? vend : "?", rend ? rend : "?", vers ? vers : "?");
    }

    static const char* kVertSrc =
        "attribute vec2 a_pos;\n"
        "attribute vec2 a_uv;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "    v_uv = a_uv;\n"
        "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";
    // Universal GLES 2.0/3.0 normalized GL_LUMINANCE + 256x1 RGBA palette lookup
    // (avoids Mali-G52 GL_R8UI/isampler2D driver quirks and guarantees crisp GL_NEAREST pixels)
    static const char* kFragSrc =
        "precision mediump float;\n"
        "varying vec2 v_uv;\n"
        "uniform sampler2D u_indexTex;\n"
        "uniform sampler2D u_palTex;\n"
        "void main() {\n"
        "    float idx = texture2D(u_indexTex, v_uv).r;\n"
        "    gl_FragColor = texture2D(u_palTex, vec2((idx * 255.0 + 0.5) / 256.0, 0.5));\n"
        "}\n";

    auto compile = [](GLenum type, const char* src) -> GLuint {
        GLuint s = glCreateShader(type);
        if (!s) return 0;
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glDeleteShader(s);
            return 0;
        }
        return s;
    };

    GLuint vs = compile(GL_VERTEX_SHADER, kVertSrc);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kFragSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        std::snprintf(gl_status_tag_, sizeof(gl_status_tag_), vs ? "CPU:FS" : "CPU:VS");
        return false;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(prog);
        std::snprintf(gl_status_tag_, sizeof(gl_status_tag_), "CPU:LINK");
        return false;
    }

    GLint prev_vbo = 0, prev_tex = 0, prev_active = GL_TEXTURE0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);

    static const float kQuad[16] = {
        -1.0f,  1.0f, 0.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
    };
    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);

    // Triple-buffered ring indexed textures (texs[0..2]) + palette LUT (texs[3])
    // Prevents Mali-G52 tile-GPU pipeline stalls on glTexSubImage2D!
    GLuint texs[4]{0, 0, 0, 0};
    glGenTextures(4, texs);
    for (int i = 0; i < 4; ++i) {
        glBindTexture(GL_TEXTURE_2D, texs[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindTexture(GL_TEXTURE_2D, texs[3]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, palette_rgba_.data());

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
    glActiveTexture(static_cast<GLenum>(prev_active));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_vbo));

    gl_prog_ = prog;
    gl_vbo_ = vbo;
    gl_index_tex_[0] = texs[0];
    gl_index_tex_[1] = texs[1];
    gl_index_tex_[2] = texs[2];
    gl_index_slot_ = 0;
    gl_pal_tex_ = texs[3];
    gl_tex_w_[0] = gl_tex_w_[1] = gl_tex_w_[2] = 0;
    gl_tex_h_[0] = gl_tex_h_[1] = gl_tex_h_[2] = 0;
    gl_loc_pos_ = glGetAttribLocation(prog, "a_pos");
    gl_loc_uv_  = glGetAttribLocation(prog, "a_uv");
    gl_loc_idx_ = glGetUniformLocation(prog, "u_indexTex");
    gl_loc_pal_ = glGetUniformLocation(prog, "u_palTex");
    const GLenum init_err = glGetError();
    if (gl_loc_pos_ < 0 || gl_loc_uv_ < 0 || gl_loc_idx_ < 0 || gl_loc_pal_ < 0 ||
        !gl_vbo_ || !gl_index_tex_[0] || !gl_index_tex_[1] || !gl_index_tex_[2] || !gl_pal_tex_ ||
        init_err != GL_NO_ERROR) {
        gl_ready_ = true;
        DestroyGlesResources(true);
        gl_checked_ = true;
        std::snprintf(gl_status_tag_, sizeof(gl_status_tag_),
                      init_err != GL_NO_ERROR ? "CPU:GLERR" : "CPU:LOC");
        return false;
    }
    palette_dirty_ = true;
    gl_ready_ = true;
    std::snprintf(gl_status_tag_, sizeof(gl_status_tag_), "GL");
    return true;
}

bool HALVideo::PresentBufferGles(SDL_Renderer* renderer, int src_w, int src_h,
                                 const uint8_t* src_idx, const uint32_t* pal_rgba,
                                 bool upload_pixels, bool upload_palette,
                                 const SDL_Rect& dst_rect, int dst_h) {
    if (!TryInitGlesPaletteShader(renderer)) return false;

    SDL_RenderFlush(renderer);
    if ((gl_validate_ctr_++ & 63u) == 0u) {
        if (!glIsProgram(gl_prog_) || !glIsTexture(gl_index_tex_[0]) ||
            !glIsTexture(gl_index_tex_[1]) || !glIsTexture(gl_index_tex_[2]) ||
            !glIsTexture(gl_pal_tex_) || !glIsBuffer(gl_vbo_)) {
            DestroyGlesResources(false);
            if (!TryInitGlesPaletteShader(renderer)) return false;
            SDL_RenderFlush(renderer);
            if (!glIsProgram(gl_prog_)) {
                DestroyGlesResources(false);
                gl_checked_ = true;
                std::snprintf(gl_status_tag_, sizeof(gl_status_tag_), "CPU:CTX");
                return false;
            }
        }
    }

    GLint prev_prog = 0, prev_vbo = 0, prev_active = GL_TEXTURE0;
    GLint prev_tex0 = 0, prev_tex1 = 0, prev_unpack = 4;
    GLint prev_vp[4]{0, 0, 0, 0};
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_unpack);
    const GLboolean had_blend = glIsEnabled(GL_BLEND);
    const GLboolean had_scissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean had_depth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean had_cull = glIsEnabled(GL_CULL_FACE);

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex0);
    if (upload_pixels) {
        gl_index_slot_ = (gl_index_slot_ + 1) % 3;
    }
    const int slot = gl_index_slot_;
    glBindTexture(GL_TEXTURE_2D, gl_index_tex_[slot]);
    if (upload_pixels || gl_tex_w_[slot] != src_w || gl_tex_h_[slot] != src_h) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (gl_tex_w_[slot] != src_w || gl_tex_h_[slot] != src_h) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, src_w, src_h, 0,
                         GL_LUMINANCE, GL_UNSIGNED_BYTE, src_idx);
            gl_tex_w_[slot] = src_w;
            gl_tex_h_[slot] = src_h;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, src_w, src_h,
                            GL_LUMINANCE, GL_UNSIGNED_BYTE, src_idx);
        }
    }

    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex1);
    glBindTexture(GL_TEXTURE_2D, gl_pal_tex_);
    if (upload_palette) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, pal_rgba);
    }

    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glViewport(dst_rect.x, dst_h - dst_rect.y - dst_rect.h, dst_rect.w, dst_rect.h);

    glUseProgram(gl_prog_);
    glUniform1i(gl_loc_idx_, 0);
    glUniform1i(gl_loc_pal_, 1);

    GLint prev_en_pos = 0, prev_en_uv = 0;
    glGetVertexAttribiv(static_cast<GLuint>(gl_loc_pos_), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_en_pos);
    glGetVertexAttribiv(static_cast<GLuint>(gl_loc_uv_), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_en_uv);
    glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);
    glEnableVertexAttribArray(static_cast<GLuint>(gl_loc_pos_));
    glEnableVertexAttribArray(static_cast<GLuint>(gl_loc_uv_));
    glVertexAttribPointer(static_cast<GLuint>(gl_loc_pos_), 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(static_cast<GLuint>(gl_loc_uv_), 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (!prev_en_pos) glDisableVertexAttribArray(static_cast<GLuint>(gl_loc_pos_));
    if (!prev_en_uv)  glDisableVertexAttribArray(static_cast<GLuint>(gl_loc_uv_));

    if (__builtin_expect(wheel_enabled_.load(std::memory_order_relaxed) &&
                         wheel_visible_.load(std::memory_order_relaxed), 0)) {
        cockpit_wheel_.RenderGles(wheel_angle_deg_.load(std::memory_order_relaxed));
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (had_blend) glEnable(GL_BLEND);
    if (had_scissor) glEnable(GL_SCISSOR_TEST);
    if (had_depth) glEnable(GL_DEPTH_TEST);
    if (had_cull) glEnable(GL_CULL_FACE);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex1));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex0));
    glActiveTexture(static_cast<GLenum>(prev_active));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prev_vbo));
    glUseProgram(static_cast<GLuint>(prev_prog));
    return true;
}

bool HALVideo::PresentGles(SDL_Renderer* renderer, const SDL_Rect& dst_rect, int dst_h) {
    const size_t px_count = static_cast<size_t>(width_) * static_cast<size_t>(height_);
    const uint8_t* src_idx = nullptr;

    if (mode_kind_ == VideoModeKind::VgaMode12h) {
        if (indexed_fb_.size() != px_count) indexed_fb_.resize(px_count);
        if (dirty_) {
            const uint32_t row_bytes = static_cast<uint32_t>(width_) / 8u;
            for (int y = 0; y < height_; ++y) {
                for (uint32_t bx = 0; bx < row_bytes; ++bx) {
                    uint32_t byte_idx = static_cast<uint32_t>(y) * row_bytes + bx;
                    uint8_t p0 = planes_[0][byte_idx];
                    uint8_t p1 = planes_[1][byte_idx];
                    uint8_t p2 = planes_[2][byte_idx];
                    uint8_t p3 = planes_[3][byte_idx];
                    uint8_t* out = &indexed_fb_[static_cast<size_t>(y) * static_cast<size_t>(width_) + bx * 8u];
                    for (int bit = 7; bit >= 0; --bit) {
                        out[7 - bit] = static_cast<uint8_t>(((p0 >> bit) & 1u) |
                                                            (((p1 >> bit) & 1u) << 1) |
                                                            (((p2 >> bit) & 1u) << 2) |
                                                            (((p3 >> bit) & 1u) << 3));
                    }
                }
            }
        }
        src_idx = indexed_fb_.data();
    } else if (mode_kind_ == VideoModeKind::Vesa640x480 || mode_kind_ == VideoModeKind::Vesa800x600) {
        const uint64_t start_off = static_cast<uint64_t>(pan_y_) * static_cast<uint64_t>(width_) + pan_x_;
        if (start_off <= vesa_lfb_.size() && px_count <= vesa_lfb_.size() - start_off) {
            src_idx = vesa_lfb_.data() + start_off;
        } else {
            if (indexed_fb_.size() != px_count) indexed_fb_.assign(px_count, 0);
            if (dirty_) {
                for (size_t i = 0; i < px_count; ++i) {
                    indexed_fb_[i] = (start_off + i < vesa_lfb_.size()) ? vesa_lfb_[static_cast<size_t>(start_off + i)] : 0;
                }
            }
            src_idx = indexed_fb_.data();
        }
    } else {
        if (indexed_fb_.size() < px_count) indexed_fb_.resize(px_count, 0);
        src_idx = indexed_fb_.data();
    }

    const bool ok = PresentBufferGles(renderer, width_, height_, src_idx, palette_rgba_.data(),
                                      dirty_, palette_dirty_, dst_rect, dst_h);
    if (ok) {
        dirty_ = false;
        palette_dirty_ = false;
    }
    return ok;
}
#endif

SDL_Rect HALVideo::ComputeDstRect(VideoModeKind kind, int src_w, int src_h, int dst_w, int dst_h) {
    const float src_aspect = 4.0f / 3.0f;
    const float dst_aspect = (dst_h > 0) ? (static_cast<float>(dst_w) / static_cast<float>(dst_h)) : src_aspect;
    SDL_Rect dst_rect{0, 0, dst_w, dst_h};
    if (dst_aspect > src_aspect) {
        dst_rect.w = static_cast<int>(dst_h * src_aspect);
        dst_rect.x = (dst_w - dst_rect.w) / 2;
    } else {
        dst_rect.h = static_cast<int>(dst_w / src_aspect);
        dst_rect.y = (dst_h - dst_rect.h) / 2;
    }
    if (kind == VideoModeKind::VgaMode13h && src_w == 320 && src_h == 200) {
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
    return dst_rect;
}

void HALVideo::PublishAsyncFrame() {
    // Lock-free 3-slot triple-buffer publish: picks a slot strictly distinct from both
    // the last published slot and the slot currently read by the 2nd A75 Present/EGL thread!
    const int last = latest_slot_.load(std::memory_order_acquire);
    const int reading = reading_slot_.load(std::memory_order_acquire);
    int next = 0;
    while (next == last || next == reading) {
        next = (next + 1) % 3;
    }

    PresentSlot& slot = present_ring_[next];
    slot.mode_kind = mode_kind_;
    slot.width = width_;
    slot.height = height_;
    slot.palette_rgba = palette_rgba_;

    const size_t px_count = static_cast<size_t>(width_) * static_cast<size_t>(height_);
    if (slot.indexed.size() != px_count) {
        slot.indexed.resize(px_count);
    }

    if (mode_kind_ == VideoModeKind::VgaMode12h) {
        const uint32_t row_bytes = static_cast<uint32_t>(width_) / 8u;
        for (int y = 0; y < height_; ++y) {
            for (uint32_t bx = 0; bx < row_bytes; ++bx) {
                uint32_t byte_idx = static_cast<uint32_t>(y) * row_bytes + bx;
                uint8_t p0 = planes_[0][byte_idx];
                uint8_t p1 = planes_[1][byte_idx];
                uint8_t p2 = planes_[2][byte_idx];
                uint8_t p3 = planes_[3][byte_idx];
                uint8_t* out = &slot.indexed[static_cast<size_t>(y) * static_cast<size_t>(width_) + bx * 8u];
                for (int bit = 7; bit >= 0; --bit) {
                    out[7 - bit] = static_cast<uint8_t>(((p0 >> bit) & 1u) |
                                                        (((p1 >> bit) & 1u) << 1) |
                                                        (((p2 >> bit) & 1u) << 2) |
                                                        (((p3 >> bit) & 1u) << 3));
                }
            }
        }
    } else if (mode_kind_ == VideoModeKind::Vesa640x480 || mode_kind_ == VideoModeKind::Vesa800x600) {
        const uint64_t start_off = static_cast<uint64_t>(pan_y_) * static_cast<uint64_t>(width_) + pan_x_;
        if (start_off <= vesa_lfb_.size() && px_count <= vesa_lfb_.size() - start_off) {
            std::memcpy(slot.indexed.data(), vesa_lfb_.data() + start_off, px_count);
        } else {
            for (size_t i = 0; i < px_count; ++i) {
                slot.indexed[i] = (start_off + i < vesa_lfb_.size())
                                      ? vesa_lfb_[static_cast<size_t>(start_off + i)]
                                      : 0u;
            }
        }
    } else {
        const size_t n = std::min(px_count, indexed_fb_.size());
        if (n > 0) std::memcpy(slot.indexed.data(), indexed_fb_.data(), n);
        if (n < px_count) std::memset(slot.indexed.data() + n, 0, px_count - n);
    }

    dirty_ = false;
    palette_dirty_ = false;
    latest_slot_.store(next, std::memory_order_release);
    published_seq_.fetch_add(1u, std::memory_order_release);
}

void HALVideo::PresentBufferCpu(SDL_Renderer* renderer, VideoModeKind /*kind*/, int src_w, int src_h,
                                const uint8_t* src_idx, const uint32_t* pal_rgba, const SDL_Rect& dst_rect) {
    int tex_w = 0, tex_h = 0;
    if (!texture_ || SDL_QueryTexture(texture_, nullptr, nullptr, &tex_w, &tex_h) != 0 ||
        tex_w != src_w || tex_h != src_h) {
        RebuildTexture(renderer, src_w, src_h);
    }
    if (!texture_) return;
    const size_t px_count = static_cast<size_t>(src_w) * static_cast<size_t>(src_h);
    if (rgba_fb_.size() != px_count) rgba_fb_.resize(px_count);
    uint32_t* __restrict dst = rgba_fb_.data();
    size_t i = 0;
    for (; i + 4 <= px_count; i += 4) {
        dst[i + 0] = pal_rgba[src_idx[i + 0]];
        dst[i + 1] = pal_rgba[src_idx[i + 1]];
        dst[i + 2] = pal_rgba[src_idx[i + 2]];
        dst[i + 3] = pal_rgba[src_idx[i + 3]];
    }
    for (; i < px_count; ++i) {
        dst[i] = pal_rgba[src_idx[i]];
    }
    if (__builtin_expect(wheel_enabled_.load(std::memory_order_relaxed) &&
                         wheel_visible_.load(std::memory_order_relaxed), 0)) {
        cockpit_wheel_.RenderCpuToRgba(rgba_fb_.data(), src_w, src_h,
                                       wheel_angle_deg_.load(std::memory_order_relaxed));
    }
    if (SDL_UpdateTexture(texture_, nullptr, rgba_fb_.data(), src_w * 4) != 0) {
        RebuildTexture(renderer, src_w, src_h);
        if (texture_) {
            SDL_UpdateTexture(texture_, nullptr, rgba_fb_.data(), src_w * 4);
        }
    }
    if (texture_) {
        SDL_RenderCopy(renderer, texture_, nullptr, &dst_rect);
    }
}

bool HALVideo::PresentLatestAsync(SDL_Renderer* renderer, int dst_w, int dst_h) {
    if (!renderer) return false;
    const uint64_t seq = published_seq_.load(std::memory_order_acquire);
    int slot_idx = latest_slot_.load(std::memory_order_acquire);
    if (slot_idx < 0 || slot_idx >= 3) return false;

    // Claim slot with release-acquire handshake so producer cannot pick it while we upload
    reading_slot_.store(slot_idx, std::memory_order_seq_cst);
    const int confirm_idx = latest_slot_.load(std::memory_order_seq_cst);
    if (confirm_idx != slot_idx && confirm_idx >= 0 && confirm_idx < 3) {
        slot_idx = confirm_idx;
        reading_slot_.store(slot_idx, std::memory_order_seq_cst);
    }

    const PresentSlot& slot = present_ring_[slot_idx];
    const SDL_Rect dst_rect = ComputeDstRect(slot.mode_kind, slot.width, slot.height, dst_w, dst_h);
    const bool new_frame = (seq != presented_seq_);
    (void)new_frame;

    bool presented_gl = false;
#ifdef __ANDROID__
    presented_gl = PresentBufferGles(renderer, slot.width, slot.height,
                                     slot.indexed.data(), slot.palette_rgba.data(),
                                     new_frame, new_frame, dst_rect, dst_h);
#endif
    if (!presented_gl) {
        PresentBufferCpu(renderer, slot.mode_kind, slot.width, slot.height,
                         slot.indexed.data(), slot.palette_rgba.data(), dst_rect);
    }

    presented_seq_ = seq;
    reading_slot_.store(-1, std::memory_order_release);
    return true;
}

void HALVideo::Present(SDL_Renderer* renderer, int dst_w, int dst_h) {
    if (!renderer) return;
    const SDL_Rect dst_rect = ComputeDstRect(mode_kind_, width_, height_, dst_w, dst_h);

#ifdef __ANDROID__
    // Fast-path: offload 8-bit indexed palette -> RGBA conversion directly to Mali-G52 / OpenGL ES 2.0 GPU!
    // Uploads only 1 byte/pixel (307 KB for 640x480 instead of 1.23 MB RGBA8888) and 0 CPU conversion.
    if (PresentGles(renderer, dst_rect, dst_h)) {
        return;
    }
#endif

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
            const uint64_t start_off = static_cast<uint64_t>(pan_y_) * static_cast<uint64_t>(width_) + pan_x_;
            const uint32_t* __restrict pal = palette_rgba_.data();
            uint32_t* __restrict dst = rgba_fb_.data();
            if (start_off <= vesa_lfb_.size() && px_count <= vesa_lfb_.size() - start_off) {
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
                    uint8_t idx = (start_off + i < vesa_lfb_.size()) ? vesa_lfb_[static_cast<size_t>(start_off + i)] : 0;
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

        if (__builtin_expect(wheel_enabled_.load(std::memory_order_relaxed) &&
                             wheel_visible_.load(std::memory_order_relaxed), 0)) {
            cockpit_wheel_.RenderCpuToRgba(rgba_fb_.data(), width_, height_,
                                           wheel_angle_deg_.load(std::memory_order_relaxed));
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
        SDL_RenderCopy(renderer, texture_, nullptr, &dst_rect);
    }
}

} // namespace gp2::hal
