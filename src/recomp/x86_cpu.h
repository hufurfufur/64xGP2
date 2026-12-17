#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#define GP2_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define GP2_ALWAYS_INLINE inline
#endif

namespace gp2::hal {
class HALInterface;
}

namespace gp2::recomp {

enum EFlagsBits : uint32_t {
    FLAG_CF = 1u << 0,
    FLAG_PF = 1u << 2,
    FLAG_AF = 1u << 4,
    FLAG_ZF = 1u << 6,
    FLAG_SF = 1u << 7,
    FLAG_IF = 1u << 9,
    FLAG_DF = 1u << 10,
    FLAG_OF = 1u << 11,
};

struct X86CPUState {
    // General-purpose registers in x86 encoding order: EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI
    uint32_t regs[8]{};
    uint32_t eip = 0;
    uint32_t eflags = 0x00000202u;

    // Segment registers (ES, CS, SS, DS, FS, GS)
    uint16_t seg[6]{};
    uint32_t seg_base[6]{}; // Support DPMI non-zero bases (e.g., 0xA0000 selector)

    // x87 FPU stack
    double fpu_st[8]{};
    int fpu_top = 0;
    uint16_t fpu_cw = 0x037Fu;
    uint16_t fpu_sw = 0;

    // Flat guest memory + VESA LFB mapping
    uint8_t* mem = nullptr;
    uint32_t mem_size = 0;

    // Optional VESA linear framebuffer alias (guest addr >= vesa_lfb_base)
    uint32_t vesa_lfb_base = 0xE0000000u;
    uint8_t* vesa_lfb_ptr = nullptr;
    uint32_t vesa_lfb_size = 0;

    // Direct zero-overhead pointer to active 64KB VESA bank in vesa_lfb_ptr (VESA 0x101/0x103)
    uint8_t* vesa_bank_ptr = nullptr;
    bool vesa_bank_dirty = false;
    uint32_t vesa_bank_bytes = 0;

    bool halted = false;
    int exit_code = 0;
    uint64_t cycle_count = 0;

    gp2::hal::HALInterface* hal = nullptr;

    // Named register helpers
    uint32_t& eax() { return regs[0]; }
    uint32_t& ecx() { return regs[1]; }
    uint32_t& edx() { return regs[2]; }
    uint32_t& ebx() { return regs[3]; }
    uint32_t& esp() { return regs[4]; }
    uint32_t& ebp() { return regs[5]; }
    uint32_t& esi() { return regs[6]; }
    uint32_t& edi() { return regs[7]; }

    uint16_t reg16(int idx) const { return static_cast<uint16_t>(regs[idx] & 0xFFFFu); }
    void set_reg16(int idx, uint16_t v) { regs[idx] = (regs[idx] & 0xFFFF0000u) | v; }

    uint8_t reg8(int idx) const {
        if (idx < 4) return static_cast<uint8_t>(regs[idx] & 0xFFu);
        return static_cast<uint8_t>((regs[idx - 4] >> 8) & 0xFFu);
    }
    void set_reg8(int idx, uint8_t v) {
        if (idx < 4) {
            regs[idx] = (regs[idx] & 0xFFFFFF00u) | v;
        } else {
            int r = idx - 4;
            regs[r] = (regs[r] & 0xFFFF00FFu) | (static_cast<uint32_t>(v) << 8);
        }
    }

    bool cf() const { return (eflags & FLAG_CF) != 0; }
    bool pf() const { return (eflags & FLAG_PF) != 0; }
    bool af() const { return (eflags & FLAG_AF) != 0; }
    bool zf() const { return (eflags & FLAG_ZF) != 0; }
    bool sf() const { return (eflags & FLAG_SF) != 0; }
    bool iflag() const { return (eflags & FLAG_IF) != 0; }
    bool df() const { return (eflags & FLAG_DF) != 0; }
    bool of() const { return (eflags & FLAG_OF) != 0; }

    void set_flag(uint32_t bit, bool v) {
        if (v) eflags |= bit;
        else eflags &= ~bit;
    }

