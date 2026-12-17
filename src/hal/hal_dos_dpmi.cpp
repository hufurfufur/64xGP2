#include "hal_dos_dpmi.h"
#include "../recomp/recomp_runtime.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>

namespace gp2::hal {

bool HALDosDpmi::Initialize(const gp2::byoa::BYOALoader& byoa, HALVideo* video, HALAudio* audio) {
    byoa_ = &byoa;
    video_ = video;
    audio_ = audio;
    heap_cursor_ = 0x00800000u;
    dos_low_cursor_ = 0x00020000u;
    dta_addr_ = 0x00001080u;
    next_handle_ = 5;
    next_selector_ = 0x0100u;
    open_files_.clear();
    selector_bases_.clear();
    prot_ivect_.clear();
    real_ivect_.clear();
    key_queue_.clear();
    kbd_scancode_queue_.clear();
    last_mouse_x_ = touch_.mouse_x;
    last_mouse_y_ = touch_.mouse_y;
    last_mouse_buttons_ = touch_.mouse_buttons;
    mouse_cb_mask_ = 0;
    mouse_cb_cs_ = 0;
    mouse_cb_eip_ = 0;
    gp2_cursor_x_addr_ = 0;
    gp2_cursor_y_addr_ = 0;
    gp2_prev_si_addr_ = 0;
    gp2_prev_di_addr_ = 0;
    in_mouse_cb_ = false;
    key_state_queue_.clear();
    key_holds_.fill(KeyHoldState{});
    has_deferred_releases_.store(false, std::memory_order_relaxed);
    drv_steer_left_ = false;
    drv_steer_right_ = false;
    drv_throttle_ = false;
    drv_brake_ = false;
    drv_gear_up_ = false;
    drv_gear_down_ = false;
    drv_gear_up_phys_ = false;
    drv_gear_down_phys_ = false;
    drv_dirty_ = false;
    drv_any_active_ = false;
    joy_x_ticks_ = 0;
    joy_y_ticks_ = 0;
    has_pending_keys_.store(false, std::memory_order_relaxed);
    pit_ticks_ = 0;
    pit_reload_ = 65536;
    pit_latch_ = 0;
    pit_latch_hi_ = false;
    pit_write_hi_ = false;
    pit_write_lo_ = 0;
    pit2_reload_ = 0x48D2u;
    pit2_latch_ = 0;
    pit2_latch_hi_ = false;
    pit2_write_hi_ = false;
    pit2_write_lo_ = 0;
    pit2_gate_ = false;
    port61_ctrl_ = 0;
    pit2_armed_time_ = std::chrono::steady_clock::now();
    last_irq0_cycle_ = 0;
    next_irq0_cycle_ = 10000;
    step_tick_div_ = 0;
    irq0_since_vga_frame_ = 0;
    vga_frame_bytes_ = 0;
    rendered_frame_count_ = 0;
    in_race_cached_ = false;
    prev_in_race_ = false;
    left_race_for_menu_ = false;
    auto_unpause_armed_ = false;
    auto_unpause_vga_frames_ = 0;
    auto_unpause_attempts_ = 0;
    auto_unpause_at_ = std::chrono::steady_clock::now();
    last_irq0_time_ = std::chrono::steady_clock::now();
    last_vga_frame_time_ = last_irq0_time_;
    kbd_last_scancode_ = 0;
    current_dos_dir_.clear();
    std::memset(dma_base_addr_, 0, sizeof(dma_base_addr_));
    std::memset(dma_base_count_, 0, sizeof(dma_base_count_));
    std::memset(dma_page_, 0, sizeof(dma_page_));
    std::memset(dma_mode_, 0, sizeof(dma_mode_));
    dma_mask_ = 0x0Fu;
    dma_flipflop_ = false;
    dma_pos_ = 0;
    sb_read_queue_.clear();
    sb_reset_state_ = 0;
    sb_mixer_index_ = 0;
    std::memset(sb_mixer_regs_, 0, sizeof(sb_mixer_regs_));
    sb_mixer_regs_[0x80] = 0x04; // IRQ 7 (bit 2)
    sb_mixer_regs_[0x81] = 0x22; // DMA 1 & 5
    sb_cmd_ = 0;
    sb_cmd_params_left_ = 0;
    sb_cmd_param_idx_ = 0;
    sb_byte_rate_ = 22050;
    sb_block_size_ = 4096;
    sb_block_progress_ = 0;
    sb_dma_active_ = false;
    sb_dma_autoinit_ = false;
    sb_dma_16bit_ = false;
    sb_dma_stereo_ = false;
    sb_direct_rate_ = false;
    sb_irq_pending_ = false;
    last_dma_cycle_ = 0;
    last_dma_time_ = std::chrono::steady_clock::now();
    return true;
}

void HALDosDpmi::Shutdown() {
    for (auto& [fd, fp] : open_files_) {
        if (fp) std::fclose(fp);
    }
    open_files_.clear();
}

bool HALDosDpmi::NeedsMinHoldScancode(uint8_t sc) {
    // GP2 polls the keyboard at ~16 Hz (~62.5 ms). Hold D-Pad (Up/Down/Left/Right),
    // camera navigation keys (Home/End/PgUp/PgDn/Ins/Del), ENTER (0x1C), BACK/ESC (0x01),
    // PAUSE/'P' (0x19), SPACE (0x39), and cockpit pit-LCD keys for >= 115 ms so short taps never drop.
    return sc == 0x48u || sc == 0x50u || sc == 0x4Bu || sc == 0x4Du ||
           sc == 0x47u || sc == 0x4Fu || sc == 0x49u || sc == 0x51u || sc == 0x52u || sc == 0x53u ||
           sc == 0x1Cu || sc == 0x01u || sc == 0x19u || sc == 0x39u ||
           sc == 0x1Eu || sc == 0x2Cu || sc == 0x33u || sc == 0x34u;
}

void HALDosDpmi::PushKey(uint8_t ascii, uint8_t scancode) {
    SetKeyState(ascii, scancode, true);
    SetKeyState(0, scancode, false);
}

void HALDosDpmi::PushRawCameraKey(uint8_t scancode) {
    // Send pure XT camera scancode (0x4D Cockpit, 0x49 Onboard/T-Cam, 0x51 Chase, 0x4B Trackside TV)
    // held for >= 115 ms WITHOUT triggering Pit-LCD steering/gas mirroring or menu latches.
    constexpr auto kMinCamKeyHold = std::chrono::milliseconds(115);
    const auto now = std::chrono::steady_clock::now();
    const uint8_t sc = static_cast<uint8_t>(scancode & 0x7Fu);
    if (sc == 0) return;

    std::lock_guard<std::mutex> lk(input_mutex_);
    auto& hold = key_holds_[sc];
    hold.physical_down = false;
    hold.min_release_time = now + kMinCamKeyHold;
    if (!hold.virtual_down) {
        hold.virtual_down = true;
        kbd_scancode_queue_.push_back(sc);
        key_state_queue_.push_back(PendingKeyState{sc, true, false});
        kbd_last_scancode_ = sc;
        has_pending_keys_.store(true, std::memory_order_release);
    }
    has_deferred_releases_.store(true, std::memory_order_release);
}

void HALDosDpmi::SetKeyState(uint8_t ascii, uint8_t scancode, bool pressed) {
    constexpr auto kMinMenuKeyHold = std::chrono::milliseconds(115);
    const auto now = std::chrono::steady_clock::now();
    const uint8_t sc = static_cast<uint8_t>(scancode & 0x7Fu);

    auto apply_one = [&](uint8_t a, uint8_t s) {
        if (s == 0) {
            if (pressed && a != 0) key_queue_.push_back(KeyEvent{a, 0});
            return;
        }
        auto& hold = key_holds_[s];
        if (pressed) {
            hold.physical_down = true;
            hold.min_release_time = NeedsMinHoldScancode(s) ? (now + kMinMenuKeyHold) : now;
            if (!hold.virtual_down) {
                hold.virtual_down = true;
                if (a != 0 || s != 0) {
                    key_queue_.push_back(KeyEvent{a, s});
                }
                kbd_scancode_queue_.push_back(s);
                key_state_queue_.push_back(PendingKeyState{s, true, true});
                kbd_last_scancode_ = s;
                has_pending_keys_.store(true, std::memory_order_release);
            }
        } else {
            hold.physical_down = false;
            if (hold.virtual_down) {
                if (NeedsMinHoldScancode(s) && now < hold.min_release_time) {
                    has_deferred_releases_.store(true, std::memory_order_release);
                } else {
                    hold.virtual_down = false;
                    const uint8_t brk = static_cast<uint8_t>(s | 0x80u);
                    kbd_scancode_queue_.push_back(brk);
                    key_state_queue_.push_back(PendingKeyState{s, false, true});
                    kbd_last_scancode_ = brk;
                    has_pending_keys_.store(true, std::memory_order_release);
                }
            }
        }
    };

    std::lock_guard<std::mutex> lk(input_mutex_);
    apply_one(ascii, sc);

    // In 3D cockpit Pit/Garage LCD menu (FUEL / TIRES / LEAVE THE PITS / CAR SETUP),
    // GP2 navigates the steering-wheel LCD with A/Z/,/. and confirms with SPACE (0x39).
    // Mirror D-Pad (0x48/0x50/0x4B/0x4D) and ENTER (0x1C) to those pit-LCD keys while
    // in 3D cockpit mode (and always release if previously mirrored so keys never stick).
    uint8_t pit_sc = 0;
    uint8_t pit_asc = 0;
    switch (sc) {
        case 0x48u: pit_sc = 0x1Eu; pit_asc = 'a'; break; // UP    -> A
        case 0x50u: pit_sc = 0x2Cu; pit_asc = 'z'; break; // DOWN  -> Z
        case 0x4Bu: pit_sc = 0x33u; pit_asc = ','; break; // LEFT  -> ,
        case 0x4Du: pit_sc = 0x34u; pit_asc = '.'; break; // RIGHT -> .
        case 0x1Cu: pit_sc = 0x39u; pit_asc = ' '; break; // ENTER -> SPACE
        default: break;
    }
    if (pit_sc != 0) {
        if (pressed && in_race_cached_) {
            apply_one(pit_asc, pit_sc);
        } else if (!pressed && key_holds_[pit_sc].physical_down) {
            apply_one(0, pit_sc);
        }
    }
}

void HALDosDpmi::ProcessDeferredKeyReleases(std::chrono::steady_clock::time_point now) {
    if (!has_deferred_releases_.load(std::memory_order_acquire)) return;

    std::lock_guard<std::mutex> lk(input_mutex_);
    bool any_still_deferred = false;

    for (uint8_t sc = 1; sc < 128; ++sc) {
        auto& hold = key_holds_[sc];
        if (!hold.physical_down && hold.virtual_down) {
            if (now >= hold.min_release_time) {
                hold.virtual_down = false;
                const uint8_t brk = static_cast<uint8_t>(sc | 0x80u);
                kbd_scancode_queue_.push_back(brk);
                key_state_queue_.push_back(PendingKeyState{sc, false, true});
                kbd_last_scancode_ = brk;
                has_pending_keys_.store(true, std::memory_order_release);
            } else {
                any_still_deferred = true;
            }
        }
    }

    // Also release timed GEAR+ / GEAR- pulses cleanly once their minimum pulse elapses
    if (!drv_gear_up_phys_ && drv_gear_up_) {
        if (now >= drv_gear_up_min_rel_) {
            drv_gear_up_ = false;
            drv_dirty_ = true;
            has_pending_keys_.store(true, std::memory_order_release);
        } else {
            any_still_deferred = true;
        }
    }
    if (!drv_gear_down_phys_ && drv_gear_down_) {
        if (now >= drv_gear_down_min_rel_) {
            drv_gear_down_ = false;
            drv_dirty_ = true;
            has_pending_keys_.store(true, std::memory_order_release);
        } else {
            any_still_deferred = true;
        }
    }

    drv_any_active_ = drv_steer_left_ || drv_steer_right_ || drv_throttle_ ||
                      drv_brake_ || drv_gear_up_ || drv_gear_down_;
    if (!any_still_deferred) {
        has_deferred_releases_.store(false, std::memory_order_relaxed);
    }
}

void HALDosDpmi::SetDrivingControls(float steer, bool throttle, bool brake, bool gear_up, bool gear_down) {
    constexpr auto kMinGearPulse = std::chrono::milliseconds(95);
    const auto now = std::chrono::steady_clock::now();

    touch_.steer = steer;
    touch_.throttle = throttle;
    touch_.brake = brake;
    touch_.gear_up = gear_up;
    touch_.gear_down = gear_down;

    const bool sl = (steer < -0.25f);
    const bool sr = (steer > 0.25f);

    std::lock_guard<std::mutex> lk(input_mutex_);

    bool eff_gu = drv_gear_up_;
    if (gear_up) {
        if (!drv_gear_up_phys_) {
            drv_gear_up_min_rel_ = now + kMinGearPulse;
        }
        drv_gear_up_phys_ = true;
        eff_gu = true;
    } else {
        drv_gear_up_phys_ = false;
        if (drv_gear_up_ && now < drv_gear_up_min_rel_) {
            eff_gu = true;
            has_deferred_releases_.store(true, std::memory_order_release);
        } else {
            eff_gu = false;
        }
    }

    bool eff_gd = drv_gear_down_;
    if (gear_down) {
        if (!drv_gear_down_phys_) {
            drv_gear_down_min_rel_ = now + kMinGearPulse;
        }
        drv_gear_down_phys_ = true;
        eff_gd = true;
    } else {
        drv_gear_down_phys_ = false;
        if (drv_gear_down_ && now < drv_gear_down_min_rel_) {
            eff_gd = true;
            has_deferred_releases_.store(true, std::memory_order_release);
        } else {
            eff_gd = false;
        }
    }

    if (sl != drv_steer_left_ || sr != drv_steer_right_ ||
        throttle != drv_throttle_ || brake != drv_brake_ ||
        eff_gu != drv_gear_up_ || eff_gd != drv_gear_down_) {
        drv_steer_left_ = sl;
        drv_steer_right_ = sr;
        drv_throttle_ = throttle;
        drv_brake_ = brake;
        drv_gear_up_ = eff_gu;
        drv_gear_down_ = eff_gd;
        drv_any_active_ = sl || sr || throttle || brake || eff_gu || eff_gd;
        drv_dirty_ = true;
        has_pending_keys_.store(true, std::memory_order_release);
    }
}

bool HALDosDpmi::IsInGp2RaceMode(const gp2::recomp::X86CPUState& cpu) const {
    auto it15 = real_ivect_.find(0x15);
    if (it15 != real_ivect_.end() && it15->second.first != 0) {
        const uint32_t kb_base = static_cast<uint32_t>(it15->second.first) << 4;
        if (kb_base + 0x12u < cpu.mem_size) {
            // GP2 sets [kb_base + 0x10] = 0x00 upon entering 3D race (both VGA & SVGA)
            // and restores [kb_base + 0x10] = 0xFF upon returning to 2D menus.
            return cpu.read8(kb_base + 0x10u) == 0x00u;
        }
    }
    return video_ && (video_->mode_kind() == VideoModeKind::VgaMode13h);
}

void HALDosDpmi::SyncHeldKeysToGuest(gp2::recomp::X86CPUState& cpu) {
    if (!has_pending_keys_.load(std::memory_order_acquire) && !drv_any_active_) return;
    auto it15 = real_ivect_.find(0x15);
    if (it15 == real_ivect_.end() || it15->second.first == 0) return;

    std::deque<PendingKeyState> batch;
    bool apply_drv = false;
    bool sl = false, sr = false, thr = false, brk = false, gu = false, gd = false;
    {
        std::lock_guard<std::mutex> lk(input_mutex_);
        if (!key_state_queue_.empty()) {
            batch.swap(key_state_queue_);
        }
        if (drv_dirty_ || drv_any_active_) {
            apply_drv = true;
            sl = drv_steer_left_;
            sr = drv_steer_right_;
            thr = drv_throttle_;
            brk = drv_brake_;
            gu = drv_gear_up_;
            gd = drv_gear_down_;
            drv_dirty_ = false;
        }
        if (kbd_scancode_queue_.empty()) {
            has_pending_keys_.store(false, std::memory_order_relaxed);
        }
    }

    const uint32_t kb_base = static_cast<uint32_t>(it15->second.first) << 4;
    auto set_kb_bit = [&](uint8_t sc, bool pressed) {
        const uint32_t byte_addr = kb_base + (sc >> 3);
        const uint8_t bit = static_cast<uint8_t>(1u << (sc & 7));
        uint8_t cur = cpu.read8(byte_addr);
        if (pressed) cur |= bit;
        else cur &= static_cast<uint8_t>(~bit);
        cpu.write8(byte_addr, cur);
    };

    if (apply_drv) {
        // Pure driving controls resolved without arrow-key camera interference or pit/menu latch conflicts:
        //   ',' (0x33) = Steer Left, '.' (0x34) = Steer Right
        //   'A' (0x1E) = Gas (also asserted on GEAR+ when Gear-Throttle Link is on, suppressed on GEAR-)
        //   'Z' (0x2C) = Brake (also asserted on GEAR- when Gear-Throttle Link is on, suppressed on GEAR+)
        //   Space (0x39) = Shift pulse (bitmap ONLY, never written to menu/pit confirmation latch!)
        //   Alt   (0x38) = Shift Down (for when Gear-Throttle Link is turned off)
        set_kb_bit(0x33u, sl && !sr);
        set_kb_bit(0x34u, sr && !sl);
        set_kb_bit(0x1Eu, (thr || gu) && !gd);
        set_kb_bit(0x2Cu, (brk || gd) && !gu);
        set_kb_bit(0x39u, gu || gd);
        set_kb_bit(0x38u, gd);
    }

    for (const auto& ev : batch) {
        const uint8_t sc = ev.scancode & 0x7Fu;
        set_kb_bit(sc, ev.pressed);

        // Mirror GP2 OBJ#2 INT 15h latch for Space(0x39), Enter(0x1C), Esc(0x01) (menu/pit keys only)
        if (ev.allow_menu_latch && (sc == 0x39 || sc == 0x1C || sc == 0x01) &&
            cpu.read8(kb_base + 0x11u) != 0) {
            if (ev.pressed) {
                if (cpu.read8(kb_base + 0x12u) != 0xFFu) {
                    cpu.write8(kb_base + 0x12u, 0xFFu);
                    cpu.write8(kb_base + 0x13u, sc);
                }
            } else {
                if (cpu.read8(kb_base + 0x12u) != 0 && cpu.read8(kb_base + 0x13u) == sc) {
                    cpu.write8(kb_base + 0x14u, 0xFFu);
                }
            }
        }
    }
}

uint32_t HALDosDpmi::ResolveSelectorBase(uint16_t selector) const {
    auto it = selector_bases_.find(selector);
    if (it != selector_bases_.end()) {
        return it->second;
    }
    return 0;
}

uint32_t HALDosDpmi::AllocGuestLinear(uint32_t size) {
    uint32_t aligned = (size + 15u) & ~15u;
    if (heap_cursor_ + aligned > 31u * 1024u * 1024u) {
        return 0;
    }
    uint32_t ptr = heap_cursor_;
    heap_cursor_ += aligned;
    return ptr;
}

std::string HALDosDpmi::ReadGuestCString(const gp2::recomp::X86CPUState& cpu, uint32_t addr) {
    std::string out;
    for (uint32_t i = 0; i < 512; ++i) {
        uint8_t c = cpu.read8(addr + i);
        if (c == 0) break;
        out.push_back(static_cast<char>(c));
    }
    return out;
}

void HALDosDpmi::WriteGuestString(gp2::recomp::X86CPUState& cpu, uint32_t addr, const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        cpu.write8(addr + static_cast<uint32_t>(i), static_cast<uint8_t>(s[i]));
    }
    cpu.write8(addr + static_cast<uint32_t>(s.size()), 0);
}

