#pragma once

#include "hal_audio.h"
#include "hal_interface.h"
#include "hal_video.h"
#include "../byoa/byoa_loader.h"
#include "../recomp/x86_cpu.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace gp2::hal {

struct VirtualTouchState {
    float steer = 0.0f;    // -1.0 (left) .. +1.0 (right)
    bool throttle = false;
    bool brake = false;
    bool gear_up = false;
    bool gear_down = false;
    int mouse_x = 320;
    int mouse_y = 240;
    uint16_t mouse_buttons = 0;
};

struct KeyEvent {
    uint8_t ascii = 0;
    uint8_t scancode = 0;
};

class HALDosDpmi : public HALInterface {
public:
    bool Initialize(const gp2::byoa::BYOALoader& byoa, HALVideo* video, HALAudio* audio);
    void Shutdown();

    void OnInterrupt(uint8_t vector, gp2::recomp::X86CPUState& cpu) override;
    uint32_t PortIn(uint16_t port, int width_bytes) override;
    void PortOut(uint16_t port, uint32_t value, int width_bytes) override;
    void OnVideoMemoryWrite(uint32_t guest_addr, uint32_t size) override;
    void OnFrameTick(gp2::recomp::X86CPUState& cpu) override;
    void OnStepTick(gp2::recomp::X86CPUState& cpu) override;
    uint32_t ResolveSelectorBase(uint16_t selector) const override;

    void PushKey(uint8_t ascii, uint8_t scancode);
    void PushRawCameraKey(uint8_t scancode);
    void SetKeyState(uint8_t ascii, uint8_t scancode, bool pressed);
    void SetDrivingControls(float steer, bool throttle, bool brake, bool gear_up, bool gear_down);
    bool IsInGp2RaceMode(const gp2::recomp::X86CPUState& cpu) const;
    uint64_t rendered_frame_count() const { return rendered_frame_count_; }
    VirtualTouchState& touch_state() { return touch_; }

private:
    void HandleInt10(gp2::recomp::X86CPUState& cpu, uint16_t rm_es = 0, uint16_t rm_di = 0);
    void HandleInt11(gp2::recomp::X86CPUState& cpu);
    void HandleInt12(gp2::recomp::X86CPUState& cpu);
    void HandleInt15(gp2::recomp::X86CPUState& cpu);
    void HandleInt16(gp2::recomp::X86CPUState& cpu);
    void HandleInt1A(gp2::recomp::X86CPUState& cpu);
    void HandleInt21(gp2::recomp::X86CPUState& cpu);
    void HandleInt2F(gp2::recomp::X86CPUState& cpu);
    void HandleInt31(gp2::recomp::X86CPUState& cpu);
    void HandleInt33(gp2::recomp::X86CPUState& cpu);

    void FireProtectedIrq(uint8_t vector, gp2::recomp::X86CPUState& cpu);
    void DispatchMouseCallback(gp2::recomp::X86CPUState& cpu);
    void AdvanceSoundBlasterDma(gp2::recomp::X86CPUState& cpu,
                                std::chrono::steady_clock::time_point now);
    void ProcessDeferredKeyReleases(std::chrono::steady_clock::time_point now);
    void SyncHeldKeysToGuest(gp2::recomp::X86CPUState& cpu);
    uint16_t ComputePit2Remaining(std::chrono::steady_clock::time_point now, bool& out_expired) const;
    static bool NeedsMinHoldScancode(uint8_t sc);
    static constexpr uint32_t DefaultIvtStubAddr(uint8_t vec) { return 0x00000800u + static_cast<uint32_t>(vec) * 8u; }

    uint32_t AllocGuestLinear(uint32_t size);
    std::string ReadGuestCString(const gp2::recomp::X86CPUState& cpu, uint32_t addr);
    void WriteGuestString(gp2::recomp::X86CPUState& cpu, uint32_t addr, const std::string& s);

    const gp2::byoa::BYOALoader* byoa_ = nullptr;
    HALVideo* video_ = nullptr;
    HALAudio* audio_ = nullptr;

    // Guest linear heap allocator (starts at 8 MB inside 32 MB guest arena)
    uint32_t heap_cursor_ = 0x00800000u;
    uint32_t dos_low_cursor_ = 0x00020000u; // Low conventional memory for DPMI real-mode buffers
    uint32_t dta_addr_ = 0x00001080u;

    // Open DOS file handles (handle >= 5)
    int next_handle_ = 5;
    std::unordered_map<int, std::FILE*> open_files_;

    // DPMI descriptors & interrupt vectors
    uint16_t next_selector_ = 0x0100u;
    std::unordered_map<uint16_t, uint32_t> selector_bases_;
    std::unordered_map<uint8_t, std::pair<uint16_t, uint32_t>> prot_ivect_;
    std::unordered_map<uint8_t, std::pair<uint16_t, uint16_t>> real_ivect_;

    // FindFirst/FindNext state
    std::vector<std::string> find_results_;
    size_t find_index_ = 0;

