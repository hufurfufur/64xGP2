#include "recomp_runtime.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace gp2::recomp {

thread_local RecompRuntime* RecompRuntime::s_current_ = nullptr;

namespace {

static constexpr uint8_t kParityEven[256] = {
    1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
    0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
    0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
    1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
    0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,
    1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
    1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1,0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,
    0,1,1,0,1,0,0,1,1,0,0,1,0,1,1,0,1,0,0,1,0,1,1,0,0,1,1,0,1,0,0,1
};

inline bool ParityEven(uint8_t v) {
    return kParityEven[v] != 0;
}

static constexpr bool IsPrefixByte(uint8_t p) {
    return p == 0x66 || p == 0x67 || p == 0xF3 || p == 0xF2 || p == 0xF0 ||
           p == 0x26 || p == 0x2E || p == 0x36 || p == 0x3E || p == 0x64 || p == 0x65;
}

static constexpr uint32_t kLogicFlagsMask = FLAG_CF | FLAG_OF | FLAG_ZF | FLAG_SF | FLAG_PF;
static constexpr uint32_t kArithFlagsMask = FLAG_CF | FLAG_OF | FLAG_ZF | FLAG_SF | FLAG_PF | FLAG_AF;

inline void SetFlagsLogic(X86CPUState& cpu, uint32_t res, int bits) {
    uint32_t mask = (bits == 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    uint32_t sign = 1u << (bits - 1);
    res &= mask;
    uint32_t f = cpu.eflags & ~kLogicFlagsMask;
    if (res == 0) f |= FLAG_ZF;
    if (res & sign) f |= FLAG_SF;
    if (kParityEven[res & 0xFFu]) f |= FLAG_PF;
    cpu.eflags = f;
}

inline uint32_t AddWithFlags(X86CPUState& cpu, uint32_t a, uint32_t b, uint32_t carry_in, int bits) {
    uint64_t mask = (bits == 32) ? 0xFFFFFFFFull : ((1ull << bits) - 1ull);
    uint64_t sign = 1ull << (bits - 1);
    uint64_t ua = a & mask;
    uint64_t ub = b & mask;
    uint64_t sum = ua + ub + carry_in;
    uint64_t res = sum & mask;

    uint32_t f = cpu.eflags & ~kArithFlagsMask;
    if (sum > mask) f |= FLAG_CF;
    if (res == 0) f |= FLAG_ZF;
    if (res & sign) f |= FLAG_SF;
    if (kParityEven[res & 0xFFu]) f |= FLAG_PF;
    if ((ua ^ ub ^ res) & 0x10u) f |= FLAG_AF;
    if (((ua ^ res) & (ub ^ res)) & sign) f |= FLAG_OF;
    cpu.eflags = f;
    return static_cast<uint32_t>(res);
}

inline uint32_t SubWithFlags(X86CPUState& cpu, uint32_t a, uint32_t b, uint32_t borrow_in, int bits) {
    uint64_t mask = (bits == 32) ? 0xFFFFFFFFull : ((1ull << bits) - 1ull);
    uint64_t sign = 1ull << (bits - 1);
    uint64_t ua = a & mask;
    uint64_t ub = b & mask;
    uint64_t diff = ua - ub - borrow_in;
    uint64_t res = diff & mask;

    uint32_t f = cpu.eflags & ~kArithFlagsMask;
    if (ua < ub + borrow_in) f |= FLAG_CF;
    if (res == 0) f |= FLAG_ZF;
    if (res & sign) f |= FLAG_SF;
    if (kParityEven[res & 0xFFu]) f |= FLAG_PF;
    if ((ua ^ ub ^ res) & 0x10u) f |= FLAG_AF;
    if (((ua ^ ub) & (ua ^ res)) & sign) f |= FLAG_OF;
    cpu.eflags = f;
    return static_cast<uint32_t>(res);
}

inline bool EvalCond(const X86CPUState& cpu, uint8_t cc) {
    switch (cc & 0x0F) {
        case 0x0: return cpu.of();
        case 0x1: return !cpu.of();
        case 0x2: return cpu.cf();
        case 0x3: return !cpu.cf();
        case 0x4: return cpu.zf();
        case 0x5: return !cpu.zf();
        case 0x6: return cpu.cf() || cpu.zf();
        case 0x7: return !cpu.cf() && !cpu.zf();
        case 0x8: return cpu.sf();
        case 0x9: return !cpu.sf();
        case 0xA: return cpu.pf();
        case 0xB: return !cpu.pf();
        case 0xC: return cpu.sf() != cpu.of();
        case 0xD: return cpu.sf() == cpu.of();
        case 0xE: return cpu.zf() || (cpu.sf() != cpu.of());
        case 0xF: return !cpu.zf() && (cpu.sf() == cpu.of());
    }
    return false;
}

struct EA {
    bool is_mem = false;
    uint8_t reg = 0;
    uint8_t rm = 0;
    uint32_t addr = 0;
};

inline uint8_t Fetch8(X86CPUState& cpu) { return cpu.read8(cpu.seg_base[1] + cpu.eip++); }
inline uint16_t Fetch16(X86CPUState& cpu) { uint16_t v = cpu.read16(cpu.seg_base[1] + cpu.eip); cpu.eip += 2; return v; }
inline uint32_t Fetch32(X86CPUState& cpu) { uint32_t v = cpu.read32(cpu.seg_base[1] + cpu.eip); cpu.eip += 4; return v; }

inline EA DecodeEA(X86CPUState& cpu, bool addr16, int seg_ovr, bool ignore_seg = false) {
    EA ea;
    uint8_t mrm = Fetch8(cpu);
    uint8_t mod = (mrm >> 6) & 3;
    ea.reg = (mrm >> 3) & 7;
    ea.rm = mrm & 7;

    if (mod == 3) {
        ea.is_mem = false;
        return ea;
    }

    ea.is_mem = true;
    int default_seg = 3; // DS
    if (addr16) {
        uint16_t off = 0;
        if (mod == 0 && ea.rm == 6) {
            off = Fetch16(cpu);
        } else {
            switch (ea.rm) {
                case 0: off = cpu.reg16(3) + cpu.reg16(6); break;
                case 1: off = cpu.reg16(3) + cpu.reg16(7); break;
                case 2: off = cpu.reg16(5) + cpu.reg16(6); default_seg = 2; break;
                case 3: off = cpu.reg16(5) + cpu.reg16(7); default_seg = 2; break;
                case 4: off = cpu.reg16(6); break;
                case 5: off = cpu.reg16(7); break;
                case 6: off = cpu.reg16(5); default_seg = 2; break;
                case 7: off = cpu.reg16(3); break;
            }
            if (mod == 1) off = static_cast<uint16_t>(off + static_cast<int8_t>(Fetch8(cpu)));
            else if (mod == 2) off = static_cast<uint16_t>(off + static_cast<int16_t>(Fetch16(cpu)));
        }
        uint32_t sbase = ignore_seg ? 0u : cpu.seg_base[(seg_ovr >= 0) ? seg_ovr : default_seg];
        ea.addr = sbase + off;
        return ea;
    }

    uint32_t addr = 0;
    if (ea.rm == 4) {
        uint8_t sib = Fetch8(cpu);
        uint8_t scale = 1u << ((sib >> 6) & 3);
        uint8_t index = (sib >> 3) & 7;
        uint8_t base = sib & 7;
        if (!(base == 5 && mod == 0)) {
            addr += cpu.regs[base];
            if (base == 4 || base == 5) default_seg = 2;
        }
        if (index != 4) addr += cpu.regs[index] * scale;
        if (base == 5 && mod == 0) addr += Fetch32(cpu);
    } else if (mod == 0 && ea.rm == 5) {
        addr = Fetch32(cpu);
    } else {
        addr = cpu.regs[ea.rm];
        if (ea.rm == 5) default_seg = 2;
    }

    if (mod == 1) addr += static_cast<int32_t>(static_cast<int8_t>(Fetch8(cpu)));
    else if (mod == 2) addr += Fetch32(cpu);

    uint32_t sbase = ignore_seg ? 0u : cpu.seg_base[(seg_ovr >= 0) ? seg_ovr : default_seg];
    ea.addr = sbase + addr;
    return ea;
}

inline void LoadSeg(X86CPUState& cpu, int sreg, uint16_t sel) {
    sreg &= 7;
    if (sreg >= 6) return;
    cpu.seg[sreg] = sel;
    cpu.seg_base[sreg] = cpu.hal ? cpu.hal->ResolveSelectorBase(sel) : 0u;
}

inline float ReadF32(const X86CPUState& cpu, uint32_t addr) {
    uint32_t u = cpu.read32(addr);
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}
inline void WriteF32(X86CPUState& cpu, uint32_t addr, float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    cpu.write32(addr, u);
}
inline double ReadF64(const X86CPUState& cpu, uint32_t addr) {
    uint64_t u = static_cast<uint64_t>(cpu.read32(addr)) | (static_cast<uint64_t>(cpu.read32(addr + 4)) << 32);
    double d = 0.0;
    std::memcpy(&d, &u, 8);
    return d;
}
inline void WriteF64(X86CPUState& cpu, uint32_t addr, double d) {
    uint64_t u = 0;
    std::memcpy(&u, &d, 8);
    cpu.write32(addr, static_cast<uint32_t>(u & 0xFFFFFFFFu));
    cpu.write32(addr + 4, static_cast<uint32_t>(u >> 32));
}
inline void FpuCompare(X86CPUState& cpu, double a, double b) {
    cpu.fpu_sw &= ~0x4500u; // Clear C3(14), C2(10), C0(8)
    if (std::isnan(a) || std::isnan(b)) {
        cpu.fpu_sw |= 0x4500u;
    } else if (a < b) {
        cpu.fpu_sw |= 0x0100u; // C0=1
    } else if (a == b) {
        cpu.fpu_sw |= 0x4000u; // C3=1
    }
}

void ExecX87(X86CPUState& cpu, uint8_t op, bool addr16, int seg_ovr) {
    EA ea = DecodeEA(cpu, addr16, seg_ovr);
    auto update_top_sw = [&]() {
        cpu.fpu_sw = static_cast<uint16_t>((cpu.fpu_sw & ~0x3800u) | ((cpu.fpu_top & 7) << 11));
    };

    if (ea.is_mem) {
        switch (op) {
            case 0xD8: { // float32 arith
                double v = static_cast<double>(ReadF32(cpu, ea.addr));
                switch (ea.reg) {
                    case 0: cpu.st(0) += v; break;
                    case 1: cpu.st(0) *= v; break;
                    case 2: FpuCompare(cpu, cpu.st(0), v); break;
                    case 3: FpuCompare(cpu, cpu.st(0), v); cpu.fpu_pop(); break;
                    case 4: cpu.st(0) -= v; break;
                    case 5: cpu.st(0) = v - cpu.st(0); break;
                    case 6: cpu.st(0) /= v; break;
                    case 7: cpu.st(0) = v / cpu.st(0); break;
                }
                break;
            }
            case 0xD9: {
                switch (ea.reg) {
                    case 0: cpu.fpu_push(static_cast<double>(ReadF32(cpu, ea.addr))); break;
                    case 2: WriteF32(cpu, ea.addr, static_cast<float>(cpu.st(0))); break;
                    case 3: WriteF32(cpu, ea.addr, static_cast<float>(cpu.fpu_pop())); break;
                    case 5: cpu.fpu_cw = cpu.read16(ea.addr); break;
                    case 7: cpu.write16(ea.addr, cpu.fpu_cw); break;
                    default: break;
                }
                break;
            }
            case 0xDA: { // int32 arith
                double v = static_cast<double>(static_cast<int32_t>(cpu.read32(ea.addr)));
                switch (ea.reg) {
                    case 0: cpu.st(0) += v; break;
                    case 1: cpu.st(0) *= v; break;
                    case 2: FpuCompare(cpu, cpu.st(0), v); break;
                    case 3: FpuCompare(cpu, cpu.st(0), v); cpu.fpu_pop(); break;
                    case 4: cpu.st(0) -= v; break;
                    case 5: cpu.st(0) = v - cpu.st(0); break;
                    case 6: cpu.st(0) /= v; break;
                    case 7: cpu.st(0) = v / cpu.st(0); break;
                }
                break;
            }
            case 0xDB: {
                switch (ea.reg) {
                    case 0: cpu.fpu_push(static_cast<double>(static_cast<int32_t>(cpu.read32(ea.addr)))); break;
                    case 2: cpu.write32(ea.addr, static_cast<uint32_t>(static_cast<int32_t>(std::llrint(cpu.st(0))))); break;
                    case 3: cpu.write32(ea.addr, static_cast<uint32_t>(static_cast<int32_t>(std::llrint(cpu.fpu_pop())))); break;
                    default: break;
                }
                break;
            }
            case 0xDC: { // float64 arith
                double v = ReadF64(cpu, ea.addr);
                switch (ea.reg) {
                    case 0: cpu.st(0) += v; break;
                    case 1: cpu.st(0) *= v; break;
                    case 2: FpuCompare(cpu, cpu.st(0), v); break;
                    case 3: FpuCompare(cpu, cpu.st(0), v); cpu.fpu_pop(); break;
                    case 4: cpu.st(0) -= v; break;
                    case 5: cpu.st(0) = v - cpu.st(0); break;
                    case 6: cpu.st(0) /= v; break;
                    case 7: cpu.st(0) = v / cpu.st(0); break;
                }
                break;
            }
            case 0xDD: {
                switch (ea.reg) {
                    case 0: cpu.fpu_push(ReadF64(cpu, ea.addr)); break;
                    case 2: WriteF64(cpu, ea.addr, cpu.st(0)); break;
                    case 3: WriteF64(cpu, ea.addr, cpu.fpu_pop()); break;
                    case 7: update_top_sw(); cpu.write16(ea.addr, cpu.fpu_sw); break;
                    default: break;
                }
                break;
            }
            case 0xDE: { // int16 arith
                double v = static_cast<double>(static_cast<int16_t>(cpu.read16(ea.addr)));
                switch (ea.reg) {
                    case 0: cpu.st(0) += v; break;
                    case 1: cpu.st(0) *= v; break;
                    case 2: FpuCompare(cpu, cpu.st(0), v); break;
                    case 3: FpuCompare(cpu, cpu.st(0), v); cpu.fpu_pop(); break;
                    case 4: cpu.st(0) -= v; break;
                    case 5: cpu.st(0) = v - cpu.st(0); break;
                    case 6: cpu.st(0) /= v; break;
                    case 7: cpu.st(0) = v / cpu.st(0); break;
                }
                break;
            }
            case 0xDF: {
                switch (ea.reg) {
                    case 0: cpu.fpu_push(static_cast<double>(static_cast<int16_t>(cpu.read16(ea.addr)))); break;
                    case 2: cpu.write16(ea.addr, static_cast<uint16_t>(static_cast<int16_t>(std::llrint(cpu.st(0))))); break;
                    case 3: cpu.write16(ea.addr, static_cast<uint16_t>(static_cast<int16_t>(std::llrint(cpu.fpu_pop())))); break;
                    case 5: {
                        int64_t q = static_cast<int64_t>(static_cast<uint64_t>(cpu.read32(ea.addr)) |
                                                         (static_cast<uint64_t>(cpu.read32(ea.addr + 4)) << 32));
                        cpu.fpu_push(static_cast<double>(q));
                        break;
                    }
                    case 7: {
                        int64_t q = static_cast<int64_t>(std::llrint(cpu.fpu_pop()));
                        cpu.write32(ea.addr, static_cast<uint32_t>(static_cast<uint64_t>(q) & 0xFFFFFFFFu));
                        cpu.write32(ea.addr + 4, static_cast<uint32_t>(static_cast<uint64_t>(q) >> 32));
                        break;
                    }
                    default: break;
                }
                break;
            }
        }
        update_top_sw();
        return;
    }

    // Register-register x87 instructions (mod == 3)
    const int i = ea.rm;
    switch (op) {
        case 0xD8:
            switch (ea.reg) {
                case 0: cpu.st(0) += cpu.st(i); break;
                case 1: cpu.st(0) *= cpu.st(i); break;
                case 2: FpuCompare(cpu, cpu.st(0), cpu.st(i)); break;
                case 3: FpuCompare(cpu, cpu.st(0), cpu.st(i)); cpu.fpu_pop(); break;
                case 4: cpu.st(0) -= cpu.st(i); break;
                case 5: cpu.st(0) = cpu.st(i) - cpu.st(0); break;
                case 6: cpu.st(0) /= cpu.st(i); break;
                case 7: cpu.st(0) = cpu.st(i) / cpu.st(0); break;
            }
            break;
        case 0xD9:
            switch (ea.reg) {
                case 0: cpu.fpu_push(cpu.st(i)); break;
                case 1: std::swap(cpu.st(0), cpu.st(i)); break;
                case 4:
                    if (i == 0) cpu.st(0) = -cpu.st(0);       // FCHS
                    else if (i == 1) cpu.st(0) = std::fabs(cpu.st(0)); // FABS
                    else if (i == 4) FpuCompare(cpu, cpu.st(0), 0.0);  // FTST
                    break;
                case 5:
                    if (i == 0) cpu.fpu_push(1.0);
                    else if (i == 3) cpu.fpu_push(3.14159265358979323846);
                    else if (i == 6) cpu.fpu_push(0.0);
                    break;
                case 7:
                    if (i == 2) cpu.st(0) = std::tan(cpu.st(0));
                    else if (i == 3) { double y = cpu.st(1), x = cpu.fpu_pop(); cpu.st(0) = std::atan2(y, x); }
                    else if (i == 4) cpu.st(0) = std::sqrt(cpu.st(0));
                    else if (i == 5) { double a = cpu.st(0); cpu.st(0) = std::sin(a); cpu.fpu_push(std::cos(a)); }
                    else if (i == 6) cpu.st(0) = std::rint(cpu.st(0));
                    else if (i == 7) cpu.st(0) = std::ldexp(cpu.st(0), static_cast<int>(cpu.st(1)));
                    break;
                default:
                    if (ea.reg == 6 && i == 6) cpu.st(0) = std::sin(cpu.st(0));
                    else if (ea.reg == 6 && i == 7) cpu.st(0) = std::cos(cpu.st(0));
                    break;
            }
            break;
        case 0xDA:
            if (ea.reg == 5 && i == 1) { FpuCompare(cpu, cpu.st(0), cpu.st(1)); cpu.fpu_pop(); cpu.fpu_pop(); }
            break;
        case 0xDB:
            if (ea.reg == 4 && i == 3) { // FNINIT
                cpu.fpu_cw = 0x037Fu;
                cpu.fpu_sw = 0;
                cpu.fpu_top = 0;
            }
            break;
        case 0xDC:
            switch (ea.reg) {
                case 0: cpu.st(i) += cpu.st(0); break;
                case 1: cpu.st(i) *= cpu.st(0); break;
                case 4: cpu.st(i) = cpu.st(0) - cpu.st(i); break;
                case 5: cpu.st(i) -= cpu.st(0); break;
                case 6: cpu.st(i) = cpu.st(0) / cpu.st(i); break;
                case 7: cpu.st(i) /= cpu.st(0); break;
                default: break;
            }
            break;
        case 0xDD:
            switch (ea.reg) {
                case 2: cpu.st(i) = cpu.st(0); break;
                case 3: cpu.st(i) = cpu.st(0); cpu.fpu_pop(); break;
                case 4: FpuCompare(cpu, cpu.st(0), cpu.st(i)); break;
                case 5: FpuCompare(cpu, cpu.st(0), cpu.st(i)); cpu.fpu_pop(); break;
                default: break;
            }
            break;
        case 0xDE:
            switch (ea.reg) {
                case 0: cpu.st(i) += cpu.st(0); cpu.fpu_pop(); break;
                case 1: cpu.st(i) *= cpu.st(0); cpu.fpu_pop(); break;
                case 3: FpuCompare(cpu, cpu.st(0), cpu.st(1)); cpu.fpu_pop(); cpu.fpu_pop(); break;
                case 4: cpu.st(i) = cpu.st(0) - cpu.st(i); cpu.fpu_pop(); break;
                case 5: cpu.st(i) -= cpu.st(0); cpu.fpu_pop(); break;
                case 6: cpu.st(i) = cpu.st(0) / cpu.st(i); cpu.fpu_pop(); break;
                case 7: cpu.st(i) /= cpu.st(0); cpu.fpu_pop(); break;
                default: break;
            }
            break;
        case 0xDF:
            if (ea.reg == 4 && i == 0) { // FNSTSW AX
                update_top_sw();
                cpu.set_reg16(0, cpu.fpu_sw);
            }
            break;
    }
    update_top_sw();
}

uint32_t ReadRM(X86CPUState& cpu, const EA& ea, int bits) {
    if (!ea.is_mem) {
        if (bits == 8) return cpu.reg8(ea.rm);
        if (bits == 16) return cpu.reg16(ea.rm);
        return cpu.regs[ea.rm];
    }
    if (bits == 8) return cpu.read8(ea.addr);
    if (bits == 16) return cpu.read16(ea.addr);
    return cpu.read32(ea.addr);
}

void WriteRM(X86CPUState& cpu, const EA& ea, int bits, uint32_t v) {
    if (!ea.is_mem) {
        if (bits == 8) cpu.set_reg8(ea.rm, static_cast<uint8_t>(v));
        else if (bits == 16) cpu.set_reg16(ea.rm, static_cast<uint16_t>(v));
        else cpu.regs[ea.rm] = v;
        return;
    }
    if (bits == 8) cpu.write8(ea.addr, static_cast<uint8_t>(v));
    else if (bits == 16) cpu.write16(ea.addr, static_cast<uint16_t>(v));
    else cpu.write32(ea.addr, v);
}

uint32_t ReadReg(const X86CPUState& cpu, int r, int bits) {
    if (bits == 8) return cpu.reg8(r);
    if (bits == 16) return cpu.reg16(r);
    return cpu.regs[r];
}

void WriteReg(X86CPUState& cpu, int r, int bits, uint32_t v) {
    if (bits == 8) cpu.set_reg8(r, static_cast<uint8_t>(v));
    else if (bits == 16) cpu.set_reg16(r, static_cast<uint16_t>(v));
    else cpu.regs[r] = v;
}

uint32_t ExecAluOp(X86CPUState& cpu, int op_kind, uint32_t dst, uint32_t src, int bits, bool& write_back) {
    write_back = true;
    switch (op_kind & 7) {
        case 0: return AddWithFlags(cpu, dst, src, 0, bits);
        case 1: { uint32_t r = dst | src; SetFlagsLogic(cpu, r, bits); return r; }
        case 2: return AddWithFlags(cpu, dst, src, cpu.cf() ? 1u : 0u, bits);
        case 3: return SubWithFlags(cpu, dst, src, cpu.cf() ? 1u : 0u, bits);
        case 4: { uint32_t r = dst & src; SetFlagsLogic(cpu, r, bits); return r; }
        case 5: return SubWithFlags(cpu, dst, src, 0, bits);
        case 6: { uint32_t r = dst ^ src; SetFlagsLogic(cpu, r, bits); return r; }
        case 7: write_back = false; SubWithFlags(cpu, dst, src, 0, bits); return dst;
    }
    return dst;
}

uint32_t ExecShiftOp(X86CPUState& cpu, int op_kind, uint32_t val, uint8_t count, int bits) {
    count &= 31u;
    if (count == 0) return val;
    uint32_t mask = (bits == 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    uint32_t sign = 1u << (bits - 1);
    val &= mask;
    uint32_t res = val;
    bool cf = cpu.cf();

    switch (op_kind & 7) {
        case 0: // ROL
            for (uint8_t i = 0; i < count; ++i) {
                cf = (res & sign) != 0;
                res = ((res << 1) | (cf ? 1u : 0u)) & mask;
            }
            cpu.set_flag(FLAG_CF, cf);
            break;
        case 1: // ROR
            for (uint8_t i = 0; i < count; ++i) {
                cf = (res & 1u) != 0;
                res = (res >> 1) | (cf ? sign : 0u);
            }
            cpu.set_flag(FLAG_CF, cf);
            break;
        case 2: // RCL
            for (uint8_t i = 0; i < count; ++i) {
                bool next_cf = (res & sign) != 0;
                res = ((res << 1) | (cf ? 1u : 0u)) & mask;
                cf = next_cf;
            }
            cpu.set_flag(FLAG_CF, cf);
            break;
        case 3: // RCR
            for (uint8_t i = 0; i < count; ++i) {
                bool next_cf = (res & 1u) != 0;
                res = (res >> 1) | (cf ? sign : 0u);
                cf = next_cf;
            }
            cpu.set_flag(FLAG_CF, cf);
            break;
        case 4: // SHL
        case 6:
            if (count <= bits) {
                cf = ((val >> (bits - count)) & 1u) != 0;
                res = (count == bits) ? 0u : ((val << count) & mask);
            } else {
                cf = false;
                res = 0;
            }
            cpu.set_flag(FLAG_CF, cf);
            cpu.set_flag(FLAG_ZF, res == 0);
            cpu.set_flag(FLAG_SF, (res & sign) != 0);
            cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
            if (count == 1) cpu.set_flag(FLAG_OF, ((res & sign) != 0) != cf);
            break;
        case 5: // SHR
            if (count <= bits) {
                cf = ((val >> (count - 1)) & 1u) != 0;
                res = (count == bits) ? 0u : (val >> count);
            } else {
                cf = false;
                res = 0;
            }
            cpu.set_flag(FLAG_CF, cf);
            cpu.set_flag(FLAG_ZF, res == 0);
            cpu.set_flag(FLAG_SF, (res & sign) != 0);
            cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
            if (count == 1) cpu.set_flag(FLAG_OF, (val & sign) != 0);
            break;
        case 7: { // SAR
            int32_t sval = (bits == 8) ? static_cast<int8_t>(val)
                         : (bits == 16) ? static_cast<int16_t>(val)
                                        : static_cast<int32_t>(val);
            if (count >= bits) {
                cf = sval < 0;
                res = cf ? mask : 0u;
            } else {
                cf = ((sval >> (count - 1)) & 1) != 0;
                res = static_cast<uint32_t>(sval >> count) & mask;
            }
            cpu.set_flag(FLAG_CF, cf);
            cpu.set_flag(FLAG_ZF, res == 0);
            cpu.set_flag(FLAG_SF, (res & sign) != 0);
            cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
            if (count == 1) cpu.set_flag(FLAG_OF, false);
            break;
        }
        default:
            break;
    }
    return res;
}

} // namespace

void X86CPUState::WriteVgaNotify(uint32_t addr, uint32_t size) {
    if (hal) hal->OnVideoMemoryWrite(addr, size);
}

void X86CPUState::WriteLfb8(uint32_t addr, uint8_t v) {
    if (vesa_lfb_ptr && addr >= vesa_lfb_base && addr - vesa_lfb_base < vesa_lfb_size) {
        vesa_lfb_ptr[addr - vesa_lfb_base] = v;
        if (hal) hal->OnVideoMemoryWrite(addr, 1);
    }
}

void X86CPUState::WriteLfb32(uint32_t addr, uint32_t v) {
    if (vesa_lfb_ptr && addr >= vesa_lfb_base && addr - vesa_lfb_base + 4 <= vesa_lfb_size) {
        std::memcpy(&vesa_lfb_ptr[addr - vesa_lfb_base], &v, 4);
        if (hal) hal->OnVideoMemoryWrite(addr, 4);
    }
}

void recomp_pushad(X86CPUState& cpu) {
    uint32_t orig_esp = cpu.esp();
    cpu.push32(cpu.eax());
    cpu.push32(cpu.ecx());
    cpu.push32(cpu.edx());
    cpu.push32(cpu.ebx());
    cpu.push32(orig_esp);
    cpu.push32(cpu.ebp());
    cpu.push32(cpu.esi());
    cpu.push32(cpu.edi());
}

void recomp_popad(X86CPUState& cpu) {
    cpu.edi() = cpu.pop32();
    cpu.esi() = cpu.pop32();
    cpu.ebp() = cpu.pop32();
    (void)cpu.pop32(); // skip ESP
    cpu.ebx() = cpu.pop32();
    cpu.edx() = cpu.pop32();
    cpu.ecx() = cpu.pop32();
    cpu.eax() = cpu.pop32();
}

void recomp_call(X86CPUState& cpu, uint32_t target_eip) {
    cpu.eip = target_eip;
    auto* rt = RecompRuntime::Current();
    if (!rt) return;
    // Run until return back to pushed return address
    uint32_t target_sp = cpu.esp();
    while (!cpu.halted && cpu.esp() <= target_sp) {
        if (!rt->StepOne()) break;
    }
}

void recomp_exec_at(X86CPUState& cpu, uint32_t insn_eip) {
    auto* rt = RecompRuntime::Current();
    if (!rt) return;
    cpu.eip = insn_eip;
    rt->StepOne();
}

bool RecompRuntime::Initialize(LELoadedImage& image, gp2::hal::HALInterface* hal) {
    cpu_ = X86CPUState{};
    cpu_.mem = image.memory.data();
    cpu_.mem_size = static_cast<uint32_t>(image.memory.size());
    cpu_.hal = hal;

    cpu_.eip = image.entry_linear_eip;
    mirror_cache_.Reset();
    parallel_raster_.Initialize();
    cpu_.esp() = image.stack_linear_esp;
    if (cpu_.esp() == 0) {
        cpu_.esp() = 0x00500000u;
    }

    cpu_.seg[0] = LELoadedImage::FLAT_DS; // ES
    cpu_.seg[1] = LELoadedImage::FLAT_CS; // CS
    cpu_.seg[2] = LELoadedImage::FLAT_SS; // SS
    cpu_.seg[3] = LELoadedImage::FLAT_DS; // DS
    cpu_.seg[4] = LELoadedImage::FLAT_DS; // FS
    cpu_.seg[5] = LELoadedImage::FLAT_DS; // GS

    // Setup BIOS Data Area (0x0400..0x04FF), default IVT IRETD stubs (0x0800..0x0FFF),
    // and minimal DOS PSP & environment block in low conventional memory (0x1000..0x2000).
    constexpr uint32_t kPspAddr = 0x00001000u;
    constexpr uint32_t kEnvAddr = 0x00002000u;
    if (cpu_.mem_size > 0x4000u) {
        std::memset(&cpu_.mem[0x0400u], 0, 256);
        cpu_.write16(0x0410u, 0x0023u); // Equipment word: FPU + VGA + floppy
        cpu_.write16(0x0413u, 640u);    // Conventional memory KB
        cpu_.write8(0x0449u, 0x03u);    // Active video mode
        cpu_.write16(0x044Au, 80u);     // Screen columns
        cpu_.write16(0x0463u, 0x03D4u); // CRTC base port
        cpu_.write32(0x046Cu, 0u);      // BIOS 18.2Hz timer tick counter
        cpu_.write8(0x0484u, 24u);      // Screen rows - 1

        // Install default IRETD stubs for all 256 vectors at 0x0800 + vec*8
        for (uint32_t v = 0; v < 256; ++v) {
            cpu_.mem[0x0800u + v * 8u] = 0xCFu; // IRETD
        }
        // Default INT 08h stub @ 0x0840: inc dword ptr [0x0000046C]; iretd
        static const uint8_t kInt08Stub[] = {0xFF, 0x05, 0x6C, 0x04, 0x00, 0x00, 0xCF};
        std::memcpy(&cpu_.mem[0x0800u + 0x08u * 8u], kInt08Stub, sizeof(kInt08Stub));

        std::memset(&cpu_.mem[kPspAddr], 0, 256);
        cpu_.write16(kPspAddr + 0x2C, static_cast<uint16_t>(kEnvAddr >> 4));
        const char* env = "PATH=C:\\GP2\0COMSPEC=C:\\COMMAND.COM\0\0\x01\0C:\\GP2\\GP2.EXE\0";
        std::memcpy(&cpu_.mem[kEnvAddr], env, 50);
        cpu_.regs[0] = 0; // EAX
        cpu_.regs[3] = kPspAddr; // EBX = PSP linear hint
    }

    s_current_ = this;
    return true;
}

void RecompRuntime::RegisterLiftedFunction(uint32_t entry_eip, LiftedFn fn) {
    lifted_funcs_[entry_eip] = fn;
}

bool RecompRuntime::RunSlice(uint32_t max_steps, bool call_frame_tick) {
    s_current_ = this;
    if (__builtin_expect(lifted_funcs_.empty(), 1)) {
#if defined(__GNUC__) || defined(__clang__)
        if (!RunFastFlat32(max_steps)) {
            return false;
        }
#else
        for (uint32_t i = 0; i < max_steps && !cpu_.halted; ++i) {
            if (!StepOne()) {
                return false;
            }
            if ((i & 4095u) == 4095u && cpu_.hal) {
                cpu_.hal->OnStepTick(cpu_);
            }
        }
#endif
    } else {
        for (uint32_t i = 0; i < max_steps && !cpu_.halted; ++i) {
            auto it = lifted_funcs_.find(cpu_.eip);
            if (it != lifted_funcs_.end()) {
                it->second(cpu_);
                cpu_.cycle_count += 8;
            } else {
                if (!StepOne()) {
                    return false;
                }
            }
            if ((i & 4095u) == 4095u && cpu_.hal) {
                cpu_.hal->OnStepTick(cpu_);
            }
        }
    }
    if (call_frame_tick && cpu_.hal) {
        cpu_.hal->OnFrameTick(cpu_);
    }
    return !cpu_.halted;
}

#if defined(__GNUC__) || defined(__clang__)
namespace {

enum FastLazyOp : uint8_t {
    LF_NONE = 0,
    LF_ADD32,
    LF_ADD8,
    LF_SUB32,
    LF_SUB8,
    LF_INC32,
    LF_DEC32,
    LF_LOGIC32,
    LF_LOGIC8,
};

struct FastResult {
    uint32_t eip;
    uint32_t lf_a;
    uint32_t lf_b;
    uint32_t lf_res;
    uint8_t lf_op;
    bool hit;
};

// Native C++ fast-paths kept out-of-line (__attribute__((noinline))) and returning FastResult
// by value so NO local variable in RunFastFlat32 (eip, lf_a, lf_b, lf_res, lf_op) ever has its
// address taken — keeping 100% of hot interpreter state pinned in ARM64 registers!

// Range cache for GP2's fixed unrolled span tables (avoids re-verifying 20-31 bytecode bytes
// per pixel across 400,000+ span calls/sec while staying 100% safe across mem reloads).
struct UnrolledSpanRange {
    const uint8_t* mem_ptr = nullptr;
    uint32_t start_eip = 0;
    uint32_t end_eip = 0;
    uint32_t du_addr = 0;
    uint32_t lut_disp = 0;
    uint8_t step_bytes = 0;
    uint8_t step_op = 0;
    uint8_t kind = 0; // 1=ZTestPop, 2=OpaquePop, 3=AffineOpaque, 4=AffineZTest, 5=ColorKeyPop, 6=AffineColorKey, 7=UVPush, 8=AffineUnmaskedOpaque, 9=AffineUnmaskedCK
};
static UnrolledSpanRange g_span_cache[32]{};
static uint32_t g_span_cache_next = 0;

static inline bool LookupSpanCache(const uint8_t* mem, uint32_t cur_eip, uint8_t kind,
                                   uint32_t& out_count, uint32_t& out_du,
                                   uint32_t& out_lut, uint8_t& out_step_op) {
    for (int i = 0; i < 32; ++i) {
        const auto& e = g_span_cache[i];
        if (e.mem_ptr == mem && e.kind == kind && cur_eip >= e.start_eip && cur_eip < e.end_eip) {
            const uint32_t diff = e.end_eip - cur_eip;
            if ((diff % e.step_bytes) == 0u) {
                out_count = diff / e.step_bytes;
                out_du = e.du_addr;
                out_lut = e.lut_disp;
                out_step_op = e.step_op;
                return true;
            }
        }
    }
    return false;
}

static inline void StoreSpanCache(const uint8_t* mem, uint32_t start_eip, uint32_t end_eip,
                                  uint8_t step_bytes, uint8_t kind, uint32_t du_addr,
                                  uint32_t lut_disp, uint8_t step_op) {
    if (end_eip <= start_eip) return;
    for (int i = 0; i < 32; ++i) {
        auto& e = g_span_cache[i];
        if (e.mem_ptr == mem && e.kind == kind && e.end_eip == end_eip && e.step_bytes == step_bytes) {
            if (start_eip < e.start_eip) e.start_eip = start_eip;
            return;
        }
    }
    auto& slot = g_span_cache[g_span_cache_next++ & 31u];
    slot.mem_ptr = mem;
    slot.start_eip = start_eip;
    slot.end_eip = end_eip;
    slot.du_addr = du_addr;
    slot.lut_disp = lut_disp;
    slot.step_bytes = step_bytes;
    slot.step_op = step_op;
    slot.kind = kind;
}

// ARM64 NEON branchless color-key (src != 0) span blit helper for contiguous spans
static inline void BlitColorKeyContig(uint8_t* __restrict dst, const uint8_t* __restrict src, uint32_t n) {
    uint32_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t vzero = vdupq_n_u8(0);
    for (; i + 16u <= n; i += 16u) {
        uint8x16_t vs = vld1q_u8(src + i);
        uint8x16_t vd = vld1q_u8(dst + i);
        uint8x16_t mask = vceqq_u8(vs, vzero);
        vst1q_u8(dst + i, vbslq_u8(mask, vd, vs));
    }
#endif
    for (; i < n; ++i) {
        uint8_t px = src[i];
        if (px != 0u) dst[i] = px;
    }
}

__attribute__((noinline))
FastResult FastBlitZTestedSpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip, uint8_t step_op,
                               ParallelRasterEngine* par = nullptr) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    const uint32_t start_eip = eip - 1u;
    uint32_t px_count = 0, dummy_du = 0, lut_disp = 0;
    uint8_t cached_step_op = step_op;

    // Unrolled pop-blitter variants sharing `47/4F 8A 6C 24 02 5B` prefix:
    //   kind=1 (24B/px @ 0x00231630): Z-Tested (`F6 07 FF 75 0D 23 DD 8A 0C 1E 8A 99 [lut] 88 1F`)
    //   kind=5 (23B/px @ 0x002319D0): Color-Keyed close-up car wings/wheels (`23 DD 8A 0C 1E 8A 99 [lut] 0A DB 74 02 88 1F`)
    bool is_colorkey = false;

    if (LookupSpanCache(mem, start_eip, 1u, px_count, dummy_du, lut_disp, cached_step_op)) {
        is_colorkey = false;
    } else if (LookupSpanCache(mem, start_eip, 5u, px_count, dummy_du, lut_disp, cached_step_op)) {
        is_colorkey = true;
    } else {
        if (eip + 24u >= safe_eip ||
            mem[eip + 2] != 0x24 || mem[eip + 3] != 0x02 || mem[eip + 4] != 0x5B) {
            return out;
        }
        const bool sig_ztest =
            mem[eip + 5] == 0xF6 && mem[eip + 6] == 0x07 && mem[eip + 7] == 0xFF &&
            mem[eip + 8] == 0x75 && mem[eip + 9] == 0x0D && mem[eip + 10] == 0x23 &&
            mem[eip + 11] == 0xDD && mem[eip + 12] == 0x8A && mem[eip + 13] == 0x0C &&
            mem[eip + 14] == 0x1E && mem[eip + 15] == 0x8A && mem[eip + 16] == 0x99 &&
            mem[eip + 21] == 0x88 && mem[eip + 22] == 0x1F;
        is_colorkey = !sig_ztest &&
            mem[eip + 5] == 0x23 && mem[eip + 6] == 0xDD && mem[eip + 7] == 0x8A &&
            mem[eip + 8] == 0x0C && mem[eip + 9] == 0x1E && mem[eip + 10] == 0x8A &&
            mem[eip + 11] == 0x99 && mem[eip + 16] == 0x0A && mem[eip + 17] == 0xDB &&
            mem[eip + 18] == 0x74 && mem[eip + 19] == 0x02 && mem[eip + 20] == 0x88 &&
            mem[eip + 21] == 0x1F;
        if (!sig_ztest && !is_colorkey) return out;

        if (!is_colorkey) {
            std::memcpy(&lut_disp, mem + eip + 17, 4);
            uint32_t scan = start_eip;
            while (scan + 24u < safe_eip &&
                   mem[scan] == step_op && mem[scan + 1] == 0x8A && mem[scan + 2] == 0x6C &&
                   mem[scan + 3] == 0x24 && mem[scan + 4] == 0x02 && mem[scan + 5] == 0x5B &&
                   mem[scan + 6] == 0xF6 && mem[scan + 7] == 0x07 && mem[scan + 8] == 0xFF &&
                   mem[scan + 9] == 0x75 && mem[scan + 10] == 0x0D && mem[scan + 11] == 0x23 &&
                   mem[scan + 12] == 0xDD && mem[scan + 13] == 0x8A && mem[scan + 14] == 0x0C &&
                   mem[scan + 15] == 0x1E && mem[scan + 16] == 0x8A && mem[scan + 17] == 0x99 &&
                   mem[scan + 22] == 0x88 && mem[scan + 23] == 0x1F) {
                uint32_t d_check;
                std::memcpy(&d_check, mem + scan + 18, 4);
                if (d_check != lut_disp) break;
                scan += 24u;
                px_count++;
            }
            if (px_count == 0u) return out;
            StoreSpanCache(mem, start_eip, scan, 24u, 1u, 0u, lut_disp, step_op);
        } else {
            std::memcpy(&lut_disp, mem + eip + 12, 4);
            uint32_t scan = start_eip;
            while (scan + 23u < safe_eip &&
                   mem[scan] == step_op && mem[scan + 1] == 0x8A && mem[scan + 2] == 0x6C &&
                   mem[scan + 3] == 0x24 && mem[scan + 4] == 0x02 && mem[scan + 5] == 0x5B &&
                   mem[scan + 6] == 0x23 && mem[scan + 7] == 0xDD && mem[scan + 8] == 0x8A &&
                   mem[scan + 9] == 0x0C && mem[scan + 10] == 0x1E && mem[scan + 11] == 0x8A &&
                   mem[scan + 12] == 0x99 && mem[scan + 17] == 0x0A && mem[scan + 18] == 0xDB &&
                   mem[scan + 19] == 0x74 && mem[scan + 20] == 0x02 && mem[scan + 21] == 0x88 &&
                   mem[scan + 22] == 0x1F) {
                uint32_t d_check;
                std::memcpy(&d_check, mem + scan + 13, 4);
                if (d_check != lut_disp) break;
                scan += 23u;
                px_count++;
            }
            if (px_count == 0u) return out;
            StoreSpanCache(mem, start_eip, scan, 23u, 5u, 0u, lut_disp, step_op);
        }
    }

    // Fuse outer `sub dword ptr [cnt], 0x20; jns <table_start>` loop for wide spans!
    const uint32_t slot_sz = is_colorkey ? 23u : 24u;
    uint32_t end_eip = start_eip + px_count * slot_sz;
    uint32_t total_px = px_count;
    bool has_outer = false;
    uint32_t cnt_addr = 0, prev_cnt = 0, exit_eip = end_eip;
    int32_t final_cnt = 0;
    if (end_eip + 14u < safe_eip &&
        mem[end_eip] == 0x83 && mem[end_eip + 1] == 0x2D && mem[end_eip + 6] == 0x20 &&
        mem[end_eip + 7] == 0x0F && mem[end_eip + 8] == 0x89) {
        int32_t jns_rel = 0;
        std::memcpy(&cnt_addr, mem + end_eip + 2, 4);
        std::memcpy(&jns_rel, mem + end_eip + 9, 4);
        uint32_t loop_head = static_cast<uint32_t>(static_cast<int32_t>(end_eip + 13u) + jns_rel);
        if (static_cast<uint64_t>(cnt_addr) + 4u <= mem_size &&
            loop_head + 32u * slot_sz == end_eip && start_eip >= loop_head) {
            int32_t cnt = 0;
            std::memcpy(&cnt, mem + cnt_addr, 4);
            uint32_t extra_chunks = (cnt >= 32) ? static_cast<uint32_t>(cnt >> 5) : 0u;
            if (extra_chunks <= 64u) {
                has_outer = true;
                total_px = px_count + extra_chunks * 32u;
                prev_cnt = static_cast<uint32_t>(cnt - static_cast<int32_t>(extra_chunks * 32u));
                final_cnt = static_cast<int32_t>(prev_cnt) - 32;
                exit_eip = end_eip + 13u;
            }
        }
    }

    const int32_t edi_step = (step_op == 0x47) ? 1 : -1;
    uint32_t edi = cpu.regs[7];
    uint32_t esp = cpu.regs[4];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    uint32_t ecx = cpu.regs[1];
    uint32_t ebx = cpu.regs[3];
    uint32_t last_logic_res = 0;
    bool last_logic_8 = true;
    uint32_t px_done = 0;

    // Hoisted span-level bounds check (branchless inner loop for 99.99% of spans!)
    const int64_t edi0 = static_cast<int64_t>(edi) + edi_step;
    const int64_t edi1 = edi0 + static_cast<int64_t>(edi_step) * static_cast<int64_t>(total_px - 1u);
    const int64_t lo_edi = (edi0 < edi1) ? edi0 : edi1;
    const int64_t hi_edi = (edi0 > edi1) ? edi0 : edi1;
    const bool hoisted_ok =
        lo_edi >= 0 && hi_edi < static_cast<int64_t>(mem_size) &&
        !(lo_edi < 0xC0000 && hi_edi >= 0xA0000) &&
        static_cast<uint64_t>(esp) + static_cast<uint64_t>(total_px) * 4u <= mem_size &&
        static_cast<uint64_t>(esi) + static_cast<uint64_t>(ebp) < mem_size &&
        static_cast<uint64_t>(lut_disp) + ((ecx & 0xFFFF0000u) | 0xFFFFu) < mem_size;

    // Deterministic disjoint-row parallel deferral for full fused polygon scanlines!
    if (par && hoisted_ok && has_outer && mem[exit_eip] == 0xC3) {
        if (!par->CanAppendDisjoint(static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi), total_px)) {
            par->FlushBatch(mem, mem_size);
        }
        if (par->CanAppendDisjoint(static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi), total_px)) {
            DeferredSpanJob job{};
            job.kind = is_colorkey ? DeferredSpanKind::BlitColorKeyPop : DeferredSpanKind::BlitZTestPop;
            job.edi_step = static_cast<int8_t>(edi_step);
            job.px_count = total_px;
            job.edi = edi;
            job.ecx = ecx;
            job.ebp = ebp;
            job.esi = esi;
            job.lut_off = lut_disp;
            job.pop_offset = par->AllocPopSlice(mem + esp, total_px);
            par->AppendJob(job, static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi));
            std::memcpy(mem + cnt_addr, &final_cnt, 4);
            cpu.regs[4] = esp + total_px * 4u;
            cpu.regs[7] = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step * static_cast<int32_t>(total_px));
            out.lf_a = prev_cnt;
            out.lf_b = 32u;
            out.lf_res = static_cast<uint32_t>(final_cnt);
            out.lf_op = LF_SUB32;
            out.eip = exit_eip;
            out.hit = true;
            cpu.cycle_count += static_cast<uint64_t>(total_px) * 8u;
            return out;
        }
    }

    if (is_colorkey) {
        if (__builtin_expect(hoisted_ok, 1)) {
            const uint8_t* __restrict tex_base = mem + esi;
            const uint8_t* __restrict lut_base = mem + lut_disp;
            const uint32_t ecx_top = ecx & 0xFFFF0000u;
            uint32_t last_idx = 0;
            uint8_t last_shade = 0;
            if (edi_step == 1 && total_px >= 16u) {
                uint8_t* __restrict dst_base = mem + edi + 1u;
                alignas(16) uint8_t tmp[32];
                uint32_t k = 0;
                while (k < total_px) {
                    uint32_t chunk = std::min<uint32_t>(32u, total_px - k);
                    for (uint32_t j = 0; j < chunk; ++j) {
                        uint32_t popped;
                        std::memcpy(&popped, mem + esp, 4);
                        esp += 4u;
                        uint32_t idx = popped & ebp;
                        uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
                        uint8_t cl = tex_base[idx];
                        ecx = ecx_top | (static_cast<uint32_t>(ch) << 8) | cl;
                        uint8_t shade = lut_base[ecx];
                        tmp[j] = shade;
                        last_idx = idx;
                        last_shade = shade;
                    }
                    BlitColorKeyContig(dst_base + k, tmp, chunk);
                    k += chunk;
                }
                edi += total_px;
            } else {
                for (uint32_t k = 0; k < total_px; ++k) {
                    edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                    uint32_t popped;
                    std::memcpy(&popped, mem + esp, 4);
                    esp += 4u;
                    uint32_t idx = popped & ebp;
                    uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
                    uint8_t cl = tex_base[idx];
                    ecx = ecx_top | (static_cast<uint32_t>(ch) << 8) | cl;
                    uint8_t shade = lut_base[ecx];
                    if (shade != 0u) {
                        mem[edi] = shade;
                    }
                    last_idx = idx;
                    last_shade = shade;
                }
            }
            ebx = (last_idx & 0xFFFFFF00u) | last_shade;
            last_logic_res = last_shade;
            last_logic_8 = true;
            px_done = total_px;
            if (has_outer) {
                std::memcpy(mem + cnt_addr, &final_cnt, 4);
                cpu.regs[7] = edi; cpu.regs[4] = esp; cpu.regs[1] = ecx; cpu.regs[3] = ebx;
                out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
                out.eip = exit_eip; out.hit = true;
                cpu.cycle_count += static_cast<uint64_t>(px_done) * 8u;
                return out;
            }
        } else {
            for (uint32_t k = 0; k < px_count; ++k) {
                uint32_t next_edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                if (__builtin_expect(next_edi >= mem_size || static_cast<uint64_t>(esp) + 4u > mem_size ||
                                     (next_edi - 0xA0000u) < 0x20000u, 0)) break;
                uint32_t popped;
                std::memcpy(&popped, mem + esp, 4);
                uint32_t idx = popped & ebp;
                uint32_t tex_addr = esi + idx;
                if (__builtin_expect(tex_addr >= mem_size, 0)) break;
                uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
                uint8_t cl = mem[tex_addr];
                uint32_t next_ecx = (ecx & 0xFFFF0000u) | (static_cast<uint32_t>(ch) << 8) | cl;
                uint32_t lut_addr = lut_disp + next_ecx;
                if (__builtin_expect(lut_addr >= mem_size, 0)) break;
                uint8_t shade = mem[lut_addr];
                edi = next_edi;
                esp += 4u;
                ecx = next_ecx;
                ebx = (idx & 0xFFFFFF00u) | shade;
                if (shade != 0u) {
                    mem[edi] = shade;
                }
                last_logic_res = shade;
                last_logic_8 = true;
                px_done++;
            }
        }
        if (px_done == 0u) return out;
        cpu.regs[7] = edi;
        cpu.regs[4] = esp;
        cpu.regs[1] = ecx;
        cpu.regs[3] = ebx;
        out.lf_res = last_logic_res;
        out.lf_op = LF_LOGIC8;
        out.eip = start_eip + px_done * 23u;
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(px_done) * 9u - 1u;
        return out;
    }

    if (__builtin_expect(hoisted_ok, 1)) {
        const uint8_t* __restrict tex_base = mem + esi;
        const uint8_t* __restrict lut_base = mem + lut_disp;
        const uint32_t ecx_top = ecx & 0xFFFF0000u;
        for (uint32_t k = 0; k < total_px; ++k) {
            edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
            uint32_t popped;
            std::memcpy(&popped, mem + esp, 4);
            esp += 4u;
            uint8_t dst_v = mem[edi];
            uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
            if (dst_v == 0u) {
                uint32_t idx = popped & ebp;
                uint8_t cl = tex_base[idx];
                ecx = ecx_top | (static_cast<uint32_t>(ch) << 8) | cl;
                uint8_t shade = lut_base[ecx];
                ebx = (idx & 0xFFFFFF00u) | shade;
                mem[edi] = shade;
                last_logic_res = idx;
                last_logic_8 = false;
            } else {
                ecx = (ecx & 0xFFFF00FFu) | (static_cast<uint32_t>(ch) << 8);
                ebx = popped;
                last_logic_res = dst_v;
                last_logic_8 = true;
            }
        }
        px_done = total_px;
        if (has_outer) {
            std::memcpy(mem + cnt_addr, &final_cnt, 4);
            cpu.regs[7] = edi; cpu.regs[4] = esp; cpu.regs[1] = ecx; cpu.regs[3] = ebx;
            out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
            out.eip = exit_eip; out.hit = true;
            cpu.cycle_count += static_cast<uint64_t>(px_done) * 8u;
            return out;
        }
    } else {
        for (uint32_t k = 0; k < px_count; ++k) {
            uint32_t next_edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
            if (__builtin_expect(next_edi >= mem_size || static_cast<uint64_t>(esp) + 4u > mem_size ||
                                 (next_edi - 0xA0000u) < 0x20000u, 0)) break;
            uint32_t popped;
            std::memcpy(&popped, mem + esp, 4);
            uint8_t dst_v = mem[next_edi];
            if (dst_v == 0u) {
                uint32_t idx = popped & ebp;
                uint32_t tex_addr = esi + idx;
                if (__builtin_expect(tex_addr >= mem_size, 0)) break;
                uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
                uint8_t cl = mem[tex_addr];
                uint32_t next_ecx = (ecx & 0xFFFF0000u) | (static_cast<uint32_t>(ch) << 8) | cl;
                uint32_t lut_addr = lut_disp + next_ecx;
                if (__builtin_expect(lut_addr >= mem_size, 0)) break;
                uint8_t shade = mem[lut_addr];
                edi = next_edi;
                esp += 4u;
                ecx = next_ecx;
                ebx = (idx & 0xFFFFFF00u) | shade;
                mem[edi] = shade;
                last_logic_res = idx;
                last_logic_8 = false;
            } else {
                edi = next_edi;
                esp += 4u;
                uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
                ecx = (ecx & 0xFFFF00FFu) | (static_cast<uint32_t>(ch) << 8);
                ebx = popped;
                last_logic_res = dst_v;
                last_logic_8 = true;
            }
            px_done++;
        }
    }
    if (px_done == 0u) return out;
    cpu.regs[7] = edi;
    cpu.regs[4] = esp;
    cpu.regs[1] = ecx;
    cpu.regs[3] = ebx;
    out.lf_res = last_logic_res;
    out.lf_op = last_logic_8 ? LF_LOGIC8 : LF_LOGIC32;
    out.eip = start_eip + px_done * 24u;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(px_done) * 8u - 1u;
    return out;
}

__attribute__((noinline))
FastResult FastBlitOpaqueSpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip,
                              ParallelRasterEngine* par = nullptr) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    const uint32_t start_eip = eip - 2u;
    uint32_t px_count = 0, dummy_du = 0, lut_disp = 0;
    uint8_t step_op = 0;

    if (!LookupSpanCache(mem, start_eip, 2u, px_count, dummy_du, lut_disp, step_op)) {
        if (eip + 19u >= safe_eip ||
            mem[eip + 2] != 0x5B || mem[eip + 3] != 0x23 || mem[eip + 4] != 0xDD ||
            mem[eip + 5] != 0x8A || mem[eip + 6] != 0x0C || mem[eip + 7] != 0x1E ||
            (mem[eip + 8] != 0x4F && mem[eip + 8] != 0x47) ||
            mem[eip + 9] != 0x8A || mem[eip + 10] != 0x99 ||
            mem[eip + 15] != 0x88 || mem[eip + 16] != 0x1F) {
            return out;
        }
        step_op = mem[eip + 8];
        std::memcpy(&lut_disp, mem + eip + 11, 4);
        uint32_t scan = start_eip;
        while (scan + 19u < safe_eip &&
               mem[scan] == 0x8A && mem[scan + 1] == 0x6C && mem[scan + 2] == 0x24 && mem[scan + 3] == 0x02 &&
               mem[scan + 4] == 0x5B && mem[scan + 5] == 0x23 && mem[scan + 6] == 0xDD &&
               mem[scan + 7] == 0x8A && mem[scan + 8] == 0x0C && mem[scan + 9] == 0x1E &&
               mem[scan + 10] == step_op && mem[scan + 11] == 0x8A && mem[scan + 12] == 0x99 &&
               mem[scan + 17] == 0x88 && mem[scan + 18] == 0x1F) {
            uint32_t d_check;
            std::memcpy(&d_check, mem + scan + 13, 4);
            if (d_check != lut_disp) break;
            scan += 19u;
            px_count++;
        }
        if (px_count == 0u) return out;
        StoreSpanCache(mem, start_eip, scan, 19u, 2u, 0u, lut_disp, step_op);
    }

    // Fuse outer `sub dword ptr [cnt], 0x20; jns <table_start>` loop for wide spans!
    uint32_t end_eip = start_eip + px_count * 19u;
    uint32_t total_px = px_count;
    bool has_outer = false;
    uint32_t cnt_addr = 0, prev_cnt = 0, exit_eip = end_eip;
    int32_t final_cnt = 0;
    if (end_eip + 14u < safe_eip &&
        mem[end_eip] == 0x83 && mem[end_eip + 1] == 0x2D && mem[end_eip + 6] == 0x20 &&
        mem[end_eip + 7] == 0x0F && mem[end_eip + 8] == 0x89) {
        int32_t jns_rel = 0;
        std::memcpy(&cnt_addr, mem + end_eip + 2, 4);
        std::memcpy(&jns_rel, mem + end_eip + 9, 4);
        uint32_t loop_head = static_cast<uint32_t>(static_cast<int32_t>(end_eip + 13u) + jns_rel);
        if (static_cast<uint64_t>(cnt_addr) + 4u <= mem_size &&
            loop_head + 32u * 19u == end_eip && start_eip >= loop_head) {
            int32_t cnt = 0;
            std::memcpy(&cnt, mem + cnt_addr, 4);
            uint32_t extra_chunks = (cnt >= 32) ? static_cast<uint32_t>(cnt >> 5) : 0u;
            if (extra_chunks <= 64u) {
                has_outer = true;
                total_px = px_count + extra_chunks * 32u;
                prev_cnt = static_cast<uint32_t>(cnt - static_cast<int32_t>(extra_chunks * 32u));
                final_cnt = static_cast<int32_t>(prev_cnt) - 32;
                exit_eip = end_eip + 13u;
            }
        }
    }

    const int32_t edi_step = (step_op == 0x47) ? 1 : -1;
    uint32_t edi = cpu.regs[7];
    uint32_t esp = cpu.regs[4];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    uint32_t ecx = cpu.regs[1];
    uint32_t ebx = cpu.regs[3];
    uint32_t last_edi_before = edi;
    uint32_t px_done = 0;

    // Hoisted span-level bounds check (zero per-pixel bounds branches!)
    const int64_t edi0 = static_cast<int64_t>(edi) + edi_step;
    const int64_t edi1 = edi0 + static_cast<int64_t>(edi_step) * static_cast<int64_t>(total_px - 1u);
    const int64_t lo_edi = (edi0 < edi1) ? edi0 : edi1;
    const int64_t hi_edi = (edi0 > edi1) ? edi0 : edi1;
    const bool hoisted_ok =
        lo_edi >= 0 && hi_edi < static_cast<int64_t>(mem_size) &&
        !(lo_edi < 0xC0000 && hi_edi >= 0xA0000) &&
        static_cast<uint64_t>(esp) + static_cast<uint64_t>(total_px) * 4u <= mem_size &&
        static_cast<uint64_t>(esi) + static_cast<uint64_t>(ebp) < mem_size &&
        static_cast<uint64_t>(lut_disp) + ((ecx & 0xFFFF0000u) | 0xFFFFu) < mem_size;

    if (par && hoisted_ok && has_outer && mem[exit_eip] == 0xC3) {
        if (!par->CanAppendDisjoint(static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi), total_px)) {
            par->FlushBatch(mem, mem_size);
        }
        if (par->CanAppendDisjoint(static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi), total_px)) {
            DeferredSpanJob job{};
            job.kind = DeferredSpanKind::BlitOpaquePop;
            job.edi_step = static_cast<int8_t>(edi_step);
            job.px_count = total_px;
            job.edi = edi;
            job.ecx = ecx;
            job.ebp = ebp;
            job.esi = esi;
            job.lut_off = lut_disp;
            job.pop_offset = par->AllocPopSlice(mem + esp, total_px);
            par->AppendJob(job, static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi));
            std::memcpy(mem + cnt_addr, &final_cnt, 4);
            cpu.regs[4] = esp + total_px * 4u;
            cpu.regs[7] = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step * static_cast<int32_t>(total_px));
            out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
            out.eip = exit_eip; out.hit = true;
            cpu.cycle_count += static_cast<uint64_t>(total_px) * 7u;
            return out;
        }
    }

    if (__builtin_expect(hoisted_ok, 1)) {
        const uint8_t* __restrict tex_base = mem + esi;
        const uint8_t* __restrict lut_base = mem + lut_disp;
        const uint32_t ecx_top = ecx & 0xFFFF0000u;
        uint32_t last_idx = 0;
        uint8_t last_shade = 0;
        for (uint32_t k = 0; k < total_px; ++k) {
            edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
            uint32_t popped;
            std::memcpy(&popped, mem + esp, 4);
            esp += 4u;
            uint32_t idx = popped & ebp;
            uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
            uint8_t cl = tex_base[idx];
            ecx = ecx_top | (static_cast<uint32_t>(ch) << 8) | cl;
            uint8_t shade = lut_base[ecx];
            mem[edi] = shade;
            last_idx = idx;
            last_shade = shade;
        }
        last_edi_before = static_cast<uint32_t>(static_cast<int32_t>(edi) - edi_step);
        ebx = (last_idx & 0xFFFFFF00u) | last_shade;
        px_done = total_px;
        if (has_outer) {
            std::memcpy(mem + cnt_addr, &final_cnt, 4);
            cpu.regs[7] = edi;
            cpu.regs[4] = esp;
            cpu.regs[1] = ecx;
            cpu.regs[3] = ebx;
            out.lf_a = prev_cnt;
            out.lf_b = 32u;
            out.lf_res = static_cast<uint32_t>(final_cnt);
            out.lf_op = LF_SUB32;
            out.eip = exit_eip;
            out.hit = true;
            cpu.cycle_count += static_cast<uint64_t>(px_done) * 7u;
            return out;
        }
    } else {
        for (uint32_t k = 0; k < px_count; ++k) {
            uint32_t next_edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
            if (__builtin_expect(next_edi >= mem_size || static_cast<uint64_t>(esp) + 4u > mem_size ||
                                 (next_edi - 0xA0000u) < 0x20000u, 0)) break;
            uint32_t popped;
            std::memcpy(&popped, mem + esp, 4);
            uint32_t idx = popped & ebp;
            uint32_t tex_addr = esi + idx;
            if (__builtin_expect(tex_addr >= mem_size, 0)) break;
            uint8_t ch = static_cast<uint8_t>((popped >> 16) & 0xFFu);
            uint8_t cl = mem[tex_addr];
            uint32_t next_ecx = (ecx & 0xFFFF0000u) | (static_cast<uint32_t>(ch) << 8) | cl;
            uint32_t lut_addr = lut_disp + next_ecx;
            if (__builtin_expect(lut_addr >= mem_size, 0)) break;
            uint8_t shade = mem[lut_addr];
            esp += 4u;
            last_edi_before = edi;
            edi = next_edi;
            ecx = next_ecx;
            ebx = (idx & 0xFFFFFF00u) | shade;
            mem[edi] = shade;
            px_done++;
        }
    }
    if (px_done == 0u) return out;
    cpu.regs[7] = edi;
    cpu.regs[4] = esp;
    cpu.regs[1] = ecx;
    cpu.regs[3] = ebx;
    cpu.eflags &= ~FLAG_CF;
    out.lf_a = last_edi_before;
    out.lf_res = edi;
    out.lf_op = (step_op == 0x47) ? LF_INC32 : LF_DEC32;
    out.eip = start_eip + px_done * 19u;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(px_done) * 7u - 1u;
    return out;
}

__attribute__((noinline))
FastResult FastScanlineZeroCheck(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    if (eip + 35u >= safe_eip ||
        mem[eip + 1] != 0xFF || mem[eip + 2] != 0x00 || mem[eip + 3] != 0x00 || mem[eip + 4] != 0x00 ||
        mem[eip + 6] != 0x23 || mem[eip + 7] != 0xA9 || mem[eip + 9] != 0xFF ||
        mem[eip + 12] != 0x74 || mem[eip + 13] != 0x1C || mem[eip + 14] != 0xA9 || mem[eip + 17] != 0xFF ||
        mem[eip + 19] != 0x74 || mem[eip + 20] != 0x15 || mem[eip + 21] != 0xA9 || mem[eip + 25] != 0xFF ||
        mem[eip + 26] != 0x74 || mem[eip + 27] != 0x0E || mem[eip + 28] != 0x83 || mem[eip + 29] != 0xC7 ||
        mem[eip + 30] != 0x04 || mem[eip + 31] != 0xE2 || mem[eip + 32] != 0xDD) {
        return out;
    }
    uint32_t cnt = cpu.regs[1];
    uint32_t edi = cpu.regs[7];
    if (cnt == 0u || cnt > 65536u || static_cast<uint64_t>(edi) + static_cast<uint64_t>(cnt) * 4u > mem_size) return out;
    const uint8_t* p = mem + edi;
    const void* z = std::memchr(p, 0, static_cast<size_t>(cnt) * 4u);
    if (!z) {
        uint32_t last_w;
        std::memcpy(&last_w, p + (cnt - 1u) * 4u, 4);
        cpu.regs[0] = last_w;
        cpu.regs[7] = edi + cnt * 4u;
        cpu.regs[1] = 0u;
        out.lf_a = edi + (cnt - 1u) * 4u;
        out.lf_b = 4u;
        out.lf_res = cpu.regs[7];
        out.lf_op = LF_ADD32;
        out.eip = eip + 33u;
        cpu.cycle_count += static_cast<uint64_t>(cnt) * 11u - 1u;
    } else {
        uint32_t byte_off = static_cast<uint32_t>(static_cast<const uint8_t*>(z) - p);
        uint32_t dword_idx = byte_off >> 2;
        uint32_t hit_w;
        std::memcpy(&hit_w, p + dword_idx * 4u, 4);
        cpu.regs[0] = hit_w;
        cpu.regs[7] = edi + dword_idx * 4u;
        cpu.regs[1] = cnt - dword_idx;
        out.lf_res = 0u;
        out.lf_op = LF_LOGIC32;
        out.eip = eip + 42u;
        cpu.cycle_count += static_cast<uint64_t>(dword_idx) * 11u + 3u;
    }
    out.hit = true;
    return out;
}

__attribute__((noinline))
FastResult FastAffineTextureSpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip,
                                 ParallelRasterEngine* par = nullptr) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Unrolled affine texture span blitters:
    //   kind=3 Opaque Masked     (26B/px @ 0x0022B960): 03 05 [du] 12 D8 03 D5 12 FC 23 DA 8A 0C 1E (47|4F) 8A 89 [lut] 88 0F
    //   kind=4 Z-Test Masked     (31B/px @ 0x0022C300): 03 05 [du] 12 D8 03 D5 12 FC F6 07 FF 75 0D 23 DA 8A 0C 1E 8A 89 [lut] 88 0F (47|4F)
    //   kind=6 Color-Key Masked  (30B/px @ 0x0022BEA0): 03 05 [du] 12 D8 03 D5 12 FC 23 DA 8A 0C 1E (47|4F) 8A 89 [lut] 0A C9 74 02 88 0F
    //   kind=8 Opaque Unmasked   (24B/px @ 0x0022C740): 03 05 [du] 12 D8 03 D5 12 FC 8A 0C 1E (47|4F) 8A 89 [lut] 88 0F
    //   kind=9 Color-Key Unmasked(28B/px @ 0x0022CB20): 03 05 [du] 12 D8 03 D5 12 FC 8A 0C 1E (47|4F) 8A 89 [lut] 0A C9 74 02 88 0F
    //   kind=10 Shadow/Mask Span (53B/px @ 0x0022D660): 03 05 [du] 12 D8 03 D5 12 FC 47 F6 04 33 FF 74 22 F6 05 A9 7C 2B 00 FF 74 0F ...
    const uint32_t start_eip = eip - 2u;
    uint32_t px_count = 0, du_addr = 0, lut_disp = 0;
    uint8_t step_op = 0;
    uint8_t variant = 0;

    if (LookupSpanCache(mem, start_eip, 3u, px_count, du_addr, lut_disp, step_op)) {
        variant = 3u;
    } else if (LookupSpanCache(mem, start_eip, 4u, px_count, du_addr, lut_disp, step_op)) {
        variant = 4u;
    } else if (LookupSpanCache(mem, start_eip, 6u, px_count, du_addr, lut_disp, step_op)) {
        variant = 6u;
    } else if (LookupSpanCache(mem, start_eip, 8u, px_count, du_addr, lut_disp, step_op)) {
        variant = 8u;
    } else if (LookupSpanCache(mem, start_eip, 9u, px_count, du_addr, lut_disp, step_op)) {
        variant = 9u;
    } else if (LookupSpanCache(mem, start_eip, 10u, px_count, du_addr, lut_disp, step_op)) {
        variant = 10u;
    } else {
        if (eip + 28u >= safe_eip || mem[eip + 6] != 0x03 || mem[eip + 7] != 0xD5 ||
            mem[eip + 8] != 0x12 || mem[eip + 9] != 0xFC) {
            return out;
        }
        const bool base_aft =
            mem[eip + 10] == 0x23 && mem[eip + 11] == 0xDA &&
            mem[eip + 12] == 0x8A && mem[eip + 13] == 0x0C && mem[eip + 14] == 0x1E &&
            (mem[eip + 15] == 0x47 || mem[eip + 15] == 0x4F) &&
            mem[eip + 16] == 0x8A && mem[eip + 17] == 0x89;
        const bool base_unmasked = !base_aft &&
            mem[eip + 10] == 0x8A && mem[eip + 11] == 0x0C && mem[eip + 12] == 0x1E &&
            (mem[eip + 13] == 0x47 || mem[eip + 13] == 0x4F) &&
            mem[eip + 14] == 0x8A && mem[eip + 15] == 0x89;
        if (base_aft && mem[eip + 22] == 0x88 && mem[eip + 23] == 0x0F) {
            variant = 3u;
        } else if (base_aft && mem[eip + 22] == 0x0A && mem[eip + 23] == 0xC9 &&
                   mem[eip + 24] == 0x74 && mem[eip + 25] == 0x02 &&
                   mem[eip + 26] == 0x88 && mem[eip + 27] == 0x0F) {
            variant = 6u;
        } else if (base_unmasked && mem[eip + 20] == 0x88 && mem[eip + 21] == 0x0F) {
            variant = 8u;
        } else if (base_unmasked && mem[eip + 20] == 0x0A && mem[eip + 21] == 0xC9 &&
                   mem[eip + 22] == 0x74 && mem[eip + 23] == 0x02 &&
                   mem[eip + 24] == 0x88 && mem[eip + 25] == 0x0F) {
            variant = 9u;
        } else if (eip + 51u < safe_eip &&
                   (mem[eip + 10] == 0x47 || mem[eip + 10] == 0x4F) &&
                   mem[eip + 11] == 0xF6 && mem[eip + 12] == 0x04 && mem[eip + 13] == 0x33 && mem[eip + 14] == 0xFF &&
                   mem[eip + 15] == 0x74 && mem[eip + 16] == 0x22 &&
                   mem[eip + 17] == 0xF6 && mem[eip + 18] == 0x05 &&
                   mem[eip + 41] == 0x8A && mem[eip + 42] == 0x0F &&
                   mem[eip + 43] == 0x8A && mem[eip + 44] == 0x89 &&
                   mem[eip + 49] == 0x88 && mem[eip + 50] == 0x0F) {
            variant = 10u;
        } else if (mem[eip + 10] == 0xF6 && mem[eip + 11] == 0x07 && mem[eip + 12] == 0xFF &&
                   mem[eip + 13] == 0x75 && mem[eip + 14] == 0x0D &&
                   mem[eip + 15] == 0x23 && mem[eip + 16] == 0xDA &&
                   mem[eip + 17] == 0x8A && mem[eip + 18] == 0x0C && mem[eip + 19] == 0x1E &&
                   mem[eip + 20] == 0x8A && mem[eip + 21] == 0x89 &&
                   mem[eip + 26] == 0x88 && mem[eip + 27] == 0x0F) {
            variant = 4u;
        } else {
            return out;
        }

        std::memcpy(&du_addr, mem + eip, 4);
        const uint32_t lut_off_in =
            (variant == 10u) ? 45u : ((variant == 4u) ? 22u : ((variant >= 8u) ? 16u : 18u));
        const uint32_t sop_off_in =
            (variant == 10u) ? 10u : ((variant == 4u) ? 28u : ((variant >= 8u) ? 13u : 15u));
        std::memcpy(&lut_disp, mem + eip + lut_off_in, 4);
        step_op = (variant == 4u && mem[eip + 28] != 0x47 && mem[eip + 28] != 0x4F) ? 0x47u : mem[eip + sop_off_in];
        uint32_t scan = start_eip;
        if (variant == 10u) {
            while (scan + 53u < safe_eip &&
                   mem[scan] == 0x03 && mem[scan + 1] == 0x05 &&
                   mem[scan + 6] == 0x12 && mem[scan + 7] == 0xD8 &&
                   mem[scan + 8] == 0x03 && mem[scan + 9] == 0xD5 &&
                   mem[scan + 10] == 0x12 && mem[scan + 11] == 0xFC &&
                   mem[scan + 12] == step_op &&
                   mem[scan + 13] == 0xF6 && mem[scan + 14] == 0x04 && mem[scan + 15] == 0x33 && mem[scan + 16] == 0xFF &&
                   mem[scan + 43] == 0x8A && mem[scan + 44] == 0x0F &&
                   mem[scan + 45] == 0x8A && mem[scan + 46] == 0x89 &&
                   mem[scan + 51] == 0x88 && mem[scan + 52] == 0x0F) {
                uint32_t du_c, lut_c;
                std::memcpy(&du_c, mem + scan + 2, 4);
                std::memcpy(&lut_c, mem + scan + 47, 4);
                if (du_c != du_addr || lut_c != lut_disp) break;
                scan += 53u;
                px_count++;
            }
            if (px_count == 0u) return out;
            StoreSpanCache(mem, start_eip, scan, 53u, 10u, du_addr, lut_disp, step_op);
        } else if (variant == 3u) {
            while (scan + 26u < safe_eip &&
                   mem[scan] == 0x03 && mem[scan + 1] == 0x05 &&
                   mem[scan + 6] == 0x12 && mem[scan + 7] == 0xD8 &&
                   mem[scan + 8] == 0x03 && mem[scan + 9] == 0xD5 &&
                   mem[scan + 10] == 0x12 && mem[scan + 11] == 0xFC &&
                   mem[scan + 12] == 0x23 && mem[scan + 13] == 0xDA &&
                   mem[scan + 14] == 0x8A && mem[scan + 15] == 0x0C && mem[scan + 16] == 0x1E &&
                   mem[scan + 17] == step_op &&
                   mem[scan + 18] == 0x8A && mem[scan + 19] == 0x89 &&
                   mem[scan + 24] == 0x88 && mem[scan + 25] == 0x0F) {
                uint32_t du_c, lut_c;
                std::memcpy(&du_c, mem + scan + 2, 4);
                std::memcpy(&lut_c, mem + scan + 20, 4);
                if (du_c != du_addr || lut_c != lut_disp) break;
                scan += 26u;
                px_count++;
            }
            if (px_count == 0u) return out;
            StoreSpanCache(mem, start_eip, scan, 26u, 3u, du_addr, lut_disp, step_op);
        } else if (variant == 6u) {
            while (scan + 30u < safe_eip &&
                   mem[scan] == 0x03 && mem[scan + 1] == 0x05 &&
                   mem[scan + 6] == 0x12 && mem[scan + 7] == 0xD8 &&
                   mem[scan + 8] == 0x03 && mem[scan + 9] == 0xD5 &&
                   mem[scan + 10] == 0x12 && mem[scan + 11] == 0xFC &&
                   mem[scan + 12] == 0x23 && mem[scan + 13] == 0xDA &&
                   mem[scan + 14] == 0x8A && mem[scan + 15] == 0x0C && mem[scan + 16] == 0x1E &&
                   mem[scan + 17] == step_op &&
                   mem[scan + 18] == 0x8A && mem[scan + 19] == 0x89 &&
                   mem[scan + 24] == 0x0A && mem[scan + 25] == 0xC9 &&
                   mem[scan + 26] == 0x74 && mem[scan + 27] == 0x02 &&
                   mem[scan + 28] == 0x88 && mem[scan + 29] == 0x0F) {
                uint32_t du_c, lut_c;
                std::memcpy(&du_c, mem + scan + 2, 4);
                std::memcpy(&lut_c, mem + scan + 20, 4);
                if (du_c != du_addr || lut_c != lut_disp) break;
                scan += 30u;
                px_count++;
            }
            if (px_count == 0u) return out;
            StoreSpanCache(mem, start_eip, scan, 30u, 6u, du_addr, lut_disp, step_op);
        } else if (variant == 8u) {
            while (scan + 24u < safe_eip &&
                   mem[scan] == 0x03 && mem[scan + 1] == 0x05 &&
                   mem[scan + 6] == 0x12 && mem[scan + 7] == 0xD8 &&
                   mem[scan + 8] == 0x03 && mem[scan + 9] == 0xD5 &&
                   mem[scan + 10] == 0x12 && mem[scan + 11] == 0xFC &&
                   mem[scan + 12] == 0x8A && mem[scan + 13] == 0x0C && mem[scan + 14] == 0x1E &&
                   mem[scan + 15] == step_op &&
                   mem[scan + 16] == 0x8A && mem[scan + 17] == 0x89 &&
                   mem[scan + 22] == 0x88 && mem[scan + 23] == 0x0F) {
                uint32_t du_c, lut_c;
                std::memcpy(&du_c, mem + scan + 2, 4);
                std::memcpy(&lut_c, mem + scan + 18, 4);
                if (du_c != du_addr || lut_c != lut_disp) break;
                scan += 24u;
                px_count++;
            }
            if (px_count == 0u) return out;
            StoreSpanCache(mem, start_eip, scan, 24u, 8u, du_addr, lut_disp, step_op);
        } else if (variant == 9u) {
            while (scan + 28u < safe_eip &&
                   mem[scan] == 0x03 && mem[scan + 1] == 0x05 &&
                   mem[scan + 6] == 0x12 && mem[scan + 7] == 0xD8 &&
                   mem[scan + 8] == 0x03 && mem[scan + 9] == 0xD5 &&
                   mem[scan + 10] == 0x12 && mem[scan + 11] == 0xFC &&
                   mem[scan + 12] == 0x8A && mem[scan + 13] == 0x0C && mem[scan + 14] == 0x1E &&
                   mem[scan + 15] == step_op &&
                   mem[scan + 16] == 0x8A && mem[scan + 17] == 0x89 &&
                   mem[scan + 22] == 0x0A && mem[scan + 23] == 0xC9 &&
                   mem[scan + 24] == 0x74 && mem[scan + 25] == 0x02 &&
                   mem[scan + 26] == 0x88 && mem[scan + 27] == 0x0F) {
                uint32_t du_c, lut_c;
                std::memcpy(&du_c, mem + scan + 2, 4);
                std::memcpy(&lut_c, mem + scan + 18, 4);
                if (du_c != du_addr || lut_c != lut_disp) break;
                scan += 28u;
                px_count++;
            }
            if (px_count == 0u) return out;
            StoreSpanCache(mem, start_eip, scan, 28u, 9u, du_addr, lut_disp, step_op);
        } else {
            while (scan + 30u < safe_eip &&
                   mem[scan] == 0x03 && mem[scan + 1] == 0x05 &&
                   mem[scan + 6] == 0x12 && mem[scan + 7] == 0xD8 &&
                   mem[scan + 8] == 0x03 && mem[scan + 9] == 0xD5 &&
                   mem[scan + 10] == 0x12 && mem[scan + 11] == 0xFC &&
                   mem[scan + 12] == 0xF6 && mem[scan + 13] == 0x07 && mem[scan + 14] == 0xFF &&
                   mem[scan + 15] == 0x75 && mem[scan + 16] == 0x0D &&
                   mem[scan + 17] == 0x23 && mem[scan + 18] == 0xDA &&
                   mem[scan + 19] == 0x8A && mem[scan + 20] == 0x0C && mem[scan + 21] == 0x1E &&
                   mem[scan + 22] == 0x8A && mem[scan + 23] == 0x89 &&
                   mem[scan + 28] == 0x88 && mem[scan + 29] == 0x0F) {
                uint32_t du_c, lut_c;
                std::memcpy(&du_c, mem + scan + 2, 4);
                std::memcpy(&lut_c, mem + scan + 24, 4);
                if (du_c != du_addr || lut_c != lut_disp) break;
                if (mem[scan + 30] == step_op) {
                    scan += 31u;
                    px_count++;
                } else {
                    break;
                }
            }
            if (px_count == 0u) {
                if (start_eip + 30u < safe_eip &&
                    mem[start_eip + 28] == 0x88 && mem[start_eip + 29] == 0x0F) {
                    if (static_cast<uint64_t>(du_addr) + 4u > mem_size) return out;
                    uint32_t du_val; std::memcpy(&du_val, mem + du_addr, 4);
                    uint32_t eax = cpu.regs[0], ecx = cpu.regs[1], edx = cpu.regs[2], ebx = cpu.regs[3];
                    const uint32_t ebp = cpu.regs[5], esi = cpu.regs[6], edi = cpu.regs[7];
                    if (edi >= mem_size || (edi - 0xA0000u) < 0x20000u) return out;
                    uint32_t new_eax = eax + du_val;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                    uint32_t step_ebx = (ebx & 0xFFFF0000u) | (static_cast<uint32_t>(bh) << 8) | bl;
                    uint8_t dst_v = mem[edi];
                    if (dst_v == 0u) {
                        uint32_t masked_ebx = step_ebx & new_edx;
                        uint32_t tex_addr = esi + masked_ebx;
                        uint32_t lut_row_off = lut_disp + (ecx & 0xFFFFFF00u);
                        if (tex_addr >= mem_size || static_cast<uint64_t>(lut_row_off) + 256u > mem_size) return out;
                        uint8_t cl = mem[lut_row_off + mem[tex_addr]];
                        mem[edi] = cl;
                        ecx = (ecx & 0xFFFFFF00u) | cl;
                        ebx = masked_ebx;
                        out.lf_res = masked_ebx;
                        out.lf_op = LF_LOGIC32;
                    } else {
                        ebx = step_ebx;
                        out.lf_res = dst_v;
                        out.lf_op = LF_LOGIC8;
                    }
                    cpu.regs[0] = new_eax; cpu.regs[1] = ecx; cpu.regs[2] = new_edx; cpu.regs[3] = ebx;
                    out.eip = start_eip + 30u;
                    out.hit = true;
                    cpu.cycle_count += 8u;
                    return out;
                }
                return out;
            }
            StoreSpanCache(mem, start_eip, scan, 31u, 4u, du_addr, lut_disp, step_op);
        }
    }

    // Dedicated fast-path for variant=10 (53B/px Shadow/Mask Affine Span @ 0x0022D660..0x0022DD0D)
    // Eliminates >700,000 bailouts/sec in Side-Wheel Onboard & Corner views and fuses outer 32-px loop!
    if (variant == 10u) {
        if (static_cast<uint64_t>(du_addr) + 4u > mem_size) return out;
        uint32_t du_val;
        std::memcpy(&du_val, mem + du_addr, 4);
        const int32_t edi_step = (step_op == 0x47) ? 1 : -1;
        uint32_t flag_addr = 0, mask_tbl = 0;
        std::memcpy(&flag_addr, mem + start_eip + 21, 4);
        std::memcpy(&mask_tbl, mem + start_eip + 35, 4);
        if (flag_addr >= mem_size || static_cast<uint64_t>(mask_tbl) + 256u > mem_size) return out;

        uint32_t end_eip = start_eip + px_count * 53u;
        uint32_t total_px = px_count;
        bool has_outer = false;
        uint32_t cnt_addr = 0, prev_cnt = 0, exit_eip = end_eip;
        int32_t final_cnt = 0;
        if (end_eip + 14u < safe_eip &&
            mem[end_eip] == 0x83 && mem[end_eip + 1] == 0x2D && mem[end_eip + 6] == 0x20 &&
            mem[end_eip + 7] == 0x0F && mem[end_eip + 8] == 0x89) {
            int32_t jns_rel = 0;
            std::memcpy(&cnt_addr, mem + end_eip + 2, 4);
            std::memcpy(&jns_rel, mem + end_eip + 9, 4);
            uint32_t loop_head = static_cast<uint32_t>(static_cast<int32_t>(end_eip + 13u) + jns_rel);
            if (static_cast<uint64_t>(cnt_addr) + 4u <= mem_size &&
                loop_head + 32u * 53u == end_eip && start_eip >= loop_head) {
                int32_t cnt = 0;
                std::memcpy(&cnt, mem + cnt_addr, 4);
                uint32_t extra_chunks = (cnt >= 32) ? static_cast<uint32_t>(cnt >> 5) : 0u;
                if (extra_chunks <= 64u) {
                    has_outer = true;
                    total_px = px_count + extra_chunks * 32u;
                    prev_cnt = static_cast<uint32_t>(cnt - static_cast<int32_t>(extra_chunks * 32u));
                    final_cnt = static_cast<int32_t>(prev_cnt) - 32;
                    exit_eip = end_eip + 13u;
                }
            }
        }

        uint32_t eax = cpu.regs[0], ecx = cpu.regs[1], edx = cpu.regs[2], ebx = cpu.regs[3];
        const uint32_t ebp = cpu.regs[5], esi = cpu.regs[6];
        uint32_t edi = cpu.regs[7];
        const uint32_t ecx_hi = ecx & 0xFFFFFF00u;
        const uint32_t lut_row_off = lut_disp + ecx_hi;
        if (static_cast<uint64_t>(lut_row_off) + 256u > mem_size) return out;
        const uint8_t* __restrict lut_row = mem + lut_row_off;
        const uint32_t ebx_hi16 = ebx & 0xFFFF0000u;
        const uint32_t tex_off = esi + ebx_hi16;
        const int64_t edi0 = static_cast<int64_t>(edi) + edi_step;
        const int64_t edi1 = edi0 + static_cast<int64_t>(edi_step) * static_cast<int64_t>(total_px - 1u);
        const int64_t lo_edi = (edi0 < edi1) ? edi0 : edi1;
        const int64_t hi_edi = (edi0 > edi1) ? edi0 : edi1;
        if (lo_edi < 0 || hi_edi >= static_cast<int64_t>(mem_size) ||
            (lo_edi < 0xC0000 && hi_edi >= 0xA0000) ||
            static_cast<uint64_t>(tex_off) + 65536u > mem_size) {
            return out;
        }

        const uint8_t* __restrict tex_base = mem + tex_off;
        const bool use_mask_tbl = (mem[flag_addr] != 0u);
        const uint8_t* __restrict mask_base = mem + mask_tbl;
        if (par && has_outer && mem[exit_eip] == 0xC3) {
            if (!par->CanAppendDisjoint(static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi), 0u)) {
                par->FlushBatch(mem, mem_size);
            }
            if (par->CanAppendDisjoint(static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi), 0u)) {
                DeferredSpanJob job{};
                job.kind = DeferredSpanKind::AffineShadowMask;
                job.edi_step = static_cast<int8_t>(edi_step);
                job.use_mask_tbl = use_mask_tbl ? 1u : 0u;
                job.px_count = total_px;
                job.edi = edi; job.eax = eax; job.edx = edx; job.ebx = ebx;
                job.ebp = ebp; job.esi = esi; job.du_val = du_val;
                job.lut_off = lut_row_off; job.aux0 = mask_tbl;
                par->AppendJob(job, static_cast<uint32_t>(lo_edi), static_cast<uint32_t>(hi_edi));
                std::memcpy(mem + cnt_addr, &final_cnt, 4);
                cpu.regs[7] = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step * static_cast<int32_t>(total_px));
                out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
                out.eip = exit_eip; out.hit = true;
                cpu.cycle_count += static_cast<uint64_t>(total_px) * 14u;
                return out;
            }
        }
        uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
        uint8_t bh = static_cast<uint8_t>((ebx >> 8) & 0xFFu);
        uint8_t last_cl = static_cast<uint8_t>(ecx & 0xFFu);
        if (!use_mask_tbl) {
            for (uint32_t k = 0; k < total_px; ++k) {
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                eax = new_eax;
                edx = new_edx;
                edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                if (tex_base[(static_cast<uint32_t>(bh) << 8) | bl] != 0u) {
                    last_cl = lut_row[mem[edi]];
                    mem[edi] = last_cl;
                }
            }
        } else {
            for (uint32_t k = 0; k < total_px; ++k) {
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                eax = new_eax;
                edx = new_edx;
                edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                uint8_t tx = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
                if (tx != 0u && mask_base[tx] != 0u) {
                    last_cl = lut_row[mem[edi]];
                    mem[edi] = last_cl;
                }
            }
        }
        cpu.regs[0] = eax;
        cpu.regs[1] = ecx_hi | last_cl;
        cpu.regs[2] = edx;
        cpu.regs[3] = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
        cpu.regs[7] = edi;
        if (has_outer) {
            std::memcpy(mem + cnt_addr, &final_cnt, 4);
            out.lf_a = prev_cnt;
            out.lf_b = 32u;
            out.lf_res = static_cast<uint32_t>(final_cnt);
            out.lf_op = LF_SUB32;
        } else {
            out.lf_op = LF_NONE;
        }
        out.eip = exit_eip;
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(total_px) * 14u;
        return out;
    }

    if (static_cast<uint64_t>(du_addr) + 4u > mem_size) return out;
    uint32_t du_val;
    std::memcpy(&du_val, mem + du_addr, 4);
    const int32_t edi_step = (step_op == 0x47) ? 1 : -1;

    uint32_t eax = cpu.regs[0];
    uint32_t ecx = cpu.regs[1];
    uint32_t edx = cpu.regs[2];
    uint32_t ebx = cpu.regs[3];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    uint32_t edi = cpu.regs[7];
    uint32_t last_edi_before = edi;
    uint32_t px_done = 0;
    const uint32_t ecx_hi = ecx & 0xFFFFFF00u;
    const uint32_t lut_row_off = lut_disp + ecx_hi;
    if (static_cast<uint64_t>(lut_row_off) + 256u > mem_size) return out;
    const uint8_t* __restrict lut_row = mem + lut_row_off;

    // Fuse outer `sub [cnt], 0x20; jns <start>` loop + optional disjoint-row parallel deferral
    // for variants 3 (26B), 6 (30B), 8 (24B), 9 (28B)!
    if (variant != 4u) {
        const uint32_t stride_b = (variant == 3u) ? 26u : ((variant == 6u) ? 30u : ((variant == 8u) ? 24u : 28u));
        const uint32_t end_eip = start_eip + px_count * stride_b;
        if (end_eip + 14u < safe_eip &&
            mem[end_eip] == 0x83 && mem[end_eip + 1] == 0x2D && mem[end_eip + 6] == 0x20 &&
            mem[end_eip + 7] == 0x0F && mem[end_eip + 8] == 0x89) {
            uint32_t cnt_addr = 0;
            int32_t jns_rel = 0;
            std::memcpy(&cnt_addr, mem + end_eip + 2, 4);
            std::memcpy(&jns_rel, mem + end_eip + 9, 4);
            uint32_t loop_head = static_cast<uint32_t>(static_cast<int32_t>(end_eip + 13u) + jns_rel);
            if (static_cast<uint64_t>(cnt_addr) + 4u <= mem_size &&
                loop_head + 32u * stride_b == end_eip && start_eip >= loop_head) {
                int32_t cnt = 0;
                std::memcpy(&cnt, mem + cnt_addr, 4);
                uint32_t extra_chunks = (cnt >= 32) ? static_cast<uint32_t>(cnt >> 5) : 0u;
                if (extra_chunks <= 64u) {
                    const uint32_t total_px = px_count + extra_chunks * 32u;
                    const uint32_t prev_cnt = static_cast<uint32_t>(cnt - static_cast<int32_t>(extra_chunks * 32u));
                    const int32_t final_cnt = static_cast<int32_t>(prev_cnt) - 32;
                    const uint32_t exit_eip = end_eip + 13u;
                    const int64_t f_edi0 = static_cast<int64_t>(edi) + edi_step;
                    const int64_t f_edi1 = f_edi0 + static_cast<int64_t>(edi_step) * static_cast<int64_t>(total_px - 1u);
                    const int64_t f_lo = (f_edi0 < f_edi1) ? f_edi0 : f_edi1;
                    const int64_t f_hi = (f_edi0 > f_edi1) ? f_edi0 : f_edi1;
                    const uint32_t f_ebx_hi = ebx & 0xFFFF0000u;
                    const uint32_t f_unmasked = esi + f_ebx_hi;
                    const bool f_ok =
                        f_lo >= 0 && f_hi < static_cast<int64_t>(mem_size) &&
                        !(f_lo < 0xC0000 && f_hi >= 0xA0000) &&
                        ((variant >= 8u)
                             ? (static_cast<uint64_t>(f_unmasked) + 65536u <= mem_size)
                             : ((f_ebx_hi == 0u) && (static_cast<uint64_t>(esi) + 65536u <= mem_size)));
                    if (f_ok && mem[exit_eip] == 0xC3) {
                        DeferredSpanJob job{};
                        job.kind = static_cast<DeferredSpanKind>(variant);
                        job.edi_step = static_cast<int8_t>(edi_step);
                        job.px_count = total_px;
                        job.edi = edi; job.eax = eax; job.edx = edx; job.ebx = ebx;
                        job.ebp = ebp; job.esi = esi; job.du_val = du_val;
                        job.lut_off = lut_row_off;
                        if (par) {
                            if (!par->CanAppendDisjoint(static_cast<uint32_t>(f_lo), static_cast<uint32_t>(f_hi), 0u)) {
                                par->FlushBatch(mem, mem_size);
                            }
                            if (par->CanAppendDisjoint(static_cast<uint32_t>(f_lo), static_cast<uint32_t>(f_hi), 0u)) {
                                par->AppendJob(job, static_cast<uint32_t>(f_lo), static_cast<uint32_t>(f_hi));
                                std::memcpy(mem + cnt_addr, &final_cnt, 4);
                                cpu.regs[7] = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step * static_cast<int32_t>(total_px));
                                out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
                                out.eip = exit_eip; out.hit = true;
                                cpu.cycle_count += static_cast<uint64_t>(total_px) * 9u;
                                return out;
                            }
                        }
                        ParallelRasterEngine::ExecuteJob(mem, mem_size, nullptr, job);
                        std::memcpy(mem + cnt_addr, &final_cnt, 4);
                        cpu.regs[7] = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step * static_cast<int32_t>(total_px));
                        out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
                        out.eip = exit_eip; out.hit = true;
                        cpu.cycle_count += static_cast<uint64_t>(total_px) * 9u;
                        return out;
                    }
                }
            }
        }
    }

    // Hoisted span-level bounds check (branchless inner loop for 99.99% of SVGA 640x480 spans!)
    const bool step_before_write = (variant != 4u);
    const int64_t edi0 = step_before_write ? (static_cast<int64_t>(edi) + edi_step) : static_cast<int64_t>(edi);
    const int64_t edi1 = edi0 + static_cast<int64_t>(edi_step) * static_cast<int64_t>(px_count - 1u);
    const int64_t lo_edi = (edi0 < edi1) ? edi0 : edi1;
    const int64_t hi_edi = (edi0 > edi1) ? edi0 : edi1;
    const uint32_t ebx_hi16 = ebx & 0xFFFF0000u;
    const uint32_t unmasked_tex_off = esi + ebx_hi16;
    const bool hoisted_ok =
        lo_edi >= 0 && hi_edi < static_cast<int64_t>(mem_size) &&
        !(lo_edi < 0xC0000 && hi_edi >= 0xA0000) &&
        ((variant >= 8u)
             ? (static_cast<uint64_t>(unmasked_tex_off) + 65536u <= mem_size)
             : (((ebx & 0xFFFF0000u) == 0u) && (static_cast<uint64_t>(esi) + 65536u <= mem_size)));

    if (variant == 8u || variant == 9u) {
        const bool ck = (variant == 9u);
        uint8_t last_cl = static_cast<uint8_t>(ecx & 0xFFu);
        if (__builtin_expect(hoisted_ok, 1)) {
            const uint8_t* __restrict tex_base = mem + unmasked_tex_off;
            uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
            uint8_t bh = static_cast<uint8_t>((ebx >> 8) & 0xFFu);
            if (!ck) {
                for (uint32_t k = 0; k < px_count; ++k) {
                    uint32_t new_eax = eax + du_val;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                    eax = new_eax;
                    edx = new_edx;
                    edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                    last_cl = lut_row[tex_base[(static_cast<uint32_t>(bh) << 8) | bl]];
                    mem[edi] = last_cl;
                }
            } else {
                for (uint32_t k = 0; k < px_count; ++k) {
                    uint32_t new_eax = eax + du_val;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                    eax = new_eax;
                    edx = new_edx;
                    edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                    last_cl = lut_row[tex_base[(static_cast<uint32_t>(bh) << 8) | bl]];
                    if (last_cl != 0u) mem[edi] = last_cl;
                }
            }
            ebx = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
            ecx = ecx_hi | last_cl;
            last_edi_before = static_cast<uint32_t>(static_cast<int32_t>(edi) - edi_step);
            px_done = px_count;
        } else {
            for (uint32_t k = 0; k < px_count; ++k) {
                uint32_t next_edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                if (__builtin_expect(next_edi >= mem_size || (next_edi - 0xA0000u) < 0x20000u, 0)) break;
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                uint32_t next_ebx = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
                uint32_t tex_addr = esi + next_ebx;
                if (__builtin_expect(tex_addr >= mem_size, 0)) break;
                last_cl = lut_row[mem[tex_addr]];
                eax = new_eax;
                edx = new_edx;
                ebx = next_ebx;
                ecx = ecx_hi | last_cl;
                last_edi_before = edi;
                edi = next_edi;
                if (!ck || last_cl != 0u) mem[edi] = last_cl;
                px_done++;
            }
        }
        if (px_done == 0u) return out;
        cpu.regs[0] = eax;
        cpu.regs[1] = ecx;
        cpu.regs[2] = edx;
        cpu.regs[3] = ebx;
        cpu.regs[7] = edi;
        if (ck) {
            out.lf_res = last_cl;
            out.lf_op = LF_LOGIC8;
        } else {
            cpu.eflags &= ~FLAG_CF;
            out.lf_a = last_edi_before;
            out.lf_res = edi;
            out.lf_op = (step_op == 0x47) ? LF_INC32 : LF_DEC32;
        }
        out.eip = start_eip + px_done * (ck ? 28u : 24u);
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(px_done) * (ck ? 9u : 8u) - 1u;
        return out;
    }

    if (variant == 6u) {
        uint8_t last_cl = static_cast<uint8_t>(ecx & 0xFFu);
        if (__builtin_expect(hoisted_ok, 1)) {
            const uint8_t* __restrict tex_base = mem + esi;
            for (uint32_t k = 0; k < px_count; ++k) {
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                ebx = ((static_cast<uint32_t>(bh) << 8) | bl) & new_edx;
                eax = new_eax;
                edx = new_edx;
                edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                last_cl = lut_row[tex_base[ebx]];
                if (last_cl != 0u) {
                    mem[edi] = last_cl;
                }
            }
            ecx = ecx_hi | last_cl;
            px_done = px_count;
        } else {
            for (uint32_t k = 0; k < px_count; ++k) {
                uint32_t next_edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                if (__builtin_expect(next_edi >= mem_size || (next_edi - 0xA0000u) < 0x20000u, 0)) break;
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                uint32_t next_ebx = ((ebx & 0xFFFF0000u) | (static_cast<uint32_t>(bh) << 8) | bl) & new_edx;
                uint32_t tex_addr = esi + next_ebx;
                if (__builtin_expect(tex_addr >= mem_size, 0)) break;
                last_cl = lut_row[mem[tex_addr]];
                eax = new_eax;
                edx = new_edx;
                ebx = next_ebx;
                ecx = ecx_hi | last_cl;
                edi = next_edi;
                if (last_cl != 0u) {
                    mem[edi] = last_cl;
                }
                px_done++;
            }
        }
        if (px_done == 0u) return out;
        cpu.regs[0] = eax;
        cpu.regs[1] = ecx;
        cpu.regs[2] = edx;
        cpu.regs[3] = ebx;
        cpu.regs[7] = edi;
        out.lf_res = last_cl;
        out.lf_op = LF_LOGIC8;
        out.eip = start_eip + px_done * 30u;
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(px_done) * 10u - 1u;
        return out;
    }

    const bool is_opaque = (variant == 3u);
    if (is_opaque) {
        if (__builtin_expect(hoisted_ok, 1)) {
            const uint8_t* __restrict tex_base = mem + esi;
            uint8_t last_cl = static_cast<uint8_t>(ecx & 0xFFu);
            for (uint32_t k = 0; k < px_count; ++k) {
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                ebx = ((static_cast<uint32_t>(bh) << 8) | bl) & new_edx;
                eax = new_eax;
                edx = new_edx;
                edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                last_cl = lut_row[tex_base[ebx]];
                mem[edi] = last_cl;
            }
            ecx = ecx_hi | last_cl;
            last_edi_before = static_cast<uint32_t>(static_cast<int32_t>(edi) - edi_step);
            px_done = px_count;
        } else {
            for (uint32_t k = 0; k < px_count; ++k) {
                uint32_t next_edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                if (__builtin_expect(next_edi >= mem_size || (next_edi - 0xA0000u) < 0x20000u, 0)) break;
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                uint32_t next_ebx = ((ebx & 0xFFFF0000u) | (static_cast<uint32_t>(bh) << 8) | bl) & new_edx;
                uint32_t tex_addr = esi + next_ebx;
                if (__builtin_expect(tex_addr >= mem_size, 0)) break;
                uint8_t cl = lut_row[mem[tex_addr]];
                eax = new_eax;
                edx = new_edx;
                ebx = next_ebx;
                ecx = ecx_hi | cl;
                last_edi_before = edi;
                edi = next_edi;
                mem[edi] = cl;
                px_done++;
            }
        }
    } else {
        if (__builtin_expect(hoisted_ok, 1)) {
            const uint8_t* __restrict tex_base = mem + esi;
            for (uint32_t k = 0; k < px_count; ++k) {
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                uint32_t step_ebx = (static_cast<uint32_t>(bh) << 8) | bl;
                if (mem[edi] == 0u) {
                    uint32_t masked_ebx = step_ebx & new_edx;
                    uint8_t cl = lut_row[tex_base[masked_ebx]];
                    mem[edi] = cl;
                    ecx = ecx_hi | cl;
                    ebx = masked_ebx;
                } else {
                    ebx = step_ebx;
                }
                eax = new_eax;
                edx = new_edx;
                edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
            }
            last_edi_before = static_cast<uint32_t>(static_cast<int32_t>(edi) - edi_step);
            px_done = px_count;
        } else {
            for (uint32_t k = 0; k < px_count; ++k) {
                if (__builtin_expect(edi >= mem_size || (edi - 0xA0000u) < 0x20000u, 0)) break;
                uint32_t new_eax = eax + du_val;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                uint32_t step_ebx = (ebx & 0xFFFF0000u) | (static_cast<uint32_t>(bh) << 8) | bl;
                if (mem[edi] == 0u) {
                    uint32_t masked_ebx = step_ebx & new_edx;
                    uint32_t tex_addr = esi + masked_ebx;
                    if (__builtin_expect(tex_addr >= mem_size, 0)) break;
                    uint8_t cl = lut_row[mem[tex_addr]];
                    mem[edi] = cl;
                    ecx = ecx_hi | cl;
                    ebx = masked_ebx;
                } else {
                    ebx = step_ebx;
                }
                eax = new_eax;
                edx = new_edx;
                last_edi_before = edi;
                edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + edi_step);
                px_done++;
            }
        }
    }
    if (px_done == 0u) return out;
    cpu.regs[0] = eax;
    cpu.regs[1] = ecx;
    cpu.regs[2] = edx;
    cpu.regs[3] = ebx;
    cpu.regs[7] = edi;
    cpu.eflags &= ~FLAG_CF;
    out.lf_a = last_edi_before;
    out.lf_res = edi;
    out.lf_op = (step_op == 0x47) ? LF_INC32 : LF_DEC32;
    out.eip = start_eip + px_done * (is_opaque ? 26u : 31u);
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(px_done) * 9u - 1u;
    return out;
}

__attribute__((noinline))
FastResult FastPerspectivePreStep(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Perspective mipmap/Z pre-stepper loops (~16% of SVGA 640x480 CPU: 0x00235A33, 0x0023620F, 0x002355E0)
    if (eip + 320u >= safe_eip ||
        mem[eip + 6] != 0x0F || mem[eip + 7] != 0x88 || mem[eip + 8] != 0x94 || mem[eip + 9] != 0x00 ||
        mem[eip + 12] != 0x02 || mem[eip + 13] != 0x1D ||
        mem[eip + 18] != 0x29 || mem[eip + 19] != 0x15 ||
        mem[eip + 24] != 0x2B || mem[eip + 25] != 0xF0 ||
        mem[eip + 32] != 0xFF || mem[eip + 33] != 0x35 ||
        mem[eip + 38] != 0x8F || mem[eip + 39] != 0x05 ||
        mem[eip + 90] != 0x0F || mem[eip + 91] != 0x89 ||
        mem[eip + 154] != 0x0F || mem[eip + 155] != 0x84 ||
        mem[eip + 160] != 0x03 || mem[eip + 161] != 0x2D ||
        mem[eip + 166] != 0x0F || mem[eip + 167] != 0x88 || mem[eip + 168] != 0x88 || mem[eip + 169] != 0x00 ||
        mem[eip + 172] != 0x02 || mem[eip + 173] != 0x3D ||
        mem[eip + 246] != 0x79 ||
        mem[eip + 306] != 0x74 || mem[eip + 307] != 0x07 ||
        (mem[eip + 308] != 0x41 && mem[eip + 308] != 0x49) ||
        mem[eip + 309] != 0x0F || mem[eip + 310] != 0x85 ||
        mem[eip + 311] != 0xC3 || mem[eip + 312] != 0xFE || mem[eip + 313] != 0xFF || mem[eip + 314] != 0xFF) {
        return out;
    }

    uint32_t u_step_a, u_dir_a, mip_a, mip_out_a, v_step_a, v_dir_a;
    std::memcpy(&u_step_a,  mem + eip + 2, 4);
    std::memcpy(&u_dir_a,   mem + eip + 14, 4);
    std::memcpy(&mip_a,     mem + eip + 34, 4);
    std::memcpy(&mip_out_a, mem + eip + 40, 4);
    std::memcpy(&v_step_a,  mem + eip + 162, 4);
    std::memcpy(&v_dir_a,   mem + eip + 174, 4);
    if (static_cast<uint64_t>(u_step_a) + 4u > mem_size || u_dir_a >= mem_size ||
        static_cast<uint64_t>(mip_a) + 4u > mem_size ||
        static_cast<uint64_t>(mip_out_a) + 4u > mem_size ||
        static_cast<uint64_t>(v_step_a) + 4u > mem_size || v_dir_a >= mem_size) {
        return out;
    }

    const int32_t ecx_step = (mem[eip + 308] == 0x41) ? 1 : -1;
    uint32_t eax = cpu.regs[0], ecx = cpu.regs[1], edx = cpu.regs[2], ebx = cpu.regs[3];
    uint32_t ebp = cpu.regs[5], esi = cpu.regs[6];
    uint32_t u_step, v_step, mip_v, mip_out;
    std::memcpy(&u_step,  mem + u_step_a, 4);
    std::memcpy(&v_step,  mem + v_step_a, 4);
    std::memcpy(&mip_v,   mem + mip_a, 4);
    std::memcpy(&mip_out, mem + mip_out_a, 4);
    uint8_t u_dir = mem[u_dir_a];
    uint8_t v_dir = mem[v_dir_a];

    uint32_t iters = 0;
    uint32_t exit_eip = eip - 2u;
    uint32_t lf_a = 0, lf_b = 0, lf_res = 0;
    uint8_t lf_op = LF_NONE;

    while (iters < 65536u) {
        iters++;
        eax += edx;
        esi += u_step;
        if (static_cast<int32_t>(esi) >= 0) {
            uint8_t bl = static_cast<uint8_t>((ebx + u_dir) & 0xFFu);
            ebx = (ebx & 0xFFFFFF00u) | bl;
            u_step -= edx;
            esi -= eax;
            if (static_cast<int32_t>(esi) >= 0) {
                mip_out = mip_v;
                bl = static_cast<uint8_t>((ebx + u_dir) & 0xFFu);
                ebx = (ebx & 0xFFFFFF00u) | bl;
                u_step -= edx;
                esi -= eax;
                if (static_cast<int32_t>(esi) >= 0) {
                    bl = static_cast<uint8_t>((ebx + u_dir) & 0xFFu);
                    ebx = (ebx & 0xFFFFFF00u) | bl;
                    u_step -= edx;
                    esi -= eax;
                    if (static_cast<int32_t>(esi) >= 0) {
                        bl = static_cast<uint8_t>((ebx + u_dir) & 0xFFu);
                        ebx = (ebx & 0xFFFFFF00u) | bl;
                        u_step -= edx;
                        uint32_t prev_esi = esi;
                        esi -= eax;
                        if (static_cast<int32_t>(esi) >= 0) {
                            int32_t rel;
                            std::memcpy(&rel, mem + eip + 92, 4);
                            exit_eip = static_cast<uint32_t>(static_cast<int64_t>(eip + 96u) + rel);
                            lf_a = prev_esi; lf_b = eax; lf_res = esi; lf_op = LF_SUB32;
                            break;
                        }
                    }
                    u_step = static_cast<uint32_t>(static_cast<int32_t>(u_step) >> 1);
                    esi = static_cast<uint32_t>(static_cast<int32_t>(esi) >> 1);
                    // GP2.EXE stores unshifted mip level (0x00000100..0x00000300) here;
                    // the span callee shifts it left by 8 (`shl dword [0x374A40], 8`) into bits 16..23.
                    mip_v += 0x00000100u;
                    if (static_cast<int32_t>(mip_v) > 0x00000300) mip_v = 0x00000300u;
                    mip_out = mip_v;
                    u_dir = static_cast<uint8_t>(u_dir << 1);
                    if (u_dir == 0u) {
                        int32_t rel;
                        std::memcpy(&rel, mem + eip + 156, 4);
                        exit_eip = static_cast<uint32_t>(static_cast<int64_t>(eip + 160u) + rel);
                        lf_res = 0u; lf_op = LF_LOGIC8;
                        break;
                    }
                }
            }
        }
        ebp += v_step;
        if (static_cast<int32_t>(ebp) >= 0) {
            uint8_t bh = static_cast<uint8_t>(((ebx >> 8) + v_dir) & 0xFFu);
            ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
            v_step -= edx;
            ebp -= eax;
            if (static_cast<int32_t>(ebp) >= 0) {
                mip_out = mip_v;
                bh = static_cast<uint8_t>(((ebx >> 8) + v_dir) & 0xFFu);
                ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                v_step -= edx;
                ebp -= eax;
                if (static_cast<int32_t>(ebp) >= 0) {
                    bh = static_cast<uint8_t>(((ebx >> 8) + v_dir) & 0xFFu);
                    ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                    v_step -= edx;
                    ebp -= eax;
                    if (static_cast<int32_t>(ebp) >= 0) {
                        bh = static_cast<uint8_t>(((ebx >> 8) + v_dir) & 0xFFu);
                        ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                        v_step -= edx;
                        uint32_t prev_ebp = ebp;
                        ebp -= eax;
                        if (static_cast<int32_t>(ebp) >= 0) {
                            int8_t rel8 = static_cast<int8_t>(mem[eip + 247]);
                            exit_eip = static_cast<uint32_t>(static_cast<int64_t>(eip + 248u) + rel8);
                            lf_a = prev_ebp; lf_b = eax; lf_res = ebp; lf_op = LF_SUB32;
                            break;
                        }
                    }
                    v_step = static_cast<uint32_t>(static_cast<int32_t>(v_step) >> 1);
                    ebp = static_cast<uint32_t>(static_cast<int32_t>(ebp) >> 1);
                    mip_v += 0x00000100u;
                    if (static_cast<int32_t>(mip_v) > 0x00000300) mip_v = 0x00000300u;
                    mip_out = mip_v;
                    v_dir = static_cast<uint8_t>(v_dir << 1);
                    if (v_dir == 0u) {
                        exit_eip = eip + 315u;
                        lf_res = 0u; lf_op = LF_LOGIC8;
                        break;
                    }
                }
            }
        }
        uint32_t prev_ecx = ecx;
        ecx = static_cast<uint32_t>(static_cast<int32_t>(ecx) + ecx_step);
        if (ecx == 0u) {
            exit_eip = eip + 315u;
            lf_a = prev_ecx; lf_res = 0u;
            lf_op = (ecx_step > 0) ? LF_INC32 : LF_DEC32;
            break;
        }
    }

    cpu.regs[0] = eax; cpu.regs[1] = ecx; cpu.regs[3] = ebx;
    cpu.regs[5] = ebp; cpu.regs[6] = esi;
    std::memcpy(mem + u_step_a, &u_step, 4);
    std::memcpy(mem + v_step_a, &v_step, 4);
    std::memcpy(mem + mip_a, &mip_v, 4);
    std::memcpy(mem + mip_out_a, &mip_out, 4);
    mem[u_dir_a] = u_dir;
    mem[v_dir_a] = v_dir;
    out.lf_a = lf_a; out.lf_b = lf_b; out.lf_res = lf_res; out.lf_op = lf_op;
    out.eip = exit_eip;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(iters) * 14u;
    return out;
}

template <typename MirrorCacheT>
__attribute__((noinline))
FastResult FastSmokeTranslucentSpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip, MirrorCacheT& mc) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // GP2 Smoke / Dust / Tire Spray blenders:
    //   1) Straight 1D-step translucent @ 0x0023B8A8 & 0x0023BA88 (74 1B)
    //   2) Straight 1D-step opaque      @ 0x0023B8E0 & 0x0023BAC0 (74 0B)
    //   3) Rotated 2D-UV translucent    @ 0x0023AAB4 & 0x0023AE10 (74 27) — #1 High Res x86 hotspot!
    //   4) Rotated 2D-UV opaque         @ 0x0023AB0C & 0x0023AE68 (74 17)
    const bool is_translucent = (eip + 50u < safe_eip &&
        mem[eip + 0] == 0x8A && mem[eip + 1] == 0x2C && mem[eip + 2] == 0x1E &&
        mem[eip + 3] == 0x80 && mem[eip + 4] == 0xFD && mem[eip + 5] == 0x00 &&
        mem[eip + 6] == 0x74 && mem[eip + 7] == 0x1B &&
        mem[eip + 8] == 0x8B && mem[eip + 9] == 0x0D &&
        mem[eip + 14] == 0x8A && mem[eip + 15] == 0x0F &&
        mem[eip + 16] == 0x8A && mem[eip + 17] == 0x89 &&
        mem[eip + 22] == 0x88 && mem[eip + 23] == 0x0F &&
        mem[eip + 24] == 0x03 && mem[eip + 25] == 0xC5 &&
        mem[eip + 26] == 0x12 && mem[eip + 27] == 0xD8 &&
        mem[eip + 28] == 0x4A && mem[eip + 29] == 0x75 && mem[eip + 30] == 0xE0 &&
        mem[eip + 31] == 0xEB && mem[eip + 32] == 0x0E);
    const bool is_rot_translucent = (!is_translucent && eip + 72u < safe_eip &&
        mem[eip + 0] == 0x8A && mem[eip + 1] == 0x2C && mem[eip + 2] == 0x1E &&
        mem[eip + 3] == 0x80 && mem[eip + 4] == 0xFD && mem[eip + 5] == 0x00 &&
        mem[eip + 6] == 0x74 && mem[eip + 7] == 0x27 &&
        mem[eip + 8] == 0x8B && mem[eip + 9] == 0x0D &&
        mem[eip + 14] == 0x8A && mem[eip + 15] == 0x0F &&
        mem[eip + 16] == 0x8A && mem[eip + 17] == 0x89 &&
        mem[eip + 22] == 0x88 && mem[eip + 23] == 0x0F &&
        mem[eip + 24] == 0x03 && mem[eip + 25] == 0x05 &&
        mem[eip + 30] == 0x12 && mem[eip + 31] == 0xD8 &&
        mem[eip + 32] == 0x03 && mem[eip + 33] == 0xD5 &&
        mem[eip + 34] == 0x12 && mem[eip + 35] == 0xFC &&
        mem[eip + 36] == 0xFF && mem[eip + 37] == 0x0D &&
        mem[eip + 42] == 0x75 && mem[eip + 43] == 0xD3 &&
        mem[eip + 44] == 0xEB && mem[eip + 45] == 0x19 &&
        mem[eip + 71] == 0xE9);
    const bool is_opaque = (!is_translucent && !is_rot_translucent && eip + 34u < safe_eip &&
        mem[eip + 0] == 0x8A && mem[eip + 1] == 0x0C && mem[eip + 2] == 0x1E &&
        mem[eip + 3] == 0x80 && mem[eip + 4] == 0xF9 && mem[eip + 5] == 0x00 &&
        mem[eip + 6] == 0x74 && mem[eip + 7] == 0x0B &&
        mem[eip + 8] == 0x88 && mem[eip + 9] == 0x0F &&
        mem[eip + 10] == 0x03 && mem[eip + 11] == 0xC5 &&
        mem[eip + 12] == 0x12 && mem[eip + 13] == 0xD8 &&
        mem[eip + 14] == 0x4A && mem[eip + 15] == 0x75 && mem[eip + 16] == 0xEE &&
        mem[eip + 17] == 0xEB && mem[eip + 18] == 0x0C);
    const bool is_rot_opaque = (!is_translucent && !is_rot_translucent && !is_opaque && eip + 54u < safe_eip &&
        mem[eip + 0] == 0x8A && mem[eip + 1] == 0x14 && mem[eip + 2] == 0x1E &&
        mem[eip + 3] == 0x80 && mem[eip + 4] == 0xFA && mem[eip + 5] == 0x00 &&
        mem[eip + 6] == 0x74 && mem[eip + 7] == 0x17 &&
        mem[eip + 8] == 0x88 && mem[eip + 9] == 0x17 &&
        mem[eip + 10] == 0x03 && mem[eip + 11] == 0xC1 &&
        mem[eip + 12] == 0x12 && mem[eip + 13] == 0xD8 &&
        mem[eip + 14] == 0x03 && mem[eip + 15] == 0xD5 &&
        mem[eip + 16] == 0x12 && mem[eip + 17] == 0xFC &&
        mem[eip + 18] == 0xFF && mem[eip + 19] == 0x0D &&
        mem[eip + 24] == 0x75 && mem[eip + 25] == 0xE5 &&
        mem[eip + 26] == 0xEB && mem[eip + 27] == 0x17 &&
        mem[eip + 51] == 0xE9);
    if (!is_translucent && !is_rot_translucent && !is_opaque && !is_rot_opaque) return out;

    uint32_t eax = cpu.regs[0];
    uint32_t ecx = cpu.regs[1];
    uint32_t edx = cpu.regs[2];
    uint32_t ebx = cpu.regs[3];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    uint32_t edi = cpu.regs[7];

    if (is_rot_translucent || is_rot_opaque) {
        uint32_t cnt_addr = 0;
        std::memcpy(&cnt_addr, mem + eip + (is_rot_translucent ? 38 : 20), 4);
        if (static_cast<uint64_t>(cnt_addr) + 4u > mem_size) return out;
        uint32_t cnt = 0;
        std::memcpy(&cnt, mem + cnt_addr, 4);
        if (cnt == 0u || cnt > 4096u) return out;
        if (static_cast<uint64_t>(edi) + static_cast<uint64_t>(cnt) + 1u > mem_size ||
            (static_cast<uint64_t>(edi) + 1u < 0xC0000u && static_cast<uint64_t>(edi) + cnt + 1u > 0xA0000u)) {
            return out;
        }
        const uint32_t ebx_hi16 = ebx & 0xFFFF0000u;
        const uint32_t tex_off = esi + ebx_hi16;
        if (static_cast<uint64_t>(tex_off) + 65536u > mem_size) return out;
        const uint8_t* __restrict tex_base = mem + tex_off;

        if (is_rot_translucent) {
            uint32_t row_addr, lut_disp, du_addr;
            std::memcpy(&row_addr, mem + eip + 10, 4);
            std::memcpy(&lut_disp, mem + eip + 18, 4);
            std::memcpy(&du_addr,  mem + eip + 26, 4);
            if (static_cast<uint64_t>(row_addr) + 4u > mem_size ||
                static_cast<uint64_t>(du_addr) + 4u > mem_size) return out;
            uint32_t row_val, du_val;
            std::memcpy(&row_val, mem + row_addr, 4);
            std::memcpy(&du_val,  mem + du_addr,  4);
            const uint32_t lut_off = lut_disp + (row_val & 0xFFFFFF00u);
            if (static_cast<uint64_t>(lut_off) + 256u > mem_size) return out;
            const uint8_t* __restrict lut_row = mem + lut_off;

            const uint32_t prev_px = mc.smoke_px_frame;
            const uint32_t dither_mask = (prev_px >= 600000u) ? 7u :
                                         (prev_px >= 280000u) ? 3u :
                                         (prev_px >= 100000u) ? 1u : 0u;
            uint32_t drawn = 0;
            uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
            uint8_t bh = static_cast<uint8_t>((ebx >> 8) & 0xFFu);

            if (dither_mask == 0u) {
                for (uint32_t k = 0; k < cnt; ++k) {
                    edi++;
                    uint8_t ch = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
                    if (ch != 0u) {
                        uint8_t blended = lut_row[mem[edi]];
                        mem[edi] = blended;
                        ecx = (row_val & 0xFFFFFF00u) | blended;
                        drawn++;
                    } else {
                        ecx &= 0xFFFF00FFu;
                    }
                    uint32_t new_eax = eax + du_val;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                    eax = new_eax;
                    edx = new_edx;
                }
            } else {
                for (uint32_t k = 0; k < cnt; ++k) {
                    edi++;
                    if ((((edi ^ (edi >> 9)) & dither_mask) == 0u)) {
                        uint8_t ch = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
                        if (ch != 0u) {
                            uint8_t blended = lut_row[mem[edi]];
                            mem[edi] = blended;
                            ecx = (row_val & 0xFFFFFF00u) | blended;
                            drawn++;
                        }
                    }
                    uint32_t new_eax = eax + du_val;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                    eax = new_eax;
                    edx = new_edx;
                }
            }
            mc.smoke_px_frame += drawn;
            ebx = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
            out.eip = eip + 71u;
        } else {
            uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
            uint8_t bh = static_cast<uint8_t>((ebx >> 8) & 0xFFu);
            for (uint32_t k = 0; k < cnt; ++k) {
                edi++;
                uint8_t dl = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
                edx = (edx & 0xFFFFFF00u) | dl;
                if (dl != 0u) {
                    mem[edi] = dl;
                }
                uint32_t new_eax = eax + ecx;
                uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                uint32_t new_edx = edx + ebp;
                uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                eax = new_eax;
                edx = new_edx;
            }
            ebx = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
            out.eip = eip + 51u;
        }

        uint32_t zero = 0u;
        std::memcpy(mem + cnt_addr, &zero, 4);
        cpu.regs[0] = eax;
        cpu.regs[1] = ecx;
        cpu.regs[2] = edx;
        cpu.regs[3] = ebx;
        cpu.regs[7] = edi;
        out.lf_a = 1u;
        out.lf_res = 0u;
        out.lf_op = LF_DEC32;
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(cnt) * 10u;
        return out;
    }

    uint32_t cnt = edx; // EDX = span width for straight 1D-step blenders
    if (cnt == 0u || cnt > 4096u) return out;
    if (static_cast<uint64_t>(edi) + static_cast<uint64_t>(cnt) + 1u > mem_size ||
        (static_cast<uint64_t>(edi) + 1u < 0xC0000u && static_cast<uint64_t>(edi) + cnt + 1u > 0xA0000u)) {
        return out;
    }
    const uint32_t ebx_hi = ebx & 0xFFFFFF00u;
    const uint32_t tex_row_off = esi + ebx_hi;
    if (static_cast<uint64_t>(tex_row_off) + 256u > mem_size) return out;
    const uint8_t* __restrict tex_row = mem + tex_row_off;
    uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);

    if (is_translucent) {
        uint32_t row_addr, lut_disp;
        std::memcpy(&row_addr, mem + eip + 10, 4);
        std::memcpy(&lut_disp, mem + eip + 18, 4);
        if (static_cast<uint64_t>(row_addr) + 4u > mem_size) return out;
        uint32_t row_val;
        std::memcpy(&row_val, mem + row_addr, 4);
        const uint32_t lut_off = lut_disp + (row_val & 0xFFFFFF00u);
        if (static_cast<uint64_t>(lut_off) + 256u > mem_size) return out;
        const uint8_t* __restrict lut_row = mem + lut_off;

        // Smart overdraw protection for dense multi-layer SVGA smoke/dust clouds:
        //   Normal (<100K px/frame): 100% pixel-exact native C++ blend (~15x faster than x86)
        //   Heavy (100K..280K px/frame): alternating checkerboard blend (natural soft mist, 2x faster)
        //   Very heavy (280K..600K px/frame): 1-in-4 dithered blend
        //   Extreme (>=600K px/frame): 1-in-8 dithered blend (prevents pileup collapse)
        const uint32_t prev_px = mc.smoke_px_frame;
        const uint32_t dither_mask = (prev_px >= 600000u) ? 7u :
                                     (prev_px >= 280000u) ? 3u :
                                     (prev_px >= 100000u) ? 1u : 0u;
        uint32_t drawn = 0;

        if (dither_mask == 0u) {
            for (uint32_t k = 0; k < cnt; ++k) {
                edi++;
                uint8_t ch = tex_row[bl];
                if (ch != 0u) {
                    uint8_t dst_c = mem[edi];
                    uint8_t blended = lut_row[dst_c];
                    mem[edi] = blended;
                    ecx = (row_val & 0xFFFFFF00u) | blended;
                    drawn++;
                } else {
                    ecx &= 0xFFFF00FFu;
                }
                uint32_t new_eax = eax + ebp;
                uint32_t cf = (new_eax < eax) ? 1u : 0u;
                eax = new_eax;
                bl = static_cast<uint8_t>(bl + (eax & 0xFFu) + cf);
            }
        } else {
            for (uint32_t k = 0; k < cnt; ++k) {
                edi++;
                if ((((edi ^ (edi >> 9)) & dither_mask) == 0u)) {
                    uint8_t ch = tex_row[bl];
                    if (ch != 0u) {
                        uint8_t blended = lut_row[mem[edi]];
                        mem[edi] = blended;
                        ecx = (row_val & 0xFFFFFF00u) | blended;
                        drawn++;
                    }
                }
                uint32_t new_eax = eax + ebp;
                uint32_t cf = (new_eax < eax) ? 1u : 0u;
                eax = new_eax;
                bl = static_cast<uint8_t>(bl + (eax & 0xFFu) + cf);
            }
        }
        mc.smoke_px_frame += drawn;
        out.eip = eip + 47u;
    } else {
        for (uint32_t k = 0; k < cnt; ++k) {
            edi++;
            uint8_t cl = tex_row[bl];
            ecx = (ecx & 0xFFFFFF00u) | cl;
            if (cl != 0u) {
                mem[edi] = cl;
            }
            uint32_t new_eax = eax + ebp;
            uint32_t cf = (new_eax < eax) ? 1u : 0u;
            eax = new_eax;
            bl = static_cast<uint8_t>(bl + (eax & 0xFFu) + cf);
        }
        out.eip = eip + 31u;
    }

    cpu.regs[0] = eax;
    cpu.regs[1] = ecx;
    cpu.regs[2] = 0u;
    cpu.regs[3] = ebx_hi | bl;
    cpu.regs[7] = edi;
    out.lf_a = 1u;
    out.lf_res = 0u;
    out.lf_op = LF_DEC32;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(cnt) * 8u;
    return out;
}

__attribute__((noinline))
FastResult FastReverseMirrorCopy(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // 0x00261924: 4F AC 88 07 E2 FA (dec edi; lodsb; mov [edi], al; loop -6)
    if (cpu.df() || eip + 5u >= safe_eip ||
        mem[eip + 2] != 0x07 || mem[eip + 3] != 0xE2 || mem[eip + 4] != 0xFA) {
        return out;
    }
    uint32_t cnt = cpu.regs[1];
    uint32_t esi = cpu.regs[6];
    uint32_t edi = cpu.regs[7];
    if (cnt == 0u || cnt > 65536u || static_cast<uint64_t>(esi) + cnt > mem_size || edi < cnt || edi > mem_size) return out;
    const uint32_t dst_lo = edi - cnt;
    const uint8_t* __restrict sp = mem + esi;
    uint8_t* __restrict dp = mem + edi;
    if (cpu.vesa_bank_ptr && dst_lo >= 0xA0000u && edi <= 0xB0000u) {
        uint8_t* __restrict bp = cpu.vesa_bank_ptr + (edi - 0xA0000u);
        for (uint32_t k = 0; k < cnt; ++k) {
            uint8_t v = sp[k];
            dp[-1 - static_cast<int32_t>(k)] = v;
            bp[-1 - static_cast<int32_t>(k)] = v;
        }
        cpu.vesa_bank_dirty = true;
        cpu.vesa_bank_bytes += cnt;
    } else {
        for (uint32_t k = 0; k < cnt; ++k) {
            dp[-1 - static_cast<int32_t>(k)] = sp[k];
        }
        if (cpu.hal && dst_lo < 0xC0000u && edi > 0xA0000u) {
            uint32_t vs = std::max<uint32_t>(dst_lo, 0xA0000u);
            uint32_t ve = std::min<uint32_t>(edi, 0xC0000u);
            cpu.hal->OnVideoMemoryWrite(vs, ve - vs);
        }
    }
    cpu.regs[0] = (cpu.regs[0] & 0xFFFFFF00u) | sp[cnt - 1u];
    cpu.regs[1] = 0u;
    cpu.regs[6] = esi + cnt;
    cpu.regs[7] = dst_lo;
    out.lf_a = dst_lo + 1u;
    out.lf_res = dst_lo;
    out.lf_op = LF_DEC32;
    out.eip = eip + 5u;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(cnt) * 4u - 1u;
    return out;
}

__attribute__((noinline))
FastResult FastMipmapUVSpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    if (eip + 128u >= safe_eip ||
        (mem[eip + 1] != 0xE9 && mem[eip + 1] != 0xF7) ||
        mem[eip + 3] != 0x89 || mem[eip + 6] != 0xFF || mem[eip + 7] != 0xFF) {
        return out;
    }
    const bool is_cd = (mem[eip + 1] == 0xF7);
    const bool sig_ab = !is_cd &&
        mem[eip + 4] == 0xDA && mem[eip + 5] == 0xFE &&
        mem[eip + 8] == 0x03 && mem[eip + 9] == 0xF7 && mem[eip + 10] == 0x78 && mem[eip + 11] == 0x64 &&
        mem[eip + 12] == 0x02 && mem[eip + 13] == 0x1D &&
        mem[eip + 18] == 0x2B && mem[eip + 19] == 0xFA && mem[eip + 20] == 0x2B && mem[eip + 21] == 0xF0 &&
        mem[eip + 22] == 0x78 && mem[eip + 23] == 0x58 &&
        mem[eip + 112] == 0x53;
    const bool sig_cd = is_cd &&
        mem[eip + 4] == 0xD6 && mem[eip + 5] == 0xFE &&
        mem[eip + 8] == 0x03 && mem[eip + 9] == 0xE9 && mem[eip + 10] == 0x78 && mem[eip + 11] == 0x64 &&
        mem[eip + 12] == 0x02 && mem[eip + 13] == 0x3D &&
        mem[eip + 18] == 0x2B && mem[eip + 19] == 0xCA && mem[eip + 20] == 0x2B && mem[eip + 21] == 0xE8 &&
        mem[eip + 22] == 0x78 && mem[eip + 23] == 0x58 &&
        mem[eip + 112] == 0x53;
    if (!sig_ab && !sig_cd) return out;

    const bool use_cnt = (mem[eip + 113] == 0xFF && mem[eip + 114] == 0x0D &&
                          mem[eip + 119] == 0x75 && mem[eip + 120] == 0x85);
    const bool use_ebx = (!use_cnt && mem[eip + 113] == 0x81 && mem[eip + 114] == 0xEB &&
                          mem[eip + 115] == 0x00 && mem[eip + 116] == 0x00 && mem[eip + 117] == 0x00 &&
                          mem[eip + 118] == 0x01 && mem[eip + 119] == 0x73 && mem[eip + 120] == 0x85);
    if (!use_cnt && !use_ebx) return out;

    uint32_t dir_addr, mip_addr, cnt_addr = 0;
    std::memcpy(&dir_addr, mem + eip + 14, 4);
    std::memcpy(&mip_addr, mem + eip + 32, 4);
    if (use_cnt) std::memcpy(&cnt_addr, mem + eip + 115, 4);
    if (dir_addr >= mem_size || static_cast<uint64_t>(mip_addr) + 4u > mem_size ||
        (use_cnt && static_cast<uint64_t>(cnt_addr) + 4u > mem_size)) {
        return out;
    }

    // Check if the JNS steep-slope overflow branch right before this loop can be handled inline!
    //   For sig_ab: JNS target has `02 3D [dir2] 2B CA 2B E8 79 [rel8]` (bh += dir2; ecx -= edx; ebp -= eax; if < 0 continue!)
    //   For sig_cd: JNS target has `02 1D [dir2] 2B FA 2B F0 79 [rel8]` (bl += dir2; edi -= edx; esi -= eax; if < 0 continue!)
    int32_t jns_rel;
    std::memcpy(&jns_rel, mem + eip + 4, 4);
    const uint32_t jns_target = static_cast<uint32_t>(static_cast<int64_t>(eip + 8u) + jns_rel);
    bool can_inline_jns = false;
    uint32_t dir2_addr = 0;
    uint32_t jns_double_target = jns_target;
    if (jns_target + 16u < safe_eip) {
        if (sig_ab && mem[jns_target + 0] == 0x02 && mem[jns_target + 1] == 0x3D &&
            mem[jns_target + 6] == 0x2B && mem[jns_target + 7] == 0xCA &&
            mem[jns_target + 8] == 0x2B && mem[jns_target + 9] == 0xE8 && mem[jns_target + 10] == 0x79) {
            std::memcpy(&dir2_addr, mem + jns_target + 2, 4);
            if (dir2_addr < mem_size) {
                can_inline_jns = true;
                jns_double_target = static_cast<uint32_t>(static_cast<int64_t>(jns_target + 12u) + static_cast<int8_t>(mem[jns_target + 11]));
            }
        } else if (sig_cd && mem[jns_target + 0] == 0x02 && mem[jns_target + 1] == 0x1D &&
                   mem[jns_target + 6] == 0x2B && mem[jns_target + 7] == 0xFA &&
                   mem[jns_target + 8] == 0x2B && mem[jns_target + 9] == 0xF0 && mem[jns_target + 10] == 0x79) {
            std::memcpy(&dir2_addr, mem + jns_target + 2, 4);
            if (dir2_addr < mem_size) {
                can_inline_jns = true;
                jns_double_target = static_cast<uint32_t>(static_cast<int64_t>(jns_target + 12u) + static_cast<int8_t>(mem[jns_target + 11]));
            }
        }
    }

    uint32_t eax = cpu.regs[0], ecx = cpu.regs[1], edx = cpu.regs[2], ebx = cpu.regs[3];
    uint32_t esp = cpu.regs[4], ebp = cpu.regs[5], esi = cpu.regs[6], edi = cpu.regs[7];
    uint8_t dir_v = mem[dir_addr];
    const uint8_t dir2_v = can_inline_jns ? mem[dir2_addr] : 0u;
    uint32_t mip_v, cnt_v = 0;
    std::memcpy(&mip_v, mem + mip_addr, 4);
    if (use_cnt) {
        std::memcpy(&cnt_v, mem + cnt_addr, 4);
        if (cnt_v == 0u || cnt_v > 65536u) return out;
    }

    uint32_t iters = 0;
    uint32_t exit_eip = eip + 121u;

    if (sig_ab) {
        while (true) {
            if (__builtin_expect(esp < 0x1000u || iters >= 65536u, 0)) {
                if (iters == 0u) return out;
                exit_eip = eip - 2u;
                break;
            }
            uint32_t new_eax = eax + edx;
            uint32_t new_ebp = ebp + ecx;
            if (static_cast<int32_t>(new_ebp) >= 0) {
                if (can_inline_jns) {
                    uint8_t bh = static_cast<uint8_t>(((ebx >> 8) + dir2_v) & 0xFFu);
                    ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                    ecx -= edx;
                    uint32_t sub_ebp = new_ebp - new_eax;
                    eax = new_eax;
                    if (static_cast<int32_t>(sub_ebp) >= 0) {
                        out.lf_a = new_ebp; out.lf_b = new_eax; out.lf_res = sub_ebp; out.lf_op = LF_SUB32;
                        ebp = sub_ebp;
                        exit_eip = jns_double_target;
                        break;
                    }
                    ebp = sub_ebp;
                } else {
                    out.lf_a = ebp; out.lf_b = ecx; out.lf_res = new_ebp; out.lf_op = LF_ADD32;
                    eax = new_eax; ebp = new_ebp;
                    exit_eip = jns_target;
                    break;
                }
            } else {
                eax = new_eax; ebp = new_ebp;
            }
            esi += edi;
            if (static_cast<int32_t>(esi) >= 0) {
                uint8_t bl = static_cast<uint8_t>((ebx + dir_v) & 0xFFu);
                ebx = (ebx & 0xFFFFFF00u) | bl;
                edi -= edx;
                esi -= eax;
                if (static_cast<int32_t>(esi) >= 0) {
                    ebx = (ebx & 0xFF00FFFFu) | mip_v;
                    bl = static_cast<uint8_t>((ebx + dir_v) & 0xFFu);
                    ebx = (ebx & 0xFFFFFF00u) | bl;
                    edi -= edx;
                    esi -= eax;
                    if (static_cast<int32_t>(esi) >= 0) {
                        bl = static_cast<uint8_t>((ebx + dir_v) & 0xFFu);
                        ebx = (ebx & 0xFFFFFF00u) | bl;
                        edi -= edx;
                        esi -= eax;
                        if (static_cast<int32_t>(esi) >= 0) {
                            bl = static_cast<uint8_t>((ebx + dir_v) & 0xFFu);
                            ebx = (ebx & 0xFFFFFF00u) | bl;
                            edi -= edx;
                            esi -= eax;
                        }
                        edi = static_cast<uint32_t>(static_cast<int32_t>(edi) >> 1);
                        esi = static_cast<uint32_t>(static_cast<int32_t>(esi) >> 1);
                        dir_v = static_cast<uint8_t>(dir_v << 1);
                        mip_v += 0x00010000u;
                        if (mip_v > 0x00030000u) mip_v = 0x00030000u;
                    }
                }
            }
            esp -= 4u;
            if (__builtin_expect(static_cast<uint64_t>(esp) + 4u <= mem_size && (esp - 0xA0000u) >= 0x20000u, 1)) {
                std::memcpy(mem + esp, &ebx, 4);
            } else {
                cpu.write32(esp, ebx);
            }
            iters++;
            if (use_cnt) {
                --cnt_v;
                if (cnt_v == 0u) {
                    out.lf_a = 1u; out.lf_res = 0u; out.lf_op = LF_DEC32;
                    break;
                }
            } else {
                uint32_t prev_b = ebx;
                ebx = prev_b - 0x01000000u;
                if (prev_b < 0x01000000u) {
                    out.lf_a = prev_b; out.lf_b = 0x01000000u; out.lf_res = ebx; out.lf_op = LF_SUB32;
                    break;
                }
            }
        }
    } else {
        while (true) {
            if (__builtin_expect(esp < 0x1000u || iters >= 65536u, 0)) {
                if (iters == 0u) return out;
                exit_eip = eip - 2u;
                break;
            }
            uint32_t new_eax = eax + edx;
            uint32_t new_esi = esi + edi;
            if (static_cast<int32_t>(new_esi) >= 0) {
                if (can_inline_jns) {
                    uint8_t bl = static_cast<uint8_t>((ebx + dir2_v) & 0xFFu);
                    ebx = (ebx & 0xFFFFFF00u) | bl;
                    edi -= edx;
                    uint32_t sub_esi = new_esi - new_eax;
                    eax = new_eax;
                    if (static_cast<int32_t>(sub_esi) >= 0) {
                        out.lf_a = new_esi; out.lf_b = new_eax; out.lf_res = sub_esi; out.lf_op = LF_SUB32;
                        esi = sub_esi;
                        exit_eip = jns_double_target;
                        break;
                    }
                    esi = sub_esi;
                } else {
                    out.lf_a = esi; out.lf_b = edi; out.lf_res = new_esi; out.lf_op = LF_ADD32;
                    eax = new_eax; esi = new_esi;
                    exit_eip = jns_target;
                    break;
                }
            } else {
                eax = new_eax; esi = new_esi;
            }
            ebp += ecx;
            if (static_cast<int32_t>(ebp) >= 0) {
                uint8_t bh = static_cast<uint8_t>(((ebx >> 8) + dir_v) & 0xFFu);
                ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                ecx -= edx;
                ebp -= eax;
                if (static_cast<int32_t>(ebp) >= 0) {
                    ebx = (ebx & 0xFF00FFFFu) | mip_v;
                    bh = static_cast<uint8_t>(((ebx >> 8) + dir_v) & 0xFFu);
                    ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                    ecx -= edx;
                    ebp -= eax;
                    if (static_cast<int32_t>(ebp) >= 0) {
                        bh = static_cast<uint8_t>(((ebx >> 8) + dir_v) & 0xFFu);
                        ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                        ecx -= edx;
                        ebp -= eax;
                        if (static_cast<int32_t>(ebp) >= 0) {
                            bh = static_cast<uint8_t>(((ebx >> 8) + dir_v) & 0xFFu);
                            ebx = (ebx & 0xFFFF00FFu) | (static_cast<uint32_t>(bh) << 8);
                            ecx -= edx;
                            ebp -= eax;
                        }
                        ecx = static_cast<uint32_t>(static_cast<int32_t>(ecx) >> 1);
                        ebp = static_cast<uint32_t>(static_cast<int32_t>(ebp) >> 1);
                        dir_v = static_cast<uint8_t>(dir_v << 1);
                        mip_v += 0x00010000u;
                        if (mip_v > 0x00030000u) mip_v = 0x00030000u;
                    }
                }
            }
            esp -= 4u;
            if (__builtin_expect(static_cast<uint64_t>(esp) + 4u <= mem_size && (esp - 0xA0000u) >= 0x20000u, 1)) {
                std::memcpy(mem + esp, &ebx, 4);
            } else {
                cpu.write32(esp, ebx);
            }
            iters++;
            if (use_cnt) {
                --cnt_v;
                if (cnt_v == 0u) {
                    out.lf_a = 1u; out.lf_res = 0u; out.lf_op = LF_DEC32;
                    break;
                }
            } else {
                uint32_t prev_b = ebx;
                ebx = prev_b - 0x01000000u;
                if (prev_b < 0x01000000u) {
                    out.lf_a = prev_b; out.lf_b = 0x01000000u; out.lf_res = ebx; out.lf_op = LF_SUB32;
                    break;
                }
            }
        }
    }

    cpu.regs[0] = eax; cpu.regs[1] = ecx; cpu.regs[2] = edx; cpu.regs[3] = ebx;
    cpu.regs[4] = esp; cpu.regs[5] = ebp; cpu.regs[6] = esi; cpu.regs[7] = edi;
    mem[dir_addr] = dir_v;
    std::memcpy(mem + mip_addr, &mip_v, 4);
    if (use_cnt) std::memcpy(mem + cnt_addr, &cnt_v, 4);
    if (iters > 0u) cpu.cycle_count += static_cast<uint64_t>(iters) * 10u;
    out.eip = exit_eip;
    out.hit = true;
    return out;
}

inline bool ReadMirrorRect(const X86CPUState& cpu, int m,
                           uint32_t& backbuf, uint32_t& w, uint32_t& h,
                           uint32_t& stride, uint32_t& off) {
    const uint8_t* mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    if (mem_size <= 0x3670E0u) return false;
    std::memcpy(&backbuf, mem + 0x2BA090u, 4);
    if (backbuf < 0x10000u || backbuf >= mem_size) return false;
    bool svga = (mem[0x3670DCu] == 0xFFu);
    uint32_t tbl = svga ? 0x2BA0BCu : 0x2BA0A8u;
    uint32_t desc = 0;
    std::memcpy(&desc, mem + tbl + static_cast<uint32_t>(m + 1) * 4u, 4);
    if (desc < 0x10000u || desc + 0x90u > mem_size) return false;
    std::memcpy(&w, mem + desc + 0x00u, 4);
    std::memcpy(&h, mem + desc + 0x04u, 4);
    std::memcpy(&stride, mem + desc + 0x20u, 4);
    std::memcpy(&off, mem + desc + 0x84u, 4);
    if (w == 0u || h == 0u || w > stride || w * h > 128u * 80u) return false;
    uint64_t end_addr = static_cast<uint64_t>(backbuf) + off + static_cast<uint64_t>(h - 1u) * stride + w;
    return end_addr <= mem_size;
}

template <typename MirrorCacheT>
__attribute__((noinline))
void SaveMirrorRect(const X86CPUState& cpu, int m, MirrorCacheT& mc) {
    uint32_t backbuf, w, h, stride, off;
    if (!ReadMirrorRect(cpu, m, backbuf, w, h, stride, off)) {
        mc.valid[m] = false;
        return;
    }
    const uint8_t* src = cpu.mem + backbuf + off;
    uint8_t* dst = mc.pixels[m];
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(dst + y * w, src + y * stride, w);
    }
    mc.w[m] = w;
    mc.h[m] = h;
    mc.stride[m] = stride;
    mc.off[m] = off;
    mc.valid[m] = true;
}

template <typename MirrorCacheT>
__attribute__((noinline))
bool RestoreMirrorRect(X86CPUState& cpu, int m, const MirrorCacheT& mc) {
    if (!mc.valid[m]) return false;
    uint32_t backbuf, w, h, stride, off;
    if (!ReadMirrorRect(cpu, m, backbuf, w, h, stride, off)) return false;
    if (w != mc.w[m] || h != mc.h[m] || stride != mc.stride[m] || off != mc.off[m]) return false;
    uint8_t* dst = cpu.mem + backbuf + off;
    const uint8_t* src = mc.pixels[m];
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(dst + y * stride, src + y * w, w);
    }
    return true;
}

template <typename MirrorCacheT>
__attribute__((noinline))
uint32_t FastMirrorCadence(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip, MirrorCacheT& mc) {
    const uint8_t* mem = cpu.mem;
    if (eip + 44u >= safe_eip) return 0u;
    uint32_t imm_check;
    std::memcpy(&imm_check, mem + eip + 4, 4);
    if ((imm_check != 1u && imm_check != 2u) ||
        mem[eip + 14] != static_cast<uint8_t>(imm_check) || mem[eip + 15] != 0x00 ||
        mem[eip + 16] != 0x00 || mem[eip + 17] != 0x00 ||
        mem[eip + 18] != 0xE8 || mem[eip + 23] != 0xA1) {
        return 0u;
    }
    if (imm_check == 1u && mem[eip + 28] == 0xE8 && mem[eip + 33] == 0xE8) {
        if (__builtin_expect(mc.reset_pending.exchange(false, std::memory_order_acq_rel), 0)) {
            mc.valid[0] = false;
            mc.valid[1] = false;
            mc.capture_pending = 0;
            mc.frame_ctr = 0;
        }
        uint32_t frame = mc.frame_ctr++;
        mc.capture_pending = 0;
        mc.prev_smoke_px_frame = mc.smoke_px_frame;
        mc.smoke_px_frame = 0;
        const bool svga_heavy = (cpu.mem_size > 0x3670E0u && mem[0x3670DCu] == 0xFFu &&
                                 (mc.prev_smoke_px_frame >= 80000u || mc.last_frame_ms > 40u));
        // Render both mirrors on frames 0-1 to warm caches, then alternate Left/Right every 2 frames
        // (or dynamically relax to every 4 frames in SVGA High Res when frame_ms > 40ms or under heavy smoke).
        const bool skip_left = svga_heavy ? ((frame & 3u) != 0u) : ((frame & 1u) != 0u);
        if (frame >= 2u && skip_left && RestoreMirrorRect(cpu, 0, mc)) {
            return eip + 38u; // skip Left mirror 3D render -> proceed to Right mirror
        }
        mc.capture_pending = 1;
        return 0u;
    }
    if (imm_check == 2u && mem[eip + 28] == 0x40 && mem[eip + 29] == 0xE8 && mem[eip + 34] == 0xE8) {
        if (mc.capture_pending == 1) {
            SaveMirrorRect(cpu, 0, mc);
            mc.capture_pending = 0;
        }
        uint32_t frame = mc.frame_ctr; // already incremented at Left mirror entry
        const uint32_t cur = frame - 1u;
        const bool svga_heavy = (cpu.mem_size > 0x3670E0u && mem[0x3670DCu] == 0xFFu &&
                                 (mc.prev_smoke_px_frame >= 80000u || mc.last_frame_ms > 40u));
        const bool skip_right = svga_heavy ? ((cur & 3u) != 2u) : ((cur & 1u) == 0u);
        if (frame > 2u && skip_right && RestoreMirrorRect(cpu, 1, mc)) {
            return eip + 39u; // skip Right mirror 3D render -> proceed to restore
        }
        mc.capture_pending = 2;
        return 0u;
    }
    return 0u;
}

__attribute__((noinline))
FastResult FastMatrix3x3(X86CPUState& cpu, uint32_t target, uint32_t ret_eip, uint32_t safe_eip) {
    FastResult out{ret_eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Detect GP2 3x3 fixed-point vertex transform @ 0x00200A16 (160 bytes ending in RET 0xC3):
    //   mov eax,[vx]; imul dword [m00]; shrd eax,edx,14; mov ebp,eax; mov eax,ecx; imul [m01]; shrd 14; add ebp,eax;
    //   mov eax,[vz]; imul [m02]; shrd 14; add eax,ebp; mov [out_x],eax; (x3 rows) ret
    if (target + 160u >= safe_eip ||
        mem[target + 5] != 0xF7 || mem[target + 6] != 0x2D ||
        mem[target + 13] != 0xD0 || mem[target + 14] != 0x0E ||
        mem[target + 15] != 0x8B || mem[target + 16] != 0xE8 ||
        mem[target + 17] != 0x8B || mem[target + 18] != 0xC1 ||
        mem[target + 19] != 0xF7 || mem[target + 20] != 0x2D ||
        mem[target + 25] != 0x0F || mem[target + 26] != 0xAC || mem[target + 27] != 0xD0 || mem[target + 28] != 0x0E ||
        mem[target + 29] != 0x03 || mem[target + 30] != 0xE8 ||
        mem[target + 31] != 0xA1 || mem[target + 36] != 0xF7 || mem[target + 37] != 0x2D ||
        mem[target + 42] != 0x0F || mem[target + 43] != 0xAC || mem[target + 44] != 0xD0 || mem[target + 45] != 0x0E ||
        mem[target + 46] != 0x03 || mem[target + 47] != 0xC5 || mem[target + 48] != 0xA3 ||
        mem[target + 159] != 0xC3) {
        return out;
    }
    uint32_t vx_a, vz_a, m_a[9], out_a[3];
    std::memcpy(&vx_a, mem + target + 1, 4);
    std::memcpy(&vz_a, mem + target + 32, 4);
    static constexpr uint32_t kRowOff[3] = {0u, 53u, 106u};
    for (int r = 0; r < 3; ++r) {
        uint32_t ro = target + kRowOff[r];
        if (mem[ro] != 0xA1 || mem[ro + 48] != 0xA3) return out;
        std::memcpy(&m_a[r * 3 + 0], mem + ro + 7, 4);
        std::memcpy(&m_a[r * 3 + 1], mem + ro + 21, 4);
        std::memcpy(&m_a[r * 3 + 2], mem + ro + 38, 4);
        std::memcpy(&out_a[r], mem + ro + 49, 4);
        if (static_cast<uint64_t>(m_a[r * 3 + 0]) + 4u > mem_size ||
            static_cast<uint64_t>(m_a[r * 3 + 1]) + 4u > mem_size ||
            static_cast<uint64_t>(m_a[r * 3 + 2]) + 4u > mem_size ||
            static_cast<uint64_t>(out_a[r]) + 4u > mem_size) {
            return out;
        }
    }
    if (static_cast<uint64_t>(vx_a) + 4u > mem_size || static_cast<uint64_t>(vz_a) + 4u > mem_size) return out;

    auto rd_s32 = [&](uint32_t a) -> int64_t {
        int32_t v;
        std::memcpy(&v, mem + a, 4);
        return static_cast<int64_t>(v);
    };
    const int64_t vx = rd_s32(vx_a);
    const int64_t vy = static_cast<int64_t>(static_cast<int32_t>(cpu.regs[1]));
    const int64_t vz = rd_s32(vz_a);

    uint32_t last_ebp = 0, last_t2 = 0, last_eax = 0, last_edx = 0;
    for (int r = 0; r < 3; ++r) {
        int64_t p0 = vx * rd_s32(m_a[r * 3 + 0]);
        int64_t p1 = vy * rd_s32(m_a[r * 3 + 1]);
        int64_t p2 = vz * rd_s32(m_a[r * 3 + 2]);
        uint32_t t0 = static_cast<uint32_t>(static_cast<uint64_t>(p0) >> 14);
        uint32_t t1 = static_cast<uint32_t>(static_cast<uint64_t>(p1) >> 14);
        uint32_t t2 = static_cast<uint32_t>(static_cast<uint64_t>(p2) >> 14);
        uint32_t bp = t0 + t1;
        uint32_t res = t2 + bp;
        std::memcpy(mem + out_a[r], &res, 4);
        last_ebp = bp;
        last_t2 = t2;
        last_eax = res;
        last_edx = static_cast<uint32_t>(static_cast<uint64_t>(p2) >> 32);
    }

    cpu.regs[0] = last_eax;
    cpu.regs[2] = last_edx;
    cpu.regs[5] = last_ebp;
    out.lf_a = last_t2;
    out.lf_b = last_ebp;
    out.lf_res = last_eax;
    out.lf_op = LF_ADD32;
    out.eip = ret_eip;
    out.hit = true;
    cpu.cycle_count += 36u;
    return out;
}

__attribute__((noinline))
FastResult FastEdgeDdaFill(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip, uint8_t op) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    if (eip + 16u >= safe_eip) return out;

    // Variant A (0x0022A42A / 0x0022A4EC): (40|48) 03 FA 73 09 2B FB 4D 66 89 06 83 C6 02 3B C1 75 EE
    if ((op == 0x40u || op == 0x48u) &&
        mem[eip + 0] == 0x03 && mem[eip + 1] == 0xFA && mem[eip + 2] == 0x73 && mem[eip + 3] == 0x09 &&
        mem[eip + 4] == 0x2B && mem[eip + 5] == 0xFB && mem[eip + 6] == 0x4D &&
        mem[eip + 7] == 0x66 && mem[eip + 8] == 0x89 && mem[eip + 9] == 0x06 &&
        mem[eip + 10] == 0x83 && mem[eip + 11] == 0xC6 && mem[eip + 12] == 0x02 &&
        mem[eip + 13] == 0x3B && mem[eip + 14] == 0xC1 && mem[eip + 15] == 0x75 && mem[eip + 16] == 0xEE) {
        uint32_t eax = cpu.regs[0];
        const uint32_t ecx = cpu.regs[1];
        const uint32_t edx = cpu.regs[2];
        const uint32_t ebx = cpu.regs[3];
        uint32_t ebp = cpu.regs[5];
        uint32_t esi = cpu.regs[6];
        uint32_t edi = cpu.regs[7];
        const int32_t step = (op == 0x40u) ? 1 : -1;
        const uint32_t steps = (step > 0) ? (ecx - eax) : (eax - ecx);
        if (steps == 0u || steps > 2048u) return out;
        if (static_cast<uint64_t>(esi) + static_cast<uint64_t>(steps) * 2u > mem_size ||
            (esi < 0xC0000u && static_cast<uint64_t>(esi) + static_cast<uint64_t>(steps) * 2u > 0xA0000u)) {
            return out;
        }
        for (uint32_t k = 0; k < steps; ++k) {
            eax = static_cast<uint32_t>(static_cast<int32_t>(eax) + step);
            uint32_t new_edi = edi + edx;
            if (new_edi < edi) {
                edi = new_edi - ebx;
                ebp--;
                uint16_t ax = static_cast<uint16_t>(eax & 0xFFFFu);
                std::memcpy(mem + esi, &ax, 2);
                esi += 2u;
            } else {
                edi = new_edi;
            }
        }
        cpu.regs[0] = eax;
        cpu.regs[5] = ebp;
        cpu.regs[6] = esi;
        cpu.regs[7] = edi;
        out.lf_a = ecx;
        out.lf_b = ecx;
        out.lf_res = 0u;
        out.lf_op = LF_SUB32;
        out.eip = eip + 17u;
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(steps) * 6u;
        return out;
    }

    // Variant B (0x0022A476): 4D 66 89 06 83 C6 02 03 F9 73 03 2B FB (40|48) 3B EA 75 EE
    if (op == 0x4Du &&
        mem[eip + 0] == 0x66 && mem[eip + 1] == 0x89 && mem[eip + 2] == 0x06 &&
        mem[eip + 3] == 0x83 && mem[eip + 4] == 0xC6 && mem[eip + 5] == 0x02 &&
        mem[eip + 6] == 0x03 && mem[eip + 7] == 0xF9 && mem[eip + 8] == 0x73 && mem[eip + 9] == 0x03 &&
        mem[eip + 10] == 0x2B && mem[eip + 11] == 0xFB &&
        (mem[eip + 12] == 0x40 || mem[eip + 12] == 0x48) &&
        mem[eip + 13] == 0x3B && mem[eip + 14] == 0xEA && mem[eip + 15] == 0x75 && mem[eip + 16] == 0xEE) {
        uint32_t eax = cpu.regs[0];
        const uint32_t ecx = cpu.regs[1];
        const uint32_t edx = cpu.regs[2];
        const uint32_t ebx = cpu.regs[3];
        uint32_t ebp = cpu.regs[5];
        uint32_t esi = cpu.regs[6];
        uint32_t edi = cpu.regs[7];
        const int32_t step = (mem[eip + 12] == 0x40u) ? 1 : -1;
        const uint32_t steps = ebp - edx;
        if (steps == 0u || steps > 2048u) return out;
        if (static_cast<uint64_t>(esi) + static_cast<uint64_t>(steps) * 2u > mem_size ||
            (esi < 0xC0000u && static_cast<uint64_t>(esi) + static_cast<uint64_t>(steps) * 2u > 0xA0000u)) {
            return out;
        }
        for (uint32_t k = 0; k < steps; ++k) {
            ebp--;
            uint16_t ax = static_cast<uint16_t>(eax & 0xFFFFu);
            std::memcpy(mem + esi, &ax, 2);
            esi += 2u;
            uint32_t new_edi = edi + ecx;
            if (new_edi < edi) {
                edi = new_edi - ebx;
                eax = static_cast<uint32_t>(static_cast<int32_t>(eax) + step);
            } else {
                edi = new_edi;
            }
        }
        cpu.regs[0] = eax;
        cpu.regs[5] = ebp;
        cpu.regs[6] = esi;
        cpu.regs[7] = edi;
        out.lf_a = edx;
        out.lf_b = edx;
        out.lf_res = 0u;
        out.lf_op = LF_SUB32;
        out.eip = eip + 17u;
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(steps) * 7u;
        return out;
    }
    return out;
}

__attribute__((noinline))
FastResult FastTexFetchPush(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // 0x0023B25E & 0x0023B34E: 33 FF | 66 8B 3C 5E 57 03 C5 12 D8 4A 75 F4
    if (eip + 12u >= safe_eip ||
        mem[eip + 0] != 0x66 || mem[eip + 1] != 0x8B || mem[eip + 2] != 0x3C || mem[eip + 3] != 0x5E ||
        mem[eip + 4] != 0x57 || mem[eip + 5] != 0x03 || mem[eip + 6] != 0xC5 ||
        mem[eip + 7] != 0x12 || mem[eip + 8] != 0xD8 || mem[eip + 9] != 0x4A ||
        mem[eip + 10] != 0x75 || mem[eip + 11] != 0xF4) {
        return out;
    }
    const uint32_t cnt = cpu.regs[2];
    if (cnt == 0u || cnt > 4096u) return out;
    uint32_t esp = cpu.regs[4];
    const uint32_t push_bytes = cnt * 4u;
    if (esp < push_bytes + 0x1000u || esp > mem_size ||
        (esp - push_bytes < 0xC0000u && esp > 0xA0000u)) {
        return out;
    }
    uint32_t eax = cpu.regs[0];
    uint32_t ebx = cpu.regs[3];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    const uint32_t ebx_hi = ebx & 0xFFFFFF00u;
    const uint64_t tex_off = static_cast<uint64_t>(esi) + static_cast<uint64_t>(ebx_hi) * 2u;
    if (tex_off + 512u > mem_size) return out;
    const uint8_t* __restrict tex_row = mem + tex_off;
    uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
    uint32_t last_edi = 0u;

    for (uint32_t k = 0; k < cnt; ++k) {
        uint16_t w;
        std::memcpy(&w, tex_row + static_cast<uint32_t>(bl) * 2u, 2);
        last_edi = w;
        esp -= 4u;
        std::memcpy(mem + esp, &last_edi, 4);
        uint32_t new_eax = eax + ebp;
        uint32_t cf = (new_eax < eax) ? 1u : 0u;
        eax = new_eax;
        bl = static_cast<uint8_t>(bl + (eax & 0xFFu) + cf);
    }

    cpu.regs[0] = eax;
    cpu.regs[2] = 0u;
    cpu.regs[3] = ebx_hi | bl;
    cpu.regs[4] = esp;
    cpu.regs[7] = last_edi;
    out.lf_a = 1u;
    out.lf_res = 0u;
    out.lf_op = LF_DEC32;
    out.eip = eip + 12u;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(cnt) * 6u;
    return out;
}

__attribute__((noinline))
FastResult FastPolygonZSort(X86CPUState& cpu, uint32_t target, uint32_t ret_eip, uint32_t safe_eip) {
    FastResult out{ret_eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // GP2 20-byte polygon/object Z-sort bubble pass @ 0x002455B4..0x00245675 (194 bytes ending in C3)
    if (target + 194u >= safe_eip ||
        mem[target + 0] != 0x66 || mem[target + 1] != 0xBD || mem[target + 2] != 0x00 || mem[target + 3] != 0x80 ||
        mem[target + 4] != 0x56 || mem[target + 5] != 0xB1 || mem[target + 6] != 0x00 ||
        mem[target + 7] != 0x66 || mem[target + 8] != 0x8B || mem[target + 9] != 0x06 ||
        mem[target + 10] != 0x66 || mem[target + 11] != 0x2B || mem[target + 12] != 0x46 || mem[target + 13] != 0x14 ||
        mem[target + 14] != 0x66 || mem[target + 15] != 0x3B || mem[target + 16] != 0x05 ||
        mem[target + 21] != 0x0F || mem[target + 22] != 0x8D || mem[target + 23] != 0x8F ||
        mem[target + 170] != 0x83 || mem[target + 171] != 0xC6 || mem[target + 172] != 0x14 ||
        mem[target + 173] != 0x66 || mem[target + 174] != 0x3B || mem[target + 175] != 0x6E || mem[target + 176] != 0x14 ||
        mem[target + 177] != 0x0F || mem[target + 178] != 0x85 ||
        mem[target + 183] != 0x5E || mem[target + 184] != 0xF6 || mem[target + 185] != 0xC1 || mem[target + 186] != 0xFF ||
        mem[target + 193] != 0xC3) {
        return out;
    }

    uint32_t t_ge_addr = 0, t_le_addr = 0;
    std::memcpy(&t_ge_addr, mem + target + 17, 4);
    std::memcpy(&t_le_addr, mem + target + 30, 4);
    if (static_cast<uint64_t>(t_ge_addr) + 2u > mem_size ||
        static_cast<uint64_t>(t_le_addr) + 2u > mem_size) {
        return out;
    }
    int16_t t_ge = 0, t_le = 0;
    std::memcpy(&t_ge, mem + t_ge_addr, 2);
    std::memcpy(&t_le, mem + t_le_addr, 2);

    const uint32_t esi = cpu.regs[6];
    if (esi < 0x1000u || static_cast<uint64_t>(esi) + 40u > mem_size) return out;

    // Pre-scan for 0x8000 sentinel at [esi + k*20 + 20] (hoisted bounds check for entire sort!)
    uint32_t num_pairs = 0;
    {
        uint32_t pos = esi;
        while (num_pairs < 4096u) {
            if (static_cast<uint64_t>(pos) + 40u > mem_size) return out;
            num_pairs++;
            pos += 20u;
            if (static_cast<uint64_t>(pos) + 22u > mem_size) return out;
            uint16_t check_z = 0;
            std::memcpy(&check_z, mem + pos + 20u, 2);
            if (check_z == 0x8000u) break;
        }
        if (num_pairs >= 4096u) return out;
    }

    auto rd_s16 = [](const uint8_t* p, uint32_t o) -> int16_t {
        int16_t v;
        std::memcpy(&v, p + o, 2);
        return v;
    };

    uint8_t* const base = mem + esi;
    uint32_t passes = 0;
    uint64_t comps = 0;
    bool swapped = true;
    while (swapped && passes < 4096u) {
        swapped = false;
        passes++;
        for (uint32_t i = 0; i < num_pairs; ++i) {
            comps++;
            uint8_t* p = base + i * 20u;
            int16_t diff = static_cast<int16_t>(static_cast<uint16_t>(rd_s16(p, 0)) - static_cast<uint16_t>(rd_s16(p, 0x14)));
            if (diff >= t_ge) continue;
            bool do_swap = false;
            if (diff <= t_le) {
                do_swap = true;
            } else if (((p[0x0A] | p[0x1E]) & 0x08u) != 0u) {
                if (rd_s16(p, 0x12) < rd_s16(p, 0x26)) do_swap = true;
            } else {
                int16_t c0 = rd_s16(p, 0x0C);
                int16_t c1 = rd_s16(p, 0x20);
                if (c0 > c1) {
                    if (rd_s16(p, 0x0E) < rd_s16(p, 0x24)) do_swap = true;
                } else if (c0 < c1) {
                    if (rd_s16(p, 0x10) < rd_s16(p, 0x22)) do_swap = true;
                } else {
                    int16_t a_min = rd_s16(p, 0x10);
                    int16_t a_alt = rd_s16(p, 0x0E);
                    if (a_min > a_alt) a_min = a_alt;
                    int16_t b_min = rd_s16(p, 0x24);
                    int16_t b_alt = rd_s16(p, 0x22);
                    if (b_min > b_alt) b_min = b_alt;
                    if (a_min < b_min && rd_s16(p, 0x0E) < rd_s16(p, 0x24)) {
                        do_swap = true;
                    }
                }
            }
            if (do_swap) {
                uint8_t tmp[20];
                std::memcpy(tmp, p, 20);
                std::memcpy(p, p + 20, 20);
                std::memcpy(p + 20, tmp, 20);
                swapped = true;
            }
        }
    }
    if (swapped) return out; // Did not converge within 4096 passes -> fall back safely

    cpu.regs[1] &= 0xFFFFFF00u; // cl = 0
    cpu.regs[5] = (cpu.regs[5] & 0xFFFF0000u) | 0x8000u; // bp = 0x8000
    out.lf_res = 0u;
    out.lf_op = LF_LOGIC8;
    out.eip = ret_eip;
    out.hit = true;
    cpu.cycle_count += comps * 12u;
    return out;
}

__attribute__((noinline))
FastResult FastCarDecalSpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Close-up LOD 0 car decal / shaded transparent spans:
    //   2D Rotated @ 0x0023ABA8 & 0x0023AF04 (74 19): ... 03 05 [du] 12 D8 03 D5 12 FC FF 0D [cnt] 75 DB EB 19 -> eip+62
    //   1D Straight @ 0x0023B94C & 0x0023BB2C (74 0D): ... 03 C5 12 D8 4A 75 E8 EB 0E -> eip+38
    if (eip + 40u >= safe_eip ||
        mem[eip + 0] != 0x1E || mem[eip + 1] != 0x47 ||
        mem[eip + 2] != 0x8A || mem[eip + 3] != 0x89 ||
        mem[eip + 8] != 0x80 || mem[eip + 9] != 0xF9 || mem[eip + 10] != 0x00 ||
        mem[eip + 11] != 0x74 || mem[eip + 13] != 0x88 || mem[eip + 14] != 0x0F) {
        return out;
    }

    if (mem[eip + 12] == 0x0D &&
        mem[eip + 15] == 0x03 && mem[eip + 16] == 0xC5 &&
        mem[eip + 17] == 0x12 && mem[eip + 18] == 0xD8 &&
        mem[eip + 19] == 0x4A && mem[eip + 20] == 0x75 && mem[eip + 21] == 0xE8 &&
        mem[eip + 22] == 0xEB && mem[eip + 23] == 0x0E &&
        mem[eip + 38] == 0x59 && mem[eip + 39] == 0x5D) {
        uint32_t lut_disp;
        std::memcpy(&lut_disp, mem + eip + 4, 4);
        const uint32_t cnt = cpu.regs[2];
        if (cnt == 0u || cnt > 4096u) return out;
        uint32_t eax = cpu.regs[0];
        uint32_t ecx = cpu.regs[1];
        uint32_t ebx = cpu.regs[3];
        const uint32_t ebp = cpu.regs[5];
        const uint32_t esi = cpu.regs[6];
        uint32_t edi = cpu.regs[7];
        if (static_cast<uint64_t>(edi) + static_cast<uint64_t>(cnt) + 1u > mem_size ||
            (static_cast<uint64_t>(edi) + 1u < 0xC0000u && static_cast<uint64_t>(edi) + cnt + 1u > 0xA0000u)) {
            return out;
        }
        const uint32_t ebx_hi = ebx & 0xFFFFFF00u;
        const uint32_t tex_row_off = esi + ebx_hi;
        if (static_cast<uint64_t>(tex_row_off) + 256u > mem_size) return out;
        const uint32_t ecx_hi = ecx & 0xFFFFFF00u;
        const uint32_t lut_off = lut_disp + ecx_hi;
        if (static_cast<uint64_t>(lut_off) + 256u > mem_size) return out;

        const uint8_t* __restrict tex_row = mem + tex_row_off;
        const uint8_t* __restrict lut_row = mem + lut_off;
        uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
        uint8_t last_cl = static_cast<uint8_t>(ecx & 0xFFu);

        for (uint32_t k = 0; k < cnt; ++k) {
            uint8_t raw = tex_row[bl];
            edi++;
            last_cl = lut_row[raw];
            if (last_cl != 0u) {
                mem[edi] = last_cl;
            }
            uint32_t new_eax = eax + ebp;
            uint32_t cf = (new_eax < eax) ? 1u : 0u;
            eax = new_eax;
            bl = static_cast<uint8_t>(bl + (eax & 0xFFu) + cf);
        }

        cpu.regs[0] = eax;
        cpu.regs[1] = ecx_hi | last_cl;
        cpu.regs[2] = 0u;
        cpu.regs[3] = ebx_hi | bl;
        cpu.regs[7] = edi;
        out.lf_a = 1u;
        out.lf_res = 0u;
        out.lf_op = LF_DEC32;
        out.eip = eip + 38u;
        out.hit = true;
        cpu.cycle_count += static_cast<uint64_t>(cnt) * 8u;
        return out;
    }

    if (eip + 64u >= safe_eip ||
        mem[eip + 12] != 0x19 ||
        mem[eip + 15] != 0x03 || mem[eip + 16] != 0x05 ||
        mem[eip + 21] != 0x12 || mem[eip + 22] != 0xD8 ||
        mem[eip + 23] != 0x03 || mem[eip + 24] != 0xD5 ||
        mem[eip + 25] != 0x12 || mem[eip + 26] != 0xFC ||
        mem[eip + 27] != 0xFF || mem[eip + 28] != 0x0D ||
        mem[eip + 33] != 0x75 || mem[eip + 34] != 0xDB ||
        mem[eip + 35] != 0xEB || mem[eip + 36] != 0x19 ||
        mem[eip + 62] != 0x59 || mem[eip + 63] != 0x5D) {
        return out;
    }
    uint32_t lut_disp, du_addr, cnt_addr;
    std::memcpy(&lut_disp, mem + eip + 4, 4);
    std::memcpy(&du_addr,  mem + eip + 17, 4);
    std::memcpy(&cnt_addr, mem + eip + 29, 4);
    if (static_cast<uint64_t>(du_addr) + 4u > mem_size ||
        static_cast<uint64_t>(cnt_addr) + 4u > mem_size) {
        return out;
    }
    uint32_t cnt = 0, du_val = 0;
    std::memcpy(&cnt,    mem + cnt_addr, 4);
    std::memcpy(&du_val, mem + du_addr,  4);
    if (cnt == 0u || cnt > 4096u) return out;

    uint32_t eax = cpu.regs[0];
    uint32_t ecx = cpu.regs[1];
    uint32_t edx = cpu.regs[2];
    uint32_t ebx = cpu.regs[3];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    uint32_t edi = cpu.regs[7];

    // Hoisted span-level bounds checks (zero per-pixel bounds branches!)
    if (static_cast<uint64_t>(edi) + static_cast<uint64_t>(cnt) + 1u > mem_size ||
        (static_cast<uint64_t>(edi) + 1u < 0xC0000u && static_cast<uint64_t>(edi) + cnt + 1u > 0xA0000u)) {
        return out;
    }
    const uint32_t ebx_hi16 = ebx & 0xFFFF0000u;
    const uint32_t tex_off = esi + ebx_hi16;
    if (static_cast<uint64_t>(tex_off) + 65536u > mem_size) return out;
    const uint32_t ecx_hi = ecx & 0xFFFFFF00u;
    const uint32_t lut_off = lut_disp + ecx_hi;
    if (static_cast<uint64_t>(lut_off) + 256u > mem_size) return out;

    const uint8_t* __restrict tex_base = mem + tex_off;
    const uint8_t* __restrict lut_row = mem + lut_off;
    uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
    uint8_t bh = static_cast<uint8_t>((ebx >> 8) & 0xFFu);
    uint8_t last_cl = static_cast<uint8_t>(ecx & 0xFFu);

    for (uint32_t k = 0; k < cnt; ++k) {
        uint8_t raw = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
        edi++;
        last_cl = lut_row[raw];
        if (last_cl != 0u) {
            mem[edi] = last_cl;
        }
        uint32_t new_eax = eax + du_val;
        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
        uint32_t new_edx = edx + ebp;
        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
        eax = new_eax;
        edx = new_edx;
    }

    uint32_t zero = 0u;
    std::memcpy(mem + cnt_addr, &zero, 4);
    cpu.regs[0] = eax;
    cpu.regs[1] = ecx_hi | last_cl;
    cpu.regs[2] = edx;
    cpu.regs[3] = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
    cpu.regs[7] = edi;
    out.lf_a = 1u;
    out.lf_res = 0u;
    out.lf_op = LF_DEC32;
    out.eip = eip + 62u;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(cnt) * 10u;
    return out;
}

__attribute__((noinline))
FastResult FastUnrolledUVPush(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Unrolled 32-pixel affine UV stack pusher @ 0x0022F800..0x0022F92F (9B/px + `sub [cnt], 32; jns`):
    //   03 C6 | 12 D8 03 D5 12 FC 53 (x N) + optional 83 2D [cnt_addr] 20 0F 89 [rel32]
    const uint32_t start_eip = eip - 2u;
    uint32_t px_first = 0, dummy_du = 0, dummy_lut = 0;
    uint8_t dummy_op = 0;

    if (!LookupSpanCache(mem, start_eip, 7u, px_first, dummy_du, dummy_lut, dummy_op)) {
        uint32_t scan = start_eip;
        while (scan + 9u < safe_eip &&
               mem[scan + 0] == 0x03 && mem[scan + 1] == 0xC6 &&
               mem[scan + 2] == 0x12 && mem[scan + 3] == 0xD8 &&
               mem[scan + 4] == 0x03 && mem[scan + 5] == 0xD5 &&
               mem[scan + 6] == 0x12 && mem[scan + 7] == 0xFC &&
               mem[scan + 8] == 0x53) {
            scan += 9u;
            px_first++;
        }
        if (px_first == 0u) return out;
        StoreSpanCache(mem, start_eip, scan, 9u, 7u, 0u, 0u, 0u);
    }

    const uint32_t tail_eip = start_eip + px_first * 9u;
    uint32_t total_px = px_first;
    uint32_t exit_eip = tail_eip;
    bool has_outer_loop = false;
    uint32_t cnt_addr = 0;
    int32_t final_cnt = 0;
    uint32_t prev_cnt = 0;

    // Check if immediately followed by `83 2D [cnt_addr] 20 0F 89 [rel32]` (`sub dword [cnt], 32; jns table_start`)
    if (tail_eip + 13u < safe_eip &&
        mem[tail_eip + 0] == 0x83 && mem[tail_eip + 1] == 0x2D && mem[tail_eip + 6] == 0x20 &&
        mem[tail_eip + 7] == 0x0F && mem[tail_eip + 8] == 0x89) {
        int32_t rel = 0;
        std::memcpy(&rel, mem + tail_eip + 9, 4);
        const uint32_t loop_target = static_cast<uint32_t>(static_cast<int64_t>(tail_eip + 13u) + rel);
        if (loop_target < tail_eip && ((tail_eip - loop_target) % 9u) == 0u) {
            const uint32_t chunk_px = (tail_eip - loop_target) / 9u;
            std::memcpy(&cnt_addr, mem + tail_eip + 2, 4);
            if (chunk_px == 32u && static_cast<uint64_t>(cnt_addr) + 4u <= mem_size) {
                int32_t cval = 0;
                std::memcpy(&cval, mem + cnt_addr, 4);
                if (cval >= -4096 && cval <= 4096) {
                    // Execute ALL remaining 32-pixel chunks in one single native call!
                    uint32_t extra_chunks = 0;
                    int32_t cur_c = cval;
                    while (true) {
                        prev_cnt = static_cast<uint32_t>(cur_c);
                        cur_c -= 32;
                        if (cur_c < 0) break;
                        extra_chunks++;
                        if (extra_chunks > 128u) break;
                    }
                    if (cur_c < 0) {
                        has_outer_loop = true;
                        final_cnt = cur_c;
                        total_px = px_first + extra_chunks * 32u;
                        exit_eip = tail_eip + 13u;
                    }
                }
            }
        }
    }

    uint32_t esp = cpu.regs[4];
    const uint32_t push_bytes = total_px * 4u;
    if (esp < push_bytes + 0x1000u || esp > mem_size ||
        (esp - push_bytes < 0xC0000u && esp > 0xA0000u)) {
        return out;
    }

    uint32_t eax = cpu.regs[0];
    uint32_t edx = cpu.regs[2];
    uint32_t ebx = cpu.regs[3];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    const uint32_t ebx_hi16 = ebx & 0xFFFF0000u;
    uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
    uint8_t bh = static_cast<uint8_t>((ebx >> 8) & 0xFFu);

    for (uint32_t k = 0; k < total_px; ++k) {
        uint32_t new_eax = eax + esi;
        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
        uint32_t new_edx = edx + ebp;
        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
        eax = new_eax;
        edx = new_edx;
        ebx = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
        esp -= 4u;
        std::memcpy(mem + esp, &ebx, 4);
    }

    cpu.regs[0] = eax;
    cpu.regs[2] = edx;
    cpu.regs[3] = ebx;
    cpu.regs[4] = esp;
    if (has_outer_loop) {
        std::memcpy(mem + cnt_addr, &final_cnt, 4);
        out.lf_a = prev_cnt;
        out.lf_b = 32u;
        out.lf_res = static_cast<uint32_t>(final_cnt);
        out.lf_op = LF_SUB32;
    } else {
        out.lf_op = LF_NONE;
    }
    out.eip = exit_eip;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(total_px) * 5u;
    return out;
}

// ============================================================================
// High-Res 25.6 FPS Corner & Side-Wheel Onboard Native C++ Fast-Paths
// ============================================================================

__attribute__((noinline))
FastResult FastSpecularPopBlit(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip,
                               ParallelRasterEngine* par = nullptr) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Unrolled 79-byte/px Specular/Environment-Mapped Car Body & Helmet Pop-Blitters:
    //   Table A @ 0x0022E300..0x0022ECED (32 pixels * 79B = 0x9E0)
    //   Table B @ 0x0022ED80..0x0022F76D (32 pixels * 79B = 0x9E0)
    // Accounts for ~41.5% of CPU in Side-Wheel Onboard ("Riding with...") & ~10% in Heavy Corner!
    const uint32_t start_eip = eip - 1u;
    if (start_eip + 79u >= safe_eip ||
        mem[start_eip + 10] != 0x8A || mem[start_eip + 11] != 0x0C || mem[start_eip + 12] != 0x1E ||
        mem[start_eip + 32] != 0x03 || mem[start_eip + 33] != 0xDF ||
        mem[start_eip + 34] != 0x2B || mem[start_eip + 35] != 0xDD ||
        mem[start_eip + 36] != 0x78 || mem[start_eip + 37] != 0x21 ||
        mem[start_eip + 77] != 0x88 || mem[start_eip + 78] != 0x07) {
        return out;
    }

    uint32_t norm_tbl, diff_tbl, pal_tbl, specx_tbl, specy_tbl, rowy_addr, clamp_x, clamp_y, spec_lut, shade_lut;
    std::memcpy(&norm_tbl,  mem + start_eip + 6,  4);
    std::memcpy(&diff_tbl,  mem + start_eip + 15, 4);
    std::memcpy(&pal_tbl,   mem + start_eip + 21, 4);
    std::memcpy(&specx_tbl, mem + start_eip + 28, 4);
    std::memcpy(&specy_tbl, mem + start_eip + 41, 4);
    std::memcpy(&rowy_addr, mem + start_eip + 47, 4);
    std::memcpy(&clamp_x,   mem + start_eip + 53, 4);
    std::memcpy(&clamp_y,   mem + start_eip + 59, 4);
    std::memcpy(&spec_lut,  mem + start_eip + 67, 4);
    std::memcpy(&shade_lut, mem + start_eip + 73, 4);

    // Count remaining unrolled 79-byte slots up to `sub dword ptr [cnt], 0x20`
    uint32_t scan = start_eip;
    uint32_t first_px = 0;
    while (scan + 79u < safe_eip && first_px < 32u &&
           mem[scan] == 0x5B && mem[scan + 1] == 0x4F &&
           mem[scan + 2] == 0x66 && mem[scan + 3] == 0x8B &&
           mem[scan + 77] == 0x88 && mem[scan + 78] == 0x07) {
        scan += 79u;
        first_px++;
    }
    if (first_px == 0u) return out;

    uint32_t total_px = first_px;
    bool has_outer = false;
    uint32_t cnt_addr = 0, prev_cnt = 0, exit_eip = scan;
    int32_t final_cnt = 0;
    if (scan + 14u < safe_eip &&
        mem[scan] == 0x83 && mem[scan + 1] == 0x2D && mem[scan + 6] == 0x20 &&
        mem[scan + 7] == 0x0F && mem[scan + 8] == 0x89) {
        int32_t jns_rel = 0;
        std::memcpy(&cnt_addr, mem + scan + 2, 4);
        std::memcpy(&jns_rel, mem + scan + 9, 4);
        uint32_t loop_head = static_cast<uint32_t>(static_cast<int32_t>(scan + 13u) + jns_rel);
        if (static_cast<uint64_t>(cnt_addr) + 4u <= mem_size &&
            loop_head + 32u * 79u == scan && start_eip >= loop_head) {
            int32_t cnt = 0;
            std::memcpy(&cnt, mem + cnt_addr, 4);
            uint32_t extra_chunks = (cnt >= 32) ? static_cast<uint32_t>(cnt >> 5) : 0u;
            if (extra_chunks <= 64u) {
                has_outer = true;
                total_px = first_px + extra_chunks * 32u;
                prev_cnt = static_cast<uint32_t>(cnt - static_cast<int32_t>(extra_chunks * 32u));
                final_cnt = static_cast<int32_t>(prev_cnt) - 32;
                exit_eip = scan + 13u;
            }
        }
    }

    uint32_t esp = cpu.regs[4];
    uint32_t edi = cpu.regs[7];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    const uint32_t eax_hi16 = cpu.regs[0] & 0xFFFF0000u;
    const uint32_t ecx_hi24 = cpu.regs[1] & 0xFFFFFF00u;
    uint32_t edx = cpu.regs[2];
    if (static_cast<uint64_t>(esp) + static_cast<uint64_t>(total_px) * 4u > mem_size ||
        edi < total_px || edi > mem_size ||
        (edi - total_px < 0xC0000u && edi > 0xA0000u) ||
        static_cast<uint64_t>(rowy_addr) + 4u > mem_size ||
        static_cast<uint64_t>(shade_lut) + 65536u > mem_size ||
        static_cast<uint64_t>(pal_tbl) + ecx_hi24 + 256u > mem_size ||
        static_cast<uint64_t>(spec_lut) + 65536u > mem_size) {
        return out;
    }
    int32_t row_y = 0;
    std::memcpy(&row_y, mem + rowy_addr, 4);
    if (par && has_outer && mem[exit_eip] == 0xC3) {
        const uint32_t lo_edi = edi - total_px;
        const uint32_t hi_edi = edi - 1u;
        if (!par->CanAppendDisjoint(lo_edi, hi_edi, total_px)) {
            par->FlushBatch(mem, mem_size);
        }
        if (par->CanAppendDisjoint(lo_edi, hi_edi, total_px)) {
            DeferredSpanJob job{};
            job.kind = DeferredSpanKind::SpecularPop;
            job.edi_step = -1;
            job.px_count = total_px;
            job.edi = edi;
            job.eax = cpu.regs[0];
            job.ecx = cpu.regs[1];
            job.edx = edx;
            job.ebp = ebp;
            job.esi = esi;
            job.aux0 = norm_tbl;
            job.aux1 = diff_tbl;
            job.aux2 = pal_tbl;
            job.aux3 = specx_tbl;
            job.aux4 = specy_tbl;
            job.aux5 = clamp_x;
            job.aux6 = clamp_y;
            job.aux7 = spec_lut;
            job.aux8 = shade_lut;
            job.row_y = row_y;
            job.pop_offset = par->AllocPopSlice(mem + esp, total_px);
            par->AppendJob(job, lo_edi, hi_edi);
            std::memcpy(mem + cnt_addr, &final_cnt, 4);
            cpu.regs[4] = esp + total_px * 4u;
            cpu.regs[7] = edi - total_px;
            out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
            out.eip = exit_eip; out.hit = true;
            cpu.cycle_count += static_cast<uint64_t>(total_px) * 16u;
            return out;
        }
    }
    const uint8_t* __restrict pal_row = mem + pal_tbl + ecx_hi24;
    const uint8_t* __restrict shade_base = mem + shade_lut + eax_hi16;
    const uint8_t* __restrict spec_base = mem + spec_lut;
    const uint32_t* __restrict pop_ptr = reinterpret_cast<const uint32_t*>(mem + esp);
    uint32_t last_ebx = cpu.regs[3];
    uint8_t last_al = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
    uint8_t last_ah = static_cast<uint8_t>((cpu.regs[0] >> 8) & 0xFFu);
    uint8_t last_cl = static_cast<uint8_t>(cpu.regs[1] & 0xFFu);

    for (uint32_t k = 0; k < total_px; ++k) {
        uint32_t bx;
        std::memcpy(&bx, pop_ptr + k, 4);
        edi--;
        const uint32_t norm_off = norm_tbl + bx * 2u;
        const uint32_t tex_off = esi + bx;
        if (__builtin_expect(norm_off + 2u > mem_size || tex_off >= mem_size, 0)) return out;
        uint16_t dx16;
        std::memcpy(&dx16, mem + norm_off, 2);
        edx = (edx & 0xFFFF0000u) | dx16;
        last_cl = mem[tex_off];
        if (__builtin_expect(diff_tbl + edx >= mem_size || specx_tbl + edx * 4u + 4u > mem_size, 0)) return out;
        last_ah = mem[diff_tbl + edx];
        last_al = pal_row[last_cl];
        int32_t sx;
        std::memcpy(&sx, mem + specx_tbl + edx * 4u, 4);
        int32_t bx_s = sx + static_cast<int32_t>(edi) - static_cast<int32_t>(ebp);
        last_ebx = static_cast<uint32_t>(bx_s);
        if (bx_s >= 0) {
            if (__builtin_expect(specy_tbl + edx * 4u + 4u > mem_size, 0)) return out;
            int32_t sy;
            std::memcpy(&sy, mem + specy_tbl + edx * 4u, 4);
            int32_t dy = sy - row_y;
            uint32_t cx_addr = clamp_x + static_cast<uint32_t>(bx_s);
            uint32_t cy_addr = clamp_y + static_cast<uint32_t>(dy);
            if (__builtin_expect(cx_addr >= mem_size || cy_addr >= mem_size, 0)) return out;
            uint8_t bl_s = mem[cx_addr];
            uint8_t bh_s = mem[cy_addr];
            last_ebx = (last_ebx & 0xFFFF0000u) | (static_cast<uint32_t>(bh_s) << 8) | bl_s;
            edx = 0u;
            if (__builtin_expect(spec_lut + last_ebx >= mem_size, 0)) return out;
            last_ah = static_cast<uint8_t>(last_ah + spec_base[last_ebx & 0xFFFFu]);
        }
        last_al = shade_base[(static_cast<uint32_t>(last_ah) << 8) | last_al];
        mem[edi] = last_al;
    }

    cpu.regs[0] = eax_hi16 | (static_cast<uint32_t>(last_ah) << 8) | last_al;
    cpu.regs[1] = ecx_hi24 | last_cl;
    cpu.regs[2] = edx;
    cpu.regs[3] = last_ebx;
    cpu.regs[4] = esp + total_px * 4u;
    cpu.regs[7] = edi;
    if (has_outer) {
        std::memcpy(mem + cnt_addr, &final_cnt, 4);
        out.lf_a = prev_cnt;
        out.lf_b = 32u;
        out.lf_res = static_cast<uint32_t>(final_cnt);
        out.lf_op = LF_SUB32;
    } else {
        out.lf_op = LF_NONE;
    }
    out.eip = exit_eip;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(total_px) * 16u;
    return out;
}

__attribute__((noinline))
FastResult FastCarSpecularDecalLoop(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Unified 4-variant Specular + Shadow + Color-Key Car Body Pop-Blitter Loop:
    //   0x0023A06C, 0x0023A16C, 0x0023B284, 0x0023B374 (~8-10% of Scene A & Scene B CPU!)
    const uint32_t s = eip - 1u;
    if (s + 185u >= safe_eip ||
        mem[s + 10] != 0x81 || mem[s + 11] != 0xFB || mem[s + 12] != 0x00 || mem[s + 13] != 0xE1 ||
        mem[s + 74] != 0x8A || mem[s + 75] != 0x0C || mem[s + 76] != 0x1E ||
        mem[s + 170] != 0x88 || mem[s + 171] != 0x0F ||
        mem[s + 172] != 0xFF || mem[s + 173] != 0x0D ||
        mem[s + 178] != 0x0F || mem[s + 179] != 0x85) {
        return out;
    }

    uint32_t norm2, tex2_ptr_addr, diff2, pal2, specx2, specy2;
    uint32_t norm1, pal1, diff1, specx1, specy1, rowy_addr, clamp_x, clamp_y, spec_lut, shade_lut, cnt_addr;
    std::memcpy(&norm2,         mem + s + 28,  4);
    std::memcpy(&tex2_ptr_addr, mem + s + 34,  4);
    std::memcpy(&diff2,         mem + s + 42,  4);
    std::memcpy(&pal2,          mem + s + 48,  4);
    std::memcpy(&specx2,        mem + s + 55,  4);
    std::memcpy(&specy2,        mem + s + 68,  4);
    std::memcpy(&norm1,         mem + s + 102, 4);
    std::memcpy(&pal1,          mem + s + 108, 4);
    std::memcpy(&diff1,         mem + s + 114, 4);
    std::memcpy(&specx1,        mem + s + 121, 4);
    std::memcpy(&specy1,        mem + s + 134, 4);
    std::memcpy(&rowy_addr,     mem + s + 140, 4);
    std::memcpy(&clamp_x,       mem + s + 146, 4);
    std::memcpy(&clamp_y,       mem + s + 152, 4);
    std::memcpy(&spec_lut,      mem + s + 160, 4);
    std::memcpy(&shade_lut,     mem + s + 166, 4);
    std::memcpy(&cnt_addr,      mem + s + 174, 4);

    if (static_cast<uint64_t>(cnt_addr) + 4u > mem_size ||
        static_cast<uint64_t>(tex2_ptr_addr) + 4u > mem_size ||
        static_cast<uint64_t>(rowy_addr) + 4u > mem_size ||
        static_cast<uint64_t>(shade_lut) + 65536u > mem_size ||
        static_cast<uint64_t>(spec_lut) + 65536u > mem_size) {
        return out;
    }
    uint32_t count = 0;
    std::memcpy(&count, mem + cnt_addr, 4);
    if (count == 0u || count > 2048u) return out;

    uint32_t esp = cpu.regs[4];
    uint32_t edi = cpu.regs[7];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    if (static_cast<uint64_t>(esp) + static_cast<uint64_t>(count) * 4u > mem_size ||
        edi < count || edi > mem_size ||
        (edi - count < 0xC0000u && edi > 0xA0000u)) {
        return out;
    }

    uint32_t tex2_base = 0;
    int32_t row_y = 0;
    std::memcpy(&tex2_base, mem + tex2_ptr_addr, 4);
    std::memcpy(&row_y, mem + rowy_addr, 4);
    const uint32_t eax_hi16 = cpu.regs[0] & 0xFFFF0000u;
    const uint32_t ecx_hi24 = cpu.regs[1] & 0xFFFFFF00u;
    uint32_t eax = cpu.regs[0];
    uint32_t ecx = cpu.regs[1];
    uint32_t edx = cpu.regs[2];
    uint32_t ebx = cpu.regs[3];
    const uint8_t* __restrict shade_base = mem + shade_lut + eax_hi16;
    const uint8_t* __restrict spec_base = mem + spec_lut;
    const uint32_t* __restrict pop_ptr = reinterpret_cast<const uint32_t*>(mem + esp);

    for (uint32_t k = 0; k < count; ++k) {
        std::memcpy(&ebx, pop_ptr + k, 4);
        edi--;
        if (ebx == 0u) continue;
        int32_t bx_signed = static_cast<int32_t>(ebx);
        if (bx_signed >= 0xE100) {
            ebx -= 0xE100u;
            const uint32_t n_off = norm2 + ebx * 2u;
            const uint32_t t_off = tex2_base + ebx;
            if (__builtin_expect(n_off + 2u > mem_size || t_off >= mem_size, 0)) return out;
            uint16_t dx16; std::memcpy(&dx16, mem + n_off, 2);
            edx = (edx & 0xFFFF0000u) | dx16;
            uint8_t cl = mem[t_off];
            ecx = ecx_hi24 | cl;
            if (__builtin_expect(diff2 + edx >= mem_size || pal2 + ecx >= mem_size ||
                                 specx2 + edx * 4u + 4u > mem_size, 0)) return out;
            uint8_t ah = mem[diff2 + edx];
            uint8_t al = mem[pal2 + ecx];
            int32_t sx; std::memcpy(&sx, mem + specx2 + edx * 4u, 4);
            int32_t bx_s = sx + static_cast<int32_t>(edi) - static_cast<int32_t>(ebp);
            ebx = static_cast<uint32_t>(bx_s);
            if (bx_s >= 0) {
                if (__builtin_expect(specy2 + edx * 4u + 4u > mem_size, 0)) return out;
                int32_t sy; std::memcpy(&sy, mem + specy2 + edx * 4u, 4);
                uint32_t cx_a = clamp_x + static_cast<uint32_t>(bx_s);
                uint32_t cy_a = clamp_y + static_cast<uint32_t>(sy - row_y);
                if (__builtin_expect(cx_a >= mem_size || cy_a >= mem_size, 0)) return out;
                uint8_t bl_s = mem[cx_a];
                uint8_t bh_s = mem[cy_a];
                ebx = (ebx & 0xFFFF0000u) | (static_cast<uint32_t>(bh_s) << 8) | bl_s;
                edx = 0u;
                ah = static_cast<uint8_t>(ah + spec_base[ebx & 0xFFFFu]);
            }
            eax = eax_hi16 | (static_cast<uint32_t>(ah) << 8) | al;
            cl = shade_base[(static_cast<uint32_t>(ah) << 8) | al];
            ecx = ecx_hi24 | cl;
            mem[edi] = cl;
        } else {
            const uint32_t t_off = esi + ebx;
            if (__builtin_expect(t_off >= mem_size, 0)) return out;
            uint8_t cl = mem[t_off];
            ecx = ecx_hi24 | cl;
            if ((ebx & 0xFFu) == 0u) {
                if (((ebx >> 8) & 0xFFu) == 0x20u) {
                    uint8_t al = mem[edi];
                    eax = eax_hi16 | 0x0400u | al;
                    cl = shade_base[0x0400u | al];
                    ecx = ecx_hi24 | cl;
                }
                mem[edi] = cl;
            } else {
                const uint32_t n_off = norm1 + ebx * 2u;
                if (__builtin_expect(n_off + 2u > mem_size, 0)) return out;
                uint16_t dx16; std::memcpy(&dx16, mem + n_off, 2);
                edx = (edx & 0xFFFF0000u) | dx16;
                if (__builtin_expect(pal1 + ecx >= mem_size || diff1 + edx >= mem_size ||
                                     specx1 + edx * 4u + 4u > mem_size, 0)) return out;
                uint8_t al = mem[pal1 + ecx];
                uint8_t ah = mem[diff1 + edx];
                int32_t sx; std::memcpy(&sx, mem + specx1 + edx * 4u, 4);
                int32_t bx_s = sx + static_cast<int32_t>(edi) - static_cast<int32_t>(ebp);
                ebx = static_cast<uint32_t>(bx_s);
                if (bx_s >= 0) {
                    if (__builtin_expect(specy1 + edx * 4u + 4u > mem_size, 0)) return out;
                    int32_t sy; std::memcpy(&sy, mem + specy1 + edx * 4u, 4);
                    uint32_t cx_a = clamp_x + static_cast<uint32_t>(bx_s);
                    uint32_t cy_a = clamp_y + static_cast<uint32_t>(sy - row_y);
                    if (__builtin_expect(cx_a >= mem_size || cy_a >= mem_size, 0)) return out;
                    uint8_t bl_s = mem[cx_a];
                    uint8_t bh_s = mem[cy_a];
                    ebx = (ebx & 0xFFFF0000u) | (static_cast<uint32_t>(bh_s) << 8) | bl_s;
                    edx = 0u;
                    ah = static_cast<uint8_t>(ah + spec_base[ebx & 0xFFFFu]);
                }
                eax = eax_hi16 | (static_cast<uint32_t>(ah) << 8) | al;
                cl = shade_base[(static_cast<uint32_t>(ah) << 8) | al];
                ecx = ecx_hi24 | cl;
                mem[edi] = cl;
            }
        }
    }

    uint32_t zero = 0u;
    std::memcpy(mem + cnt_addr, &zero, 4);
    cpu.regs[0] = eax;
    cpu.regs[1] = ecx;
    cpu.regs[2] = edx;
    cpu.regs[3] = ebx;
    cpu.regs[4] = esp + count * 4u;
    cpu.regs[7] = edi;
    out.lf_a = 1u;
    out.lf_res = 0u;
    out.lf_op = LF_DEC32;
    out.eip = s + 184u; // right at `ret` (0xC3)
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(count) * 14u;
    return out;
}

__attribute__((noinline))
FastResult FastAffineBgSkySpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip,
                               ParallelRasterEngine* par = nullptr) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Unrolled 19-byte/px Background/Sky Affine Span (`0x0022E000..0x0022E26D`, ~3.8% of all 3 scenes!):
    //   47 03 C1 12 D8 03 D5 12 FC F6 07 FF 75 05 8A 14 33 88 17
    const uint32_t start_eip = eip - 1u;
    if (start_eip + 19u >= safe_eip ||
        mem[start_eip + 7] != 0x12 || mem[start_eip + 8] != 0xFC ||
        mem[start_eip + 9] != 0xF6 || mem[start_eip + 10] != 0x07 || mem[start_eip + 11] != 0xFF ||
        mem[start_eip + 12] != 0x75 || mem[start_eip + 13] != 0x05 ||
        mem[start_eip + 14] != 0x8A || mem[start_eip + 15] != 0x14 || mem[start_eip + 16] != 0x33 ||
        mem[start_eip + 17] != 0x88 || mem[start_eip + 18] != 0x17) {
        return out;
    }

    uint32_t scan = start_eip;
    uint32_t first_px = 0;
    while (scan + 19u < safe_eip && first_px < 32u &&
           mem[scan] == 0x47 && mem[scan + 1] == 0x03 && mem[scan + 2] == 0xC1 &&
           mem[scan + 17] == 0x88 && mem[scan + 18] == 0x17) {
        scan += 19u;
        first_px++;
    }
    if (first_px == 0u) return out;

    uint32_t total_px = first_px;
    bool has_outer = false;
    uint32_t cnt_addr = 0, prev_cnt = 0, exit_eip = scan;
    int32_t final_cnt = 0;
    if (scan + 14u < safe_eip &&
        mem[scan] == 0x83 && mem[scan + 1] == 0x2D && mem[scan + 6] == 0x20 &&
        mem[scan + 7] == 0x0F && mem[scan + 8] == 0x89) {
        int32_t jns_rel = 0;
        std::memcpy(&cnt_addr, mem + scan + 2, 4);
        std::memcpy(&jns_rel, mem + scan + 9, 4);
        uint32_t loop_head = static_cast<uint32_t>(static_cast<int32_t>(scan + 13u) + jns_rel);
        if (static_cast<uint64_t>(cnt_addr) + 4u <= mem_size &&
            loop_head + 32u * 19u == scan && start_eip >= loop_head) {
            int32_t cnt = 0;
            std::memcpy(&cnt, mem + cnt_addr, 4);
            uint32_t extra_chunks = (cnt >= 32) ? static_cast<uint32_t>(cnt >> 5) : 0u;
            if (extra_chunks <= 64u) {
                has_outer = true;
                total_px = first_px + extra_chunks * 32u;
                prev_cnt = static_cast<uint32_t>(cnt - static_cast<int32_t>(extra_chunks * 32u));
                final_cnt = static_cast<int32_t>(prev_cnt) - 32;
                exit_eip = scan + 13u;
            }
        }
    }

    uint32_t eax = cpu.regs[0];
    const uint32_t ecx = cpu.regs[1];
    uint32_t edx = cpu.regs[2];
    uint32_t ebx = cpu.regs[3];
    const uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    uint32_t edi = cpu.regs[7];
    const uint32_t ebx_hi16 = ebx & 0xFFFF0000u;
    const uint32_t tex_off = esi + ebx_hi16;
    if (static_cast<uint64_t>(edi) + 1u + total_px > mem_size ||
        (edi + 1u < 0xC0000u && edi + total_px >= 0xA0000u) ||
        static_cast<uint64_t>(tex_off) + 65536u > mem_size) {
        return out;
    }

    const uint8_t* __restrict tex_base = mem + tex_off;
    if (par && has_outer && mem[exit_eip] == 0xC3) {
        const uint32_t lo_edi = edi + 1u;
        const uint32_t hi_edi = edi + total_px;
        if (!par->CanAppendDisjoint(lo_edi, hi_edi, 0u)) {
            par->FlushBatch(mem, mem_size);
        }
        if (par->CanAppendDisjoint(lo_edi, hi_edi, 0u)) {
            DeferredSpanJob job{};
            job.kind = DeferredSpanKind::AffineBgSky;
            job.edi_step = 1;
            job.px_count = total_px;
            job.edi = edi; job.eax = eax; job.ecx = ecx; job.edx = edx;
            job.ebx = ebx; job.ebp = ebp; job.esi = esi;
            par->AppendJob(job, lo_edi, hi_edi);
            std::memcpy(mem + cnt_addr, &final_cnt, 4);
            cpu.regs[7] = edi + total_px;
            out.lf_a = prev_cnt; out.lf_b = 32u; out.lf_res = static_cast<uint32_t>(final_cnt); out.lf_op = LF_SUB32;
            out.eip = exit_eip; out.hit = true;
            cpu.cycle_count += static_cast<uint64_t>(total_px) * 7u;
            return out;
        }
    }
    uint8_t bl = static_cast<uint8_t>(ebx & 0xFFu);
    uint8_t bh = static_cast<uint8_t>((ebx >> 8) & 0xFFu);
    for (uint32_t k = 0; k < total_px; ++k) {
        edi++;
        uint32_t new_eax = eax + ecx;
        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
        uint32_t new_edx = edx + ebp;
        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
        eax = new_eax;
        edx = new_edx;
        if (mem[edi] == 0u) {
            uint8_t px = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
            edx = (edx & 0xFFFFFF00u) | px;
            mem[edi] = px;
        }
    }

    cpu.regs[0] = eax;
    cpu.regs[2] = edx;
    cpu.regs[3] = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
    cpu.regs[7] = edi;
    if (has_outer) {
        std::memcpy(mem + cnt_addr, &final_cnt, 4);
        out.lf_a = prev_cnt;
        out.lf_b = 32u;
        out.lf_res = static_cast<uint32_t>(final_cnt);
        out.lf_op = LF_SUB32;
    } else {
        out.lf_op = LF_NONE;
    }
    out.eip = exit_eip;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(total_px) * 7u;
    return out;
}

__attribute__((noinline))
FastResult FastAffine16UVPush(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Tight 20-byte Affine 16-bit Normal/Texel Stack Pusher (`0x0023A040`, `0x0023A140`):
    //   66 8B 3C 5E 57 03 05 [du:4] 12 D8 03 D5 12 FC 49 75 EC
    const uint32_t s = eip - 2u;
    if (s + 20u >= safe_eip ||
        mem[s + 5] != 0x03 || mem[s + 6] != 0x05 ||
        mem[s + 11] != 0x12 || mem[s + 12] != 0xD8 ||
        mem[s + 13] != 0x03 || mem[s + 14] != 0xD5 ||
        mem[s + 15] != 0x12 || mem[s + 16] != 0xFC ||
        mem[s + 17] != 0x49 || mem[s + 18] != 0x75 || mem[s + 19] != 0xEC) {
        return out;
    }
    uint32_t du_addr = 0;
    std::memcpy(&du_addr, mem + s + 7, 4);
    uint32_t count = cpu.regs[1];
    if (count == 0u || count > 2048u || static_cast<uint64_t>(du_addr) + 4u > mem_size) return out;
    uint32_t du_val = 0;
    std::memcpy(&du_val, mem + du_addr, 4);

    uint32_t esp = cpu.regs[4];
    const uint32_t esi = cpu.regs[6];
    const uint32_t ebx_hi16 = cpu.regs[3] & 0xFFFF0000u;
    const uint32_t tex_off = esi + ebx_hi16 * 2u;
    if (esp < count * 4u + 0x1000u || esp > mem_size ||
        static_cast<uint64_t>(tex_off) + 131072u > mem_size) {
        return out;
    }

    uint32_t eax = cpu.regs[0];
    uint32_t edx = cpu.regs[2];
    const uint32_t ebp = cpu.regs[5];
    uint32_t edi = cpu.regs[7] & 0xFFFF0000u;
    uint8_t bl = static_cast<uint8_t>(cpu.regs[3] & 0xFFu);
    uint8_t bh = static_cast<uint8_t>((cpu.regs[3] >> 8) & 0xFFu);
    const uint8_t* __restrict tex16 = mem + tex_off;

    for (uint32_t k = 0; k < count; ++k) {
        uint16_t di16;
        std::memcpy(&di16, tex16 + (((static_cast<uint32_t>(bh) << 8) | bl) * 2u), 2);
        edi = (edi & 0xFFFF0000u) | di16;
        esp -= 4u;
        std::memcpy(mem + esp, &edi, 4);
        uint32_t new_eax = eax + du_val;
        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
        uint32_t new_edx = edx + ebp;
        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
        eax = new_eax;
        edx = new_edx;
    }

    cpu.regs[0] = eax;
    cpu.regs[1] = 0u;
    cpu.regs[2] = edx;
    cpu.regs[3] = ebx_hi16 | (static_cast<uint32_t>(bh) << 8) | bl;
    cpu.regs[4] = esp;
    cpu.regs[7] = edi;
    out.lf_a = 1u;
    out.lf_res = 0u;
    out.lf_op = LF_DEC32;
    out.eip = s + 20u;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(count) * 7u;
    return out;
}

__attribute__((noinline))
FastResult FastScanlinePerspectiveSetup(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Perspective + Affine + Mipmap Scanline Setup (`0x00236B4D` and `0x00237C0F`):
    // Identical 2,216-byte scanline dispatcher accounting for ~25-28% of ALL CPU across all 3 scenes!
    // Replaces 6x 64-bit x86 `idiv` + 180+ interpreter ops per scanline with native ARM64 math.
    const uint32_t s = eip - 2u;
    if (s + 0x8ACu >= safe_eip || mem_size < 0x6B5000u ||
        mem[s + 7] != 0x0F || mem[s + 8] != 0x84 ||
        mem[s + 9] != 0x94 || mem[s + 10] != 0x07 || mem[s + 11] != 0x00 || mem[s + 12] != 0x00 ||
        mem[s + 0x8A2] != 0xFF || mem[s + 0x8A3] != 0x15 ||
        mem[s + 0x8A4] != 0x50 || mem[s + 0x8A5] != 0x4A) {
        return out;
    }

    auto rd32m = [&](uint32_t a) -> int32_t {
        int32_t v; std::memcpy(&v, mem + a, 4); return v;
    };
    auto rdu32m = [&](uint32_t a) -> uint32_t {
        uint32_t v; std::memcpy(&v, mem + a, 4); return v;
    };
    auto wr32m = [&](uint32_t a, int32_t v) {
        std::memcpy(mem + a, &v, 4);
    };
    auto safe_idiv64 = [](uint32_t lo, uint32_t hi, int32_t denom) -> int32_t {
        int64_t ebp_g = static_cast<int64_t>(static_cast<int32_t>((hi << 1) | (lo >> 31)));
        if (ebp_g < 0) ebp_g = -ebp_g;
        ebp_g += 1;
        if (ebp_g < static_cast<int64_t>(denom)) ebp_g = static_cast<int64_t>(denom);
        if (ebp_g == 0) ebp_g = 1;
        const int64_t num = static_cast<int64_t>((static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo));
        return static_cast<int32_t>(num / ebp_g);
    };

    const uint8_t flags = mem[0x373325u];
    uint32_t ecx = cpu.regs[1];
    const uint32_t ret_eip = s + 0x8A8u; // 0x2373F5 or 0x2384B7

    if ((flags & 0x80u) != 0u) {
        if ((flags & 0x04u) == 0u) {
            wr32m(0x36EB5Cu, rd32m(0x36EA54u) >> 9);
        } else {
            const int32_t ebx = rd32m(0x36EAB4u);
            int32_t z = safe_idiv64(rdu32m(0x36EA94u), rdu32m(0x36EA98u), ebx);
            if (z < 1) z = 1;
            wr32m(0x36EB5Cu, z);
            int32_t u = safe_idiv64(rdu32m(0x36EA84u), rdu32m(0x36EA88u), ebx) + rd32m(0x36EA5Cu);
            int32_t old_u = rd32m(0x36EA44u);
            wr32m(0x36EA44u, u);
            wr32m(0x36EA6Cu, u - old_u);
            int32_t v = safe_idiv64(rdu32m(0x36EA8Cu), rdu32m(0x36EA90u), ebx) + rd32m(0x36EA60u);
            int32_t old_v = rd32m(0x36EA48u);
            wr32m(0x36EA48u, v);
            wr32m(0x36EA70u, v - old_v);
        }
        if ((flags & 0x08u) == 0u) {
            wr32m(0x36EB60u, rd32m(0x36EA58u) >> 9);
        } else {
            const int32_t ebx = rd32m(0x36EABCu);
            int32_t z = safe_idiv64(rdu32m(0x36EAACu), rdu32m(0x36EAB0u), ebx);
            if (z < 1) z = 1;
            wr32m(0x36EB60u, z);
            int32_t u = safe_idiv64(rdu32m(0x36EA9Cu), rdu32m(0x36EAA0u), ebx) + rd32m(0x36EA64u);
            int32_t old_u = rd32m(0x36EA4Cu);
            wr32m(0x36EA4Cu, u);
            wr32m(0x36EA74u, u - old_u);
            int32_t v = safe_idiv64(rdu32m(0x36EAA4u), rdu32m(0x36EAA8u), ebx) + rd32m(0x36EA68u);
            int32_t old_v = rd32m(0x36EA50u);
            wr32m(0x36EA50u, v);
            wr32m(0x36EA78u, v - old_v);
        }

        if ((flags & 0x10u) != 0u) {
            int32_t zL = rd32m(0x36EB5Cu);
            int32_t zR = rd32m(0x36EB60u);
            const bool rev = (zL > zR);
            const uint32_t len_p1 = ecx + 1u;
            if (!rev) {
                while (zR >= 0x7F00) { zR >>= 1; zL >>= 1; }
                wr32m(0x36EB5Cu, zL);
                wr32m(0x36EB60u, zR);
            } else {
                while (zL >= 0x7F00) { zL >>= 1; zR >>= 1; }
                wr32m(0x36EB5Cu, zL);
                wr32m(0x36EB60u, zR);
            }
            const int32_t z_near = rev ? zR : zL;
            const int32_t z_far  = rev ? zL : zR;
            const int32_t u0 = rev ? rd32m(0x36EA4Cu) : rd32m(0x36EA44u);
            const int32_t u1 = rev ? rd32m(0x36EA44u) : rd32m(0x36EA4Cu);
            const int32_t v0 = rev ? rd32m(0x36EA50u) : rd32m(0x36EA48u);
            const int32_t v1 = rev ? rd32m(0x36EA48u) : rd32m(0x36EA50u);

            int8_t sgn_u = 1;
            int64_t du_prod = static_cast<int64_t>(u1 - u0) * static_cast<int64_t>(z_near);
            int32_t du_s = static_cast<int32_t>(static_cast<uint64_t>(du_prod) >> 14);
            if (du_s < 0) { du_s = -du_s; sgn_u = -1; }
            int8_t sgn_v = 1;
            int64_t dv_prod = static_cast<int64_t>(v1 - v0) * static_cast<int64_t>(z_near);
            int32_t dv_s = static_cast<int32_t>(static_cast<uint64_t>(dv_prod) >> 14);
            if (dv_s < 0) { dv_s = -dv_s; sgn_v = -1; }

            const int32_t dz = z_near - z_far;
            const int32_t z_span = static_cast<int32_t>(static_cast<int64_t>(z_far) * static_cast<int64_t>(len_p1));
            wr32m(0x36EB08u, dz);
            wr32m(0x36EAF4u, z_span);

            int32_t fu = (u0 >> 6) & 0xFF;
            if (sgn_u < 0) fu = 256 - fu;
            int32_t esi = static_cast<int32_t>(static_cast<int64_t>(fu) * static_cast<int64_t>(z_span)) >> 8;
            du_s += static_cast<int32_t>(static_cast<int64_t>(fu) * static_cast<int64_t>(dz)) >> 8;

            int32_t fv = (v0 >> 6) & 0xFF;
            if (sgn_v < 0) fv = 256 - fv;
            int32_t ebp = static_cast<int32_t>(static_cast<int64_t>(fv) * static_cast<int64_t>(z_span)) >> 8;
            dv_s += static_cast<int32_t>(static_cast<int64_t>(fv) * static_cast<int64_t>(dz)) >> 8;

            static constexpr uint32_t kShiftTbl[8] = {
                0x100u, 0x201u, 0x302u, 0x303u, 0x304u, 0x305u, 0x306u, 0x307u
            };
            auto calc_shift = [&](int32_t dval) -> uint32_t {
                int64_t a = static_cast<int64_t>(z_span) + static_cast<int64_t>(dz);
                if (a >= static_cast<int64_t>(dval)) return 0u;
                for (int i = 0; i < 7; ++i) {
                    a *= 2;
                    if (a >= static_cast<int64_t>(dval)) return kShiftTbl[i];
                }
                return kShiftTbl[7];
            };
            uint32_t bx_u = calc_shift(du_s);
            uint8_t sh_u = static_cast<uint8_t>(bx_u & 0xFFu);
            uint32_t mip_u = bx_u & 0xFFFFFF00u;
            mem[0x3732FEu] = sh_u;
            uint32_t bx_v = calc_shift(dv_s);
            uint8_t sh_v = static_cast<uint8_t>(bx_v & 0xFFu);
            uint32_t mip_v = bx_v & 0xFFFFFF00u;
            mem[0x3732FFu] = sh_v;
            int32_t mip = static_cast<int32_t>((mip_v >= mip_u) ? mip_v : mip_u);

            mem[0x374A6Bu] = 0xFFu;
            int32_t edge_d = 0;
            if (du_s < dv_s) {
                if ((static_cast<int64_t>(du_s) * 2) < static_cast<int64_t>(dv_s)) {
                    edge_d = rev ? rd32m(0x36EA74u) : rd32m(0x36EA6Cu);
                    mem[0x374A6Bu] = 0x00u;
                }
            } else {
                if ((du_s >> 1) >= dv_s) {
                    edge_d = rev ? rd32m(0x36EA78u) : rd32m(0x36EA70u);
                }
            }
            int64_t ed_mip = static_cast<int64_t>(edge_d >> 6);
            if (ed_mip < 0) ed_mip = -ed_mip;
            ed_mip &= ~int64_t(0xFF);
            if (static_cast<int64_t>(mip) < ed_mip) mip = static_cast<int32_t>(std::min<int64_t>(ed_mip, 0x300));
            if (mip > 0x300) mip = 0x300;
            if (mip < 0) mip = 0;
            wr32m(0x374A3Cu, mip);
            wr32m(0x374A40u, (mip < 0x100) ? 0x100 : mip);

            uint32_t ebx_uv = (static_cast<uint32_t>((u0 >> 14) & 0xFFu)) |
                              (static_cast<uint32_t>((v0 >> 14) & 0xFFu) << 8);
            du_s -= dz;
            dv_s -= dz;
            esi -= z_span;
            ebp -= z_span;
            if (sh_u != 0u) {
                du_s >>= sh_u;
                esi >>= sh_u;
                sgn_u = static_cast<int8_t>(static_cast<uint8_t>(sgn_u) << sh_u);
            }
            if (sh_v != 0u) {
                // Exact GP2 quirk (0x236FC4 / 0x2372C3): shifts by sh_u when sh_v != 0
                dv_s >>= sh_u;
                ebp >>= sh_u;
                sgn_v = static_cast<int8_t>(static_cast<uint8_t>(sgn_v) << sh_u);
            }
            mem[0x3732FCu] = static_cast<uint8_t>(sgn_u);
            mem[0x3732FDu] = static_cast<uint8_t>(sgn_v);
            wr32m(0x36EB0Cu, du_s);
            wr32m(0x36EB10u, dv_s);
            wr32m(0x6B6CE0u, static_cast<int32_t>(ecx));

            // Push ret_eip (skipping intermediate `jmp ret_eip`) and jump directly to 0x22F9D0 or 0x230B90
            uint32_t sp = cpu.regs[4] - 4u;
            if (sp < 0x1000u || sp + 4u > mem_size) return out;
            std::memcpy(mem + sp, &ret_eip, 4);
            cpu.regs[0] = static_cast<uint32_t>(z_span);
            cpu.regs[1] = static_cast<uint32_t>(mip);
            cpu.regs[2] = static_cast<uint32_t>(dz);
            cpu.regs[3] = ebx_uv;
            cpu.regs[4] = sp;
            cpu.regs[5] = static_cast<uint32_t>(ebp);
            cpu.regs[6] = static_cast<uint32_t>(esi);
            out.lf_op = LF_NONE;
            out.eip = rev ? 0x00230B90u : 0x0022F9D0u;
            out.hit = true;
            cpu.cycle_count += 90u;
            return out;
        }
    }

    // Affine scanline branch (`0x2372EE` / `0x2383B0`)
    if (ecx == 0u) return out;
    const int32_t uL = rd32m(0x36EA44u);
    const int32_t vL = rd32m(0x36EA48u);
    const int32_t uR = rd32m(0x36EA4Cu);
    const int32_t vR = rd32m(0x36EA50u);
    const int32_t du = (uR != uL) ? ((uR - uL) / static_cast<int32_t>(ecx)) : 0;
    const int32_t dv = (vR != vL) ? ((vR - vL) / static_cast<int32_t>(ecx)) : 0;
    wr32m(0x36EA24u, du >> 1);
    wr32m(0x36EA28u, dv >> 1);

    int32_t au = (du < 0) ? -du : du;
    int32_t av = (dv < 0) ? -dv : dv;
    int32_t max_d;
    if (au < av) {
        int32_t a6c = rd32m(0x36EA6Cu);
        if (a6c < 0) a6c = -a6c;
        max_d = (av >= a6c) ? av : a6c;
    } else {
        int32_t a70 = rd32m(0x36EA70u);
        if (a70 < 0) a70 = -a70;
        max_d = (au >= a70) ? au : a70;
    }
    uint32_t midx = static_cast<uint32_t>(max_d) >> 14;
    if (midx > 0x7Fu) midx = 0x7Fu;
    uint32_t mip_aff = static_cast<uint32_t>(mem[0x6B4DB8u + midx]) << 8;
    wr32m(0x374A30u, static_cast<int32_t>(mip_aff));

    uint32_t eax = static_cast<uint32_t>(uL) << 10;
    uint32_t edx = static_cast<uint32_t>(vL) << 10;
    uint32_t esi = static_cast<uint32_t>(du) << 10;
    uint32_t ebp = static_cast<uint32_t>(dv) << 10;
    uint32_t ebx = (((edx >> 24) & 0xFFu) << 8) | ((eax >> 24) & 0xFFu);
    uint8_t dl_v = static_cast<uint8_t>(ebp >> 24);
    ebp <<= 8;
    uint8_t al_u = static_cast<uint8_t>(esi >> 24);
    esi <<= 8;
    eax = (eax << 8) | (static_cast<uint32_t>(dl_v) << 8) | al_u; // exact: shld eax, esi, 8 then mov ah, dl
    edx = (edx << 8) | dl_v;

    uint32_t fn_target = rdu32m(0x374A50u);
    uint32_t sp = cpu.regs[4] - 4u;
    if (fn_target >= safe_eip || sp < 0x1000u || sp + 4u > mem_size) return out;
    std::memcpy(mem + sp, &ret_eip, 4);
    cpu.regs[0] = eax;
    cpu.regs[2] = edx;
    cpu.regs[3] = ebx;
    cpu.regs[4] = sp;
    cpu.regs[5] = ebp;
    cpu.regs[6] = esi;
    out.lf_op = LF_NONE;
    out.eip = fn_target;
    out.hit = true;
    cpu.cycle_count += 65u;
    return out;
}

__attribute__((noinline))
FastResult FastScanlineEdgeAdvance(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Scanline Edge Accumulator Stepper (`0x002373FA..0x002374E0` & `0x002384BC..0x002385A2`):
    // Advances left & right 64-bit u/z, v/z, z edges, steps `edi -= [0x2BA6A0]`, `dec bp; jne`!
    const uint32_t s = eip - 2u;
    if (s + 0xE7u >= safe_eip || mem_size < 0x373400u ||
        mem[s + 0xD8] != 0x2B || mem[s + 0xD9] != 0x3D ||
        mem[s + 0xDE] != 0x66 || mem[s + 0xDF] != 0x4D ||
        mem[s + 0xE0] != 0x0F || mem[s + 0xE1] != 0x85) {
        return out;
    }

    auto add32m = [&](uint32_t dst, uint32_t src) {
        uint32_t a, b;
        std::memcpy(&a, mem + dst, 4);
        std::memcpy(&b, mem + src, 4);
        a += b;
        std::memcpy(mem + dst, &a, 4);
    };
    auto add64m = [&](uint32_t dst, uint32_t src) {
        uint64_t a, b;
        std::memcpy(&a, mem + dst, 8);
        std::memcpy(&b, mem + src, 8);
        a += b;
        std::memcpy(mem + dst, &a, 8);
    };

    const uint8_t flags = mem[0x373325u];
    if ((flags & 0x04u) != 0u) {
        add32m(0x36EAB4u, 0x36EAD4u);
        add64m(0x36EA84u, 0x36EAC4u);
        add64m(0x36EA8Cu, 0x36EACCu);
    } else {
        add32m(0x36EA44u, 0x36EA6Cu);
        add32m(0x36EA48u, 0x36EA70u);
        if ((flags & 0x80u) != 0u) add32m(0x36EA54u, 0x36EA7Cu);
    }
    if ((flags & 0x08u) != 0u) {
        add32m(0x36EABCu, 0x36EAECu);
        add64m(0x36EA9Cu, 0x36EADCu);
        add64m(0x36EAA4u, 0x36EAE4u);
    } else {
        add32m(0x36EA4Cu, 0x36EA74u);
        add32m(0x36EA50u, 0x36EA78u);
        if ((flags & 0x80u) != 0u) add32m(0x36EA58u, 0x36EA80u);
    }

    uint32_t stride = 0;
    std::memcpy(&stride, mem + 0x2BA6A0u, 4);
    cpu.regs[7] -= stride;
    uint16_t bp = static_cast<uint16_t>((cpu.regs[5] - 1u) & 0xFFFFu);
    cpu.regs[5] = (cpu.regs[5] & 0xFFFF0000u) | bp;
    int32_t rel = 0;
    std::memcpy(&rel, mem + s + 0xE2, 4);
    out.eip = (bp != 0u) ? static_cast<uint32_t>(static_cast<int32_t>(s + 0xE6u) + rel) : (s + 0xE6u);
    out.lf_op = LF_NONE;
    if (bp == 0u) cpu.eflags |= FLAG_ZF; else cpu.eflags &= ~FLAG_ZF;
    out.hit = true;
    cpu.cycle_count += 24u;
    return out;
}

__attribute__((noinline))
FastResult FastCarEnvLightTable(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Per-Frame Car Normal/Specular Lighting Table Builder (`0x0022AB76..0x0022AC90`, ~2% Scene A & B)
    const uint32_t s = eip - 2u;
    if (s + 0x11Cu >= safe_eip || mem_size < 0x6B5000u ||
        mem[s + 2] != 0x8A || mem[s + 3] != 0x5E || mem[s + 4] != 0x01 ||
        mem[s + 5] != 0x8A || mem[s + 6] != 0x4E || mem[s + 7] != 0x02 ||
        mem[s + 0x10E] != 0x47 || mem[s + 0x10F] != 0x83 || mem[s + 0x110] != 0xC6 || mem[s + 0x111] != 0x08 ||
        mem[s + 0x112] != 0x3B || mem[s + 0x113] != 0xF5 ||
        mem[s + 0x114] != 0x0F || mem[s + 0x115] != 0x82) {
        return out;
    }

    uint32_t esi = cpu.regs[6];
    const uint32_t ebp = cpu.regs[5];
    uint32_t edi = cpu.regs[7];
    if (esi >= ebp || ebp > mem_size) return out;
    const uint32_t iters = (ebp - esi + 7u) >> 3;
    if (iters == 0u || iters > 16384u ||
        static_cast<uint64_t>(0x6A7440u) + edi + iters > mem_size ||
        static_cast<uint64_t>(0x6A6490u) + (edi + iters) * 4u > mem_size) {
        return out;
    }

    const uint8_t* __restrict dot_lut = mem + 0x675FFCu;
    const uint32_t a8 = static_cast<uint32_t>(mem[0x6B4CA8u]) << 8;
    const uint32_t a9 = static_cast<uint32_t>(mem[0x6B4CA9u]) << 8;
    const uint32_t aa = static_cast<uint32_t>(mem[0x6B4CAAu]) << 8;
    const uint32_t b5 = static_cast<uint32_t>(mem[0x6B4CB5u]) << 8;
    const uint32_t b6 = static_cast<uint32_t>(mem[0x6B4CB6u]) << 8;
    const uint32_t b7 = static_cast<uint32_t>(mem[0x6B4CB7u]) << 8;
    const uint32_t b2 = static_cast<uint32_t>(mem[0x6B4CB2u]) << 8;
    const uint32_t b3 = static_cast<uint32_t>(mem[0x6B4CB3u]) << 8;
    const uint32_t b4 = static_cast<uint32_t>(mem[0x6B4CB4u]) << 8;
    const uint32_t af = static_cast<uint32_t>(mem[0x6B4CAFu]) << 8;
    const uint32_t b0 = static_cast<uint32_t>(mem[0x6B4CB0u]) << 8;
    const uint32_t b1 = static_cast<uint32_t>(mem[0x6B4CB1u]) << 8;
    const uint8_t d8 = mem[0x6B4CD8u];
    const uint8_t d7 = mem[0x6B4CD7u];
    const uint8_t d6 = mem[0x6B4CD6u];
    uint8_t* __restrict out_diff = mem + 0x6A7440u;
    uint32_t* __restrict out_sx  = reinterpret_cast<uint32_t*>(mem + 0x6A54E0u);
    uint32_t* __restrict out_sy  = reinterpret_cast<uint32_t*>(mem + 0x6A6490u);
    const uint32_t* __restrict tbl_x = reinterpret_cast<const uint32_t*>(mem + 0x6B4158u);
    const uint32_t* __restrict tbl_y = reinterpret_cast<const uint32_t*>(mem + 0x6B4558u);

    while (esi < ebp) {
        const uint32_t nx = mem[esi];
        const uint32_t ny = mem[esi + 1u];
        const uint32_t nz = mem[esi + 2u];
        uint8_t dl = static_cast<uint8_t>(dot_lut[a8 | nx] + dot_lut[a9 | ny] + dot_lut[aa | nz]);
        const uint32_t dh = static_cast<uint32_t>(dl) << 8;
        out_diff[edi] = static_cast<uint8_t>((static_cast<int8_t>(dl) >> 4) + 8);

        uint8_t s1 = static_cast<uint8_t>(dot_lut[b5 | nx] + dot_lut[b6 | ny] + dot_lut[b7 | nz]);
        uint8_t zc = static_cast<uint8_t>((dot_lut[dh | s1] << 1) - d8);
        if (static_cast<int8_t>(zc) >= 0) {
            uint32_t neg_inf = 0xC0000000u;
            std::memcpy(out_sx + edi, &neg_inf, 4);
        } else {
            uint8_t s2 = static_cast<uint8_t>(dot_lut[b2 | nx] + dot_lut[b3 | ny] + dot_lut[b4 | nz]);
            uint8_t yc = static_cast<uint8_t>((dot_lut[dh | s2] << 1) - d7);
            mem[0x6B4958u] = yc;
            uint8_t s3 = static_cast<uint8_t>(dot_lut[af | nx] + dot_lut[b0 | ny] + dot_lut[b1 | nz]);
            uint8_t xc = static_cast<uint8_t>((dot_lut[dh | s3] << 1) - d6);
            std::memcpy(out_sx + edi, tbl_x + xc, 4);
            std::memcpy(out_sy + edi, tbl_y + yc, 4);
        }
        edi++;
        esi += 8u;
    }

    cpu.regs[0] = 0u;
    cpu.regs[6] = esi;
    cpu.regs[7] = edi;
    out.lf_a = esi;
    out.lf_b = ebp;
    out.lf_res = esi - ebp;
    out.lf_op = LF_SUB32;
    out.eip = s + 0x11Au; // right at `popal; ret`
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(iters) * 32u;
    return out;
}

__attribute__((noinline))
FastResult FastUiTranslucentSpan(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // Translucent Onboard Banner Blitter (`0x0026128A..0x0026129F`, "Riding with..." top bar, ~1.3% Scene C):
    //   AC 3C FF 75 0D 8A 1F 8A 83 [lut:4] AA E2 F0 EB 03 AA E2 EB
    const uint32_t s = eip - 1u;
    if (s + 21u >= safe_eip || cpu.df() ||
        mem[s + 5] != 0x8A || mem[s + 6] != 0x1F ||
        mem[s + 7] != 0x8A || mem[s + 8] != 0x83 ||
        mem[s + 13] != 0xAA || mem[s + 14] != 0xE2 || mem[s + 15] != 0xF0 ||
        mem[s + 16] != 0xEB || mem[s + 17] != 0x03 ||
        mem[s + 18] != 0xAA || mem[s + 19] != 0xE2 || mem[s + 20] != 0xEB) {
        return out;
    }
    uint32_t lut_disp = 0;
    std::memcpy(&lut_disp, mem + s + 9, 4);
    const uint32_t count = cpu.regs[1];
    uint32_t esi = cpu.regs[6];
    uint32_t edi = cpu.regs[7];
    const uint32_t ebx_hi = cpu.regs[3] & 0xFFFFFF00u;
    const uint32_t lut_row_off = lut_disp + ebx_hi;
    if (count == 0u || count > 2048u ||
        static_cast<uint64_t>(esi) + count > mem_size ||
        static_cast<uint64_t>(edi) + count > mem_size ||
        (edi < 0xC0000u && edi + count > 0xA0000u) ||
        static_cast<uint64_t>(lut_row_off) + 256u > mem_size) {
        return out;
    }
    const uint8_t* __restrict src = mem + esi;
    uint8_t* __restrict dst = mem + edi;
    const uint8_t* __restrict lut = mem + lut_row_off;
    uint8_t last_al = static_cast<uint8_t>(cpu.regs[0] & 0xFFu);
    uint8_t last_bl = static_cast<uint8_t>(cpu.regs[3] & 0xFFu);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t px = src[i];
        if (px == 0xFFu) {
            last_bl = dst[i];
            last_al = lut[last_bl];
            dst[i] = last_al;
        } else {
            last_al = px;
            dst[i] = px;
        }
    }
    cpu.regs[0] = (cpu.regs[0] & 0xFFFFFF00u) | last_al;
    cpu.regs[1] = 0u;
    cpu.regs[3] = ebx_hi | last_bl;
    cpu.regs[6] = esi + count;
    cpu.regs[7] = edi + count;
    out.lf_op = LF_NONE;
    out.eip = s + 21u;
    out.hit = true;
    cpu.cycle_count += static_cast<uint64_t>(count) * 6u;
    return out;
}

__attribute__((noinline))
FastResult FastProjectEdgeVertices(X86CPUState& cpu, uint32_t eip, uint32_t safe_eip) {
    FastResult out{eip, 0, 0, 0, LF_NONE, false};
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    // 3D->2D Perspective Vertex Projection (`0x00229876..0x00229928`, ~3.5-4.5% of all 3 scenes!):
    // Replaces 4x 32-bit x86 `imul` + 4x `idiv` per polygon edge with native ARM64 integer math.
    const uint32_t s = eip - 2u;
    if (s + 0xB3u >= safe_eip || mem_size < 0x2BA700u ||
        mem[s + 2] != 0x14 || mem[s + 3] != 0xFF || mem[s + 4] != 0xFF ||
        mem[s + 7] != 0x78 || mem[s + 8] != 0x50 ||
        mem[s + 9] != 0x8B || mem[s + 10] != 0x6E || mem[s + 11] != 0x08 ||
        mem[s + 0x59] != 0xF7 || mem[s + 0x5A] != 0x43 || mem[s + 0x5B] != 0x14) {
        return out;
    }
    const uint32_t esi = cpu.regs[6];
    const uint32_t ebx = cpu.regs[3];
    if (static_cast<uint64_t>(esi) + 0x18u > mem_size ||
        static_cast<uint64_t>(ebx) + 0x18u > mem_size) {
        return out;
    }
    int32_t fov_x, fov_y, cx, cy;
    std::memcpy(&fov_x, mem + 0x2BA6DCu, 4);
    std::memcpy(&fov_y, mem + 0x2BA6E0u, 4);
    std::memcpy(&cx,    mem + 0x2BA688u, 4);
    std::memcpy(&cy,    mem + 0x2BA68Cu, 4);

    auto project_v = [&](uint32_t vptr) {
        uint32_t fl;
        std::memcpy(&fl, mem + vptr + 0x14u, 4);
        if ((fl & 0x80000000u) != 0u) return;
        int32_t vx, vy, vz;
        std::memcpy(&vx, mem + vptr + 0x00u, 4);
        std::memcpy(&vy, mem + vptr + 0x04u, 4);
        std::memcpy(&vz, mem + vptr + 0x08u, 4);
        if (vz == 0) vz = 1;
        int32_t sx = static_cast<int32_t>((static_cast<int64_t>(vx) * fov_x) / vz + static_cast<int64_t>(cx));
        int32_t sy = static_cast<int32_t>(-((static_cast<int64_t>(vy) * fov_y) / vz) + static_cast<int64_t>(cy));
        std::memcpy(mem + vptr + 0x0Cu, &sx, 4);
        std::memcpy(mem + vptr + 0x10u, &sy, 4);
        fl |= 0x80000000u;
        std::memcpy(mem + vptr + 0x14u, &fl, 4);
    };
    project_v(esi);
    project_v(ebx);
    out.eip = s + 0xB2u; // 0x00229928
    out.lf_op = LF_NONE;
    out.hit = true;
    cpu.cycle_count += 36u;
    return out;
}

__attribute__((noinline))
bool FastHmiStereoMix8(X86CPUState& cpu) {
    uint8_t* const mem = cpu.mem;
    const uint32_t mem_size = cpu.mem_size;
    const uint32_t lin = cpu.seg_base[1] + cpu.eip;
    // Detect HMI/SOS runtime-assembled 115-byte stereo 8-bit PCM mixer inner loop (~8% of 26-car CPU!)
    if (lin + 115u > mem_size ||
        mem[lin + 0] != 0x8A || mem[lin + 1] != 0x04 || mem[lin + 2] != 0x0E ||
        mem[lin + 3] != 0x64 || mem[lin + 4] != 0x66 || mem[lin + 5] != 0x03 || mem[lin + 6] != 0x2D ||
        mem[lin + 11] != 0x64 || mem[lin + 12] != 0x13 || mem[lin + 13] != 0x0D ||
        mem[lin + 18] != 0x34 || mem[lin + 19] != 0x80 ||
        mem[lin + 20] != 0x64 || mem[lin + 21] != 0xF6 || mem[lin + 22] != 0x2D ||
        mem[lin + 27] != 0xC1 || mem[lin + 28] != 0xE8 || mem[lin + 29] != 0x07 ||
        mem[lin + 30] != 0x26 || mem[lin + 31] != 0x8A || mem[lin + 32] != 0x27 ||
        mem[lin + 58] != 0x8A || mem[lin + 59] != 0x04 || mem[lin + 60] != 0x0E ||
        mem[lin + 63] != 0x64 || mem[lin + 64] != 0xF6 || mem[lin + 65] != 0x2D ||
        mem[lin + 101] != 0x64 || mem[lin + 102] != 0x83 || mem[lin + 103] != 0x2D ||
        mem[lin + 108] != 0x01 || mem[lin + 109] != 0x0F || mem[lin + 110] != 0x85 ||
        mem[lin + 111] != 0x8D || mem[lin + 112] != 0xFF || mem[lin + 113] != 0xFF || mem[lin + 114] != 0xFF) {
        return false;
    }
    uint32_t off_frac, off_int, off_volL, off_volR, off_cnt;
    std::memcpy(&off_frac, mem + lin + 7, 4);
    std::memcpy(&off_int,  mem + lin + 14, 4);
    std::memcpy(&off_volL, mem + lin + 23, 4);
    std::memcpy(&off_volR, mem + lin + 66, 4);
    std::memcpy(&off_cnt,  mem + lin + 104, 4);

    const uint32_t es_base = cpu.seg_base[0];
    const uint32_t ds_base = cpu.seg_base[3];
    const uint32_t fs_base = cpu.seg_base[4];
    if (static_cast<uint64_t>(fs_base) + off_frac + 2u > mem_size ||
        static_cast<uint64_t>(fs_base) + off_int + 4u > mem_size ||
        static_cast<uint64_t>(fs_base) + off_volL >= mem_size ||
        static_cast<uint64_t>(fs_base) + off_volR >= mem_size ||
        static_cast<uint64_t>(fs_base) + off_cnt + 4u > mem_size) {
        return false;
    }

    uint32_t cnt = 0;
    std::memcpy(&cnt, mem + fs_base + off_cnt, 4);
    if (cnt == 0u || cnt > 65536u) return false;

    uint16_t frac_step = 0;
    uint32_t int_step = 0;
    std::memcpy(&frac_step, mem + fs_base + off_frac, 2);
    std::memcpy(&int_step,  mem + fs_base + off_int, 4);
    const int8_t vol_l = static_cast<int8_t>(mem[fs_base + off_volL]);
    const int8_t vol_r = static_cast<int8_t>(mem[fs_base + off_volR]);

    uint32_t eax = cpu.regs[0];
    uint32_t ecx = cpu.regs[1];
    uint32_t ebp = cpu.regs[5];
    const uint32_t esi = cpu.regs[6];
    uint32_t edi = cpu.regs[7];

    // Bounds check destination DMA buffer (2 bytes per stereo sample)
    if (static_cast<uint64_t>(es_base) + edi + static_cast<uint64_t>(cnt) * 2u > mem_size) return false;
    // Quick source bounds check for monotonic forward steps
    uint64_t max_ecx = static_cast<uint64_t>(ecx) + static_cast<uint64_t>(cnt) * (static_cast<uint64_t>(int_step) + 1u);
    if (static_cast<uint64_t>(ds_base) + esi + max_ecx >= mem_size) return false;

    const uint8_t* __restrict src = mem + ds_base + esi;
    uint8_t* __restrict dst = mem + es_base + edi;

    auto mix_ch = [&](uint8_t raw_s, int8_t vol, uint8_t& out_b) {
        int8_t s = static_cast<int8_t>(raw_s ^ 0x80u);
        int16_t prod = static_cast<int16_t>(s) * static_cast<int16_t>(vol);
        eax = (eax & 0xFFFF0000u) | static_cast<uint16_t>(prod);
        eax >>= 7;
        uint8_t al = static_cast<uint8_t>(eax & 0xFFu);
        uint8_t ah = static_cast<uint8_t>(out_b ^ 0x80u);
        uint8_t sum = static_cast<uint8_t>(al + ah);
        bool ovf = (((al ^ sum) & (ah ^ sum)) & 0x80u) != 0u;
        if (ovf) {
            al = (static_cast<int8_t>(sum) < 0) ? 0x7Fu : 0x00u;
        } else {
            al = sum;
        }
        out_b = static_cast<uint8_t>(al ^ 0x80u);
        eax = (eax & 0xFFFF0000u) | (static_cast<uint32_t>(ah) << 8) | out_b;
    };

    for (uint32_t i = 0; i < cnt; ++i) {
        uint8_t s_l = src[ecx];
        uint32_t bp_sum = (ebp & 0xFFFFu) + static_cast<uint32_t>(frac_step);
        uint32_t cf = (bp_sum >> 16) & 1u;
        ebp = (ebp & 0xFFFF0000u) | (bp_sum & 0xFFFFu);
        ecx = ecx + int_step + cf;
        mix_ch(s_l, vol_l, dst[0]);
        uint8_t s_r = src[ecx];
        mix_ch(s_r, vol_r, dst[1]);
        dst += 2;
    }

    uint32_t zero = 0u;
    std::memcpy(mem + fs_base + off_cnt, &zero, 4);
    cpu.regs[0] = eax;
    cpu.regs[1] = ecx;
    cpu.regs[5] = ebp;
    cpu.regs[7] = edi + cnt * 2u;
    // Flags after final `sub dword fs:[off_cnt], 1` yielding 0 (ZF=1, PF=1, CF=SF=OF=AF=0)
    cpu.eflags = (cpu.eflags & ~kArithFlagsMask) | FLAG_ZF | FLAG_PF;
    cpu.eip += 115u;
    cpu.cycle_count += static_cast<uint64_t>(cnt) * 32u;
    return true;
}

} // namespace

bool RecompRuntime::RunFastFlat32(uint32_t max_steps) {

    uint8_t* const mem = cpu_.mem;
    const uint32_t mem_size = cpu_.mem_size;
    if (__builtin_expect(!mem || mem_size <= 32u || cpu_.halted, 0)) {
        cpu_.halted = true;
        return false;
    }
    const uint32_t safe_eip = mem_size - 16u;
    uint32_t* const regs = cpu_.regs;
    uint32_t eip = cpu_.eip;

    uint8_t lf_op = LF_NONE;
    uint32_t lf_res = 0;
    uint32_t lf_a = 0;
    uint32_t lf_b = 0;

    auto materialize_flags = [&]() {
        if (lf_op == LF_NONE) return;
        uint32_t f = cpu_.eflags;
        switch (lf_op) {
            case LF_ADD32: {
                f &= ~kArithFlagsMask;
                if (lf_res < lf_a) f |= FLAG_CF;
                if (lf_res == 0) f |= FLAG_ZF;
                if (lf_res & 0x80000000u) f |= FLAG_SF;
                if (kParityEven[lf_res & 0xFFu]) f |= FLAG_PF;
                if ((lf_a ^ lf_b ^ lf_res) & 0x10u) f |= FLAG_AF;
                if (((lf_a ^ lf_res) & (lf_b ^ lf_res)) & 0x80000000u) f |= FLAG_OF;
                break;
            }
            case LF_ADD8: {
                f &= ~kArithFlagsMask;
                uint32_t ua = lf_a & 0xFFu, ub = lf_b & 0xFFu, r = lf_res & 0xFFu;
                if (ua + ub > 0xFFu) f |= FLAG_CF;
                if (r == 0) f |= FLAG_ZF;
                if (r & 0x80u) f |= FLAG_SF;
                if (kParityEven[r]) f |= FLAG_PF;
                if ((ua ^ ub ^ r) & 0x10u) f |= FLAG_AF;
                if (((ua ^ r) & (ub ^ r)) & 0x80u) f |= FLAG_OF;
                break;
            }
            case LF_SUB32: {
                f &= ~kArithFlagsMask;
                if (lf_a < lf_b) f |= FLAG_CF;
                if (lf_res == 0) f |= FLAG_ZF;
                if (lf_res & 0x80000000u) f |= FLAG_SF;
                if (kParityEven[lf_res & 0xFFu]) f |= FLAG_PF;
                if ((lf_a ^ lf_b ^ lf_res) & 0x10u) f |= FLAG_AF;
                if (((lf_a ^ lf_b) & (lf_a ^ lf_res)) & 0x80000000u) f |= FLAG_OF;
                break;
            }
            case LF_SUB8: {
                f &= ~kArithFlagsMask;
                uint32_t ua = lf_a & 0xFFu, ub = lf_b & 0xFFu, r = lf_res & 0xFFu;
                if (ua < ub) f |= FLAG_CF;
                if (r == 0) f |= FLAG_ZF;
                if (r & 0x80u) f |= FLAG_SF;
                if (kParityEven[r]) f |= FLAG_PF;
                if ((ua ^ ub ^ r) & 0x10u) f |= FLAG_AF;
                if (((ua ^ ub) & (ua ^ r)) & 0x80u) f |= FLAG_OF;
                break;
            }
            case LF_INC32: {
                f &= ~(FLAG_OF | FLAG_ZF | FLAG_SF | FLAG_PF | FLAG_AF);
                if (lf_res == 0) f |= FLAG_ZF;
                if (lf_res & 0x80000000u) f |= FLAG_SF;
                if (kParityEven[lf_res & 0xFFu]) f |= FLAG_PF;
                if ((lf_a ^ 1u ^ lf_res) & 0x10u) f |= FLAG_AF;
                if (lf_res == 0x80000000u) f |= FLAG_OF;
                break;
            }
            case LF_DEC32: {
                f &= ~(FLAG_OF | FLAG_ZF | FLAG_SF | FLAG_PF | FLAG_AF);
                if (lf_res == 0) f |= FLAG_ZF;
                if (lf_res & 0x80000000u) f |= FLAG_SF;
                if (kParityEven[lf_res & 0xFFu]) f |= FLAG_PF;
                if ((lf_a ^ 1u ^ lf_res) & 0x10u) f |= FLAG_AF;
                if (lf_a == 0x80000000u) f |= FLAG_OF;
                break;
            }
            case LF_LOGIC32: {
                f &= ~kLogicFlagsMask;
                if (lf_res == 0) f |= FLAG_ZF;
                if (lf_res & 0x80000000u) f |= FLAG_SF;
                if (kParityEven[lf_res & 0xFFu]) f |= FLAG_PF;
                break;
            }
            case LF_LOGIC8: {
                f &= ~kLogicFlagsMask;
                uint32_t r = lf_res & 0xFFu;
                if (r == 0) f |= FLAG_ZF;
                if (r & 0x80u) f |= FLAG_SF;
                if (kParityEven[r]) f |= FLAG_PF;
                break;
            }
            default:
                break;
        }
        cpu_.eflags = f;
        lf_op = LF_NONE;
    };

    auto sync_cf_only = [&]() {
        switch (lf_op) {
            case LF_NONE:
            case LF_INC32:
            case LF_DEC32:
                return;
            case LF_LOGIC32:
            case LF_LOGIC8:
                cpu_.eflags &= ~FLAG_CF;
                return;
            case LF_ADD32:
                if (lf_res < lf_a) cpu_.eflags |= FLAG_CF;
                else cpu_.eflags &= ~FLAG_CF;
                return;
            case LF_SUB32:
                if (lf_a < lf_b) cpu_.eflags |= FLAG_CF;
                else cpu_.eflags &= ~FLAG_CF;
                return;
            case LF_ADD8:
                if ((lf_a & 0xFFu) + (lf_b & 0xFFu) > 0xFFu) cpu_.eflags |= FLAG_CF;
                else cpu_.eflags &= ~FLAG_CF;
                return;
            case LF_SUB8:
                if ((lf_a & 0xFFu) < (lf_b & 0xFFu)) cpu_.eflags |= FLAG_CF;
                else cpu_.eflags &= ~FLAG_CF;
                return;
        }
    };

    auto eval_cond_fast = [&](uint8_t cc) -> bool {
        if (lf_op != LF_NONE) {
            if (cc == 0x4) return lf_res == 0;
            if (cc == 0x5) return lf_res != 0;
            if (lf_op == LF_SUB32) {
                switch (cc) {
                    case 0x2: return lf_a < lf_b;
                    case 0x3: return lf_a >= lf_b;
                    case 0x6: return lf_a <= lf_b;
                    case 0x7: return lf_a > lf_b;
                    case 0x8: return (lf_res & 0x80000000u) != 0;
                    case 0x9: return (lf_res & 0x80000000u) == 0;
                    case 0xC: return static_cast<int32_t>(lf_a) < static_cast<int32_t>(lf_b);
                    case 0xD: return static_cast<int32_t>(lf_a) >= static_cast<int32_t>(lf_b);
                    case 0xE: return static_cast<int32_t>(lf_a) <= static_cast<int32_t>(lf_b);
                    case 0xF: return static_cast<int32_t>(lf_a) > static_cast<int32_t>(lf_b);
                    default: break;
                }
            } else if (lf_op == LF_SUB8) {
                uint8_t ua = static_cast<uint8_t>(lf_a), ub = static_cast<uint8_t>(lf_b);
                switch (cc) {
                    case 0x2: return ua < ub;
                    case 0x3: return ua >= ub;
                    case 0x6: return ua <= ub;
                    case 0x7: return ua > ub;
                    case 0x8: return (lf_res & 0x80u) != 0;
                    case 0x9: return (lf_res & 0x80u) == 0;
                    case 0xC: return static_cast<int8_t>(ua) < static_cast<int8_t>(ub);
                    case 0xD: return static_cast<int8_t>(ua) >= static_cast<int8_t>(ub);
                    case 0xE: return static_cast<int8_t>(ua) <= static_cast<int8_t>(ub);
                    case 0xF: return static_cast<int8_t>(ua) > static_cast<int8_t>(ub);
                    default: break;
                }
            } else if (lf_op == LF_LOGIC32) {
                switch (cc) {
                    case 0x2: return false;
                    case 0x3: return true;
                    case 0x6: return lf_res == 0;
                    case 0x7: return lf_res != 0;
                    case 0x8: return (lf_res & 0x80000000u) != 0;
                    case 0x9: return (lf_res & 0x80000000u) == 0;
                    case 0xC: return static_cast<int32_t>(lf_res) < 0;
                    case 0xD: return static_cast<int32_t>(lf_res) >= 0;
                    case 0xE: return static_cast<int32_t>(lf_res) <= 0;
                    case 0xF: return static_cast<int32_t>(lf_res) > 0;
                    default: break;
                }
            } else if (lf_op == LF_LOGIC8) {
                int8_t sr = static_cast<int8_t>(lf_res & 0xFFu);
                switch (cc) {
                    case 0x2: return false;
                    case 0x3: return true;
                    case 0x6: return sr == 0;
                    case 0x7: return sr != 0;
                    case 0x8: return sr < 0;
                    case 0x9: return sr >= 0;
                    case 0xC: return sr < 0;
                    case 0xD: return sr >= 0;
                    case 0xE: return sr <= 0;
                    case 0xF: return sr > 0;
                    default: break;
                }
            } else if (cc == 0x8) {
                if (lf_op == LF_ADD8) return (lf_res & 0x80u) != 0;
                return (lf_res & 0x80000000u) != 0;
            } else if (cc == 0x9) {
                if (lf_op == LF_ADD8) return (lf_res & 0x80u) == 0;
                return (lf_res & 0x80000000u) == 0;
            }
            materialize_flags();
        }
        return EvalCond(cpu_, cc);
    };

    auto rd32 = [&](uint32_t addr) -> uint32_t {
        if (__builtin_expect(addr + 4u <= mem_size, 1)) {
            uint32_t v;
            std::memcpy(&v, mem + addr, 4);
            return v;
        }
        return cpu_.read32(addr);
    };
    auto rd16 = [&](uint32_t addr) -> uint16_t {
        if (__builtin_expect(addr + 2u <= mem_size, 1)) {
            uint16_t v;
            std::memcpy(&v, mem + addr, 2);
            return v;
        }
        return cpu_.read16(addr);
    };
    auto rd8 = [&](uint32_t addr) -> uint8_t {
        if (__builtin_expect(addr < mem_size, 1)) return mem[addr];
        return cpu_.read8(addr);
    };
    auto wr32 = [&](uint32_t addr, uint32_t v) {
        if (__builtin_expect(addr + 4u <= mem_size && (addr - 0xA0000u) >= 0x20000u, 1)) {
            std::memcpy(mem + addr, &v, 4);
        } else {
            cpu_.write32(addr, v);
        }
    };
    auto wr16 = [&](uint32_t addr, uint16_t v) {
        if (__builtin_expect(addr + 2u <= mem_size && (addr - 0xA0000u) >= 0x20000u, 1)) {
            std::memcpy(mem + addr, &v, 2);
        } else {
            cpu_.write16(addr, v);
        }
    };
    auto wr8 = [&](uint32_t addr, uint8_t v) {
        if (__builtin_expect(addr < mem_size && (addr - 0xA0000u) >= 0x20000u, 1)) {
            mem[addr] = v;
        } else {
            cpu_.write8(addr, v);
        }
    };
    auto f32 = [&]() -> uint32_t {
        uint32_t v;
        std::memcpy(&v, mem + eip, 4);
        eip += 4;
        return v;
    };
    auto f16 = [&]() -> uint16_t {
        uint16_t v;
        std::memcpy(&v, mem + eip, 2);
        eip += 2;
        return v;
    };
    auto get_r8 = [&](uint8_t idx) -> uint8_t {
        if (idx < 4) return static_cast<uint8_t>(regs[idx] & 0xFFu);
        return static_cast<uint8_t>((regs[idx - 4] >> 8) & 0xFFu);
    };
    auto set_r8 = [&](uint8_t idx, uint8_t v) {
        if (idx < 4) regs[idx] = (regs[idx] & 0xFFFFFF00u) | v;
        else regs[idx - 4] = (regs[idx - 4] & 0xFFFF00FFu) | (static_cast<uint32_t>(v) << 8);
    };
    auto decode_ea32 = [&](uint8_t mrm) -> uint32_t {
        uint8_t mod = mrm >> 6;
        uint8_t rm = mrm & 7;
        uint32_t addr = 0;
        if (rm == 4) {
            uint8_t sib = mem[eip++];
            uint8_t scale = (sib >> 6) & 3;
            uint8_t index = (sib >> 3) & 7;
            uint8_t base = sib & 7;
            if (base == 5 && mod == 0) {
                addr = f32();
            } else {
                addr = regs[base];
            }
            if (index != 4) addr += regs[index] << scale;
        } else if (mod == 0 && rm == 5) {
            return f32();
        } else {
            addr = regs[rm];
        }
        if (mod == 1) addr += static_cast<int32_t>(static_cast<int8_t>(mem[eip++]));
        else if (mod == 2) addr += f32();
        return addr;
    };

    static const void* const kDispatch[256] = {
        // 0x00..0x0F
        &&L_alu8,  &&L_alu32, &&L_alu8,  &&L_alu32, &&L_alu8i, &&L_alu32i, &&L_slow, &&L_slow,
        &&L_alu8,  &&L_alu32, &&L_alu8,  &&L_alu32, &&L_alu8i, &&L_alu32i, &&L_slow, &&L_0F,
        // 0x10..0x1F (ADC/SBB fast path)
        &&L_adcsbb8, &&L_adcsbb32, &&L_adcsbb8, &&L_adcsbb32, &&L_adcsbb8i, &&L_adcsbb32i, &&L_slow, &&L_slow,
        &&L_adcsbb8, &&L_adcsbb32, &&L_adcsbb8, &&L_adcsbb32, &&L_adcsbb8i, &&L_adcsbb32i, &&L_slow, &&L_slow,
        // 0x20..0x2F (AND/SUB)
        &&L_alu8,  &&L_alu32, &&L_alu8,  &&L_alu32, &&L_alu8i, &&L_alu32i, &&L_slow, &&L_slow,
        &&L_alu8,  &&L_alu32, &&L_alu8,  &&L_alu32, &&L_alu8i, &&L_alu32i, &&L_slow, &&L_slow,
        // 0x30..0x3F (XOR/CMP)
        &&L_alu8,  &&L_alu32, &&L_alu8,  &&L_alu32, &&L_alu8i, &&L_alu32i, &&L_slow, &&L_slow,
        &&L_alu8,  &&L_alu32, &&L_alu8,  &&L_alu32, &&L_alu8i, &&L_alu32i, &&L_slow, &&L_slow,
        // 0x40..0x4F (INC/DEC r32)
        &&L_inc32, &&L_inc32, &&L_inc32, &&L_inc32, &&L_inc32, &&L_inc32,  &&L_inc32, &&L_inc32,
        &&L_dec32, &&L_dec32, &&L_dec32, &&L_dec32, &&L_dec32, &&L_dec32,  &&L_dec32, &&L_dec32,
        // 0x50..0x5F (PUSH/POP r32)
        &&L_push32,&&L_push32,&&L_push32,&&L_push32,&&L_push32,&&L_push32, &&L_push32,&&L_push32,
        &&L_pop32, &&L_pop32, &&L_pop32, &&L_pop32, &&L_pop32, &&L_pop32,  &&L_pop32, &&L_pop32,
        // 0x60..0x6F
        &&L_60,    &&L_61,    &&L_slow,  &&L_slow,  &&L_slow,  &&L_slow,   &&L_66,    &&L_slow,
        &&L_68,    &&L_69,    &&L_6A,    &&L_6B,    &&L_slow,  &&L_slow,   &&L_slow,  &&L_slow,
        // 0x70..0x7F (Jcc short)
        &&L_jcc8,  &&L_jcc8,  &&L_jcc8,  &&L_jcc8,  &&L_jcc8,  &&L_jcc8,   &&L_jcc8,  &&L_jcc8,
        &&L_jcc8,  &&L_jcc8,  &&L_jcc8,  &&L_jcc8,  &&L_jcc8,  &&L_jcc8,   &&L_jcc8,  &&L_jcc8,
        // 0x80..0x8F
        &&L_80,    &&L_81,    &&L_80,    &&L_83,    &&L_84,    &&L_85,     &&L_86,    &&L_87,
        &&L_88,    &&L_89,    &&L_8A,    &&L_8B,    &&L_slow,  &&L_8D,     &&L_slow,  &&L_8F,
        // 0x90..0x9F
        &&L_90,    &&L_xchg32,&&L_xchg32,&&L_xchg32,&&L_xchg32,&&L_xchg32, &&L_xchg32,&&L_xchg32,
        &&L_98,    &&L_99,    &&L_slow,  &&L_90,    &&L_9C,    &&L_9D,     &&L_slow,  &&L_slow,
        // 0xA0..0xAF
        &&L_A0,    &&L_A1,    &&L_A2,    &&L_A3,    &&L_A4,    &&L_A5,     &&L_slow,  &&L_slow,
        &&L_A8,    &&L_A9,    &&L_AA,    &&L_AB,    &&L_AC,    &&L_AD,     &&L_slow,  &&L_slow,
        // 0xB0..0xBF
        &&L_mov8i, &&L_mov8i, &&L_mov8i, &&L_mov8i, &&L_mov8i, &&L_mov8i,  &&L_mov8i, &&L_mov8i,
        &&L_mov32i,&&L_mov32i,&&L_mov32i,&&L_mov32i,&&L_mov32i,&&L_mov32i, &&L_mov32i,&&L_mov32i,
        // 0xC0..0xCF
        &&L_sh8,   &&L_sh32,  &&L_C2,    &&L_C3,    &&L_slow,  &&L_slow,   &&L_C6,    &&L_C7,
        &&L_slow,  &&L_C9,    &&L_slow,  &&L_slow,  &&L_slow,  &&L_slow,   &&L_slow,  &&L_slow,
        // 0xD0..0xDF
        &&L_sh8,   &&L_sh32,  &&L_sh8,   &&L_sh32,  &&L_slow,  &&L_slow,   &&L_slow,  &&L_slow,
        &&L_slow,  &&L_slow,  &&L_slow,  &&L_slow,  &&L_slow,  &&L_slow,   &&L_slow,  &&L_slow,
        // 0xE0..0xEF
        &&L_slow,  &&L_slow,  &&L_E2,    &&L_slow,  &&L_E4,    &&L_slow,   &&L_E6,    &&L_slow,
        &&L_E8,    &&L_E9,    &&L_slow,  &&L_EB,    &&L_EC,    &&L_slow,   &&L_EE,    &&L_slow,
        // 0xF0..0xFF
        &&L_slow,  &&L_slow,  &&L_slow,  &&L_F3,    &&L_slow,  &&L_slow,   &&L_F6,    &&L_F7,
        &&L_F8,    &&L_F9,    &&L_slow,  &&L_slow,  &&L_FC,    &&L_FD,     &&L_FE,    &&L_FF,
    };

    uint32_t remaining = max_steps;
    uint32_t batch_size = 0;
    uint32_t tick_rem = 0;
    uint8_t op = 0;
    bool in_poly_scan = false;

#define DISPATCH_NEXT()                                        \
    do {                                                       \
        if (__builtin_expect(--tick_rem == 0, 0)) goto L_tick; \
        op = mem[eip++];                                       \
        goto *kDispatch[op];                                   \
    } while (0)

#define CHECK_EIP_AND_NEXT()                                   \
    do {                                                       \
        if (__builtin_expect(eip >= safe_eip, 0)) {            \
            --tick_rem;                                        \
            goto L_tick;                                       \
        }                                                      \
        DISPATCH_NEXT();                                       \
    } while (0)

L_start_batch:
    if (remaining == 0 || cpu_.halted) goto L_exit;
    // If any flat segment base is non-zero (e.g. HMI driver CS=0110) or near memory end, run StepOne() until flat
    if (__builtin_expect((cpu_.seg_base[0] | cpu_.seg_base[1] | cpu_.seg_base[2] | cpu_.seg_base[3]) != 0 ||
                         eip >= safe_eip, 0)) {
        materialize_flags();
        cpu_.eip = eip;
        uint32_t run_n = std::min<uint32_t>(remaining, 4096u);
        uint32_t done = 0;
        while (done < run_n && !cpu_.halted) {
            if (__builtin_expect(cpu_.seg_base[1] != 0 &&
                                 cpu_.seg_base[1] + cpu_.eip + 115u <= mem_size &&
                                 mem[cpu_.seg_base[1] + cpu_.eip] == 0x8A &&
                                 mem[cpu_.seg_base[1] + cpu_.eip + 3] == 0x64 &&
                                 mem[cpu_.seg_base[1] + cpu_.eip + 4] == 0x66, 0)) {
                if (FastHmiStereoMix8(cpu_)) {
                    done++;
                    continue;
                }
            }
            if (!StepOne()) return false;
            done++;
            if ((cpu_.seg_base[0] | cpu_.seg_base[1] | cpu_.seg_base[2] | cpu_.seg_base[3]) == 0 &&
                cpu_.eip < safe_eip) {
                break;
            }
        }
        remaining -= done;
        eip = cpu_.eip;
        if (done == 4096u && cpu_.hal && !cpu_.halted) {
            cpu_.hal->OnStepTick(cpu_);
            eip = cpu_.eip;
        }
        goto L_start_batch;
    }

    batch_size = std::min<uint32_t>(remaining, 4096u);
    tick_rem = batch_size + 1u;
    DISPATCH_NEXT();

L_tick: {
    if (__builtin_expect(parallel_raster_.has_pending_batch(), 0)) {
        parallel_raster_.FlushBatch(mem, mem_size);
    }
    uint32_t executed = batch_size - tick_rem;
    cpu_.cycle_count += executed;
    remaining -= executed;
    cpu_.eip = eip;
    materialize_flags();
    if (tick_rem == 0 && cpu_.hal && !cpu_.halted) {
        cpu_.hal->OnStepTick(cpu_);
        eip = cpu_.eip;
    }
    goto L_start_batch;
}

L_slow: {
    if (__builtin_expect(parallel_raster_.has_pending_batch(), 0)) {
        parallel_raster_.FlushBatch(mem, mem_size);
        in_poly_scan = false;
    }
    if (__builtin_expect(mirror_cache_.capture_pending == 2 && op == 0x8F &&
                         mem[eip] == 0x05 && mem[eip + 1] == 0xB8 && mem[eip + 2] == 0x70 &&
                         mem[eip + 3] == 0x36 && mem[eip + 4] == 0x00, 0)) {
        SaveMirrorRect(cpu_, 1, mirror_cache_);
        mirror_cache_.capture_pending = 0;
    }
    uint32_t fast_done = batch_size - tick_rem;
    cpu_.cycle_count += fast_done; // StepOne adds +1 for the current instruction
    uint32_t total_done = fast_done + 1u;
    remaining = (remaining > total_done) ? (remaining - total_done) : 0u;
    uint32_t left_in_batch = (tick_rem > 0u) ? (tick_rem - 1u) : 0u;
    cpu_.eip = eip - 1u;
    materialize_flags();
    if (!StepOne()) return false;
    eip = cpu_.eip;
    if (__builtin_expect(cpu_.halted || remaining == 0u, 0)) goto L_exit;
    if (__builtin_expect(left_in_batch == 0u, 0)) {
        if (cpu_.hal) {
            cpu_.hal->OnStepTick(cpu_);
            eip = cpu_.eip;
        }
        goto L_start_batch;
    }
    if (__builtin_expect((cpu_.seg_base[0] | cpu_.seg_base[1] | cpu_.seg_base[2] | cpu_.seg_base[3]) != 0 ||
                         eip >= safe_eip, 0)) {
        goto L_start_batch;
    }
    batch_size = left_in_batch;
    tick_rem = left_in_batch;
    op = mem[eip++];
    goto *kDispatch[op];
}

L_90:
    DISPATCH_NEXT();

L_inc32: {
    if (__builtin_expect(op == 0x47, 0)) {
        uint8_t m0 = mem[eip];
        if (m0 == 0x8A) {
            uint8_t m1 = mem[eip + 1];
            if (m1 == 0x6C) {
                FastResult fr = FastBlitZTestedSpan(cpu_, eip, safe_eip, 0x47, in_poly_scan ? &parallel_raster_ : nullptr);
                if (fr.hit) { eip = fr.eip; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
            } else if (m1 == 0x2C || m1 == 0x0C || m1 == 0x14) {
                if (parallel_raster_.has_pending_batch()) { parallel_raster_.FlushBatch(mem, mem_size); in_poly_scan = false; }
                FastResult fr = FastSmokeTranslucentSpan(cpu_, eip, safe_eip, mirror_cache_);
                if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
            }
        } else if (m0 == 0x03 && mem[eip + 1] == 0xC1 && mem[eip + 2] == 0x12) {
            FastResult fr = FastAffineBgSkySpan(cpu_, eip, safe_eip, in_poly_scan ? &parallel_raster_ : nullptr);
            if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        }
    } else if (__builtin_expect(op == 0x40 && mem[eip] == 0x03 && mem[eip + 1] == 0xFA, 0)) {
        FastResult fr = FastEdgeDdaFill(cpu_, eip, safe_eip, 0x40);
        if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    sync_cf_only();
    int r = op & 7;
    lf_a = regs[r];
    lf_res = lf_a + 1u;
    regs[r] = lf_res;
    lf_op = LF_INC32;
    DISPATCH_NEXT();
}

L_dec32: {
    if (__builtin_expect(op == 0x4F, 0)) {
        uint8_t m0 = mem[eip];
        if (m0 == 0x8A && mem[eip + 1] == 0x6C) {
            FastResult fr = FastBlitZTestedSpan(cpu_, eip, safe_eip, 0x4F, in_poly_scan ? &parallel_raster_ : nullptr);
            if (fr.hit) { eip = fr.eip; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        } else if (m0 == 0xAC && mem[eip + 1] == 0x88) {
            if (parallel_raster_.has_pending_batch()) { parallel_raster_.FlushBatch(mem, mem_size); in_poly_scan = false; }
            FastResult fr = FastReverseMirrorCopy(cpu_, eip, safe_eip);
            if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        }
    } else if (__builtin_expect((op == 0x48 && mem[eip] == 0x03 && mem[eip + 1] == 0xFA) ||
                                (op == 0x4D && mem[eip] == 0x66 && mem[eip + 1] == 0x89), 0)) {
        FastResult fr = FastEdgeDdaFill(cpu_, eip, safe_eip, op);
        if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    sync_cf_only();
    int r = op & 7;
    lf_a = regs[r];
    lf_res = lf_a - 1u;
    regs[r] = lf_res;
    lf_op = LF_DEC32;
    DISPATCH_NEXT();
}

L_push32: {
    uint32_t sp = regs[4] - 4u;
    regs[4] = sp;
    wr32(sp, regs[op & 7]);
    DISPATCH_NEXT();
}

L_pop32: {
    if (__builtin_expect(op == 0x5B && mem[eip] == 0x4F, 0)) {
        uint8_t m1 = mem[eip + 1];
        if (m1 == 0x66 && mem[eip + 2] == 0x8B && mem[eip + 3] == 0x14 && mem[eip + 4] == 0x5D) {
            FastResult fr = FastSpecularPopBlit(cpu_, eip, safe_eip, in_poly_scan ? &parallel_raster_ : nullptr);
            if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        } else if (m1 == 0x0B && mem[eip + 2] == 0xDB && mem[eip + 3] == 0x0F && mem[eip + 4] == 0x84 && mem[eip + 5] == 0xA2) {
            if (parallel_raster_.has_pending_batch()) { parallel_raster_.FlushBatch(mem, mem_size); in_poly_scan = false; }
            FastResult fr = FastCarSpecularDecalLoop(cpu_, eip, safe_eip);
            if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        }
    }
    uint32_t sp = regs[4];
    regs[4] = sp + 4u;
    regs[op & 7] = rd32(sp);
    DISPATCH_NEXT();
}

L_68: {
    uint32_t imm = f32();
    uint32_t sp = regs[4] - 4u;
    regs[4] = sp;
    wr32(sp, imm);
    DISPATCH_NEXT();
}

L_6A: {
    uint32_t imm = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(mem[eip++])));
    uint32_t sp = regs[4] - 4u;
    regs[4] = sp;
    wr32(sp, imm);
    DISPATCH_NEXT();
}

L_mov8i:
    set_r8(op & 7, mem[eip++]);
    DISPATCH_NEXT();

L_mov32i:
    regs[op & 7] = f32();
    DISPATCH_NEXT();

L_88: { // MOV r/m8, r8
    uint8_t mrm = mem[eip++];
    uint8_t val = get_r8((mrm >> 3) & 7);
    if ((mrm >> 6) == 3) set_r8(mrm & 7, val);
    else wr8(decode_ea32(mrm), val);
    DISPATCH_NEXT();
}

L_89: { // MOV r/m32, r32
    uint8_t mrm = mem[eip++];
    uint32_t val = regs[(mrm >> 3) & 7];
    if ((mrm >> 6) == 3) regs[mrm & 7] = val;
    else wr32(decode_ea32(mrm), val);
    DISPATCH_NEXT();
}

L_8A: { // MOV r8, r/m8 (+ exact fusion for 15-byte LUT scanline loop & 18-byte color-remap loop)
    uint8_t mrm = mem[eip++];
    if (__builtin_expect(mrm == 0x06 && mem[eip] == 0x8A && mem[eip + 1] == 0x5E && mem[eip + 2] == 0x01, 0)) {
        FastResult fr = FastCarEnvLightTable(cpu_, eip, safe_eip);
        if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    if (__builtin_expect(mrm == 0x06 && eip + 16u < safe_eip && mem[eip] == 0x46, 0)) {
        // Pattern 1 (15 bytes): mov al,[esi]; inc esi; mov al,[eax+disp32]; mov [edi],al; inc edi; dec ecx; jnz -15
        if (mem[eip + 1] == 0x8A && mem[eip + 2] == 0x80 &&
            mem[eip + 7] == 0x88 && mem[eip + 8] == 0x07 && mem[eip + 9] == 0x47 &&
            mem[eip + 10] == 0x49 && mem[eip + 11] == 0x75 && mem[eip + 12] == 0xF1) {
            uint32_t disp;
            std::memcpy(&disp, mem + eip + 3, 4);
            uint32_t lut_base = (regs[0] & 0xFFFFFF00u) + disp;
            uint32_t n = regs[1];
            uint32_t s = regs[6];
            uint32_t d = regs[7];
            if (n > 0 && n <= 65536u && lut_base + 256u <= mem_size &&
                s + n <= mem_size && d + n <= mem_size &&
                (d + n <= lut_base || lut_base + 256u <= d)) {
                const uint8_t* __restrict lut = mem + lut_base;
                const uint8_t* __restrict sp = mem + s;
                uint8_t* __restrict dp = mem + d;
                uint32_t k = 0;
                for (; k + 4u <= n; k += 4u) {
                    dp[k + 0] = lut[sp[k + 0]];
                    dp[k + 1] = lut[sp[k + 1]];
                    dp[k + 2] = lut[sp[k + 2]];
                    dp[k + 3] = lut[sp[k + 3]];
                }
                for (; k < n; ++k) {
                    dp[k] = lut[sp[k]];
                }
                uint8_t last_al = dp[n - 1u];
                if (cpu_.hal && d < 0xC0000u && d + n > 0xA0000u) {
                    uint32_t vs = std::max<uint32_t>(d, 0xA0000u);
                    uint32_t ve = std::min<uint32_t>(d + n, 0xC0000u);
                    cpu_.hal->OnVideoMemoryWrite(vs, ve - vs);
                }
                sync_cf_only();
                regs[0] = (regs[0] & 0xFFFFFF00u) | last_al;
                regs[1] = 0u;
                regs[6] = s + n;
                regs[7] = d + n;
                lf_a = 1u;
                lf_res = 0u;
                lf_op = LF_DEC32;
                eip += 13u; // advance past `dec ecx; jnz -15`
                // Charge proportional guest cycle count for smooth timing
                cpu_.cycle_count += static_cast<uint64_t>(n) * 7u - 1u;
                CHECK_EIP_AND_NEXT();
            }
        }
        // Pattern 2 (19 bytes at 0x0023B52F): mov al,[esi]; inc esi; cmp al,ah; jb +6; cmp al,dh; jae +2; add al,dl; mov [edi],al; inc edi; dec ecx; jnz -19 (0xED)
        if (mem[eip + 1] == 0x38 && mem[eip + 2] == 0xE0 &&
            mem[eip + 3] == 0x72 && mem[eip + 4] == 0x06 &&
            mem[eip + 5] == 0x38 && mem[eip + 6] == 0xF0 &&
            mem[eip + 7] == 0x73 && mem[eip + 8] == 0x02 &&
            mem[eip + 9] == 0x02 && mem[eip + 10] == 0xC2 &&
            mem[eip + 11] == 0x88 && mem[eip + 12] == 0x07 && mem[eip + 13] == 0x47 &&
            mem[eip + 14] == 0x49 && mem[eip + 15] == 0x75 &&
            (mem[eip + 16] == 0xED || mem[eip + 16] == 0xEE)) {
            uint32_t n = regs[1];
            uint32_t s = regs[6];
            uint32_t d = regs[7];
            if (n > 0 && n <= 65536u && s + n <= mem_size && d + n <= mem_size) {
                const uint8_t lo = static_cast<uint8_t>((regs[0] >> 8) & 0xFFu); // AH
                const uint8_t hi = static_cast<uint8_t>((regs[2] >> 8) & 0xFFu); // DH
                const uint8_t add = static_cast<uint8_t>(regs[2] & 0xFFu);       // DL
                const uint8_t* __restrict sp = mem + s;
                uint8_t* __restrict dp = mem + d;
                uint8_t last_al = 0;
                for (uint32_t k = 0; k < n; ++k) {
                    uint8_t v = sp[k];
                    if (v >= lo && v < hi) v = static_cast<uint8_t>(v + add);
                    dp[k] = v;
                    last_al = v;
                }
                if (cpu_.hal && d < 0xC0000u && d + n > 0xA0000u) {
                    uint32_t vs = std::max<uint32_t>(d, 0xA0000u);
                    uint32_t ve = std::min<uint32_t>(d + n, 0xC0000u);
                    cpu_.hal->OnVideoMemoryWrite(vs, ve - vs);
                }
                // Preserve CF from last add if triggered; safe to sync_cf_only via last element
                materialize_flags();
                regs[0] = (regs[0] & 0xFFFFFF00u) | last_al;
                regs[1] = 0u;
                regs[6] = s + n;
                regs[7] = d + n;
                lf_a = 1u;
                lf_res = 0u;
                lf_op = LF_DEC32;
                eip += 17u;
                cpu_.cycle_count += static_cast<uint64_t>(n) * 9u - 1u;
                CHECK_EIP_AND_NEXT();
            }
        }
    }
    if (__builtin_expect(mrm == 0x6C && mem[eip] == 0x24 && mem[eip + 1] == 0x02, 0)) {
        FastResult fr = FastBlitOpaqueSpan(cpu_, eip, safe_eip, in_poly_scan ? &parallel_raster_ : nullptr);
        if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    } else if (__builtin_expect(mrm == 0x0C && mem[eip] == 0x1E && mem[eip + 1] == 0x47 &&
                                mem[eip + 2] == 0x8A && mem[eip + 3] == 0x89, 0)) {
        FastResult fr = FastCarDecalSpan(cpu_, eip, safe_eip);
        if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    uint8_t val = ((mrm >> 6) == 3) ? get_r8(mrm & 7) : rd8(decode_ea32(mrm));
    set_r8((mrm >> 3) & 7, val);
    DISPATCH_NEXT();
}

L_86: { // XCHG r/m8, r8
    uint8_t mrm = mem[eip++];
    uint8_t reg = (mrm >> 3) & 7;
    if ((mrm >> 6) == 3) {
        uint8_t a = get_r8(mrm & 7);
        set_r8(mrm & 7, get_r8(reg));
        set_r8(reg, a);
    } else {
        uint32_t addr = decode_ea32(mrm);
        uint8_t a = rd8(addr);
        wr8(addr, get_r8(reg));
        set_r8(reg, a);
    }
    DISPATCH_NEXT();
}

L_87: { // XCHG r/m32, r32
    uint8_t mrm = mem[eip++];
    uint8_t reg = (mrm >> 3) & 7;
    if ((mrm >> 6) == 3) {
        uint32_t a = regs[mrm & 7];
        regs[mrm & 7] = regs[reg];
        regs[reg] = a;
    } else {
        uint32_t addr = decode_ea32(mrm);
        uint32_t a = rd32(addr);
        wr32(addr, regs[reg]);
        regs[reg] = a;
    }
    DISPATCH_NEXT();
}

L_xchg32: { // XCHG EAX, r32 (0x91..0x97)
    int r = op - 0x90;
    uint32_t t = regs[0];
    regs[0] = regs[r];
    regs[r] = t;
    DISPATCH_NEXT();
}

L_8F: { // POP r/m32
    uint8_t mrm = mem[eip++];
    uint32_t sp = regs[4];
    uint32_t v = rd32(sp);
    regs[4] = sp + 4u;
    if ((mrm >> 6) == 3) regs[mrm & 7] = v;
    else wr32(decode_ea32(mrm), v);
    DISPATCH_NEXT();
}

L_60: { // PUSHAD
    uint32_t orig_esp = regs[4];
    uint32_t sp = orig_esp - 32u;
    regs[4] = sp;
    if (__builtin_expect(sp + 32u <= mem_size && (sp - 0xA0000u) >= 0x20000u, 1)) {
        wr32(sp + 28u, regs[0]);
        wr32(sp + 24u, regs[1]);
        wr32(sp + 20u, regs[2]);
        wr32(sp + 16u, regs[3]);
        wr32(sp + 12u, orig_esp);
        wr32(sp + 8u,  regs[5]);
        wr32(sp + 4u,  regs[6]);
        wr32(sp + 0u,  regs[7]);
    } else {
        cpu_.write32(sp + 28u, regs[0]);
        cpu_.write32(sp + 24u, regs[1]);
        cpu_.write32(sp + 20u, regs[2]);
        cpu_.write32(sp + 16u, regs[3]);
        cpu_.write32(sp + 12u, orig_esp);
        cpu_.write32(sp + 8u,  regs[5]);
        cpu_.write32(sp + 4u,  regs[6]);
        cpu_.write32(sp + 0u,  regs[7]);
    }
    DISPATCH_NEXT();
}

L_61: { // POPAD
    if (__builtin_expect(in_poly_scan, 0)) {
        in_poly_scan = false;
        parallel_raster_.FlushBatch(mem, mem_size);
    }
    uint32_t sp = regs[4];
    regs[7] = rd32(sp + 0u);
    regs[6] = rd32(sp + 4u);
    regs[5] = rd32(sp + 8u);
    regs[3] = rd32(sp + 16u);
    regs[2] = rd32(sp + 20u);
    regs[1] = rd32(sp + 24u);
    regs[0] = rd32(sp + 28u);
    regs[4] = sp + 32u;
    DISPATCH_NEXT();
}

L_9C: { // PUSHFD
    materialize_flags();
    uint32_t sp = regs[4] - 4u;
    regs[4] = sp;
    wr32(sp, cpu_.eflags);
    DISPATCH_NEXT();
}

L_9D: { // POPFD
    uint32_t sp = regs[4];
    regs[4] = sp + 4u;
    cpu_.eflags = (rd32(sp) & 0x00257FD5u) | 0x00000002u;
    lf_op = LF_NONE;
    DISPATCH_NEXT();
}

L_A4: { // MOVSB
    int32_t step = cpu_.df() ? -1 : 1;
    wr8(regs[7], rd8(regs[6]));
    regs[6] = static_cast<uint32_t>(static_cast<int32_t>(regs[6]) + step);
    regs[7] = static_cast<uint32_t>(static_cast<int32_t>(regs[7]) + step);
    DISPATCH_NEXT();
}

L_A5: { // MOVSD
    int32_t step = cpu_.df() ? -4 : 4;
    wr32(regs[7], rd32(regs[6]));
    regs[6] = static_cast<uint32_t>(static_cast<int32_t>(regs[6]) + step);
    regs[7] = static_cast<uint32_t>(static_cast<int32_t>(regs[7]) + step);
    DISPATCH_NEXT();
}

L_AA: { // STOSB
    int32_t step = cpu_.df() ? -1 : 1;
    wr8(regs[7], static_cast<uint8_t>(regs[0] & 0xFFu));
    regs[7] = static_cast<uint32_t>(static_cast<int32_t>(regs[7]) + step);
    DISPATCH_NEXT();
}

L_AB: { // STOSD
    int32_t step = cpu_.df() ? -4 : 4;
    wr32(regs[7], regs[0]);
    regs[7] = static_cast<uint32_t>(static_cast<int32_t>(regs[7]) + step);
    DISPATCH_NEXT();
}

L_AC: { // LODSB
    if (__builtin_expect(mem[eip] == 0x3C && mem[eip + 1] == 0xFF && mem[eip + 2] == 0x75 && mem[eip + 3] == 0x0D, 0)) {
        FastResult fr = FastUiTranslucentSpan(cpu_, eip, safe_eip);
        if (fr.hit) { eip = fr.eip; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    int32_t step = cpu_.df() ? -1 : 1;
    set_r8(0, rd8(regs[6]));
    regs[6] = static_cast<uint32_t>(static_cast<int32_t>(regs[6]) + step);
    DISPATCH_NEXT();
}

L_AD: { // LODSD
    int32_t step = cpu_.df() ? -4 : 4;
    regs[0] = rd32(regs[6]);
    regs[6] = static_cast<uint32_t>(static_cast<int32_t>(regs[6]) + step);
    DISPATCH_NEXT();
}

L_E4: { // IN AL, imm8
    uint8_t port = mem[eip++];
    uint8_t v = cpu_.hal ? static_cast<uint8_t>(cpu_.hal->PortIn(port, 1) & 0xFFu) : 0xFFu;
    set_r8(0, v);
    DISPATCH_NEXT();
}

L_E6: { // OUT imm8, AL
    uint8_t port = mem[eip++];
    if (cpu_.hal) cpu_.hal->PortOut(port, regs[0] & 0xFFu, 1);
    DISPATCH_NEXT();
}

L_EC: { // IN AL, DX
    uint16_t port = static_cast<uint16_t>(regs[2] & 0xFFFFu);
    uint8_t v = cpu_.hal ? static_cast<uint8_t>(cpu_.hal->PortIn(port, 1) & 0xFFu) : 0xFFu;
    set_r8(0, v);
    DISPATCH_NEXT();
}

L_EE: { // OUT DX, AL
    uint16_t port = static_cast<uint16_t>(regs[2] & 0xFFFFu);
    if (cpu_.hal) cpu_.hal->PortOut(port, regs[0] & 0xFFu, 1);
    DISPATCH_NEXT();
}

L_adcsbb32: { // ADC (0x11, 0x13) / SBB (0x19, 0x1B) r/m32, r32 | r32, r/m32
    sync_cf_only();
    const uint32_t cin = (cpu_.eflags & FLAG_CF) ? 1u : 0u;
    const bool is_sub = (op & 8u) != 0;
    const bool dir_reg = (op & 2u) != 0;
    uint8_t mrm = mem[eip++];
    uint8_t reg = (mrm >> 3) & 7;
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint32_t rmv = is_mem ? rd32(addr = decode_ea32(mrm)) : regs[mrm & 7];
    uint32_t a = dir_reg ? regs[reg] : rmv;
    uint32_t b = dir_reg ? rmv : regs[reg];
    uint32_t r = is_sub ? SubWithFlags(cpu_, a, b, cin, 32) : AddWithFlags(cpu_, a, b, cin, 32);
    lf_op = LF_NONE;
    if (dir_reg) regs[reg] = r;
    else if (is_mem) wr32(addr, r);
    else regs[mrm & 7] = r;
    DISPATCH_NEXT();
}

L_adcsbb8: { // ADC (0x10, 0x12) / SBB (0x18, 0x1A) r/m8, r8 | r8, r/m8
    sync_cf_only();
    const uint32_t cin = (cpu_.eflags & FLAG_CF) ? 1u : 0u;
    const bool is_sub = (op & 8u) != 0;
    const bool dir_reg = (op & 2u) != 0;
    uint8_t mrm = mem[eip++];
    uint8_t reg = (mrm >> 3) & 7;
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint8_t rmv = is_mem ? rd8(addr = decode_ea32(mrm)) : get_r8(mrm & 7);
    uint8_t a = dir_reg ? get_r8(reg) : rmv;
    uint8_t b = dir_reg ? rmv : get_r8(reg);
    uint8_t r = static_cast<uint8_t>(is_sub ? SubWithFlags(cpu_, a, b, cin, 8) : AddWithFlags(cpu_, a, b, cin, 8));
    lf_op = LF_NONE;
    if (dir_reg) set_r8(reg, r);
    else if (is_mem) wr8(addr, r);
    else set_r8(mrm & 7, r);
    DISPATCH_NEXT();
}

L_adcsbb32i: { // ADC EAX, imm32 (0x15) / SBB EAX, imm32 (0x1D)
    sync_cf_only();
    const uint32_t cin = (cpu_.eflags & FLAG_CF) ? 1u : 0u;
    uint32_t b = f32();
    regs[0] = (op & 8u) ? SubWithFlags(cpu_, regs[0], b, cin, 32) : AddWithFlags(cpu_, regs[0], b, cin, 32);
    lf_op = LF_NONE;
    DISPATCH_NEXT();
}

L_adcsbb8i: { // ADC AL, imm8 (0x14) / SBB AL, imm8 (0x1C)
    sync_cf_only();
    const uint32_t cin = (cpu_.eflags & FLAG_CF) ? 1u : 0u;
    uint8_t b = mem[eip++];
    uint8_t a = static_cast<uint8_t>(regs[0] & 0xFFu);
    uint8_t r = static_cast<uint8_t>((op & 8u) ? SubWithFlags(cpu_, a, b, cin, 8) : AddWithFlags(cpu_, a, b, cin, 8));
    set_r8(0, r);
    lf_op = LF_NONE;
    DISPATCH_NEXT();
}

L_FE: { // INC/DEC r/m8
    uint32_t save_eip = eip;
    uint8_t mrm = mem[eip++];
    uint8_t kind = (mrm >> 3) & 7;
    if (__builtin_expect(kind > 1, 0)) { eip = save_eip; goto L_slow; }
    sync_cf_only();
    uint32_t cf_keep = cpu_.eflags & FLAG_CF;
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint8_t v = is_mem ? rd8(addr = decode_ea32(mrm)) : get_r8(mrm & 7);
    uint8_t r = static_cast<uint8_t>((kind == 0) ? AddWithFlags(cpu_, v, 1u, 0, 8) : SubWithFlags(cpu_, v, 1u, 0, 8));
    cpu_.eflags = (cpu_.eflags & ~FLAG_CF) | cf_keep;
    lf_op = LF_NONE;
    if (is_mem) wr8(addr, r);
    else set_r8(mrm & 7, r);
    DISPATCH_NEXT();
}

L_66: { // Fast path for most frequent 16-bit operand-size instructions
    uint8_t op16b = mem[eip++];
    if (op16b == 0x89) { // MOV r/m16, r16
        uint8_t mrm = mem[eip++];
        uint16_t val = static_cast<uint16_t>(regs[(mrm >> 3) & 7] & 0xFFFFu);
        if ((mrm >> 6) == 3) regs[mrm & 7] = (regs[mrm & 7] & 0xFFFF0000u) | val;
        else wr16(decode_ea32(mrm), val);
        DISPATCH_NEXT();
    }
    if (op16b == 0x8B) { // MOV r16, r/m16
        if (__builtin_expect(mem[eip] == 0x3C && mem[eip + 1] == 0x5E && mem[eip + 2] == 0x57, 0)) {
            FastResult fr = FastAffine16UVPush(cpu_, eip, safe_eip);
            if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        } else if (__builtin_expect(mem[eip] == 0x06 && mem[eip + 1] == 0x83 && mem[eip + 2] == 0xC6 &&
                                    mem[eip + 3] == 0x02 && mem[eip + 4] == 0x66 && mem[eip + 5] == 0x0B &&
                                    mem[eip + 6] == 0xC0 && mem[eip + 7] == 0x79 && mem[eip + 8] == 0x57, 0)) {
            // Fast scanline left/right X pair fetch (`0x00236A08..0x00236AD5`, 98% no-edge-switch path!)
            const uint32_t s_eip = eip - 2u;
            if (s_eip + 0xD0u < safe_eip &&
                mem[s_eip + 0x62] == 0x66 && mem[s_eip + 0x63] == 0x8B && mem[s_eip + 0x64] == 0x0B &&
                mem[s_eip + 0xC4] == 0x66 && mem[s_eip + 0xC5] == 0x2B && mem[s_eip + 0xC6] == 0xC8 &&
                mem[s_eip + 0xC7] == 0x0F && mem[s_eip + 0xC8] == 0x8E) {
                uint32_t si = regs[6], bx = regs[3];
                if (si + 2u <= mem_size && bx + 2u <= mem_size) {
                    int16_t ax16, cx16;
                    std::memcpy(&ax16, mem + si, 2);
                    std::memcpy(&cx16, mem + bx, 2);
                    if (ax16 >= 0 && cx16 >= 0) {
                        regs[6] = si + 2u;
                        regs[3] = bx + 2u;
                        regs[0] = (regs[0] & 0xFFFF0000u) | static_cast<uint16_t>(ax16);
                        int16_t diff = static_cast<int16_t>(cx16 - ax16);
                        regs[1] = (regs[1] & 0xFFFF0000u) | static_cast<uint16_t>(diff);
                        lf_op = LF_NONE;
                        if (diff <= 0) {
                            int32_t rel;
                            std::memcpy(&rel, mem + s_eip + 0xC9, 4);
                            eip = static_cast<uint32_t>(static_cast<int32_t>(s_eip + 0xCDu) + rel);
                        } else {
                            eip = s_eip + 0xCDu; // 0x00236AD5
                        }
                        cpu_.cycle_count += 10u;
                        CHECK_EIP_AND_NEXT();
                    }
                }
            }
        }
        uint8_t mrm = mem[eip++];
        uint16_t val = ((mrm >> 6) == 3) ? static_cast<uint16_t>(regs[mrm & 7] & 0xFFFFu) : rd16(decode_ea32(mrm));
        int reg = (mrm >> 3) & 7;
        regs[reg] = (regs[reg] & 0xFFFF0000u) | val;
        DISPATCH_NEXT();
    }
    if (op16b >= 0xB8 && op16b <= 0xBF) { // MOV r16, imm16
        int r = op16b - 0xB8;
        regs[r] = (regs[r] & 0xFFFF0000u) | f16();
        DISPATCH_NEXT();
    }
    if (op16b == 0xC7) { // MOV r/m16, imm16
        uint8_t mrm = mem[eip++];
        if ((mrm >> 6) == 3) {
            uint16_t imm = f16();
            regs[mrm & 7] = (regs[mrm & 7] & 0xFFFF0000u) | imm;
        } else {
            uint32_t addr = decode_ea32(mrm);
            wr16(addr, f16());
        }
        DISPATCH_NEXT();
    }
    if (op16b == 0xA1) { regs[0] = (regs[0] & 0xFFFF0000u) | rd16(f32()); DISPATCH_NEXT(); }
    if (op16b == 0xA3) { wr16(f32(), static_cast<uint16_t>(regs[0] & 0xFFFFu)); DISPATCH_NEXT(); }
    if (op16b >= 0x40 && op16b <= 0x4F) { // INC/DEC r16
        sync_cf_only();
        uint32_t cf_keep = cpu_.eflags & FLAG_CF;
        int r = op16b & 7;
        uint16_t v = static_cast<uint16_t>(regs[r] & 0xFFFFu);
        uint16_t res = static_cast<uint16_t>((op16b < 0x48) ? AddWithFlags(cpu_, v, 1u, 0, 16) : SubWithFlags(cpu_, v, 1u, 0, 16));
        cpu_.eflags = (cpu_.eflags & ~FLAG_CF) | cf_keep;
        lf_op = LF_NONE;
        regs[r] = (regs[r] & 0xFFFF0000u) | res;
        DISPATCH_NEXT();
    }
    if (op16b >= 0x50 && op16b <= 0x57) { // PUSH r16
        uint32_t sp = regs[4] - 2u;
        regs[4] = sp;
        wr16(sp, static_cast<uint16_t>(regs[op16b & 7] & 0xFFFFu));
        DISPATCH_NEXT();
    }
    if (op16b >= 0x58 && op16b <= 0x5F) { // POP r16
        uint32_t sp = regs[4];
        regs[4] = sp + 2u;
        int r = op16b & 7;
        regs[r] = (regs[r] & 0xFFFF0000u) | rd16(sp);
        DISPATCH_NEXT();
    }
    if ((op16b & 0xC4u) == 0x00u && (op16b & 1u) != 0 && ((op16b >> 3) & 7) != 2 && ((op16b >> 3) & 7) != 3) {
        // 16-bit ALU r/m16, r16 or r16, r/m16 (ADD, OR, AND, SUB, XOR, CMP)
        uint8_t kind = (op16b >> 3) & 7;
        bool dir_reg = (op16b & 2) != 0;
        uint8_t mrm = mem[eip++];
        uint8_t reg = (mrm >> 3) & 7;
        uint32_t addr = 0;
        bool is_mem = ((mrm >> 6) != 3);
        uint16_t rmv = is_mem ? rd16(addr = decode_ea32(mrm)) : static_cast<uint16_t>(regs[mrm & 7] & 0xFFFFu);
        uint16_t regv = static_cast<uint16_t>(regs[reg] & 0xFFFFu);
        uint16_t a = dir_reg ? regv : rmv;
        uint16_t b = dir_reg ? rmv : regv;
        bool wb = true;
        uint16_t res = static_cast<uint16_t>(ExecAluOp(cpu_, kind, a, b, 16, wb));
        lf_op = LF_NONE;
        if (wb) {
            if (dir_reg) regs[reg] = (regs[reg] & 0xFFFF0000u) | res;
            else if (is_mem) wr16(addr, res);
            else regs[mrm & 7] = (regs[mrm & 7] & 0xFFFF0000u) | res;
        }
        DISPATCH_NEXT();
    }
    if (op16b == 0x81 || op16b == 0x83) { // Group 1 r/m16, imm16 / sign-ext imm8
        uint32_t save_eip = eip;
        uint8_t mrm = mem[eip++];
        uint8_t kind = (mrm >> 3) & 7;
        if (kind == 2 || kind == 3) { eip = save_eip - 1u; goto L_slow; }
        uint32_t addr = 0;
        bool is_mem = ((mrm >> 6) != 3);
        uint16_t a = is_mem ? rd16(addr = decode_ea32(mrm)) : static_cast<uint16_t>(regs[mrm & 7] & 0xFFFFu);
        uint16_t b = (op16b == 0x81) ? f16() : static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(mem[eip++])));
        bool wb = true;
        uint16_t res = static_cast<uint16_t>(ExecAluOp(cpu_, kind, a, b, 16, wb));
        lf_op = LF_NONE;
        if (wb) {
            if (is_mem) wr16(addr, res);
            else regs[mrm & 7] = (regs[mrm & 7] & 0xFFFF0000u) | res;
        }
        DISPATCH_NEXT();
    }
    if (op16b == 0x85) { // TEST r/m16, r16
        uint8_t mrm = mem[eip++];
        uint16_t a = ((mrm >> 6) == 3) ? static_cast<uint16_t>(regs[mrm & 7] & 0xFFFFu) : rd16(decode_ea32(mrm));
        uint16_t b = static_cast<uint16_t>(regs[(mrm >> 3) & 7] & 0xFFFFu);
        SetFlagsLogic(cpu_, a & b, 16);
        lf_op = LF_NONE;
        DISPATCH_NEXT();
    }
    eip--; // rewind op16b so L_slow sees 0x66
    goto L_slow;
}

L_sh8: { // 0xC0, 0xD0, 0xD2 (SHL/SHR/SAR r/m8)
    uint32_t save_eip = eip;
    uint8_t mrm = mem[eip++];
    uint8_t kind = (mrm >> 3) & 7;
    if (__builtin_expect(kind != 4 && kind != 5 && kind != 7, 0)) { eip = save_eip; goto L_slow; }
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint8_t v = is_mem ? rd8(addr = decode_ea32(mrm)) : get_r8(mrm & 7);
    uint8_t cnt = (op == 0xC0) ? (mem[eip++] & 31u) : ((op == 0xD0) ? 1u : static_cast<uint8_t>(regs[1] & 31u));
    if (cnt != 0) {
        uint8_t res = 0;
        bool cf = false;
        bool of = false;
        if (kind == 4) {
            cf = (cnt <= 8u) ? (((v >> (8u - cnt)) & 1u) != 0) : false;
            res = (cnt < 8u) ? static_cast<uint8_t>(v << cnt) : 0u;
            of = (((res >> 7) ^ (cf ? 1u : 0u)) != 0);
        } else if (kind == 5) {
            cf = (cnt <= 8u) ? (((v >> (cnt - 1u)) & 1u) != 0) : false;
            res = (cnt < 8u) ? static_cast<uint8_t>(v >> cnt) : 0u;
            of = (v & 0x80u) != 0;
        } else {
            int8_t sv = static_cast<int8_t>(v);
            cf = (cnt <= 8u) ? (((v >> (cnt - 1u)) & 1u) != 0) : ((sv < 0));
            res = (cnt < 8u) ? static_cast<uint8_t>(sv >> cnt) : ((sv < 0) ? 0xFFu : 0x00u);
            of = false;
        }
        if (is_mem) wr8(addr, res);
        else set_r8(mrm & 7, res);
        uint32_t f = cpu_.eflags & ~kLogicFlagsMask;
        if (cf) f |= FLAG_CF;
        if (cnt == 1u && of) f |= FLAG_OF;
        if (res == 0) f |= FLAG_ZF;
        if (res & 0x80u) f |= FLAG_SF;
        if (kParityEven[res]) f |= FLAG_PF;
        cpu_.eflags = f;
        lf_op = LF_NONE;
    }
    DISPATCH_NEXT();
}

L_F6: { // Group 3 (8-bit TEST/NOT/NEG/MUL/IMUL/DIV/IDIV)
    uint32_t save_eip = eip;
    uint8_t mrm = mem[eip++];
    if (__builtin_expect(mrm == 0x05 && mem[eip] == 0x25 && mem[eip + 1] == 0x33 && mem[eip + 2] == 0x37 && mem[eip + 3] == 0x00, 0)) {
        uint8_t imm8 = mem[eip + 4];
        if (imm8 == 0x80 && mem[eip + 5] == 0x0F && mem[eip + 6] == 0x84) {
            FastResult fr = FastScanlinePerspectiveSetup(cpu_, eip, safe_eip);
            if (fr.hit) { in_poly_scan = true; eip = fr.eip; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        } else if (imm8 == 0x04 && mem[eip + 5] == 0x74 && mem[eip + 6] == 0x39) {
            FastResult fr = FastScanlineEdgeAdvance(cpu_, eip, safe_eip);
            if (fr.hit) {
                if ((regs[5] & 0xFFFFu) == 0u && in_poly_scan) {
                    in_poly_scan = false;
                    parallel_raster_.FlushBatch(mem, mem_size);
                }
                eip = fr.eip; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT();
            }
        }
    }
    uint8_t kind = (mrm >> 3) & 7;
    if (__builtin_expect(kind >= 4, 0)) { eip = save_eip; goto L_slow; }
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint8_t v = is_mem ? rd8(addr = decode_ea32(mrm)) : get_r8(mrm & 7);
    if (kind <= 1) {
        lf_res = v & mem[eip++];
        lf_op = LF_LOGIC8;
    } else if (kind == 2) {
        uint8_t r = static_cast<uint8_t>(~v);
        if (is_mem) wr8(addr, r); else set_r8(mrm & 7, r);
    } else {
        uint8_t r = static_cast<uint8_t>(0u - v);
        if (is_mem) wr8(addr, r); else set_r8(mrm & 7, r);
        lf_a = 0; lf_b = v; lf_res = r; lf_op = LF_SUB8;
    }
    DISPATCH_NEXT();
}

L_F7: { // Group 3 (32-bit TEST/NOT/NEG/MUL/IMUL/DIV/IDIV)
    uint8_t mrm = mem[eip++];
    if (__builtin_expect(mrm == 0x46 && mem[eip] == 0x14 && mem[eip + 1] == 0xFF && mem[eip + 5] == 0x78 && mem[eip + 6] == 0x50, 0)) {
        FastResult fr = FastProjectEdgeVertices(cpu_, eip, safe_eip);
        if (fr.hit) { eip = fr.eip; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    uint8_t kind = (mrm >> 3) & 7;
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint32_t v = is_mem ? rd32(addr = decode_ea32(mrm)) : regs[mrm & 7];
    switch (kind) {
        case 0: case 1:
            lf_res = v & f32();
            lf_op = LF_LOGIC32;
            break;
        case 2:
            if (is_mem) wr32(addr, ~v); else regs[mrm & 7] = ~v;
            break;
        case 3: {
            uint32_t r = 0u - v;
            if (is_mem) wr32(addr, r); else regs[mrm & 7] = r;
            lf_a = 0; lf_b = v; lf_res = r; lf_op = LF_SUB32;
            break;
        }
        case 4: { // MUL r/m32
            uint64_t p = static_cast<uint64_t>(regs[0]) * static_cast<uint64_t>(v);
            regs[0] = static_cast<uint32_t>(p);
            regs[2] = static_cast<uint32_t>(p >> 32);
            materialize_flags();
            if (regs[2] != 0) cpu_.eflags |= (FLAG_CF | FLAG_OF);
            else cpu_.eflags &= ~(FLAG_CF | FLAG_OF);
            break;
        }
        case 5: { // IMUL r/m32
            int64_t p = static_cast<int64_t>(static_cast<int32_t>(regs[0])) *
                        static_cast<int64_t>(static_cast<int32_t>(v));
            regs[0] = static_cast<uint32_t>(p);
            regs[2] = static_cast<uint32_t>(p >> 32);
            materialize_flags();
            if (p != static_cast<int32_t>(p)) cpu_.eflags |= (FLAG_CF | FLAG_OF);
            else cpu_.eflags &= ~(FLAG_CF | FLAG_OF);
            break;
        }
        case 6: // DIV r/m32
            if (v != 0) {
                uint64_t num = (static_cast<uint64_t>(regs[2]) << 32) | regs[0];
                regs[0] = static_cast<uint32_t>(num / v);
                regs[2] = static_cast<uint32_t>(num % v);
            }
            break;
        case 7: // IDIV r/m32
            if (v != 0) {
                int64_t num = static_cast<int64_t>((static_cast<uint64_t>(regs[2]) << 32) | regs[0]);
                int32_t den = static_cast<int32_t>(v);
                if (!(num == INT64_MIN && den == -1)) {
                    regs[0] = static_cast<uint32_t>(num / den);
                    regs[2] = static_cast<uint32_t>(num % den);
                }
            }
            break;
    }
    DISPATCH_NEXT();
}

L_F8:
    materialize_flags();
    cpu_.eflags &= ~FLAG_CF;
    DISPATCH_NEXT();

L_F9:
    materialize_flags();
    cpu_.eflags |= FLAG_CF;
    DISPATCH_NEXT();

L_FC:
    cpu_.eflags &= ~FLAG_DF;
    DISPATCH_NEXT();

L_FD:
    cpu_.eflags |= FLAG_DF;
    DISPATCH_NEXT();

L_8B: { // MOV r32, r/m32
    uint8_t mrm = mem[eip++];
    if (__builtin_expect(mrm == 0x07 && mem[eip] == 0xA9 && mem[eip + 5] == 0x74, 0)) {
        FastResult fr = FastScanlineZeroCheck(cpu_, eip, safe_eip);
        if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    uint32_t val = ((mrm >> 6) == 3) ? regs[mrm & 7] : rd32(decode_ea32(mrm));
    regs[(mrm >> 3) & 7] = val;
    DISPATCH_NEXT();
}

L_8D: { // LEA r32, [mem]
    uint8_t mrm = mem[eip++];
    regs[(mrm >> 3) & 7] = decode_ea32(mrm);
    DISPATCH_NEXT();
}

L_A0:
    set_r8(0, rd8(f32()));
    DISPATCH_NEXT();

L_A1:
    regs[0] = rd32(f32());
    DISPATCH_NEXT();

L_A2:
    wr8(f32(), static_cast<uint8_t>(regs[0] & 0xFFu));
    DISPATCH_NEXT();

L_A3:
    wr32(f32(), regs[0]);
    DISPATCH_NEXT();

L_C6: { // MOV r/m8, imm8
    uint8_t mrm = mem[eip++];
    if ((mrm >> 6) == 3) {
        uint8_t imm = mem[eip++];
        set_r8(mrm & 7, imm);
    } else {
        uint32_t addr = decode_ea32(mrm);
        uint8_t imm = mem[eip++];
        wr8(addr, imm);
    }
    DISPATCH_NEXT();
}

L_C7: { // MOV r/m32, imm32
    uint8_t mrm = mem[eip++];
    if (__builtin_expect(mrm == 0x05 && mem[eip + 8] == 0xC7 && mem[eip + 9] == 0x05, 0)) {
        if (__builtin_expect(parallel_raster_.has_pending_batch(), 0)) {
            parallel_raster_.FlushBatch(mem, mem_size);
            in_poly_scan = false;
        }
        uint32_t next_eip = FastMirrorCadence(cpu_, eip, safe_eip, mirror_cache_);
        if (next_eip != 0u) { eip = next_eip; CHECK_EIP_AND_NEXT(); }
    }
    if ((mrm >> 6) == 3) {
        regs[mrm & 7] = f32();
    } else {
        uint32_t addr = decode_ea32(mrm);
        uint32_t imm = f32();
        wr32(addr, imm);
    }
    DISPATCH_NEXT();
}

L_98:
    regs[0] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(regs[0] & 0xFFFFu)));
    DISPATCH_NEXT();

L_99:
    regs[2] = (regs[0] & 0x80000000u) ? 0xFFFFFFFFu : 0x00000000u;
    DISPATCH_NEXT();

L_C9: { // LEAVE
    uint32_t sp = regs[5];
    regs[5] = rd32(sp);
    regs[4] = sp + 4u;
    DISPATCH_NEXT();
}

L_alu32: { // ADD(0), OR(1), AND(4), SUB(5), XOR(6), CMP(7) r/m32, r32 | r32, r/m32
    uint8_t kind = (op >> 3) & 7;
    bool dir_reg = (op & 2) != 0;
    uint8_t mrm = mem[eip++];
    if (__builtin_expect(op == 0x03 && (mrm == 0xC2 || mrm == 0x05 || mrm == 0xC6), 0)) {
        if (mrm == 0xC2 && mem[eip] == 0x03) {
            if (mem[eip + 2] == 0x0F) {
                FastResult fr = FastMipmapUVSpan(cpu_, eip, safe_eip);
                if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
            } else if (mem[eip + 1] == 0x35) {
                FastResult fr = FastPerspectivePreStep(cpu_, eip, safe_eip);
                if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
            }
        } else if (mrm == 0x05 && mem[eip + 4] == 0x12 && mem[eip + 5] == 0xD8) {
            FastResult fr = FastAffineTextureSpan(cpu_, eip, safe_eip, in_poly_scan ? &parallel_raster_ : nullptr);
            if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        } else if (mrm == 0xC6 && mem[eip] == 0x12 && mem[eip + 1] == 0xD8 &&
                   mem[eip + 2] == 0x03 && mem[eip + 3] == 0xD5 && mem[eip + 6] == 0x53) {
            FastResult fr = FastUnrolledUVPush(cpu_, eip, safe_eip);
            if (fr.hit) {
                eip = fr.eip;
                if (fr.lf_op != LF_NONE) { lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; }
                CHECK_EIP_AND_NEXT();
            }
        }
    } else if (__builtin_expect(op == 0x33 && mrm == 0xFF && mem[eip] == 0x66 && mem[eip + 1] == 0x8B, 0)) {
        FastResult fr = FastTexFetchPush(cpu_, eip, safe_eip);
        if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
    }
    uint8_t reg = (mrm >> 3) & 7;
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint32_t rmv = is_mem ? rd32(addr = decode_ea32(mrm)) : regs[mrm & 7];
    uint32_t a = dir_reg ? regs[reg] : rmv;
    uint32_t b = dir_reg ? rmv : regs[reg];
    uint32_t r = 0;
    switch (kind) {
        case 0: r = a + b; lf_a = a; lf_b = b; lf_res = r; lf_op = LF_ADD32; break;
        case 1: r = a | b; lf_res = r; lf_op = LF_LOGIC32; break;
        case 4: r = a & b; lf_res = r; lf_op = LF_LOGIC32; break;
        case 5: r = a - b; lf_a = a; lf_b = b; lf_res = r; lf_op = LF_SUB32; break;
        case 6: r = a ^ b; lf_res = r; lf_op = LF_LOGIC32; break;
        case 7: lf_a = a; lf_b = b; lf_res = a - b; lf_op = LF_SUB32; DISPATCH_NEXT();
        default: break;
    }
    if (dir_reg) regs[reg] = r;
    else if (is_mem) wr32(addr, r);
    else regs[mrm & 7] = r;
    DISPATCH_NEXT();
}

L_alu8: {
    uint8_t kind = (op >> 3) & 7;
    bool dir_reg = (op & 2) != 0;
    uint8_t mrm = mem[eip++];
    uint8_t reg = (mrm >> 3) & 7;
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint8_t rmv = is_mem ? rd8(addr = decode_ea32(mrm)) : get_r8(mrm & 7);
    uint8_t a = dir_reg ? get_r8(reg) : rmv;
    uint8_t b = dir_reg ? rmv : get_r8(reg);
    uint8_t r = 0;
    switch (kind) {
        case 0: r = static_cast<uint8_t>(a + b); lf_a = a; lf_b = b; lf_res = r; lf_op = LF_ADD8; break;
        case 1: r = a | b; lf_res = r; lf_op = LF_LOGIC8; break;
        case 4: r = a & b; lf_res = r; lf_op = LF_LOGIC8; break;
        case 5: r = static_cast<uint8_t>(a - b); lf_a = a; lf_b = b; lf_res = r; lf_op = LF_SUB8; break;
        case 6: r = a ^ b; lf_res = r; lf_op = LF_LOGIC8; break;
        case 7: lf_a = a; lf_b = b; lf_res = static_cast<uint8_t>(a - b); lf_op = LF_SUB8; DISPATCH_NEXT();
        default: break;
    }
    if (dir_reg) set_r8(reg, r);
    else if (is_mem) wr8(addr, r);
    else set_r8(mrm & 7, r);
    DISPATCH_NEXT();
}

L_alu32i: {
    uint8_t kind = (op >> 3) & 7;
    uint32_t a = regs[0];
    uint32_t b = f32();
    switch (kind) {
        case 0: regs[0] = lf_res = a + b; lf_a = a; lf_b = b; lf_op = LF_ADD32; break;
        case 1: regs[0] = lf_res = a | b; lf_op = LF_LOGIC32; break;
        case 4: regs[0] = lf_res = a & b; lf_op = LF_LOGIC32; break;
        case 5: regs[0] = lf_res = a - b; lf_a = a; lf_b = b; lf_op = LF_SUB32; break;
        case 6: regs[0] = lf_res = a ^ b; lf_op = LF_LOGIC32; break;
        case 7: lf_a = a; lf_b = b; lf_res = a - b; lf_op = LF_SUB32; break;
        default: break;
    }
    DISPATCH_NEXT();
}

L_alu8i: {
    uint8_t kind = (op >> 3) & 7;
    uint8_t a = static_cast<uint8_t>(regs[0] & 0xFFu);
    uint8_t b = mem[eip++];
    switch (kind) {
        case 0: { uint8_t r = static_cast<uint8_t>(a + b); set_r8(0, r); lf_a = a; lf_b = b; lf_res = r; lf_op = LF_ADD8; break; }
        case 1: { uint8_t r = a | b; set_r8(0, r); lf_res = r; lf_op = LF_LOGIC8; break; }
        case 4: { uint8_t r = a & b; set_r8(0, r); lf_res = r; lf_op = LF_LOGIC8; break; }
        case 5: { uint8_t r = static_cast<uint8_t>(a - b); set_r8(0, r); lf_a = a; lf_b = b; lf_res = r; lf_op = LF_SUB8; break; }
        case 6: { uint8_t r = a ^ b; set_r8(0, r); lf_res = r; lf_op = LF_LOGIC8; break; }
        case 7: lf_a = a; lf_b = b; lf_res = static_cast<uint8_t>(a - b); lf_op = LF_SUB8; break;
        default: break;
    }
    DISPATCH_NEXT();
}

L_80: { // Group 1 r/m8, imm8
    uint32_t save_eip = eip;
    uint8_t mrm = mem[eip++];
    uint8_t kind = (mrm >> 3) & 7;
    if (__builtin_expect(kind == 2 || kind == 3, 0)) { eip = save_eip; goto L_slow; }
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint8_t a = is_mem ? rd8(addr = decode_ea32(mrm)) : get_r8(mrm & 7);
    uint8_t b = mem[eip++];
    uint8_t r = 0;
    switch (kind) {
        case 0: r = static_cast<uint8_t>(a + b); lf_a = a; lf_b = b; lf_res = r; lf_op = LF_ADD8; break;
        case 1: r = a | b; lf_res = r; lf_op = LF_LOGIC8; break;
        case 4: r = a & b; lf_res = r; lf_op = LF_LOGIC8; break;
        case 5: r = static_cast<uint8_t>(a - b); lf_a = a; lf_b = b; lf_res = r; lf_op = LF_SUB8; break;
        case 6: r = a ^ b; lf_res = r; lf_op = LF_LOGIC8; break;
        case 7: lf_a = a; lf_b = b; lf_res = static_cast<uint8_t>(a - b); lf_op = LF_SUB8; DISPATCH_NEXT();
        default: break;
    }
    if (is_mem) wr8(addr, r);
    else set_r8(mrm & 7, r);
    DISPATCH_NEXT();
}

L_81:
L_83: { // Group 1 r/m32, imm32 / sign-extended imm8
    uint32_t save_eip = eip;
    uint8_t mrm = mem[eip++];
    uint8_t kind = (mrm >> 3) & 7;
    if (__builtin_expect(kind == 2 || kind == 3, 0)) { eip = save_eip; goto L_slow; }
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint32_t a = is_mem ? rd32(addr = decode_ea32(mrm)) : regs[mrm & 7];
    uint32_t b = (op == 0x81) ? f32() : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(mem[eip++])));
    uint32_t r = 0;
    switch (kind) {
        case 0: r = a + b; lf_a = a; lf_b = b; lf_res = r; lf_op = LF_ADD32; break;
        case 1: r = a | b; lf_res = r; lf_op = LF_LOGIC32; break;
        case 4: r = a & b; lf_res = r; lf_op = LF_LOGIC32; break;
        case 5: r = a - b; lf_a = a; lf_b = b; lf_res = r; lf_op = LF_SUB32; break;
        case 6: r = a ^ b; lf_res = r; lf_op = LF_LOGIC32; break;
        case 7: lf_a = a; lf_b = b; lf_res = a - b; lf_op = LF_SUB32; DISPATCH_NEXT();
        default: break;
    }
    if (is_mem) wr32(addr, r);
    else regs[mrm & 7] = r;
    DISPATCH_NEXT();
}

L_84: { // TEST r/m8, r8
    uint8_t mrm = mem[eip++];
    uint8_t a = ((mrm >> 6) == 3) ? get_r8(mrm & 7) : rd8(decode_ea32(mrm));
    lf_res = a & get_r8((mrm >> 3) & 7);
    lf_op = LF_LOGIC8;
    DISPATCH_NEXT();
}

L_85: { // TEST r/m32, r32
    uint8_t mrm = mem[eip++];
    uint32_t a = ((mrm >> 6) == 3) ? regs[mrm & 7] : rd32(decode_ea32(mrm));
    lf_res = a & regs[(mrm >> 3) & 7];
    lf_op = LF_LOGIC32;
    DISPATCH_NEXT();
}

L_A8:
    lf_res = (regs[0] & 0xFFu) & mem[eip++];
    lf_op = LF_LOGIC8;
    DISPATCH_NEXT();

L_A9:
    lf_res = regs[0] & f32();
    lf_op = LF_LOGIC32;
    DISPATCH_NEXT();

L_jcc8: {
    int8_t rel = static_cast<int8_t>(mem[eip++]);
    if (eval_cond_fast(op & 0x0F)) {
        eip = static_cast<uint32_t>(static_cast<int64_t>(eip) + rel);
        CHECK_EIP_AND_NEXT();
    }
    DISPATCH_NEXT();
}

L_EB: {
    int8_t rel = static_cast<int8_t>(mem[eip++]);
    eip = static_cast<uint32_t>(static_cast<int64_t>(eip) + rel);
    CHECK_EIP_AND_NEXT();
}

L_E9: {
    int32_t rel = static_cast<int32_t>(f32());
    eip = static_cast<uint32_t>(static_cast<int64_t>(eip) + rel);
    CHECK_EIP_AND_NEXT();
}

L_E2: { // LOOP rel8
    int8_t rel = static_cast<int8_t>(mem[eip++]);
    if (--regs[1] != 0) {
        eip = static_cast<uint32_t>(static_cast<int64_t>(eip) + rel);
        CHECK_EIP_AND_NEXT();
    }
    DISPATCH_NEXT();
}

L_E8: { // CALL rel32
    int32_t rel = static_cast<int32_t>(f32());
    uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(eip) + rel);
    if (__builtin_expect(target + 194u < safe_eip, 1)) {
        const uint8_t t0 = mem[target];
        if (__builtin_expect(t0 == 0xA1 && mem[target + 11] == 0x0F && mem[target + 12] == 0xAC, 0)) {
            FastResult fr = FastMatrix3x3(cpu_, target, eip, safe_eip);
            if (fr.hit) { eip = fr.eip; lf_a = fr.lf_a; lf_b = fr.lf_b; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        } else if (__builtin_expect(t0 == 0x66 && mem[target + 1] == 0xBD && mem[target + 2] == 0x00 && mem[target + 3] == 0x80, 0)) {
            FastResult fr = FastPolygonZSort(cpu_, target, eip, safe_eip);
            if (fr.hit) { eip = fr.eip; lf_res = fr.lf_res; lf_op = fr.lf_op; CHECK_EIP_AND_NEXT(); }
        }
    }
    uint32_t sp = regs[4] - 4u;
    regs[4] = sp;
    wr32(sp, eip);
    eip = target;
    CHECK_EIP_AND_NEXT();
}

L_C3: { // RET
    uint32_t sp = regs[4];
    regs[4] = sp + 4u;
    eip = rd32(sp);
    CHECK_EIP_AND_NEXT();
}

L_C2: { // RET imm16
    uint16_t imm = f16();
    uint32_t sp = regs[4];
    regs[4] = sp + 4u + imm;
    eip = rd32(sp);
    CHECK_EIP_AND_NEXT();
}

L_sh32: { // 0xC1, 0xD1, 0xD3 (SHL/SHR/SAR r/m32)
    uint32_t save_eip = eip;
    uint8_t mrm = mem[eip++];
    uint8_t kind = (mrm >> 3) & 7;
    if (__builtin_expect(kind != 4 && kind != 5 && kind != 7, 0)) { eip = save_eip; goto L_slow; }
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint32_t v = is_mem ? rd32(addr = decode_ea32(mrm)) : regs[mrm & 7];
    uint8_t cnt = (op == 0xC1) ? (mem[eip++] & 31u) : ((op == 0xD1) ? 1u : static_cast<uint8_t>(regs[1] & 31u));
    if (cnt != 0) {
        uint32_t res = 0;
        bool cf = false;
        bool of = false;
        if (kind == 4) {
            res = v << cnt;
            cf = ((v >> (32u - cnt)) & 1u) != 0;
            of = (((res >> 31) ^ (cf ? 1u : 0u)) != 0);
        } else if (kind == 5) {
            res = v >> cnt;
            cf = ((v >> (cnt - 1u)) & 1u) != 0;
            of = (v & 0x80000000u) != 0;
        } else {
            res = static_cast<uint32_t>(static_cast<int32_t>(v) >> cnt);
            cf = ((v >> (cnt - 1u)) & 1u) != 0;
            of = false;
        }
        if (is_mem) wr32(addr, res);
        else regs[mrm & 7] = res;
        uint32_t f = cpu_.eflags & ~kLogicFlagsMask;
        if (cf) f |= FLAG_CF;
        if (cnt == 1u && of) f |= FLAG_OF;
        if (res == 0) f |= FLAG_ZF;
        if (res & 0x80000000u) f |= FLAG_SF;
        if (kParityEven[res & 0xFFu]) f |= FLAG_PF;
        cpu_.eflags = f;
        lf_op = LF_NONE;
    }
    DISPATCH_NEXT();
}

L_69:
L_6B: { // IMUL r32, r/m32, imm32/imm8
    uint8_t mrm = mem[eip++];
    int32_t a = static_cast<int32_t>(((mrm >> 6) == 3) ? regs[mrm & 7] : rd32(decode_ea32(mrm)));
    int32_t b = (op == 0x69) ? static_cast<int32_t>(f32()) : static_cast<int32_t>(static_cast<int8_t>(mem[eip++]));
    int64_t p = static_cast<int64_t>(a) * static_cast<int64_t>(b);
    regs[(mrm >> 3) & 7] = static_cast<uint32_t>(p);
    materialize_flags();
    bool ovf = (p != static_cast<int32_t>(p));
    if (ovf) cpu_.eflags |= (FLAG_CF | FLAG_OF);
    else cpu_.eflags &= ~(FLAG_CF | FLAG_OF);
    DISPATCH_NEXT();
}

L_0F: {
    uint8_t op2 = mem[eip++];
    if (op2 >= 0x80 && op2 <= 0x8F) {
        int32_t rel = static_cast<int32_t>(f32());
        if (eval_cond_fast(op2 & 0x0F)) {
            eip = static_cast<uint32_t>(static_cast<int64_t>(eip) + rel);
            CHECK_EIP_AND_NEXT();
        }
        DISPATCH_NEXT();
    }
    if (op2 == 0xB6) { // MOVZX r32, r/m8
        uint8_t mrm = mem[eip++];
        uint32_t v = ((mrm >> 6) == 3) ? get_r8(mrm & 7) : rd8(decode_ea32(mrm));
        regs[(mrm >> 3) & 7] = v;
        DISPATCH_NEXT();
    }
    if (op2 == 0xB7) { // MOVZX r32, r/m16
        uint8_t mrm = mem[eip++];
        uint32_t v = ((mrm >> 6) == 3) ? (regs[mrm & 7] & 0xFFFFu) : rd16(decode_ea32(mrm));
        regs[(mrm >> 3) & 7] = v;
        DISPATCH_NEXT();
    }
    if (op2 == 0xBE) { // MOVSX r32, r/m8
        uint8_t mrm = mem[eip++];
        uint8_t raw = ((mrm >> 6) == 3) ? get_r8(mrm & 7) : rd8(decode_ea32(mrm));
        regs[(mrm >> 3) & 7] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
        DISPATCH_NEXT();
    }
    if (op2 == 0xBF) { // MOVSX r32, r/m16
        uint8_t mrm = mem[eip++];
        uint16_t raw = ((mrm >> 6) == 3) ? static_cast<uint16_t>(regs[mrm & 7] & 0xFFFFu) : rd16(decode_ea32(mrm));
        regs[(mrm >> 3) & 7] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
        DISPATCH_NEXT();
    }
    if (op2 == 0xAF) { // IMUL r32, r/m32
        uint8_t mrm = mem[eip++];
        uint8_t reg = (mrm >> 3) & 7;
        int32_t a = static_cast<int32_t>(regs[reg]);
        int32_t b = static_cast<int32_t>(((mrm >> 6) == 3) ? regs[mrm & 7] : rd32(decode_ea32(mrm)));
        int64_t p = static_cast<int64_t>(a) * static_cast<int64_t>(b);
        regs[reg] = static_cast<uint32_t>(p);
        materialize_flags();
        bool ovf = (p != static_cast<int32_t>(p));
        if (ovf) cpu_.eflags |= (FLAG_CF | FLAG_OF);
        else cpu_.eflags &= ~(FLAG_CF | FLAG_OF);
        DISPATCH_NEXT();
    }
    if (op2 >= 0x90 && op2 <= 0x9F) { // SETcc r/m8
        uint8_t mrm = mem[eip++];
        uint8_t v = eval_cond_fast(op2 & 0x0F) ? 1u : 0u;
        if ((mrm >> 6) == 3) set_r8(mrm & 7, v);
        else wr8(decode_ea32(mrm), v);
        DISPATCH_NEXT();
    }
    if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD) { // SHLD / SHRD r/m32, r32, imm8/CL
        uint8_t mrm = mem[eip++];
        uint8_t reg = (mrm >> 3) & 7;
        uint32_t addr = 0;
        bool is_mem = ((mrm >> 6) != 3);
        uint32_t dst = is_mem ? rd32(addr = decode_ea32(mrm)) : regs[mrm & 7];
        uint32_t src = regs[reg];
        uint8_t cnt = ((op2 & 1u) == 0) ? (mem[eip++] & 31u) : static_cast<uint8_t>(regs[1] & 31u);
        if (cnt != 0) {
            uint32_t res = 0;
            bool cf = false;
            if (op2 == 0xA4 || op2 == 0xA5) { // SHLD
                cf = ((dst >> (32u - cnt)) & 1u) != 0;
                res = (dst << cnt) | (src >> (32u - cnt));
            } else { // SHRD
                cf = ((dst >> (cnt - 1u)) & 1u) != 0;
                res = (dst >> cnt) | (src << (32u - cnt));
            }
            if (is_mem) wr32(addr, res);
            else regs[mrm & 7] = res;
            uint32_t f = cpu_.eflags & ~kLogicFlagsMask;
            if (cf) f |= FLAG_CF;
            if (res == 0) f |= FLAG_ZF;
            if (res & 0x80000000u) f |= FLAG_SF;
            if (kParityEven[res & 0xFFu]) f |= FLAG_PF;
            cpu_.eflags = f;
            lf_op = LF_NONE;
        }
        DISPATCH_NEXT();
    }
    eip--; // rewind op2 so L_slow sees 0x0F
    goto L_slow;
}

L_F3: { // Fast bulk forward REP MOVSB/MOVSD/STOSB/STOSD (with 2-core parallel >= 32KB screen blits/clears!)
    if (__builtin_expect(parallel_raster_.has_pending_batch(), 0)) {
        parallel_raster_.FlushBatch(mem, mem_size);
        in_poly_scan = false;
    }
    uint8_t sub = mem[eip];
    if (!cpu_.df() && (sub == 0xA4 || sub == 0xA5 || sub == 0xAA || sub == 0xAB)) {
        uint32_t count = regs[1];
        uint32_t elem = (sub & 1u) ? 4u : 1u;
        uint64_t total = static_cast<uint64_t>(count) * elem;
        if (sub == 0xA4 || sub == 0xA5) {
            uint64_t s = regs[6], d = regs[7];
            if (s + total <= mem_size && d + total <= mem_size) {
                eip++;
                if (total > 0) {
                    if (d + total <= s || s + total <= d) {
                        parallel_raster_.ParallelMemcpy(mem + d, mem + s, static_cast<uint32_t>(total));
                    } else {
                        for (uint64_t k = 0; k < total; ++k) mem[d + k] = mem[s + k];
                    }
                    if (d < 0xC0000u && d + total > 0xA0000u) {
                        uint32_t vs = static_cast<uint32_t>(std::max<uint64_t>(d, 0xA0000u));
                        uint32_t ve = static_cast<uint32_t>(std::min<uint64_t>(d + total, 0xC0000u));
                        if (cpu_.vesa_bank_ptr && ve <= 0xB0000u) {
                            parallel_raster_.ParallelMemcpy(cpu_.vesa_bank_ptr + (vs - 0xA0000u), mem + vs, ve - vs);
                            cpu_.vesa_bank_dirty = true;
                            cpu_.vesa_bank_bytes += (ve - vs);
                        } else if (cpu_.hal) {
                            cpu_.hal->OnVideoMemoryWrite(vs, ve - vs);
                        }
                    }
                    regs[6] += static_cast<uint32_t>(total);
                    regs[7] += static_cast<uint32_t>(total);
                    regs[1] = 0;
                }
                DISPATCH_NEXT();
            }
        } else {
            uint64_t d = regs[7];
            if (d + total <= mem_size) {
                eip++;
                if (total > 0) {
                    if (elem == 1u) {
                        parallel_raster_.ParallelMemset(mem + d, static_cast<uint8_t>(regs[0] & 0xFFu), static_cast<uint32_t>(total));
                    } else {
                        uint32_t v = regs[0];
                        uint8_t b0 = static_cast<uint8_t>(v & 0xFFu);
                        if (v == (static_cast<uint32_t>(b0) * 0x01010101u)) {
                            parallel_raster_.ParallelMemset(mem + d, b0, static_cast<uint32_t>(total));
                        } else {
                            uint8_t* p = mem + d;
                            for (uint32_t k = 0; k < count; ++k) std::memcpy(p + k * 4u, &v, 4);
                        }
                    }
                    if (d < 0xC0000u && d + total > 0xA0000u) {
                        uint32_t vs = static_cast<uint32_t>(std::max<uint64_t>(d, 0xA0000u));
                        uint32_t ve = static_cast<uint32_t>(std::min<uint64_t>(d + total, 0xC0000u));
                        if (cpu_.vesa_bank_ptr && ve <= 0xB0000u) {
                            parallel_raster_.ParallelMemcpy(cpu_.vesa_bank_ptr + (vs - 0xA0000u), mem + vs, ve - vs);
                            cpu_.vesa_bank_dirty = true;
                            cpu_.vesa_bank_bytes += (ve - vs);
                        } else if (cpu_.hal) {
                            cpu_.hal->OnVideoMemoryWrite(vs, ve - vs);
                        }
                    }
                    regs[7] += static_cast<uint32_t>(total);
                    regs[1] = 0;
                }
                DISPATCH_NEXT();
            }
        }
    }
    goto L_slow;
}

L_FF: { // Group 5: INC/DEC/CALL/JMP/PUSH r/m32
    uint32_t save_eip = eip;
    uint8_t mrm = mem[eip++];
    uint8_t kind = (mrm >> 3) & 7;
    if (__builtin_expect(kind == 3 || kind == 5 || kind == 7, 0)) { eip = save_eip; goto L_slow; }
    uint32_t addr = 0;
    bool is_mem = ((mrm >> 6) != 3);
    uint32_t v = is_mem ? rd32(addr = decode_ea32(mrm)) : regs[mrm & 7];
    switch (kind) {
        case 0:
            sync_cf_only();
            lf_a = v; lf_res = v + 1u; lf_op = LF_INC32;
            if (is_mem) wr32(addr, lf_res); else regs[mrm & 7] = lf_res;
            DISPATCH_NEXT();
        case 1:
            sync_cf_only();
            lf_a = v; lf_res = v - 1u; lf_op = LF_DEC32;
            if (is_mem) wr32(addr, lf_res); else regs[mrm & 7] = lf_res;
            DISPATCH_NEXT();
        case 2: {
            uint32_t sp = regs[4] - 4u;
            regs[4] = sp;
            wr32(sp, eip);
            eip = v;
            CHECK_EIP_AND_NEXT();
        }
        case 4:
            eip = v;
            CHECK_EIP_AND_NEXT();
        case 6: {
            uint32_t sp = regs[4] - 4u;
            regs[4] = sp;
            wr32(sp, v);
            DISPATCH_NEXT();
        }
        default:
            break;
    }
    DISPATCH_NEXT();
}

L_exit:
    if (__builtin_expect(parallel_raster_.has_pending_batch(), 0)) {
        parallel_raster_.FlushBatch(mem, mem_size);
    }
    cpu_.eip = eip;
    materialize_flags();
    return !cpu_.halted;

#undef DISPATCH_NEXT
#undef CHECK_EIP_AND_NEXT
}
#endif

bool RecompRuntime::StepOne() {
    if (__builtin_expect(cpu_.halted || (cpu_.seg_base[1] + cpu_.eip) >= cpu_.mem_size, 0)) {
        cpu_.halted = true;
        return false;
    }

    const uint32_t insn_start_eip = cpu_.eip;
    cpu_.cycle_count++;
    bool op16 = false;
    bool addr16 = false;
    int rep_mode = 0; // 1 = REP/REPE, 2 = REPNE
    int seg_ovr = -1; // 0=ES, 1=CS, 2=SS, 3=DS, 4=FS, 5=GS

    uint8_t op = Fetch8(cpu_);
    if (__builtin_expect(IsPrefixByte(op), 0)) {
        for (int i = 0; i < 6; ++i) {
            if (op == 0x66) op16 = true;
            else if (op == 0x67) addr16 = true;
            else if (op == 0xF3) rep_mode = 1;
            else if (op == 0xF2) rep_mode = 2;
            else if (op == 0xF0) {}
            else if (op == 0x26) seg_ovr = 0;
            else if (op == 0x2E) seg_ovr = 1;
            else if (op == 0x36) seg_ovr = 2;
            else if (op == 0x3E) seg_ovr = 3;
            else if (op == 0x64) seg_ovr = 4;
            else if (op == 0x65) seg_ovr = 5;
            else break;
            op = Fetch8(cpu_);
            if (!IsPrefixByte(op)) break;
        }
    }

    const int bits = op16 ? 16 : 32;

    switch (op) {
    // Standard ALU r/m, r and r, r/m (0x00..0x3B)
    case 0x00: case 0x01: case 0x02: case 0x03:
    case 0x08: case 0x09: case 0x0A: case 0x0B:
    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x18: case 0x19: case 0x1A: case 0x1B:
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x28: case 0x29: case 0x2A: case 0x2B:
    case 0x30: case 0x31: case 0x32: case 0x33:
    case 0x38: case 0x39: case 0x3A: case 0x3B: {
        int kind = (op >> 3) & 7;
        int wbits = (op & 1) ? bits : 8;
        bool dir_reg = (op & 2) != 0;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint32_t a = dir_reg ? ReadReg(cpu_, ea.reg, wbits) : ReadRM(cpu_, ea, wbits);
        uint32_t b = dir_reg ? ReadRM(cpu_, ea, wbits) : ReadReg(cpu_, ea.reg, wbits);
        bool wb = true;
        uint32_t r = ExecAluOp(cpu_, kind, a, b, wbits, wb);
        if (wb) {
            if (dir_reg) WriteReg(cpu_, ea.reg, wbits, r);
            else WriteRM(cpu_, ea, wbits, r);
        }
        return true;
    }

    // ALU AL/EAX, imm (0x04..0x3D)
    case 0x04: case 0x05: case 0x0C: case 0x0D:
    case 0x14: case 0x15: case 0x1C: case 0x1D:
    case 0x24: case 0x25: case 0x2C: case 0x2D:
    case 0x34: case 0x35: case 0x3C: case 0x3D: {
        int kind = (op >> 3) & 7;
        int wbits = (op & 1) ? bits : 8;
        uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
        bool wb = true;
        uint32_t r = ExecAluOp(cpu_, kind, ReadReg(cpu_, 0, wbits), imm, wbits, wb);
        if (wb) WriteReg(cpu_, 0, wbits, r);
        return true;
    }

    // PUSH / POP segment registers (ES=0, CS=1, SS=2, DS=3)
    case 0x06: case 0x0E: case 0x16: case 0x1E: {
        int sreg = (op >> 3) & 3;
        if (op16) cpu_.push16(cpu_.seg[sreg]);
        else cpu_.push32(cpu_.seg[sreg]);
        return true;
    }
    case 0x07: case 0x17: case 0x1F: {
        int sreg = (op >> 3) & 3;
        uint16_t sel = op16 ? cpu_.pop16() : static_cast<uint16_t>(cpu_.pop32());
        LoadSeg(cpu_, sreg, sel);
        return true;
    }

    // BCD adjust (DAA, DAS, AAA, AAS)
    case 0x27: case 0x2F: {
        uint8_t old_al = cpu_.reg8(0);
        bool old_cf = cpu_.cf();
        uint8_t al = old_al;
        if (((al & 0x0Fu) > 9u) || cpu_.af()) {
            al = (op == 0x27) ? static_cast<uint8_t>(al + 6u) : static_cast<uint8_t>(al - 6u);
            cpu_.set_flag(FLAG_AF, true);
            if (op == 0x27 && al < old_al) cpu_.set_flag(FLAG_CF, true);
            if (op == 0x2F && al > old_al) cpu_.set_flag(FLAG_CF, true);
        } else {
            cpu_.set_flag(FLAG_AF, false);
        }
        if (old_al > 0x99u || old_cf) {
            al = (op == 0x27) ? static_cast<uint8_t>(al + 0x60u) : static_cast<uint8_t>(al - 0x60u);
            cpu_.set_flag(FLAG_CF, true);
        } else {
            cpu_.set_flag(FLAG_CF, false);
        }
        cpu_.set_reg8(0, al);
        cpu_.set_flag(FLAG_ZF, al == 0);
        cpu_.set_flag(FLAG_SF, (al & 0x80u) != 0);
        cpu_.set_flag(FLAG_PF, ParityEven(al));
        return true;
    }
    case 0x37: case 0x3F: {
        uint8_t al = cpu_.reg8(0);
        uint8_t ah = cpu_.reg8(4);
        if (((al & 0x0Fu) > 9u) || cpu_.af()) {
            al = (op == 0x37) ? static_cast<uint8_t>(al + 6u) : static_cast<uint8_t>(al - 6u);
            ah = (op == 0x37) ? static_cast<uint8_t>(ah + 1u) : static_cast<uint8_t>(ah - 1u);
            cpu_.set_flag(FLAG_AF, true);
            cpu_.set_flag(FLAG_CF, true);
        } else {
            cpu_.set_flag(FLAG_AF, false);
            cpu_.set_flag(FLAG_CF, false);
        }
        cpu_.set_reg8(0, al & 0x0Fu);
        cpu_.set_reg8(4, ah);
        return true;
    }

    // INC / DEC r32/r16 (0x40..0x4F)
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B:
    case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
        int r = op & 7;
        bool is_dec = (op & 8) != 0;
        bool saved_cf = cpu_.cf();
        uint32_t v = ReadReg(cpu_, r, bits);
        v = is_dec ? SubWithFlags(cpu_, v, 1, 0, bits) : AddWithFlags(cpu_, v, 1, 0, bits);
        cpu_.set_flag(FLAG_CF, saved_cf);
        WriteReg(cpu_, r, bits, v);
        return true;
    }

    // PUSH / POP r32/r16 (0x50..0x5F)
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57: {
        int r = op - 0x50;
        if (op16) cpu_.push16(cpu_.reg16(r));
        else cpu_.push32(cpu_.regs[r]);
        return true;
    }
    case 0x58: case 0x59: case 0x5A: case 0x5B:
    case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
        int r = op - 0x58;
        if (op16) cpu_.set_reg16(r, cpu_.pop16());
        else cpu_.regs[r] = cpu_.pop32();
        return true;
    }

    // PUSHAD/PUSHA, POPAD/POPA, PUSHFD/PUSHF, POPFD/POPF
    case 0x60:
        if (op16) {
            uint16_t sp = cpu_.reg16(4);
            cpu_.push16(cpu_.reg16(0)); cpu_.push16(cpu_.reg16(1));
            cpu_.push16(cpu_.reg16(2)); cpu_.push16(cpu_.reg16(3));
            cpu_.push16(sp);            cpu_.push16(cpu_.reg16(5));
            cpu_.push16(cpu_.reg16(6)); cpu_.push16(cpu_.reg16(7));
        } else {
            recomp_pushad(cpu_);
        }
        return true;
    case 0x61:
        if (op16) {
            cpu_.set_reg16(7, cpu_.pop16()); cpu_.set_reg16(6, cpu_.pop16());
            cpu_.set_reg16(5, cpu_.pop16()); (void)cpu_.pop16();
            cpu_.set_reg16(3, cpu_.pop16()); cpu_.set_reg16(2, cpu_.pop16());
            cpu_.set_reg16(1, cpu_.pop16()); cpu_.set_reg16(0, cpu_.pop16());
        } else {
            recomp_popad(cpu_);
        }
        return true;
    case 0x9C:
        if (op16) cpu_.push16(static_cast<uint16_t>(cpu_.eflags & 0xFFFFu));
        else cpu_.push32(cpu_.eflags);
        return true;
    case 0x9D:
        if (op16) cpu_.eflags = (cpu_.eflags & 0xFFFF0000u) | cpu_.pop16();
        else cpu_.eflags = cpu_.pop32();
        return true;

    // SAHF / LAHF / WAIT
    case 0x9E: {
        uint8_t ah = cpu_.reg8(4);
        cpu_.eflags = (cpu_.eflags & ~0x00D5u) | (ah & 0xD5u);
        return true;
    }
    case 0x9F:
        cpu_.set_reg8(4, static_cast<uint8_t>((cpu_.eflags & 0xD5u) | 0x02u));
        return true;
    case 0x9B:
        return true; // FWAIT

    // PUSH imm32/16 / imm8
    case 0x68:
        if (op16) cpu_.push16(Fetch16(cpu_));
        else cpu_.push32(Fetch32(cpu_));
        return true;
    case 0x6A: {
        int32_t imm = static_cast<int8_t>(Fetch8(cpu_));
        if (op16) cpu_.push16(static_cast<uint16_t>(imm));
        else cpu_.push32(static_cast<uint32_t>(imm));
        return true;
    }

    // IMUL r, r/m, imm (0x69 / 0x6B)
    case 0x69: case 0x6B: {
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        int64_t a = op16 ? static_cast<int16_t>(ReadRM(cpu_, ea, 16))
                         : static_cast<int32_t>(ReadRM(cpu_, ea, 32));
        int64_t b = (op == 0x69) ? (op16 ? static_cast<int16_t>(Fetch16(cpu_))
                                         : static_cast<int32_t>(Fetch32(cpu_)))
                                 : static_cast<int8_t>(Fetch8(cpu_));
        int64_t p = a * b;
        WriteReg(cpu_, ea.reg, bits, static_cast<uint32_t>(p));
        bool ovf = op16 ? (p != static_cast<int16_t>(p)) : (p != static_cast<int32_t>(p));
        cpu_.set_flag(FLAG_CF, ovf);
        cpu_.set_flag(FLAG_OF, ovf);
        return true;
    }

    // INS / OUTS (0x6C..0x6F)
    case 0x6C: case 0x6D: case 0x6E: case 0x6F: {
        int wbits = (op & 1) ? bits : 8;
        int step = (wbits / 8) * (cpu_.df() ? -1 : 1);
        uint32_t count = rep_mode ? (addr16 ? cpu_.reg16(1) : cpu_.ecx()) : 1u;
        uint16_t port = cpu_.reg16(2);
        uint32_t src_base = cpu_.seg_base[(seg_ovr >= 0) ? seg_ovr : 3];
        uint32_t dst_base = cpu_.seg_base[0];
        while (count > 0) {
            if (op == 0x6C || op == 0x6D) {
                uint32_t val = cpu_.hal ? cpu_.hal->PortIn(port, wbits / 8) : 0xFFFFFFFFu;
                uint32_t dst = dst_base + (addr16 ? cpu_.reg16(7) : cpu_.edi());
                if (wbits == 8) cpu_.write8(dst, static_cast<uint8_t>(val));
                else if (wbits == 16) cpu_.write16(dst, static_cast<uint16_t>(val));
                else cpu_.write32(dst, val);
                if (addr16) cpu_.set_reg16(7, static_cast<uint16_t>(cpu_.reg16(7) + step));
                else cpu_.edi() += step;
            } else {
                uint32_t src = src_base + (addr16 ? cpu_.reg16(6) : cpu_.esi());
                uint32_t val = (wbits == 8) ? cpu_.read8(src) : (wbits == 16 ? cpu_.read16(src) : cpu_.read32(src));
                if (cpu_.hal) cpu_.hal->PortOut(port, val, wbits / 8);
                if (addr16) cpu_.set_reg16(6, static_cast<uint16_t>(cpu_.reg16(6) + step));
                else cpu_.esi() += step;
            }
            count--;
        }
        if (rep_mode) {
            if (addr16) cpu_.set_reg16(1, 0);
            else cpu_.ecx() = 0;
        }
        return true;
    }

    // Jcc short (0x70..0x7F)
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B:
    case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        int8_t rel = static_cast<int8_t>(Fetch8(cpu_));
        if (EvalCond(cpu_, op & 0x0F)) {
            cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        }
        return true;
    }

    // Group 1 ALU r/m, imm (0x80..0x83)
    case 0x80: case 0x81: case 0x82: case 0x83: {
        int wbits = (op == 0x80 || op == 0x82) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint32_t imm = 0;
        if (op == 0x81) imm = (wbits == 16) ? Fetch16(cpu_) : Fetch32(cpu_);
        else if (op == 0x83) imm = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(Fetch8(cpu_))));
        else imm = Fetch8(cpu_);
        bool wb = true;
        uint32_t r = ExecAluOp(cpu_, ea.reg, ReadRM(cpu_, ea, wbits), imm, wbits, wb);
        if (wb) WriteRM(cpu_, ea, wbits, r);
        return true;
    }

    // TEST (0x84 / 0x85)
    case 0x84: case 0x85: {
        int wbits = (op == 0x84) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        SetFlagsLogic(cpu_, ReadRM(cpu_, ea, wbits) & ReadReg(cpu_, ea.reg, wbits), wbits);
        return true;
    }

    // XCHG (0x86 / 0x87 / 0x91..0x97) & NOP (0x90)
    case 0x86: case 0x87: {
        int wbits = (op == 0x86) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint32_t a = ReadRM(cpu_, ea, wbits);
        uint32_t b = ReadReg(cpu_, ea.reg, wbits);
        WriteRM(cpu_, ea, wbits, b);
        WriteReg(cpu_, ea.reg, wbits, a);
        return true;
    }
    case 0x90:
        return true; // NOP
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
        int r = op - 0x90;
        uint32_t t = ReadReg(cpu_, 0, bits);
        WriteReg(cpu_, 0, bits, ReadReg(cpu_, r, bits));
        WriteReg(cpu_, r, bits, t);
        return true;
    }

    // MOV r/m, r | r, r/m (0x88..0x8B) & LEA (0x8D) & MOV seg (0x8C/0x8E) & POP r/m (0x8F)
    case 0x88: case 0x89: case 0x8A: case 0x8B: {
        int wbits = (op & 1) ? bits : 8;
        bool dir_reg = (op & 2) != 0;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        if (dir_reg) WriteReg(cpu_, ea.reg, wbits, ReadRM(cpu_, ea, wbits));
        else WriteRM(cpu_, ea, wbits, ReadReg(cpu_, ea.reg, wbits));
        return true;
    }
    case 0x8C: {
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        WriteRM(cpu_, ea, 16, cpu_.seg[ea.reg & 7]);
        return true;
    }
    case 0x8E: {
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        LoadSeg(cpu_, ea.reg & 7, static_cast<uint16_t>(ReadRM(cpu_, ea, 16)));
        return true;
    }
    case 0x8D: {
        EA ea = DecodeEA(cpu_, addr16, seg_ovr, /*ignore_seg=*/true);
        WriteReg(cpu_, ea.reg, bits, ea.addr);
        return true;
    }
    case 0x8F: {
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint32_t v = op16 ? cpu_.pop16() : cpu_.pop32();
        WriteRM(cpu_, ea, bits, v);
        return true;
    }

    // CBW/CWDE (0x98), CWD/CDQ (0x99), CALL FAR ptr (0x9A)
    case 0x98:
        if (op16) cpu_.set_reg16(0, static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(cpu_.reg8(0)))));
        else cpu_.eax() = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(cpu_.reg16(0))));
        return true;
    case 0x99:
        if (op16) cpu_.set_reg16(2, (cpu_.reg16(0) & 0x8000u) ? 0xFFFFu : 0x0000u);
        else cpu_.edx() = (cpu_.eax() & 0x80000000u) ? 0xFFFFFFFFu : 0x00000000u;
        return true;
    case 0x9A: {
        uint32_t new_eip = op16 ? Fetch16(cpu_) : Fetch32(cpu_);
        uint16_t new_cs = Fetch16(cpu_);
        if (op16) { cpu_.push16(cpu_.seg[1]); cpu_.push16(static_cast<uint16_t>(cpu_.eip)); }
        else { cpu_.push32(cpu_.seg[1]); cpu_.push32(cpu_.eip); }
        LoadSeg(cpu_, 1, new_cs);
        cpu_.eip = new_eip;
        return true;
    }

    // MOV moffs (0xA0..0xA3)
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
        uint32_t sbase = cpu_.seg_base[(seg_ovr >= 0) ? seg_ovr : 3];
        uint32_t addr = sbase + (addr16 ? Fetch16(cpu_) : Fetch32(cpu_));
        int wbits = (op & 1) ? bits : 8;
        if (op <= 0xA1) WriteReg(cpu_, 0, wbits, wbits == 8 ? cpu_.read8(addr) : (wbits == 16 ? cpu_.read16(addr) : cpu_.read32(addr)));
        else {
            uint32_t v = ReadReg(cpu_, 0, wbits);
            if (wbits == 8) cpu_.write8(addr, static_cast<uint8_t>(v));
            else if (wbits == 16) cpu_.write16(addr, static_cast<uint16_t>(v));
            else cpu_.write32(addr, v);
        }
        return true;
    }

    // String ops (MOVS / CMPS / STOS / LODS / SCAS)
    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF: {
        int wbits = (op & 1) ? bits : 8;
        int elem_bytes = wbits / 8;
        int step = elem_bytes * (cpu_.df() ? -1 : 1);
        uint32_t count = rep_mode ? (addr16 ? cpu_.reg16(1) : cpu_.ecx()) : 1u;
        uint32_t src_base = cpu_.seg_base[(seg_ovr >= 0) ? seg_ovr : 3];
        uint32_t dst_base = cpu_.seg_base[0];

        // Fast bulk path for forward REP MOVS / REP STOS in 32-bit addressing
        if (rep_mode && count > 1 && !cpu_.df() && !addr16) {
            uint64_t total_bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(elem_bytes);
            if ((op == 0xA4 || op == 0xA5)) {
                uint64_t s = static_cast<uint64_t>(src_base) + cpu_.esi();
                uint64_t d = static_cast<uint64_t>(dst_base) + cpu_.edi();
                if (s + total_bytes <= cpu_.mem_size && d + total_bytes <= cpu_.mem_size) {
                    if (d + total_bytes <= s || s + total_bytes <= d) {
                        std::memcpy(&cpu_.mem[d], &cpu_.mem[s], static_cast<size_t>(total_bytes));
                    } else {
                        for (uint64_t k = 0; k < total_bytes; ++k) cpu_.mem[d + k] = cpu_.mem[s + k];
                    }
                    if (cpu_.hal && d < 0xC0000u && d + total_bytes > 0xA0000u) {
                        uint32_t vstart = static_cast<uint32_t>(std::max<uint64_t>(d, 0xA0000u));
                        uint32_t vend = static_cast<uint32_t>(std::min<uint64_t>(d + total_bytes, 0xC0000u));
                        cpu_.hal->OnVideoMemoryWrite(vstart, vend - vstart);
                    }
                    cpu_.esi() += static_cast<uint32_t>(total_bytes);
                    cpu_.edi() += static_cast<uint32_t>(total_bytes);
                    cpu_.ecx() = 0;
                    return true;
                }
            } else if ((op == 0xAA || op == 0xAB)) {
                uint64_t d = static_cast<uint64_t>(dst_base) + cpu_.edi();
                if (d + total_bytes <= cpu_.mem_size) {
                    if (wbits == 8) {
                        std::memset(&cpu_.mem[d], cpu_.reg8(0), static_cast<size_t>(total_bytes));
                    } else if (wbits == 16) {
                        uint16_t v = cpu_.reg16(0);
                        uint8_t* ptr = &cpu_.mem[d];
                        for (uint32_t k = 0; k < count; ++k) std::memcpy(ptr + k * 2u, &v, 2);
                    } else {
                        uint32_t v = cpu_.eax();
                        uint8_t* ptr = &cpu_.mem[d];
                        for (uint32_t k = 0; k < count; ++k) std::memcpy(ptr + k * 4u, &v, 4);
                    }
                    if (cpu_.hal && d < 0xC0000u && d + total_bytes > 0xA0000u) {
                        uint32_t vstart = static_cast<uint32_t>(std::max<uint64_t>(d, 0xA0000u));
                        uint32_t vend = static_cast<uint32_t>(std::min<uint64_t>(d + total_bytes, 0xC0000u));
                        cpu_.hal->OnVideoMemoryWrite(vstart, vend - vstart);
                    }
                    cpu_.edi() += static_cast<uint32_t>(total_bytes);
                    cpu_.ecx() = 0;
                    return true;
                }
            }
        }

        auto get_si = [&]() -> uint32_t { return addr16 ? cpu_.reg16(6) : cpu_.esi(); };
        auto get_di = [&]() -> uint32_t { return addr16 ? cpu_.reg16(7) : cpu_.edi(); };
        auto adv_si = [&]() { if (addr16) cpu_.set_reg16(6, static_cast<uint16_t>(cpu_.reg16(6) + step)); else cpu_.esi() += step; };
        auto adv_di = [&]() { if (addr16) cpu_.set_reg16(7, static_cast<uint16_t>(cpu_.reg16(7) + step)); else cpu_.edi() += step; };

        while (count > 0) {
            if (op == 0xA4 || op == 0xA5) {
                uint32_t s = src_base + get_si();
                uint32_t d = dst_base + get_di();
                uint32_t v = (wbits == 8) ? cpu_.read8(s) : (wbits == 16 ? cpu_.read16(s) : cpu_.read32(s));
                if (wbits == 8) cpu_.write8(d, static_cast<uint8_t>(v));
                else if (wbits == 16) cpu_.write16(d, static_cast<uint16_t>(v));
                else cpu_.write32(d, v);
                adv_si();
                adv_di();
            } else if (op == 0xA6 || op == 0xA7) {
                uint32_t s = src_base + get_si();
                uint32_t d = dst_base + get_di();
                uint32_t a = (wbits == 8) ? cpu_.read8(s) : (wbits == 16 ? cpu_.read16(s) : cpu_.read32(s));
                uint32_t b = (wbits == 8) ? cpu_.read8(d) : (wbits == 16 ? cpu_.read16(d) : cpu_.read32(d));
                SubWithFlags(cpu_, a, b, 0, wbits);
                adv_si();
                adv_di();
                count--;
                if (rep_mode == 1 && !cpu_.zf()) break;
                if (rep_mode == 2 && cpu_.zf()) break;
                continue;
            } else if (op == 0xAA || op == 0xAB) {
                uint32_t d = dst_base + get_di();
                uint32_t v = ReadReg(cpu_, 0, wbits);
                if (wbits == 8) cpu_.write8(d, static_cast<uint8_t>(v));
                else if (wbits == 16) cpu_.write16(d, static_cast<uint16_t>(v));
                else cpu_.write32(d, v);
                adv_di();
            } else if (op == 0xAC || op == 0xAD) {
                uint32_t s = src_base + get_si();
                uint32_t v = (wbits == 8) ? cpu_.read8(s) : (wbits == 16 ? cpu_.read16(s) : cpu_.read32(s));
                WriteReg(cpu_, 0, wbits, v);
                adv_si();
            } else if (op == 0xAE || op == 0xAF) {
                uint32_t d = dst_base + get_di();
                uint32_t b = (wbits == 8) ? cpu_.read8(d) : (wbits == 16 ? cpu_.read16(d) : cpu_.read32(d));
                SubWithFlags(cpu_, ReadReg(cpu_, 0, wbits), b, 0, wbits);
                adv_di();
                count--;
                if (rep_mode == 1 && !cpu_.zf()) break;
                if (rep_mode == 2 && cpu_.zf()) break;
                continue;
            }
            count--;
        }
        if (rep_mode) {
            if (addr16) cpu_.set_reg16(1, static_cast<uint16_t>(count));
            else cpu_.ecx() = count;
        }
        return true;
    }

    // TEST AL/EAX, imm (0xA8 / 0xA9)
    case 0xA8: case 0xA9: {
        int wbits = (op == 0xA8) ? 8 : bits;
        uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
        SetFlagsLogic(cpu_, ReadReg(cpu_, 0, wbits) & imm, wbits);
        return true;
    }

    // MOV reg, imm (0xB0..0xBF)
    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        cpu_.set_reg8(op - 0xB0, Fetch8(cpu_));
        return true;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
        int r = op - 0xB8;
        WriteReg(cpu_, r, bits, op16 ? Fetch16(cpu_) : Fetch32(cpu_));
        return true;
    }

    // Shifts (0xC0, 0xC1, 0xD0..0xD3)
    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
        int wbits = (op == 0xC0 || op == 0xD0 || op == 0xD2) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint8_t cnt = (op == 0xC0 || op == 0xC1) ? Fetch8(cpu_)
                    : ((op == 0xD0 || op == 0xD1) ? 1 : cpu_.reg8(1));
        uint32_t res = ExecShiftOp(cpu_, ea.reg, ReadRM(cpu_, ea, wbits), cnt, wbits);
        WriteRM(cpu_, ea, wbits, res);
        return true;
    }

    // RET / RETF / ENTER / LEAVE / LES / LDS / IRET
    case 0xC3: cpu_.eip = op16 ? cpu_.pop16() : cpu_.pop32(); return true;
    case 0xC2: { uint16_t imm = Fetch16(cpu_); cpu_.eip = op16 ? cpu_.pop16() : cpu_.pop32(); cpu_.esp() += imm; return true; }
    case 0xCA: {
        uint16_t imm = Fetch16(cpu_);
        cpu_.eip = op16 ? cpu_.pop16() : cpu_.pop32();
        LoadSeg(cpu_, 1, op16 ? cpu_.pop16() : static_cast<uint16_t>(cpu_.pop32()));
        cpu_.esp() += imm;
        return true;
    }
    case 0xCB:
        cpu_.eip = op16 ? cpu_.pop16() : cpu_.pop32();
        LoadSeg(cpu_, 1, op16 ? cpu_.pop16() : static_cast<uint16_t>(cpu_.pop32()));
        return true;
    case 0xC4: case 0xC5: { // LES / LDS
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint32_t off = op16 ? cpu_.read16(ea.addr) : cpu_.read32(ea.addr);
        uint16_t sel = cpu_.read16(ea.addr + (op16 ? 2u : 4u));
        WriteReg(cpu_, ea.reg, bits, off);
        LoadSeg(cpu_, (op == 0xC4) ? 0 : 3, sel);
        return true;
    }
    case 0xC8: { // ENTER
        uint16_t alloc_sz = Fetch16(cpu_);
        uint8_t nest = Fetch8(cpu_) & 31u;
        cpu_.push32(cpu_.ebp());
        uint32_t frame = cpu_.esp();
        if (nest > 0) {
            for (uint8_t i = 1; i < nest; ++i) {
                cpu_.ebp() -= 4;
                cpu_.push32(cpu_.read32(cpu_.ebp()));
            }
            cpu_.push32(frame);
        }
        cpu_.ebp() = frame;
        cpu_.esp() -= alloc_sz;
        return true;
    }
    case 0xC9: cpu_.esp() = cpu_.ebp(); cpu_.ebp() = op16 ? cpu_.pop16() : cpu_.pop32(); return true;
    case 0xCF: // IRETD / IRET
        if (op16) {
            cpu_.eip = cpu_.pop16();
            LoadSeg(cpu_, 1, cpu_.pop16());
            cpu_.eflags = (cpu_.eflags & 0xFFFF0000u) | cpu_.pop16();
        } else {
            cpu_.eip = cpu_.pop32();
            LoadSeg(cpu_, 1, static_cast<uint16_t>(cpu_.pop32()));
            cpu_.eflags = cpu_.pop32();
        }
        return true;

    // MOV r/m, imm (0xC6 / 0xC7)
    case 0xC6: case 0xC7: {
        int wbits = (op == 0xC6) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
        WriteRM(cpu_, ea, wbits, imm);
        return true;
    }

    // INT imm8 (0xCD) / INTO (0xCE)
    case 0xCD: {
        uint8_t vec = Fetch8(cpu_);
        if (cpu_.hal) cpu_.hal->OnInterrupt(vec, cpu_);
        return true;
    }
    case 0xCE:
        if (cpu_.of() && cpu_.hal) cpu_.hal->OnInterrupt(4, cpu_);
        return true;

    // AAM / AAD / XLATB
    case 0xD4: {
        uint8_t base = Fetch8(cpu_);
        if (base != 0) {
            uint8_t al = cpu_.reg8(0);
            cpu_.set_reg8(4, static_cast<uint8_t>(al / base));
            cpu_.set_reg8(0, static_cast<uint8_t>(al % base));
            SetFlagsLogic(cpu_, cpu_.reg8(0), 8);
        }
        return true;
    }
    case 0xD5: {
        uint8_t base = Fetch8(cpu_);
        uint8_t al = static_cast<uint8_t>((cpu_.reg8(0) + cpu_.reg8(4) * base) & 0xFFu);
        cpu_.set_reg8(0, al);
        cpu_.set_reg8(4, 0);
        SetFlagsLogic(cpu_, al, 8);
        return true;
    }
    case 0xD7: {
        uint32_t sbase = cpu_.seg_base[(seg_ovr >= 0) ? seg_ovr : 3];
        uint32_t idx = (addr16 ? cpu_.reg16(3) : cpu_.ebx()) + cpu_.reg8(0);
        cpu_.set_reg8(0, cpu_.read8(sbase + idx));
        return true;
    }

    // CALL / JMP rel / JMP FAR
    case 0xE8: {
        int32_t rel = op16 ? static_cast<int16_t>(Fetch16(cpu_)) : static_cast<int32_t>(Fetch32(cpu_));
        if (op16) cpu_.push16(static_cast<uint16_t>(cpu_.eip));
        else cpu_.push32(cpu_.eip);
        cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }
    case 0xE9: {
        int32_t rel = op16 ? static_cast<int16_t>(Fetch16(cpu_)) : static_cast<int32_t>(Fetch32(cpu_));
        cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }
    case 0xEA: {
        uint32_t new_eip = op16 ? Fetch16(cpu_) : Fetch32(cpu_);
        uint16_t new_cs = Fetch16(cpu_);
        LoadSeg(cpu_, 1, new_cs);
        cpu_.eip = new_eip;
        return true;
    }
    case 0xEB: {
        int8_t rel = static_cast<int8_t>(Fetch8(cpu_));
        cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }

    // LOOP / JECXZ (0xE0..0xE3)
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: {
        int8_t rel = static_cast<int8_t>(Fetch8(cpu_));
        bool take = false;
        uint32_t cnt = addr16 ? cpu_.reg16(1) : cpu_.ecx();
        if (op == 0xE3) {
            take = (cnt == 0);
        } else {
            cnt--;
            if (addr16) cpu_.set_reg16(1, static_cast<uint16_t>(cnt));
            else cpu_.ecx() = cnt;
            if (op == 0xE2) take = (cnt != 0);
            else if (op == 0xE1) take = (cnt != 0 && cpu_.zf());
            else take = (cnt != 0 && !cpu_.zf());
        }
        if (take) cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }

    // IN / OUT
    case 0xE4: case 0xE5: case 0xEC: case 0xED: {
        uint16_t port = (op <= 0xE5) ? Fetch8(cpu_) : cpu_.reg16(2);
        int wbits = (op & 1) ? bits : 8;
        uint32_t val = cpu_.hal ? cpu_.hal->PortIn(port, wbits / 8) : 0xFFFFFFFFu;
        WriteReg(cpu_, 0, wbits, val);
        return true;
    }
    case 0xE6: case 0xE7: case 0xEE: case 0xEF: {
        uint16_t port = (op <= 0xE7) ? Fetch8(cpu_) : cpu_.reg16(2);
        int wbits = (op & 1) ? bits : 8;
        if (cpu_.hal) cpu_.hal->PortOut(port, ReadReg(cpu_, 0, wbits), wbits / 8);
        return true;
    }

    // Flags & Halt
    case 0xF5: cpu_.set_flag(FLAG_CF, !cpu_.cf()); return true;
    case 0xF8: cpu_.set_flag(FLAG_CF, false); return true;
    case 0xF9: cpu_.set_flag(FLAG_CF, true); return true;
    case 0xFA: cpu_.set_flag(FLAG_IF, false); return true; // CLI
    case 0xFB: cpu_.set_flag(FLAG_IF, true); return true;  // STI
    case 0xFC: cpu_.set_flag(FLAG_DF, false); return true;
    case 0xFD: cpu_.set_flag(FLAG_DF, true); return true;
    case 0xCC: case 0xF4: cpu_.halted = true; return false;

    // Group 3 (0xF6 / 0xF7)
    case 0xF6: case 0xF7: {
        int wbits = (op == 0xF6) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        uint32_t val = ReadRM(cpu_, ea, wbits);
        switch (ea.reg) {
            case 0:
            case 1: {
                uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
                SetFlagsLogic(cpu_, val & imm, wbits);
                break;
            }
            case 2: WriteRM(cpu_, ea, wbits, ~val); break;
            case 3: {
                uint32_t res = SubWithFlags(cpu_, 0, val, 0, wbits);
                cpu_.set_flag(FLAG_CF, val != 0);
                WriteRM(cpu_, ea, wbits, res);
                break;
            }
            case 4: { // MUL
                uint64_t p = static_cast<uint64_t>(ReadReg(cpu_, 0, wbits)) * static_cast<uint64_t>(val);
                bool hi = false;
                if (wbits == 8) { cpu_.set_reg16(0, static_cast<uint16_t>(p)); hi = (p >> 8) != 0; }
                else if (wbits == 16) { cpu_.set_reg16(0, static_cast<uint16_t>(p)); cpu_.set_reg16(2, static_cast<uint16_t>(p >> 16)); hi = (p >> 16) != 0; }
                else { cpu_.eax() = static_cast<uint32_t>(p); cpu_.edx() = static_cast<uint32_t>(p >> 32); hi = (p >> 32) != 0; }
                cpu_.set_flag(FLAG_CF, hi);
                cpu_.set_flag(FLAG_OF, hi);
                break;
            }
            case 5: { // IMUL
                int64_t sa = (wbits == 8) ? static_cast<int8_t>(cpu_.reg8(0)) : (wbits == 16 ? static_cast<int16_t>(cpu_.reg16(0)) : static_cast<int32_t>(cpu_.eax()));
                int64_t sb = (wbits == 8) ? static_cast<int8_t>(val) : (wbits == 16 ? static_cast<int16_t>(val) : static_cast<int32_t>(val));
                int64_t p = sa * sb;
                bool ovf = false;
                if (wbits == 8) { cpu_.set_reg16(0, static_cast<uint16_t>(p)); ovf = (p != static_cast<int8_t>(p)); }
                else if (wbits == 16) { cpu_.set_reg16(0, static_cast<uint16_t>(p)); cpu_.set_reg16(2, static_cast<uint16_t>(p >> 16)); ovf = (p != static_cast<int16_t>(p)); }
                else { cpu_.eax() = static_cast<uint32_t>(p); cpu_.edx() = static_cast<uint32_t>(p >> 32); ovf = (p != static_cast<int32_t>(p)); }
                cpu_.set_flag(FLAG_CF, ovf);
                cpu_.set_flag(FLAG_OF, ovf);
                break;
            }
            case 6: // DIV
                if (val != 0) {
                    if (wbits == 32) {
                        uint64_t num = (static_cast<uint64_t>(cpu_.edx()) << 32) | cpu_.eax();
                        cpu_.eax() = static_cast<uint32_t>(num / val);
                        cpu_.edx() = static_cast<uint32_t>(num % val);
                    } else if (wbits == 16) {
                        uint32_t num = (static_cast<uint32_t>(cpu_.reg16(2)) << 16) | cpu_.reg16(0);
                        cpu_.set_reg16(0, static_cast<uint16_t>(num / val));
                        cpu_.set_reg16(2, static_cast<uint16_t>(num % val));
                    } else {
                        uint16_t num = cpu_.reg16(0);
                        cpu_.set_reg8(0, static_cast<uint8_t>(num / val));
                        cpu_.set_reg8(4, static_cast<uint8_t>(num % val));
                    }
                }
                break;
            case 7: // IDIV
                if (val != 0) {
                    if (wbits == 32) {
                        int64_t num = static_cast<int64_t>((static_cast<uint64_t>(cpu_.edx()) << 32) | cpu_.eax());
                        int32_t den = static_cast<int32_t>(val);
                        if (!(num == INT64_MIN && den == -1)) {
                            cpu_.eax() = static_cast<uint32_t>(num / den);
                            cpu_.edx() = static_cast<uint32_t>(num % den);
                        }
                    } else if (wbits == 16) {
                        int32_t num = static_cast<int32_t>((static_cast<uint32_t>(cpu_.reg16(2)) << 16) | cpu_.reg16(0));
                        int16_t den = static_cast<int16_t>(val);
                        if (!(num == INT32_MIN && den == -1)) {
                            cpu_.set_reg16(0, static_cast<uint16_t>(num / den));
                            cpu_.set_reg16(2, static_cast<uint16_t>(num % den));
                        }
                    } else {
                        int16_t num = static_cast<int16_t>(cpu_.reg16(0));
                        int8_t den = static_cast<int8_t>(val);
                        if (!(num == INT16_MIN && den == -1)) {
                            cpu_.set_reg8(0, static_cast<uint8_t>(num / den));
                            cpu_.set_reg8(4, static_cast<uint8_t>(num % den));
                        }
                    }
                }
                break;
        }
        return true;
    }

    // Group 4/5 (0xFE / 0xFF)
    case 0xFE: case 0xFF: {
        int wbits = (op == 0xFE) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_ovr);
        switch (ea.reg) {
            case 0: {
                bool cf = cpu_.cf();
                WriteRM(cpu_, ea, wbits, AddWithFlags(cpu_, ReadRM(cpu_, ea, wbits), 1, 0, wbits));
                cpu_.set_flag(FLAG_CF, cf);
                break;
            }
            case 1: {
                bool cf = cpu_.cf();
                WriteRM(cpu_, ea, wbits, SubWithFlags(cpu_, ReadRM(cpu_, ea, wbits), 1, 0, wbits));
                cpu_.set_flag(FLAG_CF, cf);
                break;
            }
            case 2: { // CALL r/m
                uint32_t tgt = ReadRM(cpu_, ea, bits);
                if (op16) cpu_.push16(static_cast<uint16_t>(cpu_.eip));
                else cpu_.push32(cpu_.eip);
                cpu_.eip = tgt;
                break;
            }
            case 3: { // CALL FAR m16:32 / m16:16
                uint32_t tgt_eip = op16 ? cpu_.read16(ea.addr) : cpu_.read32(ea.addr);
                uint16_t tgt_cs = cpu_.read16(ea.addr + (op16 ? 2u : 4u));
                if (op16) { cpu_.push16(cpu_.seg[1]); cpu_.push16(static_cast<uint16_t>(cpu_.eip)); }
                else { cpu_.push32(cpu_.seg[1]); cpu_.push32(cpu_.eip); }
                LoadSeg(cpu_, 1, tgt_cs);
                cpu_.eip = tgt_eip;
                break;
            }
            case 4: // JMP r/m
                cpu_.eip = ReadRM(cpu_, ea, bits);
                break;
            case 5: { // JMP FAR m16:32 / m16:16
                uint32_t tgt_eip = op16 ? cpu_.read16(ea.addr) : cpu_.read32(ea.addr);
                uint16_t tgt_cs = cpu_.read16(ea.addr + (op16 ? 2u : 4u));
                LoadSeg(cpu_, 1, tgt_cs);
                cpu_.eip = tgt_eip;
                break;
            }
            case 6: // PUSH r/m
                if (op16) cpu_.push16(static_cast<uint16_t>(ReadRM(cpu_, ea, 16)));
                else cpu_.push32(ReadRM(cpu_, ea, 32));
                break;
            default:
                break;
        }
        return true;
    }

    // 0x0F two-byte instructions
    case 0x0F: {
        uint8_t op2 = Fetch8(cpu_);
        if (op2 >= 0x80 && op2 <= 0x8F) {
            int32_t rel = op16 ? static_cast<int16_t>(Fetch16(cpu_)) : static_cast<int32_t>(Fetch32(cpu_));
            if (EvalCond(cpu_, op2 & 0x0F)) {
                cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
            }
            return true;
        }
        if (op2 >= 0x90 && op2 <= 0x9F) {
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            WriteRM(cpu_, ea, 8, EvalCond(cpu_, op2 & 0x0F) ? 1u : 0u);
            return true;
        }
        if (op2 == 0xA0) { if (op16) cpu_.push16(cpu_.seg[4]); else cpu_.push32(cpu_.seg[4]); return true; }
        if (op2 == 0xA1) { LoadSeg(cpu_, 4, op16 ? cpu_.pop16() : static_cast<uint16_t>(cpu_.pop32())); return true; }
        if (op2 == 0xA8) { if (op16) cpu_.push16(cpu_.seg[5]); else cpu_.push32(cpu_.seg[5]); return true; }
        if (op2 == 0xA9) { LoadSeg(cpu_, 5, op16 ? cpu_.pop16() : static_cast<uint16_t>(cpu_.pop32())); return true; }
        if (op2 == 0xA2) { // CPUID
            if (cpu_.eax() == 0) {
                cpu_.eax() = 1;
                cpu_.ebx() = 0x756E6547u; // "Genu"
                cpu_.edx() = 0x49656E69u; // "ineI"
                cpu_.ecx() = 0x6C65746Eu; // "ntel"
            } else {
                cpu_.eax() = 0x0000052Bu; // Pentium
                cpu_.ebx() = 0;
                cpu_.ecx() = 0;
                cpu_.edx() = 0x00000001u; // FPU present
            }
            return true;
        }
        if (op2 == 0x31) { // RDTSC
            cpu_.eax() = static_cast<uint32_t>(cpu_.cycle_count & 0xFFFFFFFFu);
            cpu_.edx() = static_cast<uint32_t>(cpu_.cycle_count >> 32);
            return true;
        }
        if (op2 == 0x02 || op2 == 0x03) { // LAR / LSL
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            (void)ReadRM(cpu_, ea, 16);
            WriteReg(cpu_, ea.reg, bits, (op2 == 0x03) ? 0xFFFFFFFFu : 0x0000CF92u);
            cpu_.set_flag(FLAG_ZF, true);
            return true;
        }
        if (op2 == 0x00 || op2 == 0x01) { // SLDT / SMSW etc.
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            if (op2 == 0x01 && ea.reg == 4) WriteRM(cpu_, ea, 16, 0x0001u); // Protected mode bit set
            return true;
        }
        if (op2 == 0xAF) {
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            int64_t a = op16 ? static_cast<int16_t>(ReadReg(cpu_, ea.reg, 16))
                             : static_cast<int32_t>(ReadReg(cpu_, ea.reg, 32));
            int64_t b = op16 ? static_cast<int16_t>(ReadRM(cpu_, ea, 16))
                             : static_cast<int32_t>(ReadRM(cpu_, ea, 32));
            int64_t res = a * b;
            WriteReg(cpu_, ea.reg, bits, static_cast<uint32_t>(res));
            bool ovf = op16 ? (res != static_cast<int16_t>(res)) : (res != static_cast<int32_t>(res));
            cpu_.set_flag(FLAG_CF, ovf);
            cpu_.set_flag(FLAG_OF, ovf);
            return true;
        }
        if (op2 == 0xB2 || op2 == 0xB4 || op2 == 0xB5) { // LSS / LFS / LGS
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            int sreg = (op2 == 0xB2) ? 2 : ((op2 == 0xB4) ? 4 : 5);
            uint32_t off = op16 ? cpu_.read16(ea.addr) : cpu_.read32(ea.addr);
            uint16_t sel = cpu_.read16(ea.addr + (op16 ? 2u : 4u));
            WriteReg(cpu_, ea.reg, bits, off);
            LoadSeg(cpu_, sreg, sel);
            return true;
        }
        if (op2 == 0xB6 || op2 == 0xB7) {
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            uint32_t v = ReadRM(cpu_, ea, (op2 == 0xB6) ? 8 : 16);
            WriteReg(cpu_, ea.reg, bits, v);
            return true;
        }
        if (op2 == 0xBE || op2 == 0xBF) {
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            uint32_t raw = ReadRM(cpu_, ea, (op2 == 0xBE) ? 8 : 16);
            int32_t sv = (op2 == 0xBE) ? static_cast<int8_t>(raw) : static_cast<int16_t>(raw);
            WriteReg(cpu_, ea.reg, bits, static_cast<uint32_t>(sv));
            return true;
        }
        if (op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB || op2 == 0xBA) { // BT/BTS/BTR/BTC
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            int kind = (op2 == 0xBA) ? (ea.reg & 7) : ((op2 == 0xA3) ? 4 : ((op2 == 0xAB) ? 5 : ((op2 == 0xB3) ? 6 : 7)));
            int32_t bit = (op2 == 0xBA) ? static_cast<int32_t>(Fetch8(cpu_) & (bits - 1))
                                        : (op16 ? static_cast<int16_t>(ReadReg(cpu_, ea.reg, 16))
                                                : static_cast<int32_t>(ReadReg(cpu_, ea.reg, 32)));
            EA target = ea;
            if (ea.is_mem && op2 != 0xBA) {
                int32_t byte_off = (bit >= 0) ? (bit / bits) * (bits / 8) : -(((-bit + bits - 1) / bits) * (bits / 8));
                target.addr = static_cast<uint32_t>(static_cast<int64_t>(ea.addr) + byte_off);
            }
            uint32_t bit_idx = static_cast<uint32_t>(bit) & static_cast<uint32_t>(bits - 1);
            uint32_t mask = 1u << bit_idx;
            uint32_t v = ReadRM(cpu_, target, bits);
            cpu_.set_flag(FLAG_CF, (v & mask) != 0);
            if (kind == 5) WriteRM(cpu_, target, bits, v | mask);
            else if (kind == 6) WriteRM(cpu_, target, bits, v & ~mask);
            else if (kind == 7) WriteRM(cpu_, target, bits, v ^ mask);
            return true;
        }
        if (op2 == 0xBC || op2 == 0xBD) { // BSF / BSR
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            uint32_t v = ReadRM(cpu_, ea, bits);
            if (v == 0) {
                cpu_.set_flag(FLAG_ZF, true);
            } else {
                cpu_.set_flag(FLAG_ZF, false);
                uint32_t idx = 0;
                if (op2 == 0xBC) {
                    while (((v >> idx) & 1u) == 0) idx++;
                } else {
                    idx = static_cast<uint32_t>(bits - 1);
                    while (((v >> idx) & 1u) == 0) idx--;
                }
                WriteReg(cpu_, ea.reg, bits, idx);
            }
            return true;
        }
        if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD) { // SHLD / SHRD
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            uint8_t cnt = (op2 == 0xA4 || op2 == 0xAC) ? Fetch8(cpu_) : cpu_.reg8(1);
            cnt &= 31u;
            if (cnt > 0) {
                uint32_t dst = ReadRM(cpu_, ea, bits);
                uint32_t src = ReadReg(cpu_, ea.reg, bits);
                uint32_t mask = (bits == 32) ? 0xFFFFFFFFu : 0xFFFFu;
                uint32_t res = 0;
                bool cf = false;
                if (op2 == 0xA4 || op2 == 0xA5) {
                    if (cnt <= bits) {
                        cf = ((dst >> (bits - cnt)) & 1u) != 0;
                        res = ((cnt == bits ? 0u : (dst << cnt)) | (src >> (bits - cnt))) & mask;
                    }
                } else {
                    if (cnt <= bits) {
                        cf = ((dst >> (cnt - 1)) & 1u) != 0;
                        res = ((cnt == bits ? 0u : (dst >> cnt)) | (src << (bits - cnt))) & mask;
                    }
                }
                WriteRM(cpu_, ea, bits, res);
                cpu_.set_flag(FLAG_CF, cf);
                cpu_.set_flag(FLAG_ZF, res == 0);
                cpu_.set_flag(FLAG_SF, (res & (1u << (bits - 1))) != 0);
                cpu_.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
            }
            return true;
        }
        if (op2 == 0xC0 || op2 == 0xC1) { // XADD
            int wbits = (op2 == 0xC0) ? 8 : bits;
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            uint32_t d = ReadRM(cpu_, ea, wbits);
            uint32_t s = ReadReg(cpu_, ea.reg, wbits);
            uint32_t sum = AddWithFlags(cpu_, d, s, 0, wbits);
            WriteRM(cpu_, ea, wbits, sum);
            WriteReg(cpu_, ea.reg, wbits, d);
            return true;
        }
        if (op2 == 0xB0 || op2 == 0xB1) { // CMPXCHG
            int wbits = (op2 == 0xB0) ? 8 : bits;
            EA ea = DecodeEA(cpu_, addr16, seg_ovr);
            uint32_t acc = ReadReg(cpu_, 0, wbits);
            uint32_t d = ReadRM(cpu_, ea, wbits);
            SubWithFlags(cpu_, acc, d, 0, wbits);
            if (acc == d) WriteRM(cpu_, ea, wbits, ReadReg(cpu_, ea.reg, wbits));
            else WriteReg(cpu_, 0, wbits, d);
            return true;
        }
        if (op2 >= 0xC8 && op2 <= 0xCF) { // BSWAP
            int r = op2 - 0xC8;
            uint32_t v = cpu_.regs[r];
            cpu_.regs[r] = ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
            return true;
        }
        return true;
    }

    // x87 FPU (0xD8..0xDF)
    case 0xD8: case 0xD9: case 0xDA: case 0xDB:
    case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        ExecX87(cpu_, op, addr16, seg_ovr);
        return true;

    default:
        break;
    }

    (void)insn_start_eip;
    return true;
}

} // namespace gp2::recomp
