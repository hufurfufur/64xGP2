#include "recomp_runtime.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gp2::recomp {

thread_local RecompRuntime* RecompRuntime::s_current_ = nullptr;

namespace {

inline bool ParityEven(uint8_t v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return (v & 1u) == 0;
}

inline void SetFlagsLogic(X86CPUState& cpu, uint32_t res, int bits) {
    uint32_t mask = (bits == 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    uint32_t sign = 1u << (bits - 1);
    res &= mask;
    cpu.set_flag(FLAG_CF, false);
    cpu.set_flag(FLAG_OF, false);
    cpu.set_flag(FLAG_ZF, res == 0);
    cpu.set_flag(FLAG_SF, (res & sign) != 0);
    cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
}

inline uint32_t AddWithFlags(X86CPUState& cpu, uint32_t a, uint32_t b, uint32_t carry_in, int bits) {
    uint64_t mask = (bits == 32) ? 0xFFFFFFFFull : ((1ull << bits) - 1ull);
    uint64_t sign = 1ull << (bits - 1);
    uint64_t ua = a & mask;
    uint64_t ub = b & mask;
    uint64_t sum = ua + ub + carry_in;
    uint64_t res = sum & mask;

    cpu.set_flag(FLAG_CF, sum > mask);
    cpu.set_flag(FLAG_ZF, res == 0);
    cpu.set_flag(FLAG_SF, (res & sign) != 0);
    cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
    cpu.set_flag(FLAG_AF, ((ua ^ ub ^ res) & 0x10u) != 0);
    cpu.set_flag(FLAG_OF, (((ua ^ res) & (ub ^ res)) & sign) != 0);
    return static_cast<uint32_t>(res);
}

inline uint32_t SubWithFlags(X86CPUState& cpu, uint32_t a, uint32_t b, uint32_t borrow_in, int bits) {
    uint64_t mask = (bits == 32) ? 0xFFFFFFFFull : ((1ull << bits) - 1ull);
    uint64_t sign = 1ull << (bits - 1);
    uint64_t ua = a & mask;
    uint64_t ub = b & mask;
    uint64_t diff = ua - ub - borrow_in;
    uint64_t res = diff & mask;

    cpu.set_flag(FLAG_CF, ua < ub + borrow_in);
    cpu.set_flag(FLAG_ZF, res == 0);
    cpu.set_flag(FLAG_SF, (res & sign) != 0);
    cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
    cpu.set_flag(FLAG_AF, ((ua ^ ub ^ res) & 0x10u) != 0);
    cpu.set_flag(FLAG_OF, (((ua ^ ub) & (ua ^ res)) & sign) != 0);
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

inline uint8_t Fetch8(X86CPUState& cpu) { return cpu.read8(cpu.eip++); }
inline uint16_t Fetch16(X86CPUState& cpu) { uint16_t v = cpu.read16(cpu.eip); cpu.eip += 2; return v; }
inline uint32_t Fetch32(X86CPUState& cpu) { uint32_t v = cpu.read32(cpu.eip); cpu.eip += 4; return v; }

EA DecodeEA(X86CPUState& cpu, bool addr16, uint32_t seg_base) {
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
    if (addr16) {
        uint16_t off = 0;
        if (mod == 0 && ea.rm == 6) {
            off = Fetch16(cpu);
        } else {
            switch (ea.rm) {
                case 0: off = cpu.reg16(3) + cpu.reg16(6); break;
                case 1: off = cpu.reg16(3) + cpu.reg16(7); break;
                case 2: off = cpu.reg16(5) + cpu.reg16(6); break;
                case 3: off = cpu.reg16(5) + cpu.reg16(7); break;
                case 4: off = cpu.reg16(6); break;
                case 5: off = cpu.reg16(7); break;
                case 6: off = cpu.reg16(5); break;
                case 7: off = cpu.reg16(3); break;
            }
            if (mod == 1) off = static_cast<uint16_t>(off + static_cast<int8_t>(Fetch8(cpu)));
            else if (mod == 2) off = static_cast<uint16_t>(off + static_cast<int16_t>(Fetch16(cpu)));
        }
        ea.addr = seg_base + off;
        return ea;
    }

    uint32_t addr = 0;
    if (ea.rm == 4) {
        uint8_t sib = Fetch8(cpu);
        uint8_t scale = 1u << ((sib >> 6) & 3);
        uint8_t index = (sib >> 3) & 7;
        uint8_t base = sib & 7;
        if (!(base == 5 && mod == 0)) addr += cpu.regs[base];
        if (index != 4) addr += cpu.regs[index] * scale;
        if (base == 5 && mod == 0) addr += Fetch32(cpu);
    } else if (mod == 0 && ea.rm == 5) {
        addr = Fetch32(cpu);
    } else {
        addr = cpu.regs[ea.rm];
    }

    if (mod == 1) addr += static_cast<int32_t>(static_cast<int8_t>(Fetch8(cpu)));
    else if (mod == 2) addr += Fetch32(cpu);

    ea.addr = seg_base + addr;
    return ea;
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
        case 4: // SHL
        case 6:
            cf = ((val >> (bits - count)) & 1u) != 0;
            res = (val << count) & mask;
            cpu.set_flag(FLAG_CF, cf);
            cpu.set_flag(FLAG_ZF, res == 0);
            cpu.set_flag(FLAG_SF, (res & sign) != 0);
            cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
            break;
        case 5: // SHR
            cf = ((val >> (count - 1)) & 1u) != 0;
            res = val >> count;
            cpu.set_flag(FLAG_CF, cf);
            cpu.set_flag(FLAG_ZF, res == 0);
            cpu.set_flag(FLAG_SF, (res & sign) != 0);
            cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
            break;
        case 7: { // SAR
            int32_t sval = (bits == 8) ? static_cast<int8_t>(val)
                         : (bits == 16) ? static_cast<int16_t>(val)
                                        : static_cast<int32_t>(val);
            cf = ((sval >> (count - 1)) & 1) != 0;
            res = static_cast<uint32_t>(sval >> count) & mask;
            cpu.set_flag(FLAG_CF, cf);
            cpu.set_flag(FLAG_ZF, res == 0);
            cpu.set_flag(FLAG_SF, (res & sign) != 0);
            cpu.set_flag(FLAG_PF, ParityEven(static_cast<uint8_t>(res & 0xFFu)));
            break;
        }
        default:
            break;
    }
    return res;
}

} // namespace

void X86CPUState::write8(uint32_t addr, uint8_t v) {
    if (vesa_lfb_ptr && addr >= vesa_lfb_base && addr - vesa_lfb_base < vesa_lfb_size) {
        vesa_lfb_ptr[addr - vesa_lfb_base] = v;
        if (hal) hal->OnVideoMemoryWrite(addr, 1);
        return;
    }
    if (addr < mem_size) {
        mem[addr] = v;
        if (hal && addr >= 0xA0000u && addr < 0xC0000u) {
            hal->OnVideoMemoryWrite(addr, 1);
        }
    }
}

void X86CPUState::write16(uint32_t addr, uint16_t v) {
    write8(addr, static_cast<uint8_t>(v & 0xFFu));
    write8(addr + 1, static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void X86CPUState::write32(uint32_t addr, uint32_t v) {
    if (vesa_lfb_ptr && addr >= vesa_lfb_base && addr - vesa_lfb_base + 4 <= vesa_lfb_size) {
        std::memcpy(&vesa_lfb_ptr[addr - vesa_lfb_base], &v, 4);
        if (hal) hal->OnVideoMemoryWrite(addr, 4);
        return;
    }
    if (addr + 4 <= mem_size) {
        std::memcpy(&mem[addr], &v, 4);
        if (hal && addr >= 0xA0000u && addr < 0xC0000u) {
            hal->OnVideoMemoryWrite(addr, 4);
        }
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

    // Setup minimal DOS PSP & environment block in low conventional memory (0x1000..0x2000)
    constexpr uint32_t kPspAddr = 0x00001000u;
    constexpr uint32_t kEnvAddr = 0x00002000u;
    if (cpu_.mem_size > 0x4000u) {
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

bool RecompRuntime::RunSlice(uint32_t max_steps) {
    s_current_ = this;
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
    }
    if (cpu_.hal) {
        cpu_.hal->OnFrameTick(cpu_);
    }
    return !cpu_.halted;
}

bool RecompRuntime::StepOne() {
    if (cpu_.halted || cpu_.eip >= cpu_.mem_size) {
        cpu_.halted = true;
        return false;
    }

    cpu_.cycle_count++;
    bool op16 = false;
    bool addr16 = false;
    int rep_mode = 0; // 1 = REP/REPE, 2 = REPNE
    uint32_t seg_base = 0;

    for (int i = 0; i < 4; ++i) {
        uint8_t p = cpu_.read8(cpu_.eip);
        if (p == 0x66) { op16 = true; cpu_.eip++; }
        else if (p == 0x67) { addr16 = true; cpu_.eip++; }
        else if (p == 0xF3) { rep_mode = 1; cpu_.eip++; }
        else if (p == 0xF2) { rep_mode = 2; cpu_.eip++; }
        else if (p == 0xF0) { cpu_.eip++; }
        else if (p == 0x26) { seg_base = cpu_.seg_base[0]; cpu_.eip++; }
        else if (p == 0x2E) { seg_base = cpu_.seg_base[1]; cpu_.eip++; }
        else if (p == 0x36) { seg_base = cpu_.seg_base[2]; cpu_.eip++; }
        else if (p == 0x3E) { seg_base = cpu_.seg_base[3]; cpu_.eip++; }
        else if (p == 0x64) { seg_base = cpu_.seg_base[4]; cpu_.eip++; }
        else if (p == 0x65) { seg_base = cpu_.seg_base[5]; cpu_.eip++; }
        else break;
    }

    const int bits = op16 ? 16 : 32;
    const uint8_t op = Fetch8(cpu_);

    // Standard ALU r/m, r and r, r/m (0x00..0x3B)
    if (op <= 0x3B && (op & 0x07) < 4) {
        int kind = (op >> 3) & 7;
        int wbits = (op & 1) ? bits : 8;
        bool dir_reg = (op & 2) != 0;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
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
    if (op <= 0x3D && ((op & 0x07) == 4 || (op & 0x07) == 5)) {
        int kind = (op >> 3) & 7;
        int wbits = (op & 1) ? bits : 8;
        uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
        bool wb = true;
        uint32_t r = ExecAluOp(cpu_, kind, ReadReg(cpu_, 0, wbits), imm, wbits, wb);
        if (wb) WriteReg(cpu_, 0, wbits, r);
        return true;
    }

    // INC / DEC r32 (0x40..0x4F)
    if (op >= 0x40 && op <= 0x4F) {
        int r = op & 7;
        bool is_dec = (op & 8) != 0;
        bool saved_cf = cpu_.cf();
        uint32_t v = ReadReg(cpu_, r, bits);
        v = is_dec ? SubWithFlags(cpu_, v, 1, 0, bits) : AddWithFlags(cpu_, v, 1, 0, bits);
        cpu_.set_flag(FLAG_CF, saved_cf);
        WriteReg(cpu_, r, bits, v);
        return true;
    }

    // PUSH / POP r32 (0x50..0x5F)
    if (op >= 0x50 && op <= 0x57) { cpu_.push32(cpu_.regs[op - 0x50]); return true; }
    if (op >= 0x58 && op <= 0x5F) { cpu_.regs[op - 0x58] = cpu_.pop32(); return true; }

    // PUSHAD / POPAD / PUSHFD / POPFD
    if (op == 0x60) { recomp_pushad(cpu_); return true; }
    if (op == 0x61) { recomp_popad(cpu_); return true; }
    if (op == 0x9C) { cpu_.push32(cpu_.eflags); return true; }
    if (op == 0x9D) { cpu_.eflags = cpu_.pop32(); return true; }

    // PUSH imm32 / imm8
    if (op == 0x68) { cpu_.push32(op16 ? Fetch16(cpu_) : Fetch32(cpu_)); return true; }
    if (op == 0x6A) { cpu_.push32(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(Fetch8(cpu_))))); return true; }

    // IMUL r, r/m, imm (0x69 / 0x6B)
    if (op == 0x69 || op == 0x6B) {
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        int32_t a = static_cast<int32_t>(ReadRM(cpu_, ea, bits));
        int32_t b = (op == 0x69) ? static_cast<int32_t>(op16 ? static_cast<int16_t>(Fetch16(cpu_)) : Fetch32(cpu_))
                                 : static_cast<int8_t>(Fetch8(cpu_));
        int64_t p = static_cast<int64_t>(a) * static_cast<int64_t>(b);
        WriteReg(cpu_, ea.reg, bits, static_cast<uint32_t>(p));
        return true;
    }

    // Jcc short (0x70..0x7F)
    if (op >= 0x70 && op <= 0x7F) {
        int8_t rel = static_cast<int8_t>(Fetch8(cpu_));
        if (EvalCond(cpu_, op & 0x0F)) {
            cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        }
        return true;
    }

    // Group 1 ALU r/m, imm (0x80..0x83)
    if (op >= 0x80 && op <= 0x83) {
        int wbits = (op == 0x80 || op == 0x82) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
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
    if (op == 0x84 || op == 0x85) {
        int wbits = (op == 0x84) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        SetFlagsLogic(cpu_, ReadRM(cpu_, ea, wbits) & ReadReg(cpu_, ea.reg, wbits), wbits);
        return true;
    }

    // XCHG (0x86 / 0x87 / 0x91..0x97)
    if (op == 0x86 || op == 0x87) {
        int wbits = (op == 0x86) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        uint32_t a = ReadRM(cpu_, ea, wbits);
        uint32_t b = ReadReg(cpu_, ea.reg, wbits);
        WriteRM(cpu_, ea, wbits, b);
        WriteReg(cpu_, ea.reg, wbits, a);
        return true;
    }
    if (op >= 0x91 && op <= 0x97) {
        int r = op - 0x90;
        uint32_t t = ReadReg(cpu_, 0, bits);
        WriteReg(cpu_, 0, bits, ReadReg(cpu_, r, bits));
        WriteReg(cpu_, r, bits, t);
        return true;
    }
    if (op == 0x90) return true; // NOP

    // MOV r/m, r | r, r/m (0x88..0x8B) & LEA (0x8D) & MOV seg (0x8C/0x8E)
    if (op >= 0x88 && op <= 0x8B) {
        int wbits = (op & 1) ? bits : 8;
        bool dir_reg = (op & 2) != 0;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        if (dir_reg) WriteReg(cpu_, ea.reg, wbits, ReadRM(cpu_, ea, wbits));
        else WriteRM(cpu_, ea, wbits, ReadReg(cpu_, ea.reg, wbits));
        return true;
    }
    if (op == 0x8C) {
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        WriteRM(cpu_, ea, 16, cpu_.seg[ea.reg & 7]);
        return true;
    }
    if (op == 0x8E) {
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        cpu_.seg[ea.reg & 7] = static_cast<uint16_t>(ReadRM(cpu_, ea, 16));
        return true;
    }
    if (op == 0x8D) {
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        WriteReg(cpu_, ea.reg, bits, ea.addr);
        return true;
    }

    // CBW/CWDE (0x98), CWD/CDQ (0x99)
    if (op == 0x98) {
        if (op16) cpu_.set_reg16(0, static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(cpu_.reg8(0)))));
        else cpu_.eax() = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(cpu_.reg16(0))));
        return true;
    }
    if (op == 0x99) {
        if (op16) cpu_.set_reg16(2, (cpu_.reg16(0) & 0x8000u) ? 0xFFFFu : 0x0000u);
        else cpu_.edx() = (cpu_.eax() & 0x80000000u) ? 0xFFFFFFFFu : 0x00000000u;
        return true;
    }

    // MOV moffs (0xA0..0xA3)
    if (op >= 0xA0 && op <= 0xA3) {
        uint32_t addr = seg_base + (addr16 ? Fetch16(cpu_) : Fetch32(cpu_));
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

    // String ops (MOVS / STOS / LODS / SCAS / CMPS)
    if (op == 0xA4 || op == 0xA5 || op == 0xAA || op == 0xAB || op == 0xAC || op == 0xAD || op == 0xAE || op == 0xAF) {
        int wbits = (op & 1) ? bits : 8;
        int step = (wbits / 8) * (cpu_.df() ? -1 : 1);
        uint32_t count = rep_mode ? cpu_.ecx() : 1u;
        while (count > 0) {
            if (op == 0xA4 || op == 0xA5) {
                uint32_t v = (wbits == 8) ? cpu_.read8(cpu_.esi()) : (wbits == 16 ? cpu_.read16(cpu_.esi()) : cpu_.read32(cpu_.esi()));
                if (wbits == 8) cpu_.write8(cpu_.edi(), static_cast<uint8_t>(v));
                else if (wbits == 16) cpu_.write16(cpu_.edi(), static_cast<uint16_t>(v));
                else cpu_.write32(cpu_.edi(), v);
                cpu_.esi() += step;
                cpu_.edi() += step;
            } else if (op == 0xAA || op == 0xAB) {
                uint32_t v = ReadReg(cpu_, 0, wbits);
                if (wbits == 8) cpu_.write8(cpu_.edi(), static_cast<uint8_t>(v));
                else if (wbits == 16) cpu_.write16(cpu_.edi(), static_cast<uint16_t>(v));
                else cpu_.write32(cpu_.edi(), v);
                cpu_.edi() += step;
            } else if (op == 0xAC || op == 0xAD) {
                uint32_t v = (wbits == 8) ? cpu_.read8(cpu_.esi()) : (wbits == 16 ? cpu_.read16(cpu_.esi()) : cpu_.read32(cpu_.esi()));
                WriteReg(cpu_, 0, wbits, v);
                cpu_.esi() += step;
            } else if (op == 0xAE || op == 0xAF) {
                uint32_t b = (wbits == 8) ? cpu_.read8(cpu_.edi()) : (wbits == 16 ? cpu_.read16(cpu_.edi()) : cpu_.read32(cpu_.edi()));
                SubWithFlags(cpu_, ReadReg(cpu_, 0, wbits), b, 0, wbits);
                cpu_.edi() += step;
                if (rep_mode == 1 && !cpu_.zf()) { count--; break; }
                if (rep_mode == 2 && cpu_.zf()) { count--; break; }
            }
            count--;
        }
        if (rep_mode) cpu_.ecx() = count;
        return true;
    }

    // TEST AL/EAX, imm (0xA8 / 0xA9)
    if (op == 0xA8 || op == 0xA9) {
        int wbits = (op == 0xA8) ? 8 : bits;
        uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
        SetFlagsLogic(cpu_, ReadReg(cpu_, 0, wbits) & imm, wbits);
        return true;
    }

    // MOV reg, imm (0xB0..0xBF)
    if (op >= 0xB0 && op <= 0xB7) { cpu_.set_reg8(op - 0xB0, Fetch8(cpu_)); return true; }
    if (op >= 0xB8 && op <= 0xBF) {
        int r = op - 0xB8;
        WriteReg(cpu_, r, bits, op16 ? Fetch16(cpu_) : Fetch32(cpu_));
        return true;
    }

    // Shifts (0xC0, 0xC1, 0xD0..0xD3)
    if (op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD3)) {
        int wbits = (op == 0xC0 || op == 0xD0 || op == 0xD2) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        uint8_t cnt = (op == 0xC0 || op == 0xC1) ? Fetch8(cpu_)
                    : ((op == 0xD0 || op == 0xD1) ? 1 : cpu_.reg8(1));
        uint32_t res = ExecShiftOp(cpu_, ea.reg, ReadRM(cpu_, ea, wbits), cnt, wbits);
        WriteRM(cpu_, ea, wbits, res);
        return true;
    }

    // RET / RETF / LEAVE
    if (op == 0xC3) { cpu_.eip = cpu_.pop32(); return true; }
    if (op == 0xC2) { uint16_t imm = Fetch16(cpu_); cpu_.eip = cpu_.pop32(); cpu_.esp() += imm; return true; }
    if (op == 0xCB) { cpu_.eip = cpu_.pop32(); cpu_.seg[1] = static_cast<uint16_t>(cpu_.pop32()); return true; }
    if (op == 0xC9) { cpu_.esp() = cpu_.ebp(); cpu_.ebp() = cpu_.pop32(); return true; }

    // MOV r/m, imm (0xC6 / 0xC7)
    if (op == 0xC6 || op == 0xC7) {
        int wbits = (op == 0xC6) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
        WriteRM(cpu_, ea, wbits, imm);
        return true;
    }

    // INT imm8 (0xCD)
    if (op == 0xCD) {
        uint8_t vec = Fetch8(cpu_);
        if (cpu_.hal) cpu_.hal->OnInterrupt(vec, cpu_);
        return true;
    }

    // CALL / JMP rel
    if (op == 0xE8) {
        int32_t rel = static_cast<int32_t>(Fetch32(cpu_));
        cpu_.push32(cpu_.eip);
        cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }
    if (op == 0xE9) {
        int32_t rel = static_cast<int32_t>(Fetch32(cpu_));
        cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }
    if (op == 0xEB) {
        int8_t rel = static_cast<int8_t>(Fetch8(cpu_));
        cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }

    // LOOP / JECXZ (0xE0..0xE3)
    if (op >= 0xE0 && op <= 0xE3) {
        int8_t rel = static_cast<int8_t>(Fetch8(cpu_));
        bool take = false;
        if (op == 0xE3) take = (cpu_.ecx() == 0);
        else {
            cpu_.ecx()--;
            if (op == 0xE2) take = (cpu_.ecx() != 0);
            else if (op == 0xE1) take = (cpu_.ecx() != 0 && cpu_.zf());
            else take = (cpu_.ecx() != 0 && !cpu_.zf());
        }
        if (take) cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
        return true;
    }

    // IN / OUT
    if (op == 0xE4 || op == 0xE5 || op == 0xEC || op == 0xED) {
        uint16_t port = (op <= 0xE5) ? Fetch8(cpu_) : cpu_.reg16(2);
        int wbits = (op & 1) ? bits : 8;
        uint32_t val = cpu_.hal ? cpu_.hal->PortIn(port, wbits / 8) : 0xFFFFFFFFu;
        WriteReg(cpu_, 0, wbits, val);
        return true;
    }
    if (op == 0xE6 || op == 0xE7 || op == 0xEE || op == 0xEF) {
        uint16_t port = (op <= 0xE7) ? Fetch8(cpu_) : cpu_.reg16(2);
        int wbits = (op & 1) ? bits : 8;
        if (cpu_.hal) cpu_.hal->PortOut(port, ReadReg(cpu_, 0, wbits), wbits / 8);
        return true;
    }

    // Flags & Halt
    if (op == 0xF8) { cpu_.set_flag(FLAG_CF, false); return true; }
    if (op == 0xF9) { cpu_.set_flag(FLAG_CF, true); return true; }
    if (op == 0xFA || op == 0xFB) { return true; } // CLI/STI
    if (op == 0xFC) { cpu_.set_flag(FLAG_DF, false); return true; }
    if (op == 0xFD) { cpu_.set_flag(FLAG_DF, true); return true; }
    if (op == 0xCC || op == 0xF4) { cpu_.halted = true; return false; }

    // Group 3 (0xF6 / 0xF7)
    if (op == 0xF6 || op == 0xF7) {
        int wbits = (op == 0xF6) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        uint32_t val = ReadRM(cpu_, ea, wbits);
        switch (ea.reg) {
            case 0:
            case 1: {
                uint32_t imm = (wbits == 8) ? Fetch8(cpu_) : (wbits == 16 ? Fetch16(cpu_) : Fetch32(cpu_));
                SetFlagsLogic(cpu_, val & imm, wbits);
                break;
            }
            case 2: WriteRM(cpu_, ea, wbits, ~val); break;
            case 3: WriteRM(cpu_, ea, wbits, SubWithFlags(cpu_, 0, val, 0, wbits)); break;
            case 4: { // MUL
                uint64_t p = static_cast<uint64_t>(ReadReg(cpu_, 0, wbits)) * static_cast<uint64_t>(val);
                if (wbits == 8) cpu_.set_reg16(0, static_cast<uint16_t>(p));
                else if (wbits == 16) { cpu_.set_reg16(0, static_cast<uint16_t>(p)); cpu_.set_reg16(2, static_cast<uint16_t>(p >> 16)); }
                else { cpu_.eax() = static_cast<uint32_t>(p); cpu_.edx() = static_cast<uint32_t>(p >> 32); }
                break;
            }
            case 5: { // IMUL
                int64_t sa = (wbits == 8) ? static_cast<int8_t>(cpu_.reg8(0)) : (wbits == 16 ? static_cast<int16_t>(cpu_.reg16(0)) : static_cast<int32_t>(cpu_.eax()));
                int64_t sb = (wbits == 8) ? static_cast<int8_t>(val) : (wbits == 16 ? static_cast<int16_t>(val) : static_cast<int32_t>(val));
                int64_t p = sa * sb;
                if (wbits == 8) cpu_.set_reg16(0, static_cast<uint16_t>(p));
                else if (wbits == 16) { cpu_.set_reg16(0, static_cast<uint16_t>(p)); cpu_.set_reg16(2, static_cast<uint16_t>(p >> 16)); }
                else { cpu_.eax() = static_cast<uint32_t>(p); cpu_.edx() = static_cast<uint32_t>(p >> 32); }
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
                        int64_t num = (static_cast<int64_t>(static_cast<int32_t>(cpu_.edx())) << 32) | cpu_.eax();
                        int32_t den = static_cast<int32_t>(val);
                        cpu_.eax() = static_cast<uint32_t>(num / den);
                        cpu_.edx() = static_cast<uint32_t>(num % den);
                    }
                }
                break;
        }
        return true;
    }