    // Input & minimum key-hold state (>= 115ms for D-pad, ENTER, BACK/ESC so GP2 ~16Hz poll never drops taps)
    struct KeyHoldState {
        bool physical_down = false;
        bool virtual_down = false;
        std::chrono::steady_clock::time_point min_release_time{};
    };
    std::mutex input_mutex_;
    std::atomic<bool> has_pending_keys_{false};
    std::atomic<bool> has_deferred_releases_{false};
    std::array<KeyHoldState, 128> key_holds_{};
    std::deque<KeyEvent> key_queue_;
    std::deque<uint8_t> kbd_scancode_queue_;
    struct PendingKeyState {
        uint8_t scancode = 0;
        bool pressed = false;
        bool allow_menu_latch = true;
    };
    std::deque<PendingKeyState> key_state_queue_;

    // Resolved driving control state (cleanly isolated from menu/pit latches and camera arrows)
    bool drv_steer_left_ = false;
    bool drv_steer_right_ = false;
    bool drv_throttle_ = false;
    bool drv_brake_ = false;
    bool drv_gear_up_ = false;
    bool drv_gear_down_ = false;
    bool drv_gear_up_phys_ = false;
    bool drv_gear_down_phys_ = false;
    std::chrono::steady_clock::time_point drv_gear_up_min_rel_{};
    std::chrono::steady_clock::time_point drv_gear_down_min_rel_{};
    bool drv_dirty_ = false;
    bool drv_any_active_ = false;

    // Analog Gameport 0x201 axis discharge counters
    int joy_x_ticks_ = 0;
    int joy_y_ticks_ = 0;
    VirtualTouchState touch_{};
    int last_mouse_x_ = 320;
    int last_mouse_y_ = 240;
    uint16_t last_mouse_buttons_ = 0;
    uint16_t mouse_cb_mask_ = 0;
    uint16_t mouse_cb_cs_ = 0;
    uint32_t mouse_cb_eip_ = 0;
    uint32_t gp2_cursor_x_addr_ = 0;
    uint32_t gp2_cursor_y_addr_ = 0;
    uint32_t gp2_prev_si_addr_ = 0;
    uint32_t gp2_prev_di_addr_ = 0;
    bool in_mouse_cb_ = false;

    // PIT Channel 0 & Channel 2 (GP2 uses PIT0 @ 64Hz + PIT2 one-shot for sub-tick timing)
    uint32_t pit_ticks_ = 0;
    uint32_t pit_reload_ = 65536;
    uint16_t pit_latch_ = 0;
    bool pit_latch_hi_ = false;
    bool pit_write_hi_ = false;
    uint8_t pit_write_lo_ = 0;

    uint32_t pit2_reload_ = 0x48D2u;
    uint16_t pit2_latch_ = 0;
    bool pit2_latch_hi_ = false;
    bool pit2_write_hi_ = false;
    uint8_t pit2_write_lo_ = 0;
    bool pit2_gate_ = false;
    uint8_t port61_ctrl_ = 0;
    std::chrono::steady_clock::time_point pit2_armed_time_{};

    uint64_t last_irq0_cycle_ = 0;
    uint64_t next_irq0_cycle_ = 0;
    uint32_t step_tick_div_ = 0;
    uint32_t irq0_since_vga_frame_ = 0;
    uint32_t vga_frame_bytes_ = 0;
    uint64_t rendered_frame_count_ = 0;
    bool in_race_cached_ = false;
    bool prev_in_race_ = false;
    bool left_race_for_menu_ = false;
    bool auto_unpause_armed_ = false;
    uint32_t auto_unpause_vga_frames_ = 0;
    uint32_t auto_unpause_attempts_ = 0;
    std::chrono::steady_clock::time_point auto_unpause_at_{};
    std::chrono::steady_clock::time_point last_irq0_time_{};
    std::chrono::steady_clock::time_point last_vga_frame_time_{};
    uint8_t kbd_last_scancode_ = 0;
    std::string current_dos_dir_;

    // 8237 DMA controller (channels 0..3) + Sound Blaster Pro/16 DSP state
    uint16_t dma_base_addr_[4]{};
    uint16_t dma_base_count_[4]{};
    uint8_t dma_page_[4]{};
    uint8_t dma_mode_[4]{};
    uint8_t dma_mask_ = 0x0Fu;
    bool dma_flipflop_ = false;
    uint32_t dma_pos_ = 0;

    std::deque<uint8_t> sb_read_queue_;
    uint8_t sb_reset_state_ = 0;
    uint8_t sb_mixer_index_ = 0;
    uint8_t sb_mixer_regs_[256]{};
    uint8_t sb_cmd_ = 0;
    int sb_cmd_params_left_ = 0;
    uint8_t sb_cmd_params_[4]{};
    int sb_cmd_param_idx_ = 0;
    uint32_t sb_byte_rate_ = 22050;
    uint32_t sb_block_size_ = 4096;
    uint32_t sb_block_progress_ = 0;
    bool sb_dma_active_ = false;
    bool sb_dma_autoinit_ = false;
    bool sb_dma_16bit_ = false;
    bool sb_dma_stereo_ = false;
    bool sb_direct_rate_ = false;
    bool sb_irq_pending_ = false;
    uint64_t last_dma_cycle_ = 0;
    std::chrono::steady_clock::time_point last_dma_time_{};
};

} // namespace gp2::hal
