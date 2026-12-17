#include "cockpit_wheel_overlay.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef __ANDROID__
#include <GLES2/gl2.h>
#endif

namespace gp2::hal {

namespace {

inline float Clamp01(float v) {
    return (v < 0.0f) ? 0.0f : ((v > 1.0f) ? 1.0f : v);
}

inline float SmoothStep(float e0, float e1, float x) {
    float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline uint32_t Hash2D(int x, int y) {
    uint32_t h = static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

struct RgbaF {
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
};

inline RgbaF BlendOver(const RgbaF& dst, float sr, float sg, float sb, float sa) {
    sa = Clamp01(sa);
    float out_a = sa + dst.a * (1.0f - sa);
    if (out_a <= 1e-5f) return {0.0f, 0.0f, 0.0f, 0.0f};
    float inv = 1.0f / out_a;
    return {
        (sr * sa + dst.r * dst.a * (1.0f - sa)) * inv,
        (sg * sa + dst.g * dst.a * (1.0f - sa)) * inv,
        (sb * sa + dst.b * dst.a * (1.0f - sa)) * inv,
        out_a
    };
}

// Signed distance to a capsule / line segment from (ax, ay) to (bx, by) with radius rad
inline float SdSegment(float px, float py, float ax, float ay, float bx, float by, float rad) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 1e-6f) ? Clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return std::sqrt(dx * dx + dy * dy) - rad;
}

} // namespace

void CockpitWheelOverlay::EnsureSpriteBuilt() {
    if (!sprite_rgba_.empty()) return;
    sprite_rgba_.assign(static_cast<size_t>(kTexSize) * static_cast<size_t>(kTexSize) * 4u, 0u);

    constexpr float kPi = 3.14159265358979323846f;
    const float aa = 2.0f / static_cast<float>(kTexSize);

    for (int py = 0; py < kTexSize; ++py) {
        const float v = (static_cast<float>(py) + 0.5f) / static_cast<float>(kTexSize) * 2.0f - 1.0f; // -1=top, +1=bottom
        for (int px = 0; px < kTexSize; ++px) {
            const float u = (static_cast<float>(px) + 0.5f) / static_cast<float>(kTexSize) * 2.0f - 1.0f; // -1=left, +1=right
            const float r = std::sqrt(u * u + v * v);
            const float grain = (static_cast<float>(Hash2D(px, py) & 0xFFu) / 255.0f - 0.5f) * 0.045f;

            RgbaF col{};

            // ------------------------------------------------------------
            // 1) Retro 90s F1 anodized dark-metal spokes (positioned below
            //    the upper LCD opening so KPH/FUEL/POS/LAP stays unobstructed!)
            // ------------------------------------------------------------
            const float sd_spoke_l = SdSegment(u, v, -0.16f, 0.05f, -0.80f, 0.10f, 0.095f);
            const float sd_spoke_r = SdSegment(u, v,  0.16f, 0.05f,  0.80f, 0.10f, 0.095f);
            const float sd_spoke_b = SdSegment(u, v,  0.00f, 0.14f,  0.00f, 0.84f, 0.115f);
            const float sd_spokes = std::min(sd_spoke_b, std::min(sd_spoke_l, sd_spoke_r));
            if (sd_spokes < aa * 1.5f) {
                const float alpha = 1.0f - SmoothStep(-aa, aa, sd_spokes);
                // Brushed dark charcoal metallic shading + crisp bevel
                const float bevel = SmoothStep(-0.030f, -0.004f, sd_spokes);
                const float top_hi = Clamp01(0.55f - (v - 0.04f) * 1.1f - u * 0.25f);
                float base = 0.13f + 0.08f * top_hi + grain * 0.5f;
                base *= (1.0f - 0.45f * bevel);
                col = BlendOver(col, base * 0.94f, base * 0.98f, base * 1.08f, alpha);
            }

            // ------------------------------------------------------------
            // 2) Ergonomic 90s F1 Matte Suede / Carbon Circular Rim
            //    Inner radius ~0.725 leaves GP2's entire LCD window open.
            // ------------------------------------------------------------
            // Subtle ergonomic 9-and-3 thumb bolsters inside the rim
            const float grip_band = std::exp(-((v - 0.02f) * (v - 0.02f)) / 0.045f) *
                                    SmoothStep(0.50f, 0.80f, std::fabs(u));
            const float r_inner = 0.730f - 0.055f * grip_band;
            const float r_outer = 0.975f;
            const float r_mid = 0.5f * (r_inner + r_outer);
            const float r_half = 0.5f * (r_outer - r_inner);
            const float sd_rim = std::fabs(r - r_mid) - r_half;

            // Soft drop-shadow halo right outside/inside rim for crisp contrast on cockpit
            if (sd_rim >= 0.0f && sd_rim < 0.028f) {
                const float sh_a = (1.0f - SmoothStep(0.0f, 0.028f, sd_rim)) * 0.42f;
                col = BlendOver(col, 0.02f, 0.02f, 0.03f, sh_a);
            }

            if (sd_rim < aa * 1.5f) {
                const float alpha = 1.0f - SmoothStep(-aa, aa, sd_rim);
                // Cylindrical tube profile t in [-1..+1] across rim cross-section
                const float t = std::clamp((r - r_mid) / std::max(r_half, 1e-4f), -1.0f, 1.0f);
                const float nz = std::sqrt(std::max(0.0f, 1.0f - t * t));
                const float nx = (r > 1e-4f) ? (u / r) * t : 0.0f;
                const float ny = (r > 1e-4f) ? (v / r) * t : 0.0f;
                // Soft overhead cockpit directional lighting
                const float diff = Clamp01(nx * (-0.30f) + ny * (-0.52f) + nz * 0.80f);
                const float spec = std::pow(Clamp01(nx * (-0.25f) + ny * (-0.48f) + nz * 0.84f), 8.0f);

                // Matte charcoal suede base + subtle micro-grain + edge darkening
                float sr = 0.075f + 0.135f * diff + 0.045f * spec + grain;
                float sg = 0.080f + 0.142f * diff + 0.048f * spec + grain;
                float sb = 0.092f + 0.158f * diff + 0.056f * spec + grain;

                // Subtle suede grip stitch seam along inner 9-and-3 curves
                const float seam = std::exp(-((t + 0.35f) * (t + 0.35f)) / 0.008f) * grip_band;
                sr *= (1.0f - 0.25f * seam);
                sg *= (1.0f - 0.25f * seam);
                sb *= (1.0f - 0.25f * seam);

                // Thin vibrant crimson 12-o'clock top-center stripe (#D92626)
                if (v < -0.60f) {
                    const float half_w = 0.052f;
                    const float stripe_dist = std::fabs(u) - half_w;
                    if (stripe_dist < aa * 2.5f) {
                        const float smask = 1.0f - SmoothStep(-aa, aa, stripe_dist);
                        // Crisp 1-px dark border flanking the red tape
                        const float border = (1.0f - SmoothStep(aa, aa * 2.5f, std::fabs(stripe_dist))) * 0.45f;
                        sr *= (1.0f - border);
                        sg *= (1.0f - border);
                        sb *= (1.0f - border);
                        const float rr = 0.62f + 0.32f * diff + 0.10f * spec;
                        const float rg = 0.09f + 0.08f * diff + 0.04f * spec;
                        const float rb = 0.09f + 0.08f * diff + 0.04f * spec;
                        sr = sr * (1.0f - smask) + rr * smask;
                        sg = sg * (1.0f - smask) + rg * smask;
                        sb = sb * (1.0f - smask) + rb * smask;
                    }
                }

                // Crisp dark outer/inner rim edge
                const float rim_edge = SmoothStep(0.82f, 0.99f, std::fabs(t));
                sr *= (1.0f - 0.45f * rim_edge);
                sg *= (1.0f - 0.45f * rim_edge);
                sb *= (1.0f - 0.45f * rim_edge);

                col = BlendOver(col, Clamp01(sr), Clamp01(sg), Clamp01(sb), alpha);
            }

            // ------------------------------------------------------------
            // 3) Compact Matte Carbon Central Boss (zero brand logos!)
            // ------------------------------------------------------------
            const float boss_r = std::sqrt(u * u + (v - 0.06f) * (v - 0.06f));
            if (boss_r < 0.215f + aa) {
                const float alpha = 1.0f - SmoothStep(0.215f - aa, 0.215f + aa, boss_r);
                // Outer anodized aluminum collar ring (0.178..0.215)
                if (boss_r >= 0.178f) {
                    const float ring_hi = Clamp01(0.55f - (v - 0.06f) * 1.6f - u * 0.6f);
                    const float c = 0.18f + 0.14f * ring_hi;
                    col = BlendOver(col, c * 0.94f, c * 0.97f, c * 1.06f, alpha);
                } else {
                    // Inner matte carbon cap + subtle weave + thin red motorsport bar
                    const float weave = (((px >> 1) + (py >> 1)) & 1) ? 0.014f : -0.014f;
                    const float cap_hi = Clamp01(0.45f - (v - 0.06f) * 1.2f);
                    float cr = 0.085f + 0.055f * cap_hi + weave;
                    float cg = 0.090f + 0.058f * cap_hi + weave;
                    float cb = 0.105f + 0.068f * cap_hi + weave;
                    // Subtle thin red center indicator bar (no text/brand)
                    if (std::fabs(u) < 0.080f && std::fabs(v - 0.06f) < 0.014f) {
                        cr = 0.78f; cg = 0.14f; cb = 0.14f;
                    }
                    col = BlendOver(col, Clamp01(cr), Clamp01(cg), Clamp01(cb), alpha);
                }

                // 6 symmetrical hex-socket mounting bolts around r = 0.140
                for (int k = 0; k < 6; ++k) {
                    const float a = static_cast<float>(k) * (kPi / 3.0f) + (kPi / 6.0f);
                    const float bx = 0.140f * std::cos(a);
                    const float by = 0.06f + 0.140f * std::sin(a);
                    const float bd = std::sqrt((u - bx) * (u - bx) + (v - by) * (v - by));
                    if (bd < 0.019f + aa) {
                        const float ba = 1.0f - SmoothStep(0.019f - aa, 0.019f + aa, bd);
                        const float bolt = (bd < 0.010f) ? 0.16f : 0.44f;
                        col = BlendOver(col, bolt * 0.95f, bolt * 0.97f, bolt * 1.04f, ba);
                    }
                }
            }

            // ------------------------------------------------------------
            // 4) Retro 90s F1 Spoke Push-Buttons (red / amber / blue / green)
            // ------------------------------------------------------------
            struct BtnDef { float x, y, rad, r, g, b; };
            static constexpr BtnDef kBtns[4] = {
                {-0.52f, 0.09f, 0.044f, 0.86f, 0.16f, 0.16f}, // Left crimson (Pit Limiter)
                {-0.37f, 0.12f, 0.032f, 0.88f, 0.66f, 0.12f}, // Left amber (Radio)
                { 0.52f, 0.09f, 0.044f, 0.16f, 0.46f, 0.86f}, // Right cobalt (Neutral)
                { 0.37f, 0.12f, 0.032f, 0.18f, 0.72f, 0.34f}, // Right green (Confirm)
            };
            for (const auto& b : kBtns) {
                const float bd = std::sqrt((u - b.x) * (u - b.x) + (v - b.y) * (v - b.y));
                if (bd < b.rad + 0.012f + aa) {
                    const float bezel_a = 1.0f - SmoothStep(b.rad + 0.010f - aa, b.rad + 0.010f + aa, bd);
                    col = BlendOver(col, 0.08f, 0.09f, 0.11f, bezel_a);
                    if (bd < b.rad + aa) {
                        const float cap_a = 1.0f - SmoothStep(b.rad - aa, b.rad + aa, bd);
                        const float shade = Clamp01(0.70f - (v - b.y) / b.rad * 0.35f - (u - b.x) / b.rad * 0.20f);
                        col = BlendOver(col, Clamp01(b.r * shade), Clamp01(b.g * shade), Clamp01(b.b * shade), cap_a);
                    }
                }
            }

            const size_t idx = (static_cast<size_t>(py) * static_cast<size_t>(kTexSize) + static_cast<size_t>(px)) * 4u;
            sprite_rgba_[idx + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(col.r * 255.0f + 0.5f), 0, 255));
            sprite_rgba_[idx + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(col.g * 255.0f + 0.5f), 0, 255));
            sprite_rgba_[idx + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(col.b * 255.0f + 0.5f), 0, 255));
            sprite_rgba_[idx + 3] = static_cast<uint8_t>(std::clamp(static_cast<int>(col.a * 255.0f + 0.5f), 0, 255));
        }
    }
}