void HALDosDpmi::OnInterrupt(uint8_t vector, gp2::recomp::X86CPUState& cpu) {
    switch (vector) {
        case 0x10: HandleInt10(cpu); break;
        case 0x11: HandleInt11(cpu); break;
        case 0x12: HandleInt12(cpu); break;
        case 0x15: HandleInt15(cpu); break;
        case 0x16: HandleInt16(cpu); break;
        case 0x1A: HandleInt1A(cpu); break;
        case 0x21: HandleInt21(cpu); break;
        case 0x2F: HandleInt2F(cpu); break;
        case 0x31: HandleInt31(cpu); break;
        case 0x33: HandleInt33(cpu); break;
        default: break;
    }
}

void HALDosDpmi::HandleInt11(gp2::recomp::X86CPUState& cpu) {
    // Equipment list: FPU present (bit 1), VGA/color 80x25 (bits 4-5 = 2), floppy (bit 0)
    cpu.set_reg16(0, 0x0023u);
}

void HALDosDpmi::HandleInt12(gp2::recomp::X86CPUState& cpu) {
    cpu.set_reg16(0, 640u);
}

void HALDosDpmi::HandleInt15(gp2::recomp::X86CPUState& cpu) {
    uint8_t ah = cpu.reg8(4);
    if (ah == 0x88) {
        cpu.set_reg16(0, 0x3C00u); // 15 MB extended memory
        cpu.set_flag(gp2::recomp::FLAG_CF, false);
    } else if (ah == 0x86) {
        cpu.set_flag(gp2::recomp::FLAG_CF, false);
    } else {
        cpu.set_flag(gp2::recomp::FLAG_CF, true);
    }
}

void HALDosDpmi::HandleInt1A(gp2::recomp::X86CPUState& cpu) {
    uint8_t ah = cpu.reg8(4);
    if (ah == 0x00) {
        uint32_t ticks = cpu.read32(0x0000046Cu);
        cpu.set_reg16(1, static_cast<uint16_t>((ticks >> 16) & 0xFFFFu)); // CX
        cpu.set_reg16(2, static_cast<uint16_t>(ticks & 0xFFFFu));         // DX
        cpu.set_reg8(0, 0); // AL = midnight flag
    }
}

