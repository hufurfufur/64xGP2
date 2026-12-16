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
    in_mouse_cb_ = false;
    pit_ticks_ = 0;
    pit_reload_ = 65536;
    pit_latch_ = 0;
    pit_latch_hi_ = false;
    pit_write_hi_ = false;
    pit_write_lo_ = 0;
    next_irq0_cycle_ = 10000;
    kbd_last_scancode_ = 0;
    current_dos_dir_.clear();
    sb_read_queue_.clear();
    sb_reset_state_ = 0;
    sb_mixer_index_ = 0;
    std::memset(sb_mixer_regs_, 0, sizeof(sb_mixer_regs_));
    sb_mixer_regs_[0x80] = 0x02; // IRQ 5
    sb_mixer_regs_[0x81] = 0x22; // DMA 1 & 5
    sb_cmd_ = 0;
    sb_cmd_params_left_ = 0;
    return true;
}

void HALDosDpmi::Shutdown() {
    for (auto& [fd, fp] : open_files_) {
        if (fp) std::fclose(fp);
    }
    open_files_.clear();
}

void HALDosDpmi::PushKey(uint8_t ascii, uint8_t scancode) {
    std::lock_guard<std::mutex> lk(input_mutex_);
    key_queue_.push_back(KeyEvent{ascii, scancode});
    if (scancode != 0) {
        kbd_scancode_queue_.push_back(scancode);
        kbd_scancode_queue_.push_back(static_cast<uint8_t>(scancode | 0x80u)); // key release
        kbd_last_scancode_ = scancode;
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

    if (ah == 0x00) {
        uint8_t mode = cpu.reg8(0) & 0x7Fu;
        if (video_) video_->SetMode(mode);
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
        if (video_ && cpu.reg8(7) == 0) { // BH=0 -> set bank
            video_->SetVesaBank(cpu.reg16(2));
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
        case 0x0100: { // Allocate DOS memory block (BX=paragraphs)
            uint32_t bytes = static_cast<uint32_t>(cpu.reg16(3)) * 16u;
            uint32_t addr = dos_low_cursor_;
            dos_low_cursor_ += (bytes + 15u) & ~15u;
            uint16_t sel = next_selector_;
            next_selector_ += 8;
            selector_bases_[sel] = addr;
            cpu.set_reg16(0, static_cast<uint16_t>(addr >> 4));
            cpu.set_reg16(2, sel);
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
    cpu.esi() = static_cast<uint32_t>(cur_x);
    cpu.edi() = static_cast<uint32_t>(cur_y);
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
    if (port == 0x201) {
        // Gameport Joystick: bits 4-7 buttons (active low), bits 0-3 axis discharge
        uint8_t val = 0xF0u;
        if (touch_.throttle) val &= ~0x10u; // Button 1
        if (touch_.brake) val &= ~0x20u;    // Button 2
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
    if (port >= 0x41 && port <= 0x43) {
        pit_ticks_ += 17;
        return pit_ticks_ & 0xFFu;
    }
    if (port == 0x61) {
        // System control port B (bit 4 refresh toggle, bit 5 PIT channel 2 output)
        pit_ticks_++;
        return (pit_ticks_ & 1u) ? 0x30u : 0x20u;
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
                return sb_read_queue_.empty() ? 0x00u : 0x80u;
            case 0x0F: // 16-bit IRQ Ack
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
    // Sound Blaster 16 DSP / Mixer ports
    if ((port >= 0x220 && port <= 0x22F) || (port >= 0x240 && port <= 0x24F) ||
        (port >= 0x260 && port <= 0x26F) || (port >= 0x280 && port <= 0x28F)) {
        uint16_t reg = port & 0x0Fu;
        uint8_t v = static_cast<uint8_t>(value & 0xFFu);
        if (reg == 0x04) {
            sb_mixer_index_ = v;
        } else if (reg == 0x05) {
            sb_mixer_regs_[sb_mixer_index_] = v;
        } else if (reg == 0x06) { // DSP Reset
            if (v == 1) {
                sb_reset_state_ = 1;
            } else if (v == 0 && sb_reset_state_ == 1) {
                sb_reset_state_ = 0;
                sb_read_queue_.clear();
                sb_read_queue_.push_back(0xAAu); // DSP reset OK
                sb_cmd_params_left_ = 0;
            }
        } else if (reg == 0x0C) { // DSP Command / Data
            if (sb_cmd_params_left_ > 0) {
                sb_cmd_params_left_--;
                if (sb_cmd_ == 0xE0) { // DSP Identification (invert byte)
                    sb_read_queue_.push_back(static_cast<uint8_t>(~v));
                }
            } else {
                sb_cmd_ = v;
                switch (v) {
                    case 0xE1: // Get DSP version (SB16 4.05)
                        sb_read_queue_.push_back(0x04u);
                        sb_read_queue_.push_back(0x05u);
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
    if (port == 0x43) {
        uint8_t cmd = static_cast<uint8_t>(value & 0xFFu);
        if ((cmd & 0xC0u) == 0x00u) { // Channel 0
            uint8_t access = (cmd >> 4) & 0x03u;
            if (access == 0) {
                // Latch counter 0
                pit_ticks_ += 23;
                pit_latch_ = static_cast<uint16_t>((pit_reload_ - (pit_ticks_ % pit_reload_)) & 0xFFFFu);
                pit_latch_hi_ = false;
            } else {
                pit_write_hi_ = false;
            }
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
    } else if (guest_addr >= 0xE0000000u) {
        video_->WriteLfbMemory(guest_addr - 0xE0000000u, size);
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

void HALDosDpmi::OnStepTick(gp2::recomp::X86CPUState& cpu) {
    if (!cpu.iflag()) return;

    // Deliver queued keyboard IRQ1 if game hooked INT 09h
    {
        std::lock_guard<std::mutex> lk(input_mutex_);
        if (!kbd_scancode_queue_.empty() && prot_ivect_.find(0x09) != prot_ivect_.end()) {
            kbd_last_scancode_ = kbd_scancode_queue_.front();
            kbd_scancode_queue_.pop_front();
            FireProtectedIrq(0x09, cpu);
            return;
        }
    }

    // Deliver PIT IRQ0 (INT 08h) scaled by programmed PIT channel 0 divisor
    if (cpu.cycle_count >= next_irq0_cycle_) {
        // Base ~15,000 cycles for 18.2 Hz (divisor 65536), faster for smaller divisors
        uint64_t interval = std::clamp<uint64_t>((static_cast<uint64_t>(pit_reload_) * 16000ull) / 65536ull, 2000ull, 25000ull);
        next_irq0_cycle_ = cpu.cycle_count + interval;
        pit_ticks_++;
        FireProtectedIrq(0x08, cpu);
    }
}

void HALDosDpmi::OnFrameTick(gp2::recomp::X86CPUState& cpu) {
    pit_ticks_++;
    if (cpu.iflag()) {
        DispatchMouseCallback(cpu);
        if (cpu.cycle_count >= next_irq0_cycle_) {
            next_irq0_cycle_ = cpu.cycle_count + 4000ull;
            FireProtectedIrq(0x08, cpu);
        }
    }
}

} // namespace gp2::hal