#ifdef __ANDROID__
bool CockpitWheelOverlay::TryInitGles() {
    if (gl_ready_) {
        if (glIsProgram(gl_prog_) && glIsTexture(gl_tex_) && glIsBuffer(gl_vbo_)) {
            return true;
        }
        DestroyGlesResources(false);
    }
    if (gl_checked_) return false;
    gl_checked_ = true;

    EnsureSpriteBuilt();

    static const char* kVertSrc =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUv;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "  vUv = aUv;\n"
        "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "}\n";
    static const char* kFragSrc =
        "precision mediump float;\n"
        "uniform sampler2D uTex;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "  gl_FragColor = texture2D(uTex, vUv);\n"
        "}\n";

    auto compile = [](GLenum type, const char* src) -> GLuint {
        GLuint sh = glCreateShader(type);
        if (!sh) return 0;
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    };

    GLuint vs = compile(GL_VERTEX_SHADER, kVertSrc);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kFragSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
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
        return false;
    }

    gl_prog_ = prog;
    gl_loc_pos_ = glGetAttribLocation(prog, "aPos");
    gl_loc_uv_ = glGetAttribLocation(prog, "aUv");
    gl_loc_tex_ = glGetUniformLocation(prog, "uTex");
    if (gl_loc_pos_ < 0 || gl_loc_uv_ < 0 || gl_loc_tex_ < 0) {
        DestroyGlesResources(true);
        return false;
    }

    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    gl_vbo_ = vbo;
    glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);
    float dummy[16] = {};
    glBufferData(GL_ARRAY_BUFFER, sizeof(dummy), dummy, GL_STATIC_DRAW);

    GLuint tex = 0;
    glGenTextures(1, &tex);
    gl_tex_ = tex;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gl_tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kTexSize, kTexSize, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, sprite_rgba_.data());

    gl_ready_ = (glGetError() == GL_NO_ERROR);
    if (!gl_ready_) {
        DestroyGlesResources(true);
        return false;
    }
    return true;
}

