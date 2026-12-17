#pragma once

#include <cstdint>

namespace gp2::recomp {
struct X86CPUState;
}

namespace gp2::platform {

struct CrashRuntimeState {
    uint16_t video_mode = 0x03;
    int video_w = 640;
    int video_h = 480;
    bool in_race = false;
    bool gles_active = false;
    uint64_t frame_count = 0;
};

// Configure writable crash log destinations and static device metadata (call before game loop).
void ConfigureCrashLogger(const char* primary_path,
                          const char* secondary_path,
                          const char* device_info);

// Install POSIX fatal signal handlers (SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE). Safe to call multiple times.
void InstallNativeCrashHandlers();

// Update lightweight per-frame state & renderer/GL strings for crash diagnostics (lock-free, zero alloc).
void UpdateCrashRuntimeState(const CrashRuntimeState& state,
                             const gp2::recomp::X86CPUState* cpu_ptr,
                             const char* renderer_name,
                             const char* gl_info);

// Clear active CPU pointer on clean shutdown.
void ClearCrashCpuPointer();

} // namespace gp2::platform