void HALDosDpmi::HandleInt10(gp2::recomp::X86CPUState& cpu, uint16_t rm_es, uint16_t rm_di) {
    uint8_t ah = cpu.reg8(4); // AH
    uint16_t ax = cpu.reg16(0);

    auto update_vesa_bank_ptr = [&]() {
        if (video_ &&
            (video_->mode_kind() == VideoModeKind::Vesa640x480 ||
             video_->mode_kind() == VideoModeKind::Vesa800x600)) {
            uint32_t off = static_cast<uint32_t>(video_->vesa_bank()) * 65536u;
            cpu.vesa_bank_ptr = (off + 65536u <= video_->vesa_lfb_size())
                                    ? (video_->vesa_lfb_ptr() + off)
                                    : nullptr;
        } else {
            cpu.vesa_bank_ptr = nullptr;
        }
    };

    if (ah == 0x00) {
        uint8_t mode = cpu.reg8(0) & 0x7Fu;
        if (video_) video_->SetMode(mode);
        update_vesa_bank_ptr();
        cpu.write8(0x00000449u, mode);
        return;
    }
    if (ah == 0x0F) {
        cpu.set_reg8(0, static_cast<uint8_t>(video_ ? (video_->current_mode() & 0xFFu) : 0x03));
        cpu.set_reg8(4, 80); // 80 columns
        cpu.set_reg8(7, 0);  // active page
        return;
    }
    if (ah == 0x10 && cpu.reg8(0) == 0x10 && video_) {
        // Set individual DAC register: BX=index, DH=R, CH=G, CL=B
        video_->OutPort(0x3C8, static_cast<uint8_t>(cpu.reg16(3) & 0xFFu));
        video_->OutPort(0x3C9, cpu.reg8(6)); // DH
        video_->OutPort(0x3C9, cpu.reg8(5)); // CH
        video_->OutPort(0x3C9, cpu.reg8(1)); // CL
        return;
    }
    if (ah == 0x10 && cpu.reg8(0) == 0x12 && video_) {
        // Set block of DAC registers: BX=start, CX=count, ES:DX=palette
        uint16_t start = cpu.reg16(3);
        uint16_t count = cpu.reg16(1);
        uint32_t ptr = cpu.seg_base[0] + cpu.edx();
        for (uint16_t i = 0; i < count; ++i) {
            video_->OutPort(0x3C8, static_cast<uint8_t>((start + i) & 0xFFu));
            video_->OutPort(0x3C9, cpu.read8(ptr + i * 3u + 0u));
            video_->OutPort(0x3C9, cpu.read8(ptr + i * 3u + 1u));
            video_->OutPort(0x3C9, cpu.read8(ptr + i * 3u + 2u));
        }
        return;
    }
    if (ah == 0x12 && cpu.reg8(3) == 0x10) {
        // Alternate select: get EGA/VGA info
        cpu.set_reg8(7, 0);    // BH = 0 (color)
        cpu.set_reg8(3, 3);    // BL = 3 (256 KB VRAM)
        cpu.set_reg16(1, 0x0009u);
        return;
    }
    if (ax == 0x1A00) {
        // Get display combination code -> VGA color
        cpu.set_reg8(0, 0x1Au);
        cpu.set_reg8(3, 0x08u);
        cpu.set_reg8(7, 0x00u);
        return;
    }

    // VESA VBE 2.0 Extensions (AX = 4Fxx)
    if (ax == 0x4F00) {
        uint32_t buf = (rm_es != 0) ? cpu.edi() : (cpu.seg_base[0] + cpu.edi());
        for (uint32_t i = 0; i < 512; ++i) cpu.write8(buf + i, 0);
        cpu.write32(buf + 0, 0x41534556u); // "VESA"
        cpu.write16(buf + 4, 0x0200u);     // VBE 2.0
        uint32_t oem_str = buf + 256u;
        WriteGuestString(cpu, oem_str, "GP2Recomp VBE2.0");
        uint32_t modes_ptr = buf + 300u;
        cpu.write16(modes_ptr + 0, 0x0100u);
        cpu.write16(modes_ptr + 2, 0x0101u);
        cpu.write16(modes_ptr + 4, 0x0103u);
        cpu.write16(modes_ptr + 6, 0xFFFFu);
        if (rm_es != 0) {
            // Real-mode SEG:OFF far pointers for DPMI INT 31h AX=0300h callers
            uint32_t oem_far = (static_cast<uint32_t>(rm_es) << 16) | static_cast<uint16_t>((rm_di + 256u) & 0xFFFFu);
            uint32_t modes_far = (static_cast<uint32_t>(rm_es) << 16) | static_cast<uint16_t>((rm_di + 300u) & 0xFFFFu);
            cpu.write32(buf + 6, oem_far);
            cpu.write32(buf + 14, modes_far);
        } else {
            cpu.write32(buf + 6, oem_str);
            cpu.write32(buf + 14, modes_ptr);
        }
        cpu.write32(buf + 10, 0x00000001u); // 8-bit DAC capable
        cpu.write16(buf + 18, 32); // 32 * 64KB = 2 MB VRAM
        cpu.set_reg16(0, 0x004Fu);
        return;
    }
    if (ax == 0x4F01) {
        uint16_t mode = cpu.reg16(1) & 0x3FFFu;
        uint32_t info = (rm_es != 0) ? cpu.edi() : (cpu.seg_base[0] + cpu.edi());
        for (uint32_t i = 0; i < 256; ++i) cpu.write8(info + i, 0);
        uint16_t w = 640, h = 480;
        if (mode == 0x100) { w = 640; h = 400; }
        else if (mode == 0x101) { w = 640; h = 480; }
        else if (mode == 0x103) { w = 800; h = 600; }
        else {
            cpu.set_reg16(0, 0x014Fu); // Unsupported mode
            return;
        }

        cpu.write16(info + 0x00, 0x009Bu); // Supported + graphics + color + LFB
        cpu.write8(info + 0x02, 0x07);
        cpu.write8(info + 0x03, 0x07);
        cpu.write16(info + 0x04, 64);      // Window granularity 64KB
        cpu.write16(info + 0x06, 64);      // Window size 64KB
        cpu.write16(info + 0x08, 0xA000u);
        cpu.write16(info + 0x0A, 0xA000u);
        cpu.write16(info + 0x10, w);       // BytesPerScanLine
        cpu.write16(info + 0x12, w);       // XResolution
        cpu.write16(info + 0x14, h);       // YResolution
        cpu.write8(info + 0x16, 8);
        cpu.write8(info + 0x17, 16);
        cpu.write8(info + 0x18, 1);        // NumberOfPlanes
        cpu.write8(info + 0x19, 8);        // BitsPerPixel
        cpu.write8(info + 0x1A, 1);        // NumberOfBanks
        cpu.write8(info + 0x1B, 4);        // Packed pixel memory model
        cpu.write32(info + 0x28, cpu.vesa_lfb_base); // PhysBasePtr (32-bit LFB)
        cpu.set_reg16(0, 0x004Fu);
        return;
    }
    if (ax == 0x4F02) {
        if (video_) video_->SetMode(cpu.reg16(3));
        update_vesa_bank_ptr();
        cpu.write8(0x00000449u, static_cast<uint8_t>(cpu.reg16(3) & 0xFFu));
        cpu.set_reg16(0, 0x004Fu);
        return;
    }
    if (ax == 0x4F03) {
        cpu.set_reg16(3, video_ ? video_->current_mode() : 0x03u);
        cpu.set_reg16(0, 0x004Fu);
        return;
    }
    if (ax == 0x4F05) {
        if (video_) {
            if (cpu.reg8(7) == 0) { // BH=0 -> set bank & sync bank back to 0xA0000 for guest VRAM reads
                if (cpu.vesa_bank_dirty && cpu.vesa_bank_bytes >= 200000u) {
                    uint32_t flushed = cpu.vesa_bank_bytes;
                    cpu.vesa_bank_dirty = false;
                    cpu.vesa_bank_bytes = 0;
                    if (cpu.hal) cpu.hal->OnVideoMemoryWrite(0xE0000000u, flushed);
                }
                video_->SetVesaBank(cpu.reg16(2));
                update_vesa_bank_ptr();
                video_->SyncVesaBankToGuest(cpu.mem, cpu.mem_size);
            } else if (cpu.reg8(7) == 1) { // BH=1 -> get bank
                cpu.set_reg16(2, video_->vesa_bank());
            }
        }
        cpu.set_reg16(0, 0x004Fu);
        return;
    }
    if (ax == 0x4F07) {
        if (video_ && cpu.reg8(3) == 0) {
            video_->SetDisplayStart(cpu.reg16(1), cpu.reg16(2));
        }
        cpu.set_reg16(0, 0x004Fu);
        return;
    }
}

void HALDosDpmi::HandleInt16(gp2::recomp::X86CPUState& cpu) {
    uint8_t ah = cpu.reg8(4);
    std::lock_guard<std::mutex> lk(input_mutex_);
    if (ah == 0x00 || ah == 0x10) {
        if (!key_queue_.empty()) {
            KeyEvent ev = key_queue_.front();
            key_queue_.pop_front();
            cpu.set_reg8(0, ev.ascii);
            cpu.set_reg8(4, ev.scancode);
        } else {
            cpu.set_reg16(0, 0);
        }
    } else if (ah == 0x01 || ah == 0x11) {
        if (!key_queue_.empty()) {
            const KeyEvent& ev = key_queue_.front();
            cpu.set_reg8(0, ev.ascii);
            cpu.set_reg8(4, ev.scancode);
            cpu.set_flag(gp2::recomp::FLAG_ZF, false);
        } else {
            cpu.set_flag(gp2::recomp::FLAG_ZF, true);
        }
    } else if (ah == 0x02 || ah == 0x12) {
        cpu.set_reg8(0, 0);
    }
}