void CockpitWheelOverlay::DestroyGlesResources(bool delete_gl_objects) {
    if (delete_gl_objects && gl_ready_) {
        if (gl_tex_) { GLuint t = gl_tex_; glDeleteTextures(1, &t); }
        if (gl_vbo_) { GLuint b = gl_vbo_; glDeleteBuffers(1, &b); }
        if (gl_prog_) glDeleteProgram(gl_prog_);
    }
    gl_tex_ = 0;
    gl_vbo_ = 0;
    gl_prog_ = 0;
    gl_loc_pos_ = -1;
    gl_loc_uv_ = -1;
    gl_loc_tex_ = -1;
    gl_ready_ = false;
    gl_checked_ = false;
}

void CockpitWheelOverlay::RenderGles(float angle_deg) {
    if (!TryInitGles()) return;

    // 4:3 viewport NDC coordinates (glViewport is already locked to dst_rect!)
    // Y=+1 is top of cockpit, Y=-1 is bottom of cockpit.
    const float cx_ndc = kCenterXNorm * 2.0f - 1.0f;
    const float cy_ndc = 1.0f - kCenterYNorm * 2.0f;
    const float ry_ndc = kRadiusYNorm * 2.0f;
    const float rx_ndc = ry_ndc * 0.75f; // 3/4 aspect correction -> true circle inside 4:3 dst_rect

    // Positive angle_deg = clockwise right turn; negative = counter-clockwise left turn.
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float rad = std::clamp(angle_deg, -kMaxAngleDeg, kMaxAngleDeg) * kDegToRad;
    const float c = std::cos(rad);
    const float s = std::sin(rad);

    // Local corners (lx, ly) where ly=+1 is top (v=0), ly=-1 is bottom (v=1).
    // Clockwise rotation by rad: x' = x*c + y*s, y' = -x*s + y*c
    const float corners[4][4] = {
        {-1.0f, -1.0f, 0.0f, 1.0f}, // bottom-left
        { 1.0f, -1.0f, 1.0f, 1.0f}, // bottom-right
        {-1.0f,  1.0f, 0.0f, 0.0f}, // top-left
        { 1.0f,  1.0f, 1.0f, 0.0f}, // top-right
    };
    float verts[16];
    for (int i = 0; i < 4; ++i) {
        const float lx = corners[i][0];
        const float ly = corners[i][1];
        const float rx = lx * c + ly * s;
        const float ry = -lx * s + ly * c;
        verts[i * 4 + 0] = cx_ndc + rx * rx_ndc;
        verts[i * 4 + 1] = cy_ndc + ry * ry_ndc;
        verts[i * 4 + 2] = corners[i][2];
        verts[i * 4 + 3] = corners[i][3];
    }

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gl_tex_);

    glUseProgram(gl_prog_);
    glUniform1i(gl_loc_tex_, 0);

    GLint prev_en_pos = 0, prev_en_uv = 0;
    glGetVertexAttribiv(static_cast<GLuint>(gl_loc_pos_), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_en_pos);
    glGetVertexAttribiv(static_cast<GLuint>(gl_loc_uv_), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_en_uv);

    glBindBuffer(GL_ARRAY_BUFFER, gl_vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(static_cast<GLuint>(gl_loc_pos_));
    glEnableVertexAttribArray(static_cast<GLuint>(gl_loc_uv_));
    glVertexAttribPointer(static_cast<GLuint>(gl_loc_pos_), 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(static_cast<GLuint>(gl_loc_uv_), 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    if (!prev_en_pos) glDisableVertexAttribArray(static_cast<GLuint>(gl_loc_pos_));
    if (!prev_en_uv)  glDisableVertexAttribArray(static_cast<GLuint>(gl_loc_uv_));
    glDisable(GL_BLEND);
}
#endif

void CockpitWheelOverlay::RenderCpuToRgba(uint32_t* rgba_fb, int fb_w, int fb_h, float angle_deg) {
    if (!rgba_fb || fb_w <= 0 || fb_h <= 0) return;
    EnsureSpriteBuilt();

    const float cx = kCenterXNorm * static_cast<float>(fb_w);
    const float cy = kCenterYNorm * static_cast<float>(fb_h);
    const float ry = kRadiusYNorm * static_cast<float>(fb_h);
    // Account for non-square pixels in 320x200 (1.2x pixel aspect) vs square pixels in 640x480
    const float rx = ry * (static_cast<float>(fb_w) / static_cast<float>(fb_h)) * 0.75f;
    if (rx <= 1.0f || ry <= 1.0f) return;

    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float rad = std::clamp(angle_deg, -kMaxAngleDeg, kMaxAngleDeg) * kDegToRad;
    const float c = std::cos(rad);
    const float s = std::sin(rad);

    const float bound_x = rx * 1.42f;
    const float bound_y = ry * 1.42f;
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - bound_x)));
    const int x1 = std::min(fb_w - 1, static_cast<int>(std::ceil(cx + bound_x)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - bound_y)));
    const int y1 = std::min(fb_h - 1, static_cast<int>(std::ceil(cy + bound_y)));

    const float inv_rx = 1.0f / rx;
    const float inv_ry = 1.0f / ry;
    const float half_tex = static_cast<float>(kTexSize) * 0.5f;
    const uint8_t* __restrict tex = sprite_rgba_.data();

    for (int y = y0; y <= y1; ++y) {
        const float dy = (static_cast<float>(y) + 0.5f - cy) * inv_ry;
        uint32_t* __restrict row = rgba_fb + static_cast<size_t>(y) * static_cast<size_t>(fb_w);
        for (int x = x0; x <= x1; ++x) {
            const float dx = (static_cast<float>(x) + 0.5f - cx) * inv_rx;
            // Inverse clockwise rotation (in screen Y-down coords: sx = dx*c + dy*s, sy = -dx*s + dy*c)
            const float sx = dx * c + dy * s;
            const float sy = -dx * s + dy * c;
            if (sx < -1.0f || sx > 1.0f || sy < -1.0f || sy > 1.0f) continue;

            const int tx = std::clamp(static_cast<int>((sx + 1.0f) * half_tex), 0, kTexSize - 1);
            const int ty = std::clamp(static_cast<int>((sy + 1.0f) * half_tex), 0, kTexSize - 1);
            const size_t tidx = (static_cast<size_t>(ty) * static_cast<size_t>(kTexSize) + static_cast<size_t>(tx)) * 4u;
            const uint32_t sa = tex[tidx + 3];
            if (sa == 0u) continue;

            const uint32_t sr = tex[tidx + 0];
            const uint32_t sg = tex[tidx + 1];
            const uint32_t sb = tex[tidx + 2];
            if (sa == 255u) {
                row[x] = 0xFF000000u | (sb << 16) | (sg << 8) | sr;
            } else {
                const uint32_t d = row[x];
                const uint32_t dr = d & 0xFFu;
                const uint32_t dg = (d >> 8) & 0xFFu;
                const uint32_t db = (d >> 16) & 0xFFu;
                const uint32_t ia = 255u - sa;
                const uint32_t or_ = (sr * sa + dr * ia + 127u) / 255u;
                const uint32_t og_ = (sg * sa + dg * ia + 127u) / 255u;
                const uint32_t ob_ = (sb * sa + db * ia + 127u) / 255u;
                row[x] = 0xFF000000u | (ob_ << 16) | (og_ << 8) | or_;
            }
        }
    }
}

} // namespace gp2::hal
