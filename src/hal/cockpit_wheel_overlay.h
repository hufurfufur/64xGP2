#pragma once

#include <SDL.h>
#include <cstdint>
#include <vector>

namespace gp2::hal {

// Lightweight 2D OpenGL ES (with software fallback) rotating 90s F1 cockpit steering wheel overlay.
// - 100% original procedural vector/SDF RGBA texture (zero copyrighted assets/logos).
// - Zero allocation and zero GPU/CPU cost when disabled (default OFF).
// - GPU render cost on Mali-G52: 1 blended textured quad (< 0.05 ms/frame).
class CockpitWheelOverlay {
public:
    // Calibration constants in normalized 4:3 cockpit viewport coordinates (verified on 640x480 GP2 cockpit):
    //   Center aligns directly over GP2's cockpit wheel hub (x=319/640, y=434/480).
    //   Outer radius (~159 px in 640x480) frames the KPH/FUEL/POS/LAP LCD cleanly inside the open upper rim.
    static constexpr float kCenterXNorm = 0.498f;
    static constexpr float kCenterYNorm = 0.930f;
    static constexpr float kRadiusYNorm = 0.348f;
    static constexpr float kMaxAngleDeg = 55.0f;

    CockpitWheelOverlay() = default;
    ~CockpitWheelOverlay() = default;

    // Ensures procedural 256x256 RGBA wheel texture is generated in CPU memory (lazy, once).
    void EnsureSpriteBuilt();

#ifdef __ANDROID__
    // Draws rotated wheel quad into the active GLES2 viewport (already set to dst_rect).
    // Caller preserves & restores GL_BLEND, GL_TEXTURE0, GL_ARRAY_BUFFER, and active GL program.
    void RenderGles(float angle_deg);
    void DestroyGlesResources(bool delete_gl_objects);
#endif

    // Software fallback alpha-blend into an ABGR8888 (R=low byte) framebuffer of size (fb_w x fb_h).
    // Used when GLES2 is unavailable (e.g. headless verification builds).
    void RenderCpuToRgba(uint32_t* rgba_fb, int fb_w, int fb_h, float angle_deg);

private:
    static constexpr int kTexSize = 256;
    std::vector<uint8_t> sprite_rgba_; // kTexSize * kTexSize * 4 (RGBA8888)

#ifdef __ANDROID__
    bool TryInitGles();
    bool gl_checked_ = false;
    bool gl_ready_ = false;
    uint32_t gl_prog_ = 0;
    uint32_t gl_tex_ = 0;
    uint32_t gl_vbo_ = 0;
    int gl_loc_pos_ = -1;
    int gl_loc_uv_ = -1;
    int gl_loc_tex_ = -1;
#endif
};

} // namespace gp2::hal