void HALDosDpmi::HandleInt21(gp2::recomp::X86CPUState& cpu) {
    uint8_t ah = cpu.reg8(4);
    cpu.set_flag(gp2::recomp::FLAG_CF, false);

    switch (ah) {
        case 0x0E: // Select default drive
            cpu.set_reg8(0, 26); // 26 logical drives
            break;
        case 0x19: // Get current drive (2 = C:)
            cpu.set_reg8(0, 2);
            break;
        case 0x1A: // Set DTA
            dta_addr_ = cpu.seg_base[3] + cpu.edx();
            break;
        case 0x25: // Set interrupt vector
            prot_ivect_[cpu.reg8(0)] = {cpu.seg[3], cpu.edx()};
            break;
        case 0x2F: // Get DTA
            cpu.seg[0] = gp2::recomp::LELoadedImage::FLAT_DS;
            cpu.seg_base[0] = 0;
            cpu.ebx() = dta_addr_;
            break;
        case 0x2A: { // Get date (DOS/4GW returns zero-extended 32-bit ECX/EDX)
            std::time_t now = std::time(nullptr);
            std::tm* tm_info = std::localtime(&now);
            if (tm_info) {
                uint32_t year = static_cast<uint32_t>(std::clamp(tm_info->tm_year + 1900, 1980, 2099));
                uint32_t mon = static_cast<uint32_t>(tm_info->tm_mon + 1);
                uint32_t day = static_cast<uint32_t>(tm_info->tm_mday);
                cpu.ecx() = year;
                cpu.edx() = (mon << 8) | day;
                cpu.set_reg8(0, static_cast<uint8_t>(tm_info->tm_wday));
            }
            break;
        }
        case 0x2C: { // Get time (DOS/4GW returns zero-extended 32-bit ECX/EDX)
            std::time_t now = std::time(nullptr);
            std::tm* tm_info = std::localtime(&now);
            if (tm_info) {
                uint32_t hour = static_cast<uint32_t>(tm_info->tm_hour);
                uint32_t min = static_cast<uint32_t>(tm_info->tm_min);
                uint32_t sec = static_cast<uint32_t>(tm_info->tm_sec);
                cpu.ecx() = (hour << 8) | min;
                cpu.edx() = (sec << 8);
            }
            break;
        }
        case 0x30: // Get DOS version (6.22)
            cpu.set_reg8(0, 6);
            cpu.set_reg8(4, 22);
            break;
        case 0x35: { // Get interrupt vector
            uint8_t vec = cpu.reg8(0);
            auto it = prot_ivect_.find(vec);
            if (it != prot_ivect_.end()) {
                cpu.seg[0] = it->second.first;
                cpu.seg_base[0] = ResolveSelectorBase(cpu.seg[0]);
                cpu.ebx() = it->second.second;
            } else {
                cpu.seg[0] = gp2::recomp::LELoadedImage::FLAT_CS;
                cpu.seg_base[0] = 0;
                cpu.ebx() = DefaultIvtStubAddr(vec);
            }
            break;
        }
        case 0x3B: { // Change current directory
            std::string dir = ReadGuestCString(cpu, cpu.seg_base[3] + cpu.edx());
            if (dir == "\\" || dir == "/" || dir == "C:\\" || dir == "c:\\") {
                current_dos_dir_.clear();
            } else {
                current_dos_dir_ = dir;
            }
            break;
        }
        case 0x3C: // Create file
        case 0x3D: { // Open file
            std::string dos_path = ReadGuestCString(cpu, cpu.seg_base[3] + cpu.edx());
            if (!current_dos_dir_.empty() && dos_path.find('\\') == std::string::npos &&
                dos_path.find('/') == std::string::npos && dos_path.find(':') == std::string::npos) {
                std::string combined = current_dos_dir_ + "\\" + dos_path;
                if (byoa_) {
                    if (std::FILE* probe = std::fopen(byoa_->ResolveDosPath(combined).c_str(), "rb")) {
                        std::fclose(probe);
                        dos_path = combined;
                    }
                }
            }
            const char* mode = "rb";
            bool is_write = false;
            if (ah == 0x3C) {
                mode = "wb+";
                is_write = true;
            } else {
                uint8_t access = cpu.reg8(0) & 3u;
                if (access == 1) { mode = "wb"; is_write = true; }
                else if (access == 2) { mode = "rb+"; is_write = true; }
            }
            std::string host;
            if (byoa_) {
                host = is_write ? byoa_->ResolveDosWritePath(dos_path) : byoa_->ResolveDosPath(dos_path);
            }
            std::FILE* fp = host.empty() ? nullptr : std::fopen(host.c_str(), mode);
            if (!fp) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.eax() = 2; // File not found
            } else {
                int fd = next_handle_++;
                open_files_[fd] = fp;
                cpu.eax() = static_cast<uint32_t>(fd);
            }
            break;
        }
        case 0x3E: { // Close file
            int fd = static_cast<int>(cpu.reg16(3));
            auto it = open_files_.find(fd);
            if (it != open_files_.end()) {
                if (it->second) std::fclose(it->second);
                open_files_.erase(it);
            }
            break;
        }
        case 0x3F: { // Read file: BX=handle, CX/ECX=count, DS:EDX=buf
            int fd = static_cast<int>(cpu.reg16(3));
            uint32_t count = cpu.ecx();
            uint32_t dst = cpu.seg_base[3] + cpu.edx();
            auto it = open_files_.find(fd);
            if (it == open_files_.end() || !it->second) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.eax() = 6;
            } else {
                std::vector<uint8_t> tmp(count);
                size_t got = std::fread(tmp.data(), 1, count, it->second);
                for (size_t i = 0; i < got; ++i) {
                    cpu.write8(dst + static_cast<uint32_t>(i), tmp[i]);
                }
                cpu.eax() = static_cast<uint32_t>(got);
            }
            break;
        }
        case 0x40: { // Write file
            int fd = static_cast<int>(cpu.reg16(3));
            uint32_t count = cpu.ecx();
            uint32_t src = cpu.seg_base[3] + cpu.edx();
            if (fd == 1 || fd == 2) {
                cpu.eax() = count; // stdout/stderr
                break;
            }
            auto it = open_files_.find(fd);
            if (it == open_files_.end() || !it->second) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.eax() = 6;
            } else {
                std::vector<uint8_t> tmp(count);
                for (uint32_t i = 0; i < count; ++i) tmp[i] = cpu.read8(src + i);
                size_t wrote = std::fwrite(tmp.data(), 1, count, it->second);
                cpu.eax() = static_cast<uint32_t>(wrote);
            }
            break;
        }
        case 0x42: { // Lseek: AL=origin, BX=handle, CX:DX=offset (32-bit in DOS4GW or DX/CX:DX)
            int fd = static_cast<int>(cpu.reg16(3));
            auto it = open_files_.find(fd);
            if (it == open_files_.end() || !it->second) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.eax() = 6;
            } else {
                int origin = SEEK_SET;
                if (cpu.reg8(0) == 1) origin = SEEK_CUR;
                else if (cpu.reg8(0) == 2) origin = SEEK_END;
                int32_t offset = static_cast<int32_t>((static_cast<uint32_t>(cpu.reg16(1)) << 16) | cpu.reg16(2));
                std::fseek(it->second, offset, origin);
                long pos = std::ftell(it->second);
                cpu.eax() = static_cast<uint32_t>(pos);
                cpu.set_reg16(2, static_cast<uint16_t>((pos >> 16) & 0xFFFF));
            }
            break;
        }
        case 0x43: { // Get/set file attributes
            std::string dos_path = ReadGuestCString(cpu, cpu.seg_base[3] + cpu.edx());
            std::string host = byoa_ ? byoa_->ResolveDosPath(dos_path) : "";
            std::FILE* fp = host.empty() ? nullptr : std::fopen(host.c_str(), "rb");
            if (!fp) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.eax() = 2;
            } else {
                std::fclose(fp);
                cpu.set_reg16(1, 0x0020u); // Archive attribute
            }
            break;
        }
        case 0x44: // IOCTL
            cpu.set_reg16(2, 0x80D3u);
            break;
        case 0x47: // Get current dir
            WriteGuestString(cpu, cpu.seg_base[3] + cpu.esi(), current_dos_dir_.empty() ? "GP2" : current_dos_dir_);
            break;
        case 0x48: { // Allocate memory
            uint32_t ptr = AllocGuestLinear(cpu.ebx() * 16u);
            if (ptr == 0) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.eax() = 8;
            } else {
                cpu.eax() = ptr;
            }
            break;
        }
        case 0x4A: // Resize memory block
            break;
        case 0x57: // Get/set file date and time
            if (cpu.reg8(0) == 0x00) {
                cpu.set_reg16(1, 0x0000u); // CX = time
                cpu.set_reg16(2, 0x2121u); // DX = date (1996-09-01)
            }
            break;
        case 0x4C: // Exit
            cpu.exit_code = cpu.reg8(0);
            cpu.halted = true;
            break;
        case 0x4E: // FindFirst
        case 0x4F: { // FindNext
            if (ah == 0x4E && byoa_) {
                std::string spec = ReadGuestCString(cpu, cpu.seg_base[3] + cpu.edx());
                std::string dir, pat = spec;
                size_t slash = spec.find_last_of("\\/");
                if (slash != std::string::npos) {
                    dir = spec.substr(0, slash);
                    pat = spec.substr(slash + 1);
                }
                find_results_ = byoa_->ListDirectory(dir, pat);
                find_index_ = 0;
            }
            if (find_index_ < find_results_.size()) {
                WriteGuestString(cpu, dta_addr_ + 0x1E, find_results_[find_index_++]);
            } else {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.eax() = 18; // No more files
            }
            break;
        }
        case 0x51:
        case 0x62: // Get PSP address
            cpu.ebx() = 0x00001000u;
            break;
        default:
            break;
    }
}

void HALDosDpmi::HandleInt2F(gp2::recomp::X86CPUState& cpu) {
    uint16_t ax = cpu.reg16(0);
    if (ax == 0x1687) {
        cpu.set_reg16(0, 0); // DPMI present
        cpu.set_reg16(3, 1); // 32-bit supported
    } else if (ax == 0x1500) {
        cpu.ebx() = 0; // No MSCDEX CD-ROM required
    }
}

