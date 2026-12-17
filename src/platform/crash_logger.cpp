#include "crash_logger.h"
#include "../recomp/x86_cpu.h"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <unwind.h>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace gp2::platform {
namespace {

constexpr size_t kPathCap = 512;
constexpr size_t kInfoCap = 256;
constexpr size_t kBufCap  = 4096;
constexpr int    kMaxFrames = 20;

char g_primary_path[kPathCap]{};
char g_secondary_path[kPathCap]{};
char g_device_info[kInfoCap]{};
char g_renderer_name[64]{};
char g_gl_info[kInfoCap]{};

std::atomic<uint16_t> g_video_mode{0x03};
std::atomic<int> g_video_w{640};
std::atomic<int> g_video_h{480};
std::atomic<bool> g_in_race{false};
std::atomic<bool> g_gles_active{false};
std::atomic<uint64_t> g_frame_count{0};
std::atomic<const gp2::recomp::X86CPUState*> g_cpu_ptr{nullptr};
std::atomic<bool> g_handlers_installed{false};
std::atomic<bool> g_in_signal_handler{false};

void CopyTrunc(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1 < cap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

struct AsyncBuf {
    char data[kBufCap];
    size_t len = 0;

    void Clear() { len = 0; }

    void AppendChar(char c) {
        if (len + 1 < kBufCap) {
            data[len++] = c;
            data[len] = '\0';
        }
    }

    void AppendStr(const char* s) {
        if (!s) return;
        while (*s && len + 1 < kBufCap) {
            data[len++] = *s++;
        }
        data[len] = '\0';
    }

    void AppendU64(uint64_t v) {
        char tmp[24];
        int n = 0;
        if (v == 0) {
            AppendChar('0');
            return;
        }
        while (v > 0 && n < 23) {
            tmp[n++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        }
        while (n > 0) {
            AppendChar(tmp[--n]);
        }
    }

    void AppendS32(int32_t v) {
        if (v < 0) {
            AppendChar('-');
            uint64_t uv = static_cast<uint64_t>(-(static_cast<int64_t>(v)));
            AppendU64(uv);
        } else {
            AppendU64(static_cast<uint64_t>(v));
        }
    }

    void AppendHex(uint64_t v, int width) {
        static const char kHex[] = "0123456789ABCDEF";
        AppendStr("0x");
        for (int shift = (width - 1) * 4; shift >= 0; shift -= 4) {
            AppendChar(kHex[(v >> shift) & 0xFu]);
        }
    }
};

const char* SignalName(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV (Invalid memory access)";
        case SIGABRT: return "SIGABRT (Abort)";
        case SIGBUS:  return "SIGBUS (Bus/alignment error)";
        case SIGILL:  return "SIGILL (Illegal instruction)";
        case SIGFPE:  return "SIGFPE (Arithmetic exception)";
        default:      return "UNKNOWN_SIGNAL";
    }
}

const char* VideoModeLabel(uint16_t mode) {
    switch (mode) {
        case 0x101: return "High Res SVGA 640x480 (0x101)";
        case 0x100: return "SVGA 640x400 (0x100)";
        case 0x103: return "SVGA 800x600 (0x103)";
        case 0x13:  return "Low Res VGA 320x200 (0x13)";
        case 0x12:  return "VGA Planar 640x480 (0x12)";
        case 0x03:  return "Text Mode (0x03)";
        default:    return "Other Mode";
    }
}

const char* BaseName(const char* path) {
    if (!path) return "?";
    const char* slash = path;
    for (const char* p = path; *p; ++p) {
        if (*p == '/') slash = p + 1;
    }
    return slash;
}

void WriteRawFile(const char* path, const char* buf, size_t len, bool append) {
    if (!path || path[0] == '\0' || !buf || len == 0) return;
    int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
    int fd = ::open(path, flags, 0644);
    if (fd < 0) return;
    size_t written = 0;
    while (written < len) {
        ssize_t n = ::write(fd, buf + written, len - written);
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    ::close(fd);
}

struct UnwindCapture {
    uintptr_t pcs[kMaxFrames];
    int count = 0;
};

_Unwind_Reason_Code UnwindCallback(struct _Unwind_Context* ctx, void* arg) {
    auto* cap = static_cast<UnwindCapture*>(arg);
    if (cap->count >= kMaxFrames) {
        return _URC_END_OF_STACK;
    }
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc != 0) {
        cap->pcs[cap->count++] = pc;
    }
    return _URC_NO_REASON;
}

void CrashSignalHandler(int sig, siginfo_t* info, void* /*ucontext*/) {
    if (g_in_signal_handler.exchange(true, std::memory_order_acq_rel)) {
        ::_exit(128 + sig);
    }

    static AsyncBuf buf;
    buf.Clear();

    buf.AppendStr("=== GP2 Recomp Native Crash Report ===\n");
    buf.AppendStr("Signal: ");
    buf.AppendStr(SignalName(sig));
    buf.AppendStr(" (sig=");
    buf.AppendS32(sig);
    if (info) {
        buf.AppendStr(", code=");
        buf.AppendS32(info->si_code);
        buf.AppendStr(", fault_addr=");
        buf.AppendHex(reinterpret_cast<uintptr_t>(info->si_addr), 16);
    }
    buf.AppendStr(")\n");

    if (g_device_info[0] != '\0') {
        buf.AppendStr("Device: ");
        buf.AppendStr(g_device_info);
        buf.AppendChar('\n');
    }

    const uint16_t mode = g_video_mode.load(std::memory_order_relaxed);
    const int vw = g_video_w.load(std::memory_order_relaxed);
    const int vh = g_video_h.load(std::memory_order_relaxed);
    const bool in_race = g_in_race.load(std::memory_order_relaxed);
    const bool gles = g_gles_active.load(std::memory_order_relaxed);
    const uint64_t frames = g_frame_count.load(std::memory_order_relaxed);

    buf.AppendStr("Mode: ");
    buf.AppendStr(VideoModeLabel(mode));
    buf.AppendStr(" [");
    buf.AppendS32(vw);
    buf.AppendChar('x');
    buf.AppendS32(vh);
    buf.AppendStr("] | State: ");
    buf.AppendStr(in_race ? "IN_RACE (3D)" : "MENU (2D)");
    buf.AppendStr(" | Frame: ");
    buf.AppendU64(frames);
    buf.AppendChar('\n');

    buf.AppendStr("Renderer: ");
    buf.AppendStr(g_renderer_name[0] ? g_renderer_name : "unknown");
    buf.AppendStr(" | PalettePath: ");
    buf.AppendStr(gles ? "GLES2-GPU-Shader" : "CPU-Fallback");
    buf.AppendChar('\n');

    if (g_gl_info[0] != '\0') {
        buf.AppendStr("GL: ");
        buf.AppendStr(g_gl_info);
        buf.AppendChar('\n');
    }

    if (const auto* cpu = g_cpu_ptr.load(std::memory_order_acquire)) {
        buf.AppendStr("Guest x86:\n");
        buf.AppendStr("  EIP="); buf.AppendHex(cpu->eip, 8);
        buf.AppendStr(" ESP="); buf.AppendHex(cpu->regs[4], 8);
        buf.AppendStr(" EBP="); buf.AppendHex(cpu->regs[5], 8);
        buf.AppendStr(" EFLAGS="); buf.AppendHex(cpu->eflags, 8);
        buf.AppendChar('\n');
        buf.AppendStr("  EAX="); buf.AppendHex(cpu->regs[0], 8);
        buf.AppendStr(" EBX="); buf.AppendHex(cpu->regs[3], 8);
        buf.AppendStr(" ECX="); buf.AppendHex(cpu->regs[1], 8);
        buf.AppendStr(" EDX="); buf.AppendHex(cpu->regs[2], 8);
        buf.AppendChar('\n');
        buf.AppendStr("  ESI="); buf.AppendHex(cpu->regs[6], 8);
        buf.AppendStr(" EDI="); buf.AppendHex(cpu->regs[7], 8);
        buf.AppendStr(" cycles="); buf.AppendU64(cpu->cycle_count);
        buf.AppendChar('\n');
    }

    // Flush core crash header to disk FIRST so even if stack unwinding faults, diagnostics are preserved.
    WriteRawFile(g_primary_path, buf.data, buf.len, false);
    WriteRawFile(g_secondary_path, buf.data, buf.len, false);

#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_FATAL, "GP2Recomp", buf.data);
#endif

    // Capture native ARM64 backtrace
    UnwindCapture cap{};
    _Unwind_Backtrace(UnwindCallback, &cap);

    buf.Clear();
    buf.AppendStr("Native Backtrace:\n");
    if (cap.count == 0) {
        buf.AppendStr("  (no unwind frames)\n");
    } else {
        for (int i = 0; i < cap.count; ++i) {
            buf.AppendStr("  #");
            buf.AppendS32(i);
            buf.AppendChar(' ');
            buf.AppendHex(cap.pcs[i], 16);
            Dl_info dli{};
            if (dladdr(reinterpret_cast<const void*>(cap.pcs[i]), &dli) != 0) {
                buf.AppendStr(" (");
                buf.AppendStr(BaseName(dli.dli_fname));
                if (dli.dli_fbase) {
                    uintptr_t base = reinterpret_cast<uintptr_t>(dli.dli_fbase);
                    if (cap.pcs[i] >= base) {
                        buf.AppendChar('+');
                        buf.AppendHex(cap.pcs[i] - base, 8);
                    }
                }
                if (dli.dli_sname) {
                    buf.AppendChar(' ');
                    buf.AppendStr(dli.dli_sname);
                }
                buf.AppendChar(')');
            }
            buf.AppendChar('\n');
        }
    }

    WriteRawFile(g_primary_path, buf.data, buf.len, true);
    WriteRawFile(g_secondary_path, buf.data, buf.len, true);

#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_FATAL, "GP2Recomp", buf.data);
#endif

    // SA_RESETHAND restored SIG_DFL; re-raise so Android cleanly terminates the crashed activity
    std::raise(sig);
    ::_exit(128 + sig);
}

} // namespace

void ConfigureCrashLogger(const char* primary_path,
                          const char* secondary_path,
                          const char* device_info) {
    if (primary_path && primary_path[0] != '\0') {
        CopyTrunc(g_primary_path, kPathCap, primary_path);
    }
    if (secondary_path && secondary_path[0] != '\0') {
        CopyTrunc(g_secondary_path, kPathCap, secondary_path);
    }
    if (device_info && device_info[0] != '\0') {
        CopyTrunc(g_device_info, kInfoCap, device_info);
    }
}

void InstallNativeCrashHandlers() {
    if (g_handlers_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    struct sigaction sa{};
    sa.sa_sigaction = CrashSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;

    static constexpr int kSignals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE};
    for (int sig : kSignals) {
        sigaction(sig, &sa, nullptr);
    }
}

void UpdateCrashRuntimeState(const CrashRuntimeState& state,
                             const gp2::recomp::X86CPUState* cpu_ptr,
                             const char* renderer_name,
                             const char* gl_info) {
    g_video_mode.store(state.video_mode, std::memory_order_relaxed);
    g_video_w.store(state.video_w, std::memory_order_relaxed);
    g_video_h.store(state.video_h, std::memory_order_relaxed);
    g_in_race.store(state.in_race, std::memory_order_relaxed);
    g_gles_active.store(state.gles_active, std::memory_order_relaxed);
    g_frame_count.store(state.frame_count, std::memory_order_relaxed);
    g_cpu_ptr.store(cpu_ptr, std::memory_order_release);
    if (renderer_name && renderer_name[0] != '\0' && g_renderer_name[0] == '\0') {
        CopyTrunc(g_renderer_name, sizeof(g_renderer_name), renderer_name);
    }
    if (gl_info && gl_info[0] != '\0' && g_gl_info[0] == '\0') {
        CopyTrunc(g_gl_info, sizeof(g_gl_info), gl_info);
    }
}

void ClearCrashCpuPointer() {
    g_cpu_ptr.store(nullptr, std::memory_order_release);
}

} // namespace gp2::platform
