#pragma once

#include "hal_audio.h"
#include "hal_interface.h"
#include "hal_video.h"
#include "../byoa/byoa_loader.h"
#include "../recomp/x86_cpu.h"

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

    // Input & timer state
    std::mutex input_mutex_;
    std::deque<KeyEvent> key_queue_;
    std::deque<uint8_t> kbd_scancode_queue_;
    VirtualTouchState touch_{};
    int last_mouse_x_ = 320;
    int last_mouse_y_ = 240;
    uint16_t last_mouse_buttons_ = 0;
    uint16_t mouse_cb_mask_ = 0;
    uint16_t mouse_cb_cs_ = 0;
    uint32_t mouse_cb_eip_ = 0;
    bool in_mouse_cb_ = false;
    uint32_t pit_ticks_ = 0;
    uint32_t pit_reload_ = 65536;
    uint16_t pit_latch_ = 0;
    bool pit_latch_hi_ = false;
    bool pit_write_hi_ = false;
    uint8_t pit_write_lo_ = 0;
    uint64_t next_irq0_cycle_ = 0;
    uint8_t kbd_last_scancode_ = 0;
    std::string current_dos_dir_;

    // Sound Blaster DSP emulation state (for HMI SOS hmidrv.386)
    std::deque<uint8_t> sb_read_queue_;
    uint8_t sb_reset_state_ = 0;
    uint8_t sb_mixer_index_ = 0;
    uint8_t sb_mixer_regs_[256]{};
    uint8_t sb_cmd_ = 0;
    int sb_cmd_params_left_ = 0;
};

} // namespace gp2::hal