    // Group 4/5 (0xFE / 0xFF)
    if (op == 0xFE || op == 0xFF) {
        int wbits = (op == 0xFE) ? 8 : bits;
        EA ea = DecodeEA(cpu_, addr16, seg_base);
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
            case 2: {
                uint32_t tgt = ReadRM(cpu_, ea, 32);
                cpu_.push32(cpu_.eip);
                cpu_.eip = tgt;
                break;
            }
            case 4:
                cpu_.eip = ReadRM(cpu_, ea, 32);
                break;
            case 6:
                cpu_.push32(ReadRM(cpu_, ea, 32));
                break;
            default:
                break;
        }
        return true;
    }

    // 0x0F two-byte instructions
    if (op == 0x0F) {
        uint8_t op2 = Fetch8(cpu_);
        if (op2 >= 0x80 && op2 <= 0x8F) {
            int32_t rel = static_cast<int32_t>(Fetch32(cpu_));
            if (EvalCond(cpu_, op2 & 0x0F)) {
                cpu_.eip = static_cast<uint32_t>(static_cast<int64_t>(cpu_.eip) + rel);
            }
            return true;
        }
        if (op2 >= 0x90 && op2 <= 0x9F) {
            EA ea = DecodeEA(cpu_, addr16, seg_base);
            WriteRM(cpu_, ea, 8, EvalCond(cpu_, op2 & 0x0F) ? 1u : 0u);
            return true;
        }
        if (op2 == 0xAF) {
            EA ea = DecodeEA(cpu_, addr16, seg_base);
            int64_t res = static_cast<int64_t>(static_cast<int32_t>(ReadReg(cpu_, ea.reg, bits))) *
                          static_cast<int64_t>(static_cast<int32_t>(ReadRM(cpu_, ea, bits)));
            WriteReg(cpu_, ea.reg, bits, static_cast<uint32_t>(res));
            return true;
        }
        if (op2 == 0xB6 || op2 == 0xB7) {
            EA ea = DecodeEA(cpu_, addr16, seg_base);
            uint32_t v = ReadRM(cpu_, ea, (op2 == 0xB6) ? 8 : 16);
            WriteReg(cpu_, ea.reg, bits, v);
            return true;
        }
        if (op2 == 0xBE || op2 == 0xBF) {
            EA ea = DecodeEA(cpu_, addr16, seg_base);
            uint32_t raw = ReadRM(cpu_, ea, (op2 == 0xBE) ? 8 : 16);
            int32_t sv = (op2 == 0xBE) ? static_cast<int8_t>(raw) : static_cast<int16_t>(raw);
            WriteReg(cpu_, ea.reg, bits, static_cast<uint32_t>(sv));
            return true;
        }
        if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD) {
            EA ea = DecodeEA(cpu_, addr16, seg_base);
            uint8_t cnt = (op2 == 0xA4 || op2 == 0xAC) ? Fetch8(cpu_) : cpu_.reg8(1);
            cnt &= 31u;
            if (cnt > 0) {
                uint32_t dst = ReadRM(cpu_, ea, 32);
                uint32_t src = cpu_.regs[ea.reg];
                uint32_t res = (op2 == 0xA4 || op2 == 0xA5)
                    ? ((dst << cnt) | (src >> (32 - cnt)))
                    : ((dst >> cnt) | (src << (32 - cnt)));
                WriteRM(cpu_, ea, 32, res);
            }
            return true;
        }
    }

    // Minimal x87 FPU decode (consumes ModRM cleanly)
    if (op >= 0xD8 && op <= 0xDF) {
        EA ea = DecodeEA(cpu_, addr16, seg_base);
        (void)ea;
        return true;
    }

    return true;
}

} // namespace gp2::recomp
