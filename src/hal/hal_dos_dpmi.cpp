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
    next_handle_ = 5;
    open_files_.clear();
    return true;
}

void HALDosDpmi::Shutdown() {
    for (auto& [fd, fp] : open_files_) {
        if (fp) std::fclose(fp);
    }
    open_files_.clear();
}

void HALDosDpmi::PushKey(uint8_t ascii, uint8_t scancode) {
    key_queue_.push_back(KeyEvent{ascii, scancode});
    kbd_last_scancode_ = scancode;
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
        case 0x16: HandleInt16(cpu); break;
        case 0x21: HandleInt21(cpu); break;
        case 0x2F: HandleInt2F(cpu); break;
        case 0x31: HandleInt31(cpu); break;
        case 0x33: HandleInt33(cpu); break;
        default: break;
    }
}

void HALDosDpmi::HandleInt10(gp2::recomp::X86CPUState& cpu) {
    uint8_t ah = cpu.reg8(4); // AH
    uint16_t ax = cpu.reg16(0);

    if (ah == 0x00) {
        if (video_) video_->SetMode(cpu.reg8(0));
        return;
    }
    if (ah == 0x0F) {
        cpu.set_reg8(0, static_cast<uint8_t>(video_ ? (video_->current_mode() & 0xFFu) : 0x03));
        cpu.set_reg8(4, 80); // 80 columns
        cpu.set_reg8(7, 0);  // active page
        return;
    }
    if (ah == 0x10 && cpu.reg8(0) == 0x12 && video_) {
        // Set block of DAC registers: BX=start, CX=count, ES:DX=palette
        uint16_t start = cpu.reg16(3);
        uint16_t count = cpu.reg16(1);
        uint32_t ptr = cpu.edx();
        for (uint16_t i = 0; i < count; ++i) {
            video_->OutPort(0x3C8, static_cast<uint8_t>((start + i) & 0xFFu));
            video_->OutPort(0x3C9, cpu.read8(ptr + i * 3u + 0u));
            video_->OutPort(0x3C9, cpu.read8(ptr + i * 3u + 1u));
            video_->OutPort(0x3C9, cpu.read8(ptr + i * 3u + 2u));
        }
        return;
    }

    // VESA VBE 2.0 Extensions (AX = 4Fxx)
    if (ax == 0x4F00) {
        uint32_t buf = cpu.edi();
        cpu.write32(buf + 0, 0x41534556u); // "VESA"
        cpu.write16(buf + 4, 0x0200u);     // VBE 2.0
        uint32_t oem_str = buf + 256u;
        WriteGuestString(cpu, oem_str, "GP2Recomp VBE2.0");
        cpu.write32(buf + 6, oem_str);
        cpu.write32(buf + 10, 0x00000001u); // 8-bit DAC capable
        uint32_t modes_ptr = buf + 300u;
        cpu.write16(modes_ptr + 0, 0x0100u);
        cpu.write16(modes_ptr + 2, 0x0101u);
        cpu.write16(modes_ptr + 4, 0x0103u);
        cpu.write16(modes_ptr + 6, 0xFFFFu);
        cpu.write32(buf + 14, modes_ptr);
        cpu.write16(buf + 18, 32); // 32 * 64KB = 2 MB VRAM
        cpu.set_reg16(0, 0x004Fu);
        return;
    }
    if (ax == 0x4F01) {
        uint16_t mode = cpu.reg16(1) & 0x3FFFu;
        uint32_t info = cpu.edi();
        for (uint32_t i = 0; i < 256; ++i) cpu.write8(info + i, 0);
        uint16_t w = 640, h = 480;
        if (mode == 0x100) { w = 640; h = 400; }
        else if (mode == 0x103) { w = 800; h = 600; }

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
        case 0x19: // Get current drive (2 = C:)
            cpu.set_reg8(0, 2);
            break;
        case 0x1A: // Set DTA
            dta_addr_ = cpu.edx();
            break;
        case 0x25: // Set interrupt vector
            prot_ivect_[cpu.reg8(0)] = {cpu.seg[3], cpu.edx()};
            break;
        case 0x2A: { // Get date
            std::time_t now = std::time(nullptr);
            std::tm* tm_info = std::localtime(&now);
            if (tm_info) {
                cpu.set_reg16(1, static_cast<uint16_t>(tm_info->tm_year + 1900));
                cpu.set_reg8(6, static_cast<uint8_t>(tm_info->tm_mon + 1)); // DH
                cpu.set_reg8(2, static_cast<uint8_t>(tm_info->tm_mday));    // DL
                cpu.set_reg8(0, static_cast<uint8_t>(tm_info->tm_wday));
            }
            break;
        }
        case 0x2C: { // Get time
            std::time_t now = std::time(nullptr);
            std::tm* tm_info = std::localtime(&now);
            if (tm_info) {
                cpu.set_reg8(5, static_cast<uint8_t>(tm_info->tm_hour)); // CH
                cpu.set_reg8(1, static_cast<uint8_t>(tm_info->tm_min));  // CL
                cpu.set_reg8(6, static_cast<uint8_t>(tm_info->tm_sec));  // DH
                cpu.set_reg8(2, 0);
            }
            break;
        }
        case 0x30: // Get DOS version (6.22)
            cpu.set_reg8(0, 6);
            cpu.set_reg8(4, 22);
            break;
        case 0x35: { // Get interrupt vector
            auto it = prot_ivect_.find(cpu.reg8(0));
            if (it != prot_ivect_.end()) {
                cpu.seg[0] = it->second.first;
                cpu.ebx() = it->second.second;
            } else {
                cpu.seg[0] = cpu.seg[1];
                cpu.ebx() = 0;
            }
            break;
        }
        case 0x3C: // Create file
        case 0x3D: { // Open file
            std::string dos_path = ReadGuestCString(cpu, cpu.edx());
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
        case 0x3F: { // Read file: BX=handle, CX/ECX=count, EDX=buf
            int fd = static_cast<int>(cpu.reg16(3));
            uint32_t count = cpu.ecx();
            uint32_t dst = cpu.edx();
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
            uint32_t src = cpu.edx();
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
        case 0x44: // IOCTL
            cpu.set_reg16(2, 0x80D3u);
            break;
        case 0x47: // Get current dir
            WriteGuestString(cpu, cpu.esi(), "GP2");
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
        case 0x4C: // Exit
            cpu.exit_code = cpu.reg8(0);
            cpu.halted = true;
            break;
        case 0x4E: // FindFirst
        case 0x4F: { // FindNext
            if (ah == 0x4E && byoa_) {
                std::string spec = ReadGuestCString(cpu, cpu.edx());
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
            auto it = prot_ivect_.find(cpu.reg8(3));
            cpu.set_reg16(1, it != prot_ivect_.end() ? it->second.first : cpu.seg[1]);
            cpu.edx() = it != prot_ivect_.end() ? it->second.second : 0;
            break;
        }
        case 0x0205: // Set protected-mode interrupt vector
            prot_ivect_[cpu.reg8(3)] = {cpu.reg16(1), cpu.edx()};
            break;
        case 0x0300: { // Simulate real-mode interrupt (BL=int, ES:EDI=DPMI_REGS)
            uint8_t vec = cpu.reg8(3);
            uint32_t r = cpu.edi();
            gp2::recomp::X86CPUState rm = cpu;
            rm.edi() = cpu.read32(r + 0x00);
            rm.esi() = cpu.read32(r + 0x04);
            rm.ebp() = cpu.read32(r + 0x08);
            rm.ebx() = cpu.read32(r + 0x10);
            rm.edx() = cpu.read32(r + 0x14);
            rm.ecx() = cpu.read32(r + 0x18);
            rm.eax() = cpu.read32(r + 0x1C);
            // Convert real-mode ES segment to flat linear buffer if non-zero
            uint16_t rm_es = cpu.read16(r + 0x22);
            if (rm_es != 0) rm.edi() = (static_cast<uint32_t>(rm_es) << 4) + (rm.edi() & 0xFFFFu);
            OnInterrupt(vec, rm);
            cpu.write32(r + 0x00, rm.edi());
            cpu.write32(r + 0x04, rm.esi());
            cpu.write32(r + 0x10, rm.ebx());
            cpu.write32(r + 0x14, rm.edx());
            cpu.write32(r + 0x18, rm.ecx());
            cpu.write32(r + 0x1C, rm.eax());
            break;
        }
        case 0x0500: { // Get free memory info
            uint32_t buf = cpu.edi();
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
            cpu.set_reg16(0, 0xFFFFu);
            cpu.set_reg16(3, 2u);
            break;
        case 0x0003: // Get position & buttons
            cpu.set_reg16(3, touch_.mouse_buttons);
            cpu.set_reg16(1, static_cast<uint16_t>(std::clamp(touch_.mouse_x, 0, 639)));
            cpu.set_reg16(2, static_cast<uint16_t>(std::clamp(touch_.mouse_y, 0, 479)));
            break;
        default:
            break;
    }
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
        return key_queue_.empty() ? 0x00u : 0x01u;
    }
    if (port >= 0x40 && port <= 0x43) {
        pit_ticks_ += 17;
        return pit_ticks_ & 0xFFu;
    }
    return 0xFFu;
}

void HALDosDpmi::PortOut(uint16_t port, uint32_t value, int /*width_bytes*/) {
    if (port >= 0x3C0 && port <= 0x3DF && video_) {
        video_->OutPort(port, static_cast<uint8_t>(value & 0xFFu));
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

void HALDosDpmi::OnFrameTick(gp2::recomp::X86CPUState& /*cpu*/) {
    pit_ticks_++;
}

} // namespace gp2::hal
