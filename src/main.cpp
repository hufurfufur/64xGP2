#include "engine/gp2_engine.h"
#include "platform/cpu_affinity.h"
#include "platform/crash_logger.h"

#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#ifdef __ANDROID__
#include <android/log.h>
#include <jni.h>
#define GP2_LOG(...) __android_log_print(ANDROID_LOG_INFO, "GP2Recomp", __VA_ARGS__)
#else
#include <cstdio>
#define GP2_LOG(...) do { std::printf(__VA_ARGS__); std::printf("\n"); } while (0)
#endif

namespace {

std::atomic<float> g_touch_steer{0.0f};
std::atomic<bool> g_touch_throttle{false};
std::atomic<bool> g_touch_brake{false};
std::atomic<bool> g_touch_gear_up{false};
std::atomic<bool> g_touch_gear_down{false};
std::atomic<bool> g_cockpit_wheel_enabled{false};
std::atomic<int> g_mouse_x{320};
std::atomic<int> g_mouse_y{240};
std::atomic<uint16_t> g_mouse_buttons{0};
std::atomic<bool> g_mouse_dirty{false};
std::atomic<gp2::engine::GP2Engine*> g_engine_ptr{nullptr};
std::atomic<int> g_recomp_cpu_core{-1};
std::mutex g_jni_mutex;
std::string g_jni_byoa_path;

void MapWindowToGameCoords(int win_x, int win_y, int win_w, int win_h, int& out_x, int& out_y) {
    if (win_w <= 0 || win_h <= 0) {
        out_x = 320;
        out_y = 240;
        return;
    }
    const float src_aspect = 4.0f / 3.0f;
    const float dst_aspect = static_cast<float>(win_w) / static_cast<float>(win_h);
    int rx = 0, ry = 0, rw = win_w, rh = win_h;
    if (dst_aspect > src_aspect) {
        rw = static_cast<int>(win_h * src_aspect);
        rx = (win_w - rw) / 2;
    } else {
        rh = static_cast<int>(win_w / src_aspect);
        ry = (win_h - rh) / 2;
    }
    out_x = std::clamp(((win_x - rx) * 640) / (rw > 0 ? rw : 1), 0, 639);
    out_y = std::clamp(((win_y - ry) * 480) / (rh > 0 ? rh : 1), 0, 479);
}

void MapNormalizedToGameCoords(float nx, float ny, int out_w, int out_h, int& out_x, int& out_y) {
    int px = static_cast<int>(nx * static_cast<float>(out_w));
    int py = static_cast<int>(ny * static_cast<float>(out_h));
    MapWindowToGameCoords(px, py, out_w, out_h, out_x, out_y);
}

uint8_t SdlKeyToDosScancode(SDL_Keycode key, uint8_t& out_ascii) {
    out_ascii = 0;
    switch (key) {
        case SDLK_ESCAPE: out_ascii = 27; return 0x01;
        case SDLK_RETURN: out_ascii = 13; return 0x1C;
        case SDLK_SPACE:  out_ascii = ' '; return 0x39;
        case SDLK_UP:     return 0x48;
        case SDLK_DOWN:   return 0x50;
        case SDLK_LEFT:   return 0x4B;
        case SDLK_RIGHT:  return 0x4D;
        case SDLK_a:      out_ascii = 'a'; return 0x1E;
        case SDLK_z:      out_ascii = 'z'; return 0x2C;
        case SDLK_y:      out_ascii = 'y'; return 0x15;
        case SDLK_n:      out_ascii = 'n'; return 0x31;
        default:
            if (key >= SDLK_a && key <= SDLK_z) {
                out_ascii = static_cast<uint8_t>('a' + (key - SDLK_a));
                return 0x1E;
            }
            if (key >= SDLK_0 && key <= SDLK_9) {
                out_ascii = static_cast<uint8_t>('0' + (key - SDLK_0));
                return 0x02;
            }
            return 0;
    }
}

} // namespace