void HALDosDpmi::HandleInt31(gp2::recomp::X86CPUState& cpu) {
    uint16_t ax = cpu.reg16(0);
    cpu.set_flag(gp2::recomp::FLAG_CF, false);

    switch (ax) {
        case 0x0000: { // Allocate LDT descriptors
            uint16_t sel = next_selector_;
            next_selector_ += static_cast<uint16_t>(cpu.reg16(1) * 8u);
            selector_bases_[sel] = 0;
            cpu.set_reg16(0, sel);
            break;
        }
        case 0x0001: // Free LDT descriptor
            selector_bases_.erase(cpu.reg16(3));
            break;
        case 0x0006: { // Get segment base
            uint32_t base = selector_bases_[cpu.reg16(3)];
            cpu.set_reg16(1, static_cast<uint16_t>(base >> 16));
            cpu.set_reg16(2, static_cast<uint16_t>(base & 0xFFFFu));
            break;
        }
        case 0x0007: { // Set segment base
            uint32_t base = (static_cast<uint32_t>(cpu.reg16(1)) << 16) | cpu.reg16(2);
            selector_bases_[cpu.reg16(3)] = base;
            break;
        }
        case 0x0008: // Set segment limit
            break;
        case 0x0100: { // Allocate DOS memory block (BX=paragraphs, strictly below VGA VRAM 0xA0000)
            constexpr uint32_t kDosLowLimit = 0x0009F000u;
            const uint32_t req_paras = cpu.reg16(3);
            const uint32_t avail_bytes = (dos_low_cursor_ < kDosLowLimit) ? (kDosLowLimit - dos_low_cursor_) : 0u;
            const uint32_t avail_paras = avail_bytes >> 4;
            if (req_paras == 0 || req_paras > avail_paras) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.set_reg16(0, 0x0008u); // DOS error 8: insufficient memory
                cpu.set_reg16(3, static_cast<uint16_t>(std::min<uint32_t>(avail_paras, 0xFFFFu)));
                break;
            }
            const uint32_t bytes = req_paras * 16u;
            const uint32_t addr = dos_low_cursor_;
            dos_low_cursor_ += bytes;
            const uint16_t sel = next_selector_;
            next_selector_ += 8;
            selector_bases_[sel] = addr;
            cpu.set_reg16(0, static_cast<uint16_t>(addr >> 4));
            cpu.set_reg16(2, sel);
            break;
        }
        case 0x0101: // Free DOS memory block (DX=selector)
            selector_bases_.erase(cpu.reg16(2));
            break;
        case 0x0102: { // Resize DOS memory block (BX=new paragraphs, DX=selector)
            constexpr uint32_t kDosLowLimit = 0x0009F000u;
            auto it = selector_bases_.find(cpu.reg16(2));
            const uint32_t base = (it != selector_bases_.end()) ? it->second : dos_low_cursor_;
            const uint32_t req_bytes = static_cast<uint32_t>(cpu.reg16(3)) * 16u;
            if (base + req_bytes > kDosLowLimit) {
                const uint32_t max_paras = (base < kDosLowLimit) ? ((kDosLowLimit - base) >> 4) : 0u;
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
                cpu.set_reg16(0, 0x0008u);
                cpu.set_reg16(3, static_cast<uint16_t>(std::min<uint32_t>(max_paras, 0xFFFFu)));
            } else if (base + req_bytes > dos_low_cursor_) {
                dos_low_cursor_ = base + req_bytes;
            }
            break;
        }
        case 0x0200: { // Get real-mode interrupt vector
            auto it = real_ivect_.find(cpu.reg8(3));
            cpu.set_reg16(1, it != real_ivect_.end() ? it->second.first : 0);
            cpu.set_reg16(2, it != real_ivect_.end() ? it->second.second : 0);
            break;
        }
        case 0x0201: // Set real-mode interrupt vector
            real_ivect_[cpu.reg8(3)] = {cpu.reg16(1), cpu.reg16(2)};
            break;
        case 0x0204: { // Get protected-mode interrupt vector
            uint8_t vec = cpu.reg8(3);
            auto it = prot_ivect_.find(vec);
            if (it != prot_ivect_.end()) {
                cpu.set_reg16(1, it->second.first);
                cpu.edx() = it->second.second;
            } else {
                cpu.set_reg16(1, gp2::recomp::LELoadedImage::FLAT_CS);
                cpu.edx() = DefaultIvtStubAddr(vec);
            }
            break;
        }
        case 0x0205: // Set protected-mode interrupt vector
            prot_ivect_[cpu.reg8(3)] = {cpu.reg16(1), cpu.edx()};
            break;
        case 0x0300: { // Simulate real-mode interrupt (BL=int, ES:EDI=DPMI_REGS)
            uint8_t vec = cpu.reg8(3);
            uint32_t r = cpu.seg_base[0] + cpu.edi();
            gp2::recomp::X86CPUState rm = cpu;
            const uint32_t orig_edi = cpu.read32(r + 0x00);
            const uint32_t orig_edx = cpu.read32(r + 0x14);
            rm.edi() = orig_edi;
            rm.esi() = cpu.read32(r + 0x04);
            rm.ebp() = cpu.read32(r + 0x08);
            rm.ebx() = cpu.read32(r + 0x10);
            rm.edx() = orig_edx;
            rm.ecx() = cpu.read32(r + 0x18);
            rm.eax() = cpu.read32(r + 0x1C);
            rm.eflags = (rm.eflags & ~0xFFFFu) | cpu.read16(r + 0x20);
            const uint16_t rm_es = cpu.read16(r + 0x22);
            const uint16_t rm_ds = cpu.read16(r + 0x24);
            const uint16_t rm_di = static_cast<uint16_t>(orig_edi & 0xFFFFu);
            if (rm_es != 0) rm.edi() = (static_cast<uint32_t>(rm_es) << 4) + rm_di;
            if (rm_ds != 0 && vec == 0x21) rm.edx() = (static_cast<uint32_t>(rm_ds) << 4) + (orig_edx & 0xFFFFu);

            if (vec == 0x10) {
                HandleInt10(rm, rm_es, rm_di);
                cpu.vesa_bank_ptr = rm.vesa_bank_ptr;
                cpu.vesa_bank_dirty = rm.vesa_bank_dirty;
                cpu.vesa_bank_bytes = rm.vesa_bank_bytes;
            } else {
                OnInterrupt(vec, rm);
            }

            // Preserve original real-mode DI/DX if unchanged from flat conversion
            if (rm_es == 0) cpu.write32(r + 0x00, rm.edi());
            cpu.write32(r + 0x04, rm.esi());
            cpu.write32(r + 0x10, rm.ebx());
            if (!(rm_ds != 0 && vec == 0x21)) cpu.write32(r + 0x14, rm.edx());
            cpu.write32(r + 0x18, rm.ecx());
            cpu.write32(r + 0x1C, rm.eax());
            cpu.write16(r + 0x20, static_cast<uint16_t>(rm.eflags & 0xFFFFu));
            break;
        }
        case 0x0500: { // Get free memory info
            uint32_t buf = cpu.seg_base[0] + cpu.edi();
            cpu.write32(buf + 0, 16u * 1024u * 1024u);
            cpu.write32(buf + 4, 4096u);
            break;
        }
        case 0x0501: { // Allocate memory block: BX:CX=size -> BX:CX=linear, SI:DI=handle
            uint32_t sz = (static_cast<uint32_t>(cpu.reg16(3)) << 16) | cpu.reg16(1);
            uint32_t ptr = AllocGuestLinear(sz);
            if (ptr == 0) {
                cpu.set_flag(gp2::recomp::FLAG_CF, true);
            } else {
                cpu.set_reg16(3, static_cast<uint16_t>(ptr >> 16));
                cpu.set_reg16(1, static_cast<uint16_t>(ptr & 0xFFFFu));
                cpu.set_reg16(6, static_cast<uint16_t>(ptr >> 16));
                cpu.set_reg16(7, static_cast<uint16_t>(ptr & 0xFFFFu));
            }
            break;
        }
        case 0x0502: // Free memory block
        case 0x0600: // Lock linear region
        case 0x0601: // Unlock linear region
            break;
        case 0x0800: // Physical address mapping (VESA LFB passthrough)
            // Keep BX:CX unchanged so guest writes directly to VESA LFB address
            break;
        default:
            break;
    }
}

void HALDosDpmi::HandleInt33(gp2::recomp::X86CPUState& cpu) {
    uint16_t ax = cpu.reg16(0);
    switch (ax) {
        case 0x0000: // Reset mouse
            mouse_cb_mask_ = 0;
            mouse_cb_cs_ = 0;
            mouse_cb_eip_ = 0;
            cpu.set_reg16(0, 0xFFFFu);
            cpu.set_reg16(3, 2u);
            break;
        case 0x0003: // Get position & buttons
            cpu.set_reg16(3, touch_.mouse_buttons);
            cpu.set_reg16(1, static_cast<uint16_t>(std::clamp(touch_.mouse_x, 0, 639)));
            cpu.set_reg16(2, static_cast<uint16_t>(std::clamp(touch_.mouse_y, 0, 479)));
            break;
        case 0x0004: // Set cursor position
            touch_.mouse_x = std::clamp<int>(cpu.reg16(1), 0, 639);
            touch_.mouse_y = std::clamp<int>(cpu.reg16(2), 0, 479);
            last_mouse_x_ = touch_.mouse_x;
            last_mouse_y_ = touch_.mouse_y;
            break;
        case 0x000B: { // Read motion counters (mickeys since last call)
            int16_t dx = static_cast<int16_t>(touch_.mouse_x - last_mouse_x_);
            int16_t dy = static_cast<int16_t>(touch_.mouse_y - last_mouse_y_);
            last_mouse_x_ = touch_.mouse_x;
            last_mouse_y_ = touch_.mouse_y;
            cpu.set_reg16(1, static_cast<uint16_t>(dx));
            cpu.set_reg16(2, static_cast<uint16_t>(dy));
            break;
        }
        case 0x000C: // Define mouse event callback: CX=mask, ES:EDX=handler
            mouse_cb_mask_ = cpu.reg16(1);
            mouse_cb_cs_ = cpu.seg[0];
            mouse_cb_eip_ = cpu.edx();
            gp2_cursor_x_addr_ = 0;
            gp2_cursor_y_addr_ = 0;
            gp2_prev_si_addr_ = 0;
            gp2_prev_di_addr_ = 0;
            if (mouse_cb_eip_ != 0) {
                uint32_t cb = ResolveSelectorBase(mouse_cb_cs_) + mouse_cb_eip_;
                for (uint32_t off = 0; off < 0xA0u; ++off) {
                    uint8_t b0 = cpu.read8(cb + off);
                    uint8_t b1 = cpu.read8(cb + off + 1u);
                    uint8_t b2 = cpu.read8(cb + off + 2u);
                    if (b0 == 0x66 && b1 == 0x89 && b2 == 0x35 && gp2_prev_si_addr_ == 0) {
                        gp2_prev_si_addr_ = cpu.read32(cb + off + 3u);
                    } else if (b0 == 0x66 && b1 == 0x89 && b2 == 0x3D && gp2_prev_di_addr_ == 0) {
                        gp2_prev_di_addr_ = cpu.read32(cb + off + 3u);
                    } else if (b0 == 0x03 && b1 == 0x05 && gp2_cursor_x_addr_ == 0) {
                        gp2_cursor_x_addr_ = cpu.read32(cb + off + 2u);
                    } else if (b0 == 0x03 && b1 == 0x15 && gp2_cursor_y_addr_ == 0) {
                        gp2_cursor_y_addr_ = cpu.read32(cb + off + 2u);
                    }
                }
            }
            break;
        case 0x0024: // Get mouse driver version & type
            cpu.set_reg16(3, 0x0800u); // v8.00
            cpu.set_reg8(5, 4);        // CH = PS/2
            cpu.set_reg8(1, 0);        // CL = IRQ 0 (PS/2)
            break;
        default:
            break;
    }
}

