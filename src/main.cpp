#include "engine/gp2_engine.h"
#include "platform/crash_logger.h"

#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>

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
std::atomic<gp2::engine::GP2Engine*> g_engine_ptr{nullptr};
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
Java_com_gp2recomp_android_GP2SDLActivity_nativeSetKeyState(JNIEnv* /*env*/, jobject /*thiz*/,
                                                            jint ascii, jint scancode,
                                                            jboolean pressed) {
    if (auto* eng = g_engine_ptr.load()) {
        eng->hal().SetKeyState(static_cast<uint8_t>(ascii), static_cast<uint8_t>(scancode),
                               pressed == JNI_TRUE);
    }
}

JNIEXPORT jboolean JNICALL
Java_com_gp2recomp_android_GP2SDLActivity_nativeIsInRaceMode(JNIEnv* /*env*/, jobject /*thiz*/) {
    if (auto* eng = g_engine_ptr.load()) {
        return eng->is_in_race_mode() ? JNI_TRUE : JNI_FALSE;
    }
    return JNI_FALSE;
}

} // extern "C"
#endif

int main(int argc, char* argv[]) {
    gp2::platform::InstallNativeCrashHandlers();
    // Crisp nearest-neighbor scaling (eliminates blurry bilinear filtering on 320x200 VGA)
    SDL_SetHint("SDL_RENDER_SCALE_QUALITY", "0");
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

    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }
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

    g_engine_ptr.store(&engine);
    GP2_LOG("Booted BYOA image: entry=0x%08X objects=%zu fixups=%u",
            engine.image().entry_linear_eip,
            engine.image().objects.size(),
            engine.image().fixups.total_sites);

    bool running = true;
    uint64_t frame_counter = 0;
    while (running && engine.is_running()) {
        gp2::platform::CrashRuntimeState cstate{};
        cstate.video_mode = engine.video().current_mode();
        cstate.video_w = engine.video().width();
        cstate.video_h = engine.video().height();
        cstate.in_race = engine.is_in_race_mode();
        cstate.gles_active = engine.video().is_gles_active();
        cstate.frame_count = frame_counter++;
        gp2::platform::UpdateCrashRuntimeState(cstate, &engine.runtime().cpu(),
                                               renderer_name, engine.video().gl_info());

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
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
                engine.hal().touch_state().mouse_x = gx;
                engine.hal().touch_state().mouse_y = gy;
                if (ev.type == SDL_FINGERDOWN) {
                    engine.hal().touch_state().mouse_buttons |= 1u;
                } else if (ev.type == SDL_FINGERUP) {
                    engine.hal().touch_state().mouse_buttons &= ~1u;
                }
            } else if (ev.type == SDL_MOUSEMOTION) {
                int w = 1920, h = 1080;
                SDL_GetWindowSize(window, &w, &h);
                MapWindowToGameCoords(ev.motion.x, ev.motion.y, w, h,
                                      engine.hal().touch_state().mouse_x,
                                      engine.hal().touch_state().mouse_y);
            } else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
                int w = 1920, h = 1080;
                SDL_GetWindowSize(window, &w, &h);
                MapWindowToGameCoords(ev.button.x, ev.button.y, w, h,
                                      engine.hal().touch_state().mouse_x,
                                      engine.hal().touch_state().mouse_y);
                uint16_t mask = (ev.button.button == SDL_BUTTON_LEFT) ? 1u : 2u;
                if (ev.type == SDL_MOUSEBUTTONDOWN) engine.hal().touch_state().mouse_buttons |= mask;
                else engine.hal().touch_state().mouse_buttons &= ~mask;
            }
        }

        engine.hal().SetDrivingControls(
            g_touch_steer.load(),
            g_touch_throttle.load(),
            g_touch_brake.load(),
            g_touch_gear_up.load(),
            g_touch_gear_down.load());

        int win_w = 1280, win_h = 720;
        SDL_GetRendererOutputSize(renderer, &win_w, &win_h);
        if (!engine.StepFrame(renderer, win_w, win_h)) {
            running = false;
        }
    }

    gp2::platform::ClearCrashCpuPointer();
    g_engine_ptr.store(nullptr);
    engine.Shutdown();
    if (renderer) SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