#ifdef __ANDROID__
extern "C" {

JNIEXPORT void JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeSetByoaPath(JNIEnv* env, jobject /*thiz*/, jstring jpath) {
    if (!jpath) return;
    const char* cstr = env->GetStringUTFChars(jpath, nullptr);
    if (cstr) {
        std::lock_guard<std::mutex> lk(g_jni_mutex);
        g_jni_byoa_path = cstr;
        env->ReleaseStringUTFChars(jpath, cstr);
    }
}

JNIEXPORT void JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeSetCrashLogConfig(JNIEnv* env, jobject /*thiz*/,
                                                                  jstring jprimary,
                                                                  jstring jsecondary,
                                                                  jstring jdevice) {
    const char* p = jprimary ? env->GetStringUTFChars(jprimary, nullptr) : nullptr;
    const char* s = jsecondary ? env->GetStringUTFChars(jsecondary, nullptr) : nullptr;
    const char* d = jdevice ? env->GetStringUTFChars(jdevice, nullptr) : nullptr;
    gp2::platform::ConfigureCrashLogger(p, s, d);
    gp2::platform::InstallNativeCrashHandlers();
    if (p) env->ReleaseStringUTFChars(jprimary, p);
    if (s) env->ReleaseStringUTFChars(jsecondary, s);
    if (d) env->ReleaseStringUTFChars(jdevice, d);
}

JNIEXPORT void JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeSetTouchControls(JNIEnv* /*env*/, jobject /*thiz*/,
                                                                 jfloat steer, jboolean throttle,
                                                                 jboolean brake, jboolean gear_up,
                                                                 jboolean gear_down) {
    g_touch_steer.store(steer);
    g_touch_throttle.store(throttle == JNI_TRUE);
    g_touch_brake.store(brake == JNI_TRUE);
    g_touch_gear_up.store(gear_up == JNI_TRUE);
    g_touch_gear_down.store(gear_down == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeSendKey(JNIEnv* /*env*/, jobject /*thiz*/,
                                                        jint ascii, jint scancode) {
    if (auto* eng = g_engine_ptr.load()) {
        eng->hal().PushKey(static_cast<uint8_t>(ascii), static_cast<uint8_t>(scancode));
    }
}

JNIEXPORT void JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeSendCameraKey(JNIEnv* /*env*/, jobject /*thiz*/,
                                                              jint scancode) {
    if (auto* eng = g_engine_ptr.load()) {
        eng->OnCameraSwitched();
        eng->hal().PushRawCameraKey(static_cast<uint8_t>(scancode));
    }
}

JNIEXPORT void JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeSetKeyState(JNIEnv* /*env*/, jobject /*thiz*/,
                                                            jint ascii, jint scancode,
                                                            jboolean pressed) {
    if (auto* eng = g_engine_ptr.load()) {
        eng->hal().SetKeyState(static_cast<uint8_t>(ascii), static_cast<uint8_t>(scancode),
                               pressed == JNI_TRUE);
    }
}

JNIEXPORT void JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeSetCockpitWheelEnabled(JNIEnv* /*env*/, jobject /*thiz*/,
                                                                       jboolean enabled) {
    const bool en = (enabled == JNI_TRUE);
    g_cockpit_wheel_enabled.store(en, std::memory_order_release);
    if (auto* eng = g_engine_ptr.load()) {
        eng->SetCockpitWheelEnabled(en);
    }
}

JNIEXPORT jboolean JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeIsInRaceMode(JNIEnv* /*env*/, jobject /*thiz*/) {
    if (auto* eng = g_engine_ptr.load()) {
        return eng->is_in_race_mode() ? JNI_TRUE : JNI_FALSE;
    }
    return JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeGetPerfOverlayText(JNIEnv* env, jobject /*thiz*/) {
    char buf[96];
    if (auto* eng = g_engine_ptr.load()) {
        const float fps = eng->measured_fps();
        const uint32_t fms = eng->measured_frame_ms();
        const char* raw_tag = eng->video().gles_status_tag();
        const char* tag = (eng->is_parallel_raster_active() && std::strcmp(raw_tag, "GL") == 0)
                              ? "GL2"
                              : raw_tag;
        const int core = g_recomp_cpu_core.load(std::memory_order_relaxed);
        if (core >= 0) {
            std::snprintf(buf, sizeof(buf), "%.1f FPS | %s | C%d | %ums", fps, tag, core, fms);
        } else {
            std::snprintf(buf, sizeof(buf), "%.1f FPS | %s | C? | %ums", fps, tag, fms);
        }
    } else {
        std::snprintf(buf, sizeof(buf), "-- FPS | INIT");
    }
    return env->NewStringUTF(buf);
}

} // extern "C"
#endif

int main(int argc, char* argv[]) {
    gp2::platform::InstallNativeCrashHandlers();
    // Detect big-core topology (e.g. 2x Cortex-A75 on Realme C55 Helio G88):
    //   - Dedicated Recomp Thread -> Big Core #0 (cpu6)
    //   - Main SDL / EGL Present Thread + Parallel Raster Worker -> Big Core #1 (cpu7)
    const auto big_cores = gp2::platform::DetectBigCores();
    const bool dual_big = (big_cores.size() >= 2);
    const auto aff = dual_big ? gp2::platform::PinCurrentThreadToBigCoreSlot(1)
                              : gp2::platform::PinCurrentThreadToBigCores();
    if (aff.pinned_count > 0) {
        GP2_LOG("Big cores detected: %d (primary=C%d, secondary=C%d, max=%d kHz)",
                aff.pinned_count, aff.primary_core, aff.secondary_core, aff.max_freq_khz);
    }
    // Crisp nearest-neighbor scaling (eliminates blurry bilinear filtering on 320x200 VGA)
    SDL_SetHint("SDL_RENDER_SCALE_QUALITY", "0");
    // Disable VSync swap wait so mid-range GPUs/SurfaceFlinger never halve 640x480 FPS
    SDL_SetHint("SDL_RENDER_VSYNC", "0");
#ifdef __ANDROID__
    // Handle raw normalized SDL_FINGER* coordinates directly (immune to Android status bar & DPI)
    // Disable SDL2 synthetic mouse events from touch so touch & mouse paths never collide.
    SDL_SetHint("SDL_TOUCH_MOUSE_EVENTS", "0");
    SDL_SetHint("SDL_MOUSE_TOUCH_EVENTS", "0");
#endif

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0) {
        GP2_LOG("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }

    gp2::engine::EngineConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_jni_mutex);
        cfg.byoa_dir = g_jni_byoa_path;
    }
    if (cfg.byoa_dir.empty() && argc > 1 && argv[1]) {
        cfg.byoa_dir = argv[1];
    }
    if (cfg.byoa_dir.empty()) {
        if (const char* env_dir = std::getenv("GP2_BYOA_DIR")) {
            cfg.byoa_dir = env_dir;
        }
    }
#ifdef __ANDROID__
    if (const char* internal = SDL_AndroidGetInternalStoragePath()) {
        if (cfg.byoa_dir.empty()) {
            cfg.byoa_dir = std::string(internal) + "/byoa_assets";
        }
        cfg.save_dir = std::string(internal) + "/byoa_saves";
    }
#endif
    if (cfg.byoa_dir.empty()) {
        cfg.byoa_dir = ".";
    }
    if (cfg.save_dir.empty()) {
        cfg.save_dir = cfg.byoa_dir;
    }

#ifdef __ANDROID__
    Uint32 win_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_ALLOW_HIGHDPI;
#else
    Uint32 win_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
#endif
    SDL_Window* window = SDL_CreateWindow("Grand Prix 2 (BYOA Static Recomp ARM64)",
                                          SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                          1920, 1080,
                                          win_flags);
    if (!window) {
        GP2_LOG("SDL_CreateWindow failed: %s", SDL_GetError());
        SDL_Quit();
        return 2;
    }

    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }
    SDL_GL_SetSwapInterval(0);
    const char* renderer_name = "unknown";
    SDL_RendererInfo rinfo{};
    if (renderer && SDL_GetRendererInfo(renderer, &rinfo) == 0 && rinfo.name) {
        renderer_name = rinfo.name;
    }

    gp2::engine::GP2Engine engine;
    std::string boot_err;
    if (!engine.Boot(cfg, renderer, boot_err)) {
        GP2_LOG("Engine boot failed: %s", boot_err.c_str());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Grand Prix 2 - BYOA Error",
                                 boot_err.c_str(), window);
        if (renderer) SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 3;
    }

    engine.SetCockpitWheelEnabled(g_cockpit_wheel_enabled.load(std::memory_order_acquire));
    g_engine_ptr.store(&engine);
    GP2_LOG("Booted BYOA image: entry=0x%08X objects=%zu fixups=%u",
            engine.image().entry_linear_eip,
            engine.image().objects.size(),
            engine.image().fixups.total_sites);

    std::atomic<bool> running{true};
    // Publish initial blank/boot frame so async presenter has a valid slot immediately
    engine.video().PublishAsyncFrame();

    // Launch dedicated GP2 Recompilation Thread pinned to Primary Big Core (C6 on Helio G88),
    // completely decoupled from Mali-G52 glTexSubImage2D + eglSwapBuffers presentation!
    std::thread recomp_thread([&]() {
        if (dual_big) {
            gp2::platform::PinCurrentThreadToBigCoreSlot(0);
        } else {
            gp2::platform::PinCurrentThreadToBigCores();
        }
        uint64_t slice_ctr = 0;
        while (running.load(std::memory_order_acquire) && engine.is_running()) {
            if ((slice_ctr & 15u) == 0u) {
                g_recomp_cpu_core.store(gp2::platform::GetCurrentCpuCore(), std::memory_order_relaxed);
                gp2::platform::CrashRuntimeState cstate{};
                cstate.video_mode = engine.video().current_mode();
                cstate.video_w = engine.video().width();
                cstate.video_h = engine.video().height();
                cstate.in_race = engine.is_in_race_mode();
                cstate.gles_active = engine.video().is_gles_active();
                cstate.frame_count = slice_ctr;
                gp2::platform::UpdateCrashRuntimeState(cstate, &engine.runtime().cpu(),
                                                       renderer_name, engine.video().gl_info());
            }
            slice_ctr++;

            if (g_mouse_dirty.exchange(false, std::memory_order_acq_rel)) {
                engine.hal().touch_state().mouse_x = g_mouse_x.load(std::memory_order_relaxed);
                engine.hal().touch_state().mouse_y = g_mouse_y.load(std::memory_order_relaxed);
                engine.hal().touch_state().mouse_buttons = g_mouse_buttons.load(std::memory_order_relaxed);
            }
            engine.hal().SetDrivingControls(
                g_touch_steer.load(std::memory_order_relaxed),
                g_touch_throttle.load(std::memory_order_relaxed),
                g_touch_brake.load(std::memory_order_relaxed),
                g_touch_gear_up.load(std::memory_order_relaxed),
                g_touch_gear_down.load(std::memory_order_relaxed));

            if (!engine.StepRecompOnly()) {
                running.store(false, std::memory_order_release);
                break;
            }
        }
    });

    // Main thread (pinned to Secondary Big Core C7 on Helio G88) exclusively owns SDL events
    // and the Mali-G52 OpenGL ES 2.0 / EGL context for lock-free asynchronous presentation.
    auto last_swap_time = std::chrono::steady_clock::now();
    while (running.load(std::memory_order_acquire) && engine.is_running()) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running.store(false, std::memory_order_release);
            } else if (ev.type == SDL_RENDER_TARGETS_RESET || ev.type == SDL_RENDER_DEVICE_RESET) {
                engine.OnRenderDeviceReset();
            } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
                uint8_t ascii = 0;
                uint8_t sc = SdlKeyToDosScancode(ev.key.keysym.sym, ascii);
                if (sc != 0 || ascii != 0) {
                    engine.hal().SetKeyState(ascii, sc, ev.type == SDL_KEYDOWN);
                }
            } else if (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION || ev.type == SDL_FINGERUP) {
                int out_w = 1920, out_h = 1080;
                SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
                int gx = 320, gy = 240;
                MapNormalizedToGameCoords(ev.tfinger.x, ev.tfinger.y, out_w, out_h, gx, gy);
                g_mouse_x.store(gx, std::memory_order_relaxed);
                g_mouse_y.store(gy, std::memory_order_relaxed);
                uint16_t btns = g_mouse_buttons.load(std::memory_order_relaxed);
                if (ev.type == SDL_FINGERDOWN) btns |= 1u;
                else if (ev.type == SDL_FINGERUP) btns &= ~1u;
                g_mouse_buttons.store(btns, std::memory_order_relaxed);
                g_mouse_dirty.store(true, std::memory_order_release);
            } else if (ev.type == SDL_MOUSEMOTION) {
                int w = 1920, h = 1080;
                SDL_GetWindowSize(window, &w, &h);
                int gx = 320, gy = 240;
                MapWindowToGameCoords(ev.motion.x, ev.motion.y, w, h, gx, gy);
                g_mouse_x.store(gx, std::memory_order_relaxed);
                g_mouse_y.store(gy, std::memory_order_relaxed);
                g_mouse_dirty.store(true, std::memory_order_release);
            } else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
                int w = 1920, h = 1080;
                SDL_GetWindowSize(window, &w, &h);
                int gx = 320, gy = 240;
                MapWindowToGameCoords(ev.button.x, ev.button.y, w, h, gx, gy);
                g_mouse_x.store(gx, std::memory_order_relaxed);
                g_mouse_y.store(gy, std::memory_order_relaxed);
                uint16_t mask = (ev.button.button == SDL_BUTTON_LEFT) ? 1u : 2u;
                uint16_t btns = g_mouse_buttons.load(std::memory_order_relaxed);
                if (ev.type == SDL_MOUSEBUTTONDOWN) btns |= mask;
                else btns &= ~mask;
                g_mouse_buttons.store(btns, std::memory_order_relaxed);
                g_mouse_dirty.store(true, std::memory_order_release);
            }
        }

        const auto now = std::chrono::steady_clock::now();
        const bool keepalive =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_swap_time).count() >= 50;
        if (renderer && (engine.video().HasPendingAsyncFrame() || keepalive)) {
            int win_w = 1280, win_h = 720;
            SDL_GetRendererOutputSize(renderer, &win_w, &win_h);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
            if (engine.video().PresentLatestAsync(renderer, win_w, win_h)) {
                SDL_RenderPresent(renderer);
                last_swap_time = now;
            }
        } else {
            // Yield secondary big core to the Parallel Rasterizer Worker between frame presents!
            SDL_Delay(2);
        }
    }

    running.store(false, std::memory_order_release);
    if (recomp_thread.joinable()) {
        recomp_thread.join();
    }
    gp2::platform::ClearCrashCpuPointer();
    g_engine_ptr.store(nullptr);
    engine.Shutdown();
    if (renderer) SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