void HALDosDpmi::DispatchMouseCallback(gp2::recomp::X86CPUState& cpu) {
    if (in_mouse_cb_ || mouse_cb_eip_ == 0 || mouse_cb_mask_ == 0) return;

    const int cur_x = std::clamp(touch_.mouse_x, 0, 639);
    const int cur_y = std::clamp(touch_.mouse_y, 0, 479);
    const uint16_t cur_btn = touch_.mouse_buttons;

    uint16_t ev_mask = 0;
    if (cur_x != last_mouse_x_ || cur_y != last_mouse_y_) ev_mask |= 0x01u;
    if ((cur_btn & 1u) && !(last_mouse_buttons_ & 1u)) ev_mask |= 0x02u;
    if (!(cur_btn & 1u) && (last_mouse_buttons_ & 1u)) ev_mask |= 0x04u;
    if ((cur_btn & 2u) && !(last_mouse_buttons_ & 2u)) ev_mask |= 0x08u;
    if (!(cur_btn & 2u) && (last_mouse_buttons_ & 2u)) ev_mask |= 0x10u;

    last_mouse_x_ = cur_x;
    last_mouse_y_ = cur_y;
    last_mouse_buttons_ = cur_btn;

    const uint16_t fired = ev_mask & mouse_cb_mask_;
    if (fired == 0) return;

    auto* rt = gp2::recomp::RecompRuntime::Current();
    if (!rt) return;

    in_mouse_cb_ = true;
    uint32_t saved_regs[8];
    std::memcpy(saved_regs, cpu.regs, sizeof(saved_regs));
    const uint32_t saved_eip = cpu.eip;
    const uint32_t saved_eflags = cpu.eflags;
    uint16_t saved_seg[6];
    uint32_t saved_seg_base[6];
    std::memcpy(saved_seg, cpu.seg, sizeof(saved_seg));
    std::memcpy(saved_seg_base, cpu.seg_base, sizeof(saved_seg_base));

    constexpr uint32_t kMouseRetSentinel = 0x000007F0u;
    cpu.push32(gp2::recomp::LELoadedImage::FLAT_CS);
    cpu.push32(kMouseRetSentinel);
    cpu.eax() = fired;
    cpu.ebx() = cur_btn;
    cpu.ecx() = static_cast<uint32_t>(cur_x);
    cpu.edx() = static_cast<uint32_t>(cur_y);
    if (gp2_cursor_x_addr_ != 0 && gp2_cursor_y_addr_ != 0 &&
        gp2_prev_si_addr_ != 0 && gp2_prev_di_addr_ != 0) {
        // Direct 1:1 cursor sync: snap GP2 cursor directly to touched pixel and pass zero relative delta
        cpu.write32(gp2_cursor_x_addr_, static_cast<uint32_t>(std::clamp(cur_x, 0, 638)));
        cpu.write32(gp2_cursor_y_addr_, static_cast<uint32_t>(std::clamp(cur_y, 0, 478)));
        cpu.esi() = cpu.read16(gp2_prev_si_addr_);
        cpu.edi() = cpu.read16(gp2_prev_di_addr_);
    } else {
        cpu.esi() = static_cast<uint32_t>(cur_x);
        cpu.edi() = static_cast<uint32_t>(cur_y);
    }
    cpu.set_flag(gp2::recomp::FLAG_IF, false);
    cpu.seg[1] = mouse_cb_cs_;
    cpu.seg_base[1] = ResolveSelectorBase(mouse_cb_cs_);
    cpu.eip = mouse_cb_eip_;

    for (int steps = 0; steps < 4096 && !cpu.halted; ++steps) {
        if (cpu.seg_base[1] == 0 && cpu.eip == kMouseRetSentinel) break;
        if (!rt->StepOne()) break;
    }

    std::memcpy(cpu.regs, saved_regs, sizeof(saved_regs));
    cpu.eip = saved_eip;
    cpu.eflags = saved_eflags;
    std::memcpy(cpu.seg, saved_seg, sizeof(saved_seg));
    std::memcpy(cpu.seg_base, saved_seg_base, sizeof(saved_seg_base));
    in_mouse_cb_ = false;
}

uint32_t HALDosDpmi::PortIn(uint16_t port, int /*width_bytes*/) {
    if (port >= 0x3C0 && port <= 0x3DF && video_) {
        return video_->InPort(port);
    }
    // 8237 DMA1 current address & count ports (channels 0..3: 0x00..0x07)
    if (port <= 0x07) {
        int ch = port >> 1;
        bool is_count = (port & 1) != 0;
        uint32_t total = static_cast<uint32_t>(dma_base_count_[ch]) + 1u;
        uint32_t pos = (ch == 1 && sb_dma_active_ && total > 0) ? (dma_pos_ % total) : 0u;
        uint16_t val = is_count
            ? static_cast<uint16_t>((total > 0 ? (total - 1u - pos) : 0u) & 0xFFFFu)
            : static_cast<uint16_t>((dma_base_addr_[ch] + pos) & 0xFFFFu);
        uint8_t out = dma_flipflop_ ? static_cast<uint8_t>((val >> 8) & 0xFFu)
                                    : static_cast<uint8_t>(val & 0xFFu);
        dma_flipflop_ = !dma_flipflop_;
        return out;
    }
    if (port == 0x201) {
        // Gameport Joystick: bits 4-7 buttons (active low), bits 0-3 analog axis discharge timers
        uint8_t val = 0xF0u;
        if (joy_x_ticks_ > 0) {
            val |= 0x01u;
            joy_x_ticks_--;
        }
        if (joy_y_ticks_ > 0) {
            val |= 0x02u;
            joy_y_ticks_--;
        }
        if (touch_.throttle || touch_.gear_up) val &= ~0x10u; // Button 1
        if (touch_.brake || touch_.gear_down) val &= ~0x20u;  // Button 2
        if (touch_.gear_up) val &= ~0x40u;
        if (touch_.gear_down) val &= ~0x80u;
        return val;
    }
    if (port == 0x60) {
        return kbd_last_scancode_;
    }
    if (port == 0x64) {
        std::lock_guard<std::mutex> lk(input_mutex_);
        return key_queue_.empty() ? 0x00u : 0x01u;
    }
    if (port == 0x40) {
        uint8_t out = pit_latch_hi_ ? static_cast<uint8_t>((pit_latch_ >> 8) & 0xFFu)
                                    : static_cast<uint8_t>(pit_latch_ & 0xFFu);
        pit_latch_hi_ = !pit_latch_hi_;
        if (!pit_latch_hi_) {
            pit_ticks_ += 37;
            pit_latch_ = static_cast<uint16_t>((pit_reload_ - (pit_ticks_ % pit_reload_)) & 0xFFFFu);
        }
        return out;
    }
    if (port == 0x42) {
        // PIT Channel 2 counter read (used by GP2 sub-tick timer @ 0x0026A93D)
        uint8_t out = pit2_latch_hi_ ? static_cast<uint8_t>((pit2_latch_ >> 8) & 0xFFu)
                                     : static_cast<uint8_t>(pit2_latch_ & 0xFFu);
        pit2_latch_hi_ = !pit2_latch_hi_;
        return out;
    }
    if (port == 0x41 || port == 0x43) {
        pit_ticks_ += 17;
        return pit_ticks_ & 0xFFu;
    }
    if (port == 0x61) {
        // System control port B:
        //   bit 0-1: PIT2 gate & speaker control
        //   bit 4:   DRAM refresh toggle
        //   bit 5:   PIT Channel 2 OUT (0 while one-shot timer is counting down, 1 once expired)
        pit_ticks_++;
        bool expired = true;
        if (pit2_gate_) {
            ComputePit2Remaining(std::chrono::steady_clock::now(), expired);
        }
        uint8_t out = static_cast<uint8_t>(port61_ctrl_ & 0x03u);
        if (pit_ticks_ & 1u) out |= 0x10u;
        if (expired) out |= 0x20u;
        return out;
    }
    // Sound Blaster 16 DSP / Mixer ports (0x220..0x22F, 0x240..0x24F, etc.)
    if ((port >= 0x220 && port <= 0x22F) || (port >= 0x240 && port <= 0x24F) ||
        (port >= 0x260 && port <= 0x26F) || (port >= 0x280 && port <= 0x28F)) {
        uint16_t reg = port & 0x0Fu;
        switch (reg) {
            case 0x05: return sb_mixer_regs_[sb_mixer_index_];
            case 0x0A: // DSP Read Data
                if (!sb_read_queue_.empty()) {
                    uint8_t v = sb_read_queue_.front();
                    sb_read_queue_.pop_front();
                    return v;
                }
                return 0xAAu;
            case 0x0C: // DSP Write-Buffer Status (bit 7 = 0 -> ready)
                return 0x00u;
            case 0x0E: // DSP Read-Buffer Status / 8-bit IRQ Ack (bit 7 = 1 if data available)
                sb_irq_pending_ = false;
                return sb_read_queue_.empty() ? 0x00u : 0x80u;
            case 0x0F: // 16-bit IRQ Ack
                sb_irq_pending_ = false;
                return 0x00u;
            default:
                return 0x00u;
        }
    }
    if (port == 0x388 || port == 0x389) {
        return 0x00u; // AdLib/OPL status
    }
    return 0xFFu;
}