    GP2_ALWAYS_INLINE uint8_t read8(uint32_t addr) const {
        if (__builtin_expect(addr < mem_size, 1)) return mem[addr];
        if (vesa_lfb_ptr && addr >= vesa_lfb_base && addr - vesa_lfb_base < vesa_lfb_size) {
            return vesa_lfb_ptr[addr - vesa_lfb_base];
        }
        return 0;
    }
    GP2_ALWAYS_INLINE uint16_t read16(uint32_t addr) const {
        if (__builtin_expect(addr + 2 <= mem_size, 1)) {
            uint16_t v;
            std::memcpy(&v, &mem[addr], 2);
            return v;
        }
        return static_cast<uint16_t>(read8(addr)) | (static_cast<uint16_t>(read8(addr + 1)) << 8);
    }
    GP2_ALWAYS_INLINE uint32_t read32(uint32_t addr) const {
        if (__builtin_expect(addr + 4 <= mem_size, 1)) {
            uint32_t v;
            std::memcpy(&v, &mem[addr], 4);
            return v;
        }
        return static_cast<uint32_t>(read16(addr)) | (static_cast<uint32_t>(read16(addr + 2)) << 16);
    }

    GP2_ALWAYS_INLINE void write8(uint32_t addr, uint8_t v) {
        if (__builtin_expect(addr < mem_size, 1)) {
            mem[addr] = v;
            if (__builtin_expect((addr - 0xA0000u) < 0x20000u, 0)) {
                if (__builtin_expect(vesa_bank_ptr != nullptr && addr < 0xB0000u, 1)) {
                    vesa_bank_ptr[addr - 0xA0000u] = v;
                    vesa_bank_dirty = true;
                    vesa_bank_bytes += 1u;
                } else {
                    WriteVgaNotify(addr, 1);
                }
            }
            return;
        }
        WriteLfb8(addr, v);
    }
    GP2_ALWAYS_INLINE void write16(uint32_t addr, uint16_t v) {
        if (__builtin_expect(addr + 2 <= mem_size, 1)) {
            std::memcpy(&mem[addr], &v, 2);
            if (__builtin_expect((addr - 0xA0000u) < 0x20000u, 0)) {
                if (__builtin_expect(vesa_bank_ptr != nullptr && addr + 2u <= 0xB0000u, 1)) {
                    std::memcpy(&vesa_bank_ptr[addr - 0xA0000u], &v, 2);
                    vesa_bank_dirty = true;
                    vesa_bank_bytes += 2u;
                } else {
                    WriteVgaNotify(addr, 2);
                }
            }
            return;
        }
        WriteLfb8(addr, static_cast<uint8_t>(v & 0xFFu));
        WriteLfb8(addr + 1, static_cast<uint8_t>((v >> 8) & 0xFFu));
    }
    GP2_ALWAYS_INLINE void write32(uint32_t addr, uint32_t v) {
        if (__builtin_expect(addr + 4 <= mem_size, 1)) {
            std::memcpy(&mem[addr], &v, 4);
            if (__builtin_expect((addr - 0xA0000u) < 0x20000u, 0)) {
                if (__builtin_expect(vesa_bank_ptr != nullptr && addr + 4u <= 0xB0000u, 1)) {
                    std::memcpy(&vesa_bank_ptr[addr - 0xA0000u], &v, 4);
                    vesa_bank_dirty = true;
                    vesa_bank_bytes += 4u;
                } else {
                    WriteVgaNotify(addr, 4);
                }
            }
            return;
        }
        WriteLfb32(addr, v);
    }

    void WriteVgaNotify(uint32_t addr, uint32_t size);
    void WriteLfb8(uint32_t addr, uint8_t v);
    void WriteLfb32(uint32_t addr, uint32_t v);

    GP2_ALWAYS_INLINE void push16(uint16_t v) {
        regs[4] -= 2;
        write16(regs[4], v);
    }
    GP2_ALWAYS_INLINE uint16_t pop16() {
        uint16_t v = read16(regs[4]);
        regs[4] += 2;
        return v;
    }
    GP2_ALWAYS_INLINE void push32(uint32_t v) {
        regs[4] -= 4;
        write32(regs[4], v);
    }
    GP2_ALWAYS_INLINE uint32_t pop32() {
        uint32_t v = read32(regs[4]);
        regs[4] += 4;
        return v;
    }

    // FPU stack helpers
    double& st(int i) { return fpu_st[(fpu_top + i) & 7]; }
    void fpu_push(double v) {
        fpu_top = (fpu_top - 1) & 7;
        fpu_st[fpu_top] = v;
    }
    double fpu_pop() {
        double v = fpu_st[fpu_top];
        fpu_top = (fpu_top + 1) & 7;
        return v;
    }
};

} // namespace gp2::recomp