void HALDosDpmi::PortOut(uint16_t port, uint32_t value, int /*width_bytes*/) {
    if (port >= 0x3C0 && port <= 0x3DF && video_) {
        video_->OutPort(port, static_cast<uint8_t>(value & 0xFFu));
        return;
    }
    // 8237 DMA1 controller (channels 0..3) & DMA page registers
    if (port <= 0x0F) {
        uint8_t v = static_cast<uint8_t>(value & 0xFFu);
        if (port <= 0x07) {
            int ch = port >> 1;
            bool is_count = (port & 1) != 0;
            uint16_t& reg = is_count ? dma_base_count_[ch] : dma_base_addr_[ch];
            if (!dma_flipflop_) {
                reg = static_cast<uint16_t>((reg & 0xFF00u) | v);
            } else {
                reg = static_cast<uint16_t>((reg & 0x00FFu) | (static_cast<uint16_t>(v) << 8));
            }
            dma_flipflop_ = !dma_flipflop_;
        } else if (port == 0x0A) { // Single channel mask
            uint8_t ch = v & 3u;
            if (v & 4u) dma_mask_ |= static_cast<uint8_t>(1u << ch);
            else dma_mask_ &= static_cast<uint8_t>(~(1u << ch));
        } else if (port == 0x0B) { // Mode
            dma_mode_[v & 3u] = v;
        } else if (port == 0x0C) { // Clear byte pointer flip-flop
            dma_flipflop_ = false;
        }
        return;
    }
    if (port == 0x201) {
        // Trigger analog joystick axis discharge (matches GP2 default calibration center ~207, range 12..402)
        float st = std::clamp(touch_.steer, -1.0f, 1.0f);
        float y = (touch_.brake ? 1.0f : 0.0f) - (touch_.throttle ? 1.0f : 0.0f);
        joy_x_ticks_ = static_cast<int>(207.0f + st * 195.0f);
        joy_y_ticks_ = static_cast<int>(207.0f + y * 195.0f);
        return;
    }
    if (port == 0x87) { dma_page_[0] = static_cast<uint8_t>(value & 0xFFu); return; }
    if (port == 0x83) { dma_page_[1] = static_cast<uint8_t>(value & 0xFFu); return; }
    if (port == 0x81) { dma_page_[2] = static_cast<uint8_t>(value & 0xFFu); return; }
    if (port == 0x82) { dma_page_[3] = static_cast<uint8_t>(value & 0xFFu); return; }

    // Sound Blaster 16 / Pro DSP & Mixer ports
    if ((port >= 0x220 && port <= 0x22F) || (port >= 0x240 && port <= 0x24F) ||
        (port >= 0x260 && port <= 0x26F) || (port >= 0x280 && port <= 0x28F)) {
        uint16_t reg = port & 0x0Fu;
        uint8_t v = static_cast<uint8_t>(value & 0xFFu);
        if (reg == 0x04) {
            sb_mixer_index_ = v;
        } else if (reg == 0x05) {
            sb_mixer_regs_[sb_mixer_index_] = v;
            if (sb_mixer_index_ == 0x0E) {
                sb_dma_stereo_ = (v & 0x02u) != 0;
            }
        } else if (reg == 0x06) { // DSP Reset
            if (v == 1) {
                sb_reset_state_ = 1;
            } else if (v == 0 && sb_reset_state_ == 1) {
                sb_reset_state_ = 0;
                sb_read_queue_.clear();
                sb_read_queue_.push_back(0xAAu); // DSP reset OK
                sb_cmd_params_left_ = 0;
                sb_cmd_param_idx_ = 0;
                sb_dma_active_ = false;
                sb_irq_pending_ = false;
                dma_pos_ = 0;
                sb_block_progress_ = 0;
            }
        } else if (reg == 0x0C) { // DSP Command / Data
            if (sb_cmd_params_left_ > 0) {
                if (sb_cmd_param_idx_ < 4) {
                    sb_cmd_params_[sb_cmd_param_idx_++] = v;
                }
                sb_cmd_params_left_--;
                if (sb_cmd_params_left_ == 0) {
                    if (sb_cmd_ == 0xE0) { // DSP Identification (invert byte)
                        sb_read_queue_.push_back(static_cast<uint8_t>(~v));
                    } else if (sb_cmd_ == 0x40) { // Time constant
                        uint32_t tc = sb_cmd_params_[0];
                        sb_byte_rate_ = 1000000u / std::max<uint32_t>(1u, 256u - tc);
                        sb_direct_rate_ = false;
                    } else if (sb_cmd_ == 0x41 || sb_cmd_ == 0x42) { // SB16 direct sample rate (hi, lo)
                        uint32_t hz = (static_cast<uint32_t>(sb_cmd_params_[0]) << 8) | sb_cmd_params_[1];
                        if (hz >= 4000 && hz <= 48000) {
                            sb_byte_rate_ = hz;
                            sb_direct_rate_ = true;
                        }
                    } else if (sb_cmd_ == 0x48) { // Set DMA block size (lo, hi)
                        sb_block_size_ = (static_cast<uint32_t>(sb_cmd_params_[0]) |
                                          (static_cast<uint32_t>(sb_cmd_params_[1]) << 8)) + 1u;
                    } else if (sb_cmd_ == 0x14) { // 8-bit single-cycle DMA
                        sb_block_size_ = (static_cast<uint32_t>(sb_cmd_params_[0]) |
                                          (static_cast<uint32_t>(sb_cmd_params_[1]) << 8)) + 1u;
                        sb_dma_active_ = true;
                        sb_dma_autoinit_ = false;
                        sb_dma_16bit_ = false;
                        sb_block_progress_ = 0;
                        last_dma_time_ = std::chrono::steady_clock::now();
                    } else if ((sb_cmd_ & 0xF0u) == 0xB0u || (sb_cmd_ & 0xF0u) == 0xC0u) {
                        // SB16 16-bit (0xB0) or 8-bit (0xC0) DMA: mode, len_lo, len_hi
                        sb_dma_16bit_ = ((sb_cmd_ & 0xF0u) == 0xB0u);
                        sb_dma_autoinit_ = (sb_cmd_ & 0x04u) != 0;
                        sb_dma_stereo_ = (sb_cmd_params_[0] & 0x20u) != 0;
                        uint32_t samples = (static_cast<uint32_t>(sb_cmd_params_[1]) |
                                            (static_cast<uint32_t>(sb_cmd_params_[2]) << 8)) + 1u;
                        sb_block_size_ = samples * (sb_dma_16bit_ ? 2u : 1u);
                        sb_dma_active_ = true;
                        sb_block_progress_ = 0;
                        last_dma_time_ = std::chrono::steady_clock::now();
                    }
                }
            } else {
                sb_cmd_ = v;
                sb_cmd_param_idx_ = 0;
                switch (v) {
                    case 0xE1: // Get DSP version (SB16 4.05)
                        sb_read_queue_.push_back(0x04u);
                        sb_read_queue_.push_back(0x05u);
                        break;
                    case 0x1C: // 8-bit Auto-Init DMA
                    case 0x90: // High-Speed 8-bit Auto-Init DMA
                        sb_dma_active_ = true;
                        sb_dma_autoinit_ = true;
                        sb_dma_16bit_ = false;
                        sb_block_progress_ = 0;
                        last_dma_time_ = std::chrono::steady_clock::now();
                        break;
                    case 0x91: // High-Speed 8-bit Single-Cycle DMA
                        sb_dma_active_ = true;
                        sb_dma_autoinit_ = false;
                        sb_dma_16bit_ = false;
                        sb_block_progress_ = 0;
                        last_dma_time_ = std::chrono::steady_clock::now();
                        break;
                    case 0xD0: // Pause 8-bit DMA
                    case 0xD5: // Pause 16-bit DMA
                    case 0xD9: // Exit 16-bit auto-init DMA
                    case 0xDA: // Exit 8-bit auto-init DMA
                        sb_dma_active_ = false;
                        break;
                    case 0xD4: // Continue 8-bit DMA
                    case 0xD6: // Continue 16-bit DMA
                        sb_dma_active_ = true;
                        last_dma_time_ = std::chrono::steady_clock::now();
                        break;
                    case 0xE0: // DSP Identification (1 param)
                    case 0x40: // Set time constant (1 param)
                    case 0x10: // Direct DAC (1 param)
                    case 0xE4: // Write test reg (1 param)
                        sb_cmd_params_left_ = 1;
                        break;
                    case 0x41: // Set output sample rate (2 params)
                    case 0x42: // Set input sample rate (2 params)
                    case 0x48: // Set block size (2 params)
                    case 0x14: // 8-bit single-cycle DMA (2 params)
                    case 0x74:
                    case 0x75:
                    case 0x80: // Silence DAC (2 params)
                        sb_cmd_params_left_ = 2;
                        break;
                    case 0xE8: // Read test reg
                        sb_read_queue_.push_back(0x00u);
                        break;
                    default:
                        if ((v & 0xF0u) == 0xB0u || (v & 0xF0u) == 0xC0u) {
                            sb_cmd_params_left_ = 3; // SB16 16-bit/8-bit DMA cmd: mode + len_lo + len_hi
                        }
                        break;
                }
            }
        }
        return;
    }
    if (port == 0x61) {
        uint8_t v = static_cast<uint8_t>(value & 0xFFu);
        const bool new_gate = (v & 0x01u) != 0;
        if (new_gate && !pit2_gate_) {
            pit2_armed_time_ = std::chrono::steady_clock::now();
        }
        pit2_gate_ = new_gate;
        port61_ctrl_ = v;
        return;
    }
    if (port == 0x43) {
        uint8_t cmd = static_cast<uint8_t>(value & 0xFFu);
        uint8_t ch = (cmd >> 6) & 0x03u;
        uint8_t access = (cmd >> 4) & 0x03u;
        if (ch == 0) { // Channel 0
            if (access == 0) {
                pit_ticks_ += 23;
                pit_latch_ = static_cast<uint16_t>((pit_reload_ - (pit_ticks_ % pit_reload_)) & 0xFFFFu);
                pit_latch_hi_ = false;
            } else {
                pit_write_hi_ = false;
            }
        } else if (ch == 2) { // Channel 2 (GP2 high-res sub-tick one-shot timer)
            if (access == 0) {
                bool exp = false;
                pit2_latch_ = ComputePit2Remaining(std::chrono::steady_clock::now(), exp);
                pit2_latch_hi_ = false;
            } else {
                pit2_write_hi_ = false;
            }
        }
        return;
    }
    if (port == 0x42) {
        uint8_t v = static_cast<uint8_t>(value & 0xFFu);
        if (!pit2_write_hi_) {
            pit2_write_lo_ = v;
            pit2_write_hi_ = true;
        } else {
            uint32_t div = static_cast<uint32_t>(pit2_write_lo_) | (static_cast<uint32_t>(v) << 8);
            pit2_reload_ = (div == 0) ? 65536u : div;
            pit2_write_hi_ = false;
            pit2_armed_time_ = std::chrono::steady_clock::now();
        }
        return;
    }
    if (port == 0x40) {
        uint8_t v = static_cast<uint8_t>(value & 0xFFu);
        if (!pit_write_hi_) {
            pit_write_lo_ = v;
            pit_write_hi_ = true;
        } else {
            uint32_t div = static_cast<uint32_t>(pit_write_lo_) | (static_cast<uint32_t>(v) << 8);
            pit_reload_ = (div == 0) ? 65536u : div;
            pit_write_hi_ = false;
        }
        return;
    }
}

void HALDosDpmi::OnVideoMemoryWrite(uint32_t guest_addr, uint32_t size) {
    if (!video_) return;
    if (guest_addr >= 0xA0000u && guest_addr < 0xC0000u) {
        auto* rt = gp2::recomp::RecompRuntime::Current();
        if (rt) {
            video_->WriteVgaMemory(guest_addr, rt->cpu().mem, size);
        }
        vga_frame_bytes_ += size;
        // In 320x200 3D cockpit view, GP2 only redraws the 3D viewport + mirrors (~28-36 KB/frame)
        if (vga_frame_bytes_ >= 24000u) {
            vga_frame_bytes_ = 0;
            irq0_since_vga_frame_ = 0;
            rendered_frame_count_++;
            last_vga_frame_time_ = std::chrono::steady_clock::now();
            if (auto_unpause_armed_) {
                auto_unpause_vga_frames_++;
            }
        }
    } else if (guest_addr >= 0xE0000000u) {
        video_->WriteLfbMemory(guest_addr - 0xE0000000u, size);
        vga_frame_bytes_ += size;
        if (vga_frame_bytes_ >= 150000u) {
            vga_frame_bytes_ = 0;
            irq0_since_vga_frame_ = 0;
            rendered_frame_count_++;
            last_vga_frame_time_ = std::chrono::steady_clock::now();
            if (auto_unpause_armed_) {
                auto_unpause_vga_frames_++;
            }
        }
    }
}

void HALDosDpmi::FireProtectedIrq(uint8_t vector, gp2::recomp::X86CPUState& cpu) {
    auto it = prot_ivect_.find(vector);
    if (it != prot_ivect_.end() && it->second.second != 0) {
        cpu.push32(cpu.eflags);
        cpu.push32(cpu.seg[1]); // CS
        cpu.push32(cpu.eip);    // EIP
        cpu.set_flag(gp2::recomp::FLAG_IF, false);
        cpu.seg[1] = it->second.first;
        cpu.seg_base[1] = ResolveSelectorBase(cpu.seg[1]);
        cpu.eip = it->second.second;
    } else if (vector == 0x08) {
        uint32_t ticks = cpu.read32(0x0000046Cu);
        cpu.write32(0x0000046Cu, ticks + 1u);
    }
}

void HALDosDpmi::AdvanceSoundBlasterDma(gp2::recomp::X86CPUState& cpu,
                                        std::chrono::steady_clock::time_point now) {
    if (!sb_dma_active_ || !audio_) return;

    const uint32_t total_len = static_cast<uint32_t>(dma_base_count_[1]) + 1u;
    const uint32_t phys_base = (static_cast<uint32_t>(dma_page_[1]) << 16) | dma_base_addr_[1];
    if (total_len == 0 || phys_base + total_len > cpu.mem_size) return;

    const bool stereo = sb_dma_stereo_ || ((sb_mixer_regs_[0x0E] & 0x02u) != 0);
    const uint32_t bytes_per_frame = (sb_dma_16bit_ ? 2u : 1u) * (stereo ? 2u : 1u);
    const uint32_t sample_rate = sb_direct_rate_
        ? sb_byte_rate_
        : std::max<uint32_t>(4000u, stereo ? (sb_byte_rate_ / 2u) : sb_byte_rate_);
    const uint32_t effective_byte_rate = sample_rate * bytes_per_frame;

    uint64_t elapsed_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now - last_dma_time_).count());
    if (elapsed_us < 2000u) return; // Batch >= 2 ms for low overhead
    if (elapsed_us > 100000u) elapsed_us = 100000u; // Clamp after app pause
    last_dma_time_ = now;

    uint32_t nbytes = static_cast<uint32_t>((elapsed_us * effective_byte_rate) / 1000000ull);
    nbytes &= ~(bytes_per_frame - 1u);
    if (nbytes == 0) return;
    if (nbytes > total_len) nbytes = total_len;

    // Stream newly played PCM slice (handling wrap-around cleanly)
    uint32_t rem = nbytes;
    while (rem > 0) {
        uint32_t pos = dma_pos_ % total_len;
        uint32_t chunk = std::min(rem, total_len - pos);
        audio_->PushDmaPcm(&cpu.mem[phys_base + pos], chunk, sample_rate, stereo, sb_dma_16bit_);
        dma_pos_ = (pos + chunk) % total_len;
        rem -= chunk;
    }

    sb_block_progress_ += nbytes;
    const uint32_t block = std::max<uint32_t>(512u, sb_block_size_);
    if (sb_block_progress_ >= block) {
        sb_block_progress_ %= block;
        if (!sb_dma_autoinit_) {
            sb_dma_active_ = false;
        }
        sb_irq_pending_ = true;
        if (cpu.iflag()) {
            // Fire hooked SB IRQ: IRQ 7 (INT 0Fh) or IRQ 5 (INT 0Dh)
            if (prot_ivect_.find(0x0F) != prot_ivect_.end()) {
                FireProtectedIrq(0x0F, cpu);
            } else if (prot_ivect_.find(0x0D) != prot_ivect_.end()) {
                FireProtectedIrq(0x0D, cpu);
            }
        }
    }
}

uint16_t HALDosDpmi::ComputePit2Remaining(std::chrono::steady_clock::time_point now, bool& out_expired) const {
    const uint64_t elapsed_us = static_cast<uint64_t>(
        std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(now - pit2_armed_time_).count()));
    // 1.193182 MHz PIT tick rate
    const uint64_t ticks = (elapsed_us * 1193182ull) / 1000000ull;
    if (ticks >= pit2_reload_) {
        out_expired = true;
        return 0u;
    }
    out_expired = false;
    return static_cast<uint16_t>((pit2_reload_ - ticks) & 0xFFFFu);
}

void HALDosDpmi::OnStepTick(gp2::recomp::X86CPUState& cpu) {
    if (has_pending_keys_.load(std::memory_order_acquire)) {
        SyncHeldKeysToGuest(cpu);
    }
    if (!cpu.iflag()) return;

    // Deliver queued keyboard IRQ1 immediately if game hooked INT 09h
    if (has_pending_keys_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(input_mutex_);
        if (!kbd_scancode_queue_.empty() && prot_ivect_.find(0x09) != prot_ivect_.end()) {
            kbd_last_scancode_ = kbd_scancode_queue_.front();
            kbd_scancode_queue_.pop_front();
            if (kbd_scancode_queue_.empty() && key_state_queue_.empty()) {
                has_pending_keys_.store(false, std::memory_order_relaxed);
            }
            FireProtectedIrq(0x09, cpu);
            return;
        }
        if (key_state_queue_.empty()) {
            kbd_scancode_queue_.clear();
            has_pending_keys_.store(false, std::memory_order_relaxed);
        }
    }

    // Throttle steady_clock::now() syscalls (check every 4th tick = ~16K guest cycles = ~0.3ms)
    if ((++step_tick_div_ & 3u) != 0u) return;

    const auto now = std::chrono::steady_clock::now();

    if (has_deferred_releases_.load(std::memory_order_acquire)) {
        ProcessDeferredKeyReleases(now);
        if (has_pending_keys_.load(std::memory_order_acquire)) {
            SyncHeldKeysToGuest(cpu);
        }
    }

    // Advance Sound Blaster DMA audio stream & fire IRQ7/IRQ5 when a block finishes
    if (sb_dma_active_) {
        AdvanceSoundBlasterDma(cpu, now);
        if (!cpu.iflag()) return; // SB IRQ was just entered
    }

    // Deliver PIT IRQ0 (INT 08h) paced to real wall-clock time at programmed PIT frequency
    // (18.2 Hz default or 64 Hz in GP2).
    // Anti-spiral-of-death guard for 26-car 3D races:
    //   In 3D race mode, require BOTH real wall-clock period AND a minimum guest instruction budget
    //   (~1.5M cycles per 64Hz tick) before firing the next IRQ0. This mathematically prevents
    //   26-car physics ticks from piling up when a single frame takes >15.6ms on mid-range ARM CPUs
    //   (eliminating the 1-2 FPS timer spiral of death while keeping 1.0x real-time speed when fast).
    const uint64_t period_us = std::clamp<uint64_t>(
        (static_cast<uint64_t>(pit_reload_) * 1000000ull) / 1193182ull, 2000ull, 55000ull);
    const uint64_t elapsed_us = static_cast<uint64_t>(
        std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(now - last_irq0_time_).count()));

    bool fire_irq0 = false;
    if (in_race_cached_) {
        // Anti-spiral-of-death cap: allow at most 4 PIT IRQ0 ticks (62.5ms @ 64Hz) per rendered
        // 3D VGA frame. At >= 16 FPS this runs at full 1.0x real-time 64Hz; under heavy 26-car
        // load on mid-range ARM CPUs it prevents physics catch-up loops from ever spiraling to 1-2 FPS.
        constexpr uint32_t kMaxIrq0PerRenderedFrame = 4u;
        if (irq0_since_vga_frame_ < kMaxIrq0PerRenderedFrame) {
            if (elapsed_us >= period_us) {
                fire_irq0 = true;
            }
        } else {
            const uint64_t since_vga_ms = static_cast<uint64_t>(
                std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                         now - last_vga_frame_time_).count()));
            if (since_vga_ms >= 150ull && elapsed_us >= 40000ull) {
                fire_irq0 = true;
            }
        }
    } else {
        if (elapsed_us >= period_us || cpu.cycle_count >= next_irq0_cycle_) {
            fire_irq0 = true;
        }
    }

    if (fire_irq0) {
        last_irq0_time_ = now;
        last_irq0_cycle_ = cpu.cycle_count;
        next_irq0_cycle_ = cpu.cycle_count + 2000000ull;
        pit_ticks_++;
        if (in_race_cached_) {
            irq0_since_vga_frame_++;
        }
        FireProtectedIrq(0x08, cpu);
    }
}

void HALDosDpmi::OnFrameTick(gp2::recomp::X86CPUState& cpu) {
    const auto now = std::chrono::steady_clock::now();
    if (cpu.vesa_bank_dirty) {
        uint32_t flushed = cpu.vesa_bank_bytes;
        cpu.vesa_bank_dirty = false;
        cpu.vesa_bank_bytes = 0;
        if (cpu.hal) {
            cpu.hal->OnVideoMemoryWrite(0xE0000000u, flushed);
        } else if (video_) {
            video_->MarkDirty();
        }
    }
    in_race_cached_ = IsInGp2RaceMode(cpu);

    // Track 3D Cockpit -> 2D ESC Menu -> Return to Cockpit transitions.
    // GP2 automatically enters PAUSED mode on Return to Cockpit; once the cockpit fade-in
    // finishes (~300 ms and >= 2 VGA frames), send a single 'P' (0x19, 115 ms hold) if GP2's
    // internal pause flag (0x00363F06 == 0xFFFF) is active so racing resumes seamlessly.
    if (prev_in_race_ && !in_race_cached_) {
        left_race_for_menu_ = true;
        auto_unpause_armed_ = false;
        auto_unpause_vga_frames_ = 0;
        auto_unpause_attempts_ = 0;
    } else if (!prev_in_race_ && in_race_cached_) {
        if (left_race_for_menu_) {
            left_race_for_menu_ = false;
            auto_unpause_armed_ = true;
            auto_unpause_vga_frames_ = 0;
            auto_unpause_attempts_ = 0;
            auto_unpause_at_ = now + std::chrono::milliseconds(300);
        }
    }
    prev_in_race_ = in_race_cached_;

    if (auto_unpause_armed_ && in_race_cached_) {
        const bool is_gp2_paused =
            (cpu.mem_size > 0x00363F08u && cpu.read16(0x00363F06u) == 0xFFFFu);
        if (!is_gp2_paused) {
            // Already running (either unpaused cleanly or fresh race start) -> disarm immediately
            auto_unpause_armed_ = false;
        } else if (now >= auto_unpause_at_ && auto_unpause_vga_frames_ >= 2u) {
            // GP2 is still in PAUSED state after returning from ESC menu; send a 115ms 'P' pulse.
            // If GP2 was still finishing its cockpit fade-in and ignored the pulse, re-check in 300ms
            // (disarms on the very next frame the moment 0x00363F06 flips back to 0x0000).
            PushKey('p', 0x19u);
            auto_unpause_attempts_++;
            if (auto_unpause_attempts_ >= 8u) {
                auto_unpause_armed_ = false;
            } else {
                auto_unpause_at_ = now + std::chrono::milliseconds(300);
            }
        }
    }

    if (has_deferred_releases_.load(std::memory_order_acquire)) {
        ProcessDeferredKeyReleases(now);
    }
    if (has_pending_keys_.load(std::memory_order_acquire) || drv_any_active_) {
        SyncHeldKeysToGuest(cpu);
    }
    pit_ticks_++;
    if (cpu.iflag()) {
        DispatchMouseCallback(cpu);
        if (sb_dma_active_) {
            AdvanceSoundBlasterDma(cpu, now);
        }
    }
}

} // namespace gp2::hal
