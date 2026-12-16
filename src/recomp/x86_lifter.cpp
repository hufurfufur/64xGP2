#include "x86_lifter.h"

#include <cstdio>
#include <fstream>
#include <iomanip>
#include <queue>
#include <sstream>

namespace gp2::recomp {

namespace {

inline bool IsExecutableAddr(const LELoadedImage& img, uint32_t addr) {
    for (const auto& obj : img.objects) {
        if (obj.is_executable() && addr >= obj.reloc_base && addr < obj.reloc_base + obj.virtual_size) {
            return true;
        }
    }
    return false;
}

inline uint8_t FetchU8(const LELoadedImage& img, uint32_t addr) {
    return addr < img.memory.size() ? img.memory[addr] : 0;
}

inline uint16_t FetchU16(const LELoadedImage& img, uint32_t addr) {
    return static_cast<uint16_t>(FetchU8(img, addr)) |
           (static_cast<uint16_t>(FetchU8(img, addr + 1)) << 8);
}

inline uint32_t FetchU32(const LELoadedImage& img, uint32_t addr) {
    return static_cast<uint32_t>(FetchU8(img, addr)) |
           (static_cast<uint32_t>(FetchU8(img, addr + 1)) << 8) |
           (static_cast<uint32_t>(FetchU8(img, addr + 2)) << 16) |
           (static_cast<uint32_t>(FetchU8(img, addr + 3)) << 24);
}

const char* Reg32Name(int r) {
    static const char* kNames[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    return kNames[r & 7];
}

const char* CondExpr(uint8_t cc) {
    switch (cc & 0x0F) {
        case 0x0: return "cpu.of()";
        case 0x1: return "!cpu.of()";
        case 0x2: return "cpu.cf()";
        case 0x3: return "!cpu.cf()";
        case 0x4: return "cpu.zf()";
        case 0x5: return "!cpu.zf()";
        case 0x6: return "(cpu.cf() || cpu.zf())";
        case 0x7: return "(!cpu.cf() && !cpu.zf())";
        case 0x8: return "cpu.sf()";
        case 0x9: return "!cpu.sf()";
        case 0xA: return "cpu.pf()";
        case 0xB: return "!cpu.pf()";
        case 0xC: return "(cpu.sf() != cpu.of())";
        case 0xD: return "(cpu.sf() == cpu.of())";
        case 0xE: return "(cpu.zf() || (cpu.sf() != cpu.of()))";
        case 0xF: return "(!cpu.zf() && (cpu.sf() == cpu.of()))";
    }
    return "false";
}

struct ModRM {
    uint8_t mod = 0;
    uint8_t reg = 0;
    uint8_t rm = 0;
    uint32_t consumed = 0;
    std::string addr_expr;
    bool is_mem = false;
};

ModRM DecodeModRM32(const LELoadedImage& img, uint32_t p, bool addr16, const char* seg_override) {
    ModRM m;
    const uint8_t b = FetchU8(img, p);
    m.mod = (b >> 6) & 3;
    m.reg = (b >> 3) & 7;
    m.rm = b & 7;
    m.consumed = 1;

    if (m.mod == 3) {
        m.is_mem = false;
        return m;
    }

    m.is_mem = true;
    std::ostringstream ea;
    if (seg_override && seg_override[0] != '\0') {
        ea << seg_override << " + ";
    }

    if (addr16) {
        // Minimal 16-bit addressing fallback
        int32_t disp = 0;
        if (m.mod == 0 && m.rm == 6) {
            disp = FetchU16(img, p + m.consumed);
            m.consumed += 2;
            ea << "0x" << std::hex << disp;
        } else {
            ea << "/*ea16*/0";
            if (m.mod == 1) { disp = static_cast<int8_t>(FetchU8(img, p + m.consumed)); m.consumed += 1; }
            else if (m.mod == 2) { disp = static_cast<int16_t>(FetchU16(img, p + m.consumed)); m.consumed += 2; }
            if (disp != 0) ea << " + (" << std::dec << disp << ")";
        }
        m.addr_expr = ea.str();
        return m;
    }

    bool has_sib = (m.rm == 4);
    uint8_t sib = 0;
    if (has_sib) {
        sib = FetchU8(img, p + m.consumed);
        m.consumed += 1;
    }

    bool first = true;
    auto add_term = [&](const std::string& term) {
        if (!first) ea << " + ";
        ea << term;
        first = false;
    };

    if (has_sib) {
        uint8_t scale = 1u << ((sib >> 6) & 3);
        uint8_t index = (sib >> 3) & 7;
        uint8_t base = sib & 7;
        if (!(base == 5 && m.mod == 0)) {
            add_term(std::string("cpu.") + Reg32Name(base) + "()");
        }
        if (index != 4) {
            std::ostringstream t;
            t << "cpu." << Reg32Name(index) << "()";
            if (scale > 1) t << " * " << static_cast<int>(scale);
            add_term(t.str());
        }
        if (base == 5 && m.mod == 0) {
            uint32_t disp32 = FetchU32(img, p + m.consumed);
            m.consumed += 4;
            std::ostringstream t;
            t << "0x" << std::hex << disp32 << "u";
            add_term(t.str());
        }
    } else if (m.mod == 0 && m.rm == 5) {
        uint32_t disp32 = FetchU32(img, p + m.consumed);
        m.consumed += 4;
        std::ostringstream t;
        t << "0x" << std::hex << disp32 << "u";
        add_term(t.str());
    } else {
        add_term(std::string("cpu.") + Reg32Name(m.rm) + "()");
    }

    if (m.mod == 1) {
        int32_t d = static_cast<int8_t>(FetchU8(img, p + m.consumed));
        m.consumed += 1;
        if (d != 0) {
            std::ostringstream t;
            t << "static_cast<uint32_t>(" << std::dec << d << ")";
            add_term(t.str());
        }
    } else if (m.mod == 2) {
        uint32_t d = FetchU32(img, p + m.consumed);
        m.consumed += 4;
        if (d != 0) {
            std::ostringstream t;
            t << "0x" << std::hex << d << "u";
            add_term(t.str());
        }
    }

    if (first) ea << "0u";
    m.addr_expr = ea.str();
    return m;
}

std::string HexAddr(uint32_t v) {
    std::ostringstream ss;
    ss << "0x" << std::hex << std::setw(8) << std::setfill('0') << v;
    return ss.str();
}

} // namespace

DecodedInsn X86StaticLifter::DecodeInstruction(const LELoadedImage& img, uint32_t addr) {
    DecodedInsn insn;
    insn.address = addr;

    uint32_t cur = addr;
    bool op16 = false;
    bool addr16 = false;
    bool rep = false;
    bool repne = false;
    const char* seg_ovr = "";

    // Parse legacy prefixes (up to 4)
    for (int i = 0; i < 4; ++i) {
        uint8_t p = FetchU8(img, cur);
        if (p == 0x66) { op16 = true; cur++; }
        else if (p == 0x67) { addr16 = true; cur++; }
        else if (p == 0xF3) { rep = true; cur++; }
        else if (p == 0xF2) { repne = true; cur++; }
        else if (p == 0xF0) { cur++; } // LOCK
        else if (p == 0x26) { seg_ovr = "cpu.seg_base[0]"; cur++; }
        else if (p == 0x2E) { seg_ovr = "cpu.seg_base[1]"; cur++; }
        else if (p == 0x36) { seg_ovr = "cpu.seg_base[2]"; cur++; }
        else if (p == 0x3E) { seg_ovr = "cpu.seg_base[3]"; cur++; }
        else if (p == 0x64) { seg_ovr = "cpu.seg_base[4]"; cur++; }
        else if (p == 0x65) { seg_ovr = "cpu.seg_base[5]"; cur++; }
        else break;
    }

    const uint8_t op = FetchU8(img, cur++);
    std::ostringstream cpp;

    auto finish = [&](uint32_t end_addr, const std::string& mnem, X86FlowKind flow) {
        insn.length = static_cast<uint8_t>(end_addr - addr);
        insn.mnemonic = mnem;
        insn.flow = flow;
        insn.cpp_stmt = cpp.str();
        insn.raw_bytes.reserve(insn.length);
        for (uint32_t k = 0; k < insn.length; ++k) {
            insn.raw_bytes.push_back(FetchU8(img, addr + k));
        }
        return insn;
    };

    // Single-byte fast paths for common Watcom C/C++32 instructions
    if (op == 0x90) {
        cpp << "/* nop */";
        return finish(cur, "nop", X86FlowKind::Sequential);
    }
    if (op == 0xCC) {
        cpp << "cpu.halted = true;";
        return finish(cur, "int3", X86FlowKind::Halt);
    }
    if (op == 0xF4) {
        cpp << "cpu.halted = true;";
        return finish(cur, "hlt", X86FlowKind::Halt);
    }
    if (op == 0xFC) {
        cpp << "cpu.set_flag(FLAG_DF, false);";
        return finish(cur, "cld", X86FlowKind::Sequential);
    }
    if (op == 0xFD) {
        cpp << "cpu.set_flag(FLAG_DF, true);";
        return finish(cur, "std", X86FlowKind::Sequential);
    }
    if (op == 0xFA) {
        cpp << "/* cli */";
        return finish(cur, "cli", X86FlowKind::Sequential);
    }
    if (op == 0xFB) {
        cpp << "/* sti */";
        return finish(cur, "sti", X86FlowKind::Sequential);
    }
    if (op == 0x60) {
        cpp << "recomp_pushad(cpu);";
        return finish(cur, "pushad", X86FlowKind::Sequential);
    }
    if (op == 0x61) {
        cpp << "recomp_popad(cpu);";
        return finish(cur, "popad", X86FlowKind::Sequential);
    }
    if (op == 0xC3) {
        cpp << "cpu.eip = cpu.pop32(); return;";
        return finish(cur, "ret", X86FlowKind::Return);
    }
    if (op == 0xC2) {
        uint16_t imm = FetchU16(img, cur);
        cur += 2;
        cpp << "cpu.eip = cpu.pop32(); cpu.esp() += " << imm << "u; return;";
        return finish(cur, "ret imm16", X86FlowKind::Return);
    }
    if (op == 0xCB) {
        cpp << "cpu.eip = cpu.pop32(); cpu.seg[1] = static_cast<uint16_t>(cpu.pop32()); return;";
        return finish(cur, "retf", X86FlowKind::Return);
    }
    if (op == 0xCD) {
        uint8_t vec = FetchU8(img, cur++);
        insn.int_vector = vec;
        cpp << "if (cpu.hal) cpu.hal->OnInterrupt(0x" << std::hex << static_cast<int>(vec) << ", cpu);";
        return finish(cur, "int", X86FlowKind::Interrupt);
    }
    if (op >= 0x50 && op <= 0x57) {
        int r = op - 0x50;
        cpp << "cpu.push32(cpu." << Reg32Name(r) << "());";
        return finish(cur, std::string("push ") + Reg32Name(r), X86FlowKind::Sequential);
    }
    if (op >= 0x58 && op <= 0x5F) {
        int r = op - 0x58;
        cpp << "cpu." << Reg32Name(r) << "() = cpu.pop32();";
        return finish(cur, std::string("pop ") + Reg32Name(r), X86FlowKind::Sequential);
    }
    if (op == 0x68) {
        uint32_t imm = op16 ? FetchU16(img, cur) : FetchU32(img, cur);
        cur += op16 ? 2 : 4;
        cpp << "cpu.push32(0x" << std::hex << imm << "u);";
        return finish(cur, "push imm32", X86FlowKind::Sequential);
    }
    if (op == 0x6A) {
        int32_t imm = static_cast<int8_t>(FetchU8(img, cur++));
        cpp << "cpu.push32(static_cast<uint32_t>(" << std::dec << imm << "));";
        return finish(cur, "push imm8", X86FlowKind::Sequential);
    }
    if (op >= 0xB8 && op <= 0xBF) {
        int r = op - 0xB8;
        uint32_t imm = op16 ? FetchU16(img, cur) : FetchU32(img, cur);
        cur += op16 ? 2 : 4;
        if (op16) cpp << "cpu.set_reg16(" << r << ", 0x" << std::hex << imm << "u);";
        else cpp << "cpu." << Reg32Name(r) << "() = 0x" << std::hex << imm << "u;";
        return finish(cur, std::string("mov ") + Reg32Name(r) + ", imm", X86FlowKind::Sequential);
    }
    if (op >= 0xB0 && op <= 0xB7) {
        int r = op - 0xB0;
        uint8_t imm = FetchU8(img, cur++);
        cpp << "cpu.set_reg8(" << r << ", 0x" << std::hex << static_cast<int>(imm) << "u);";
        return finish(cur, "mov r8, imm8", X86FlowKind::Sequential);
    }
    if (op == 0xE8) {
        int32_t rel = static_cast<int32_t>(FetchU32(img, cur));
        cur += 4;
        uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(cur) + rel);
        insn.branch_target = target;
        cpp << "cpu.push32(" << HexAddr(cur) << "u); recomp_call(cpu, " << HexAddr(target) << "u);";
        return finish(cur, "call " + HexAddr(target), X86FlowKind::CallDirect);
    }
    if (op == 0xE9) {
        int32_t rel = static_cast<int32_t>(FetchU32(img, cur));
        cur += 4;
        uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(cur) + rel);
        insn.branch_target = target;
        cpp << "goto bb_" << std::hex << target << ";";
        return finish(cur, "jmp " + HexAddr(target), X86FlowKind::JumpUncond);
    }
    if (op == 0xEB) {
        int32_t rel = static_cast<int8_t>(FetchU8(img, cur++));
        uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(cur) + rel);
        insn.branch_target = target;
        cpp << "goto bb_" << std::hex << target << ";";
        return finish(cur, "jmp short " + HexAddr(target), X86FlowKind::JumpUncond);
    }
    if (op >= 0x70 && op <= 0x7F) {
        uint8_t cc = op & 0x0F;
        int32_t rel = static_cast<int8_t>(FetchU8(img, cur++));
        uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(cur) + rel);
        insn.branch_target = target;
        insn.cond_cc = cc;
        cpp << "if (" << CondExpr(cc) << ") goto bb_" << std::hex << target << ";";
        return finish(cur, "jcc short " + HexAddr(target), X86FlowKind::JumpCond);
    }
    if (op == 0xC9) {
        cpp << "cpu.esp() = cpu.ebp(); cpu.ebp() = cpu.pop32();";
        return finish(cur, "leave", X86FlowKind::Sequential);
    }
    if (op == 0x0F) {
        uint8_t op2 = FetchU8(img, cur++);
        if (op2 >= 0x80 && op2 <= 0x8F) {
            uint8_t cc = op2 & 0x0F;
            int32_t rel = static_cast<int32_t>(FetchU32(img, cur));
            cur += 4;
            uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(cur) + rel);
            insn.branch_target = target;
            insn.cond_cc = cc;
            cpp << "if (" << CondExpr(cc) << ") goto bb_" << std::hex << target << ";";
            return finish(cur, "jcc near " + HexAddr(target), X86FlowKind::JumpCond);
        }
        // Generic 0F two-byte ModRM instructions (movzx, movsx, shld, shrd, setcc, imul, bsf/bsr)
        if (op2 == 0xAF || op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF ||
            op2 == 0xBC || op2 == 0xBD || (op2 >= 0x90 && op2 <= 0x9F)) {
            ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
            cur += m.consumed;
            cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
            return finish(cur, "ext_0f", X86FlowKind::Sequential);
        }
        if (op2 == 0xA4 || op2 == 0xAC) {
            ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
            cur += m.consumed + 1; // + imm8
            cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
            return finish(cur, "shld_shrd", X86FlowKind::Sequential);
        }
        if (op2 == 0xA5 || op2 == 0xAD) {
            ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
            cur += m.consumed;
            cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
            return finish(cur, "shld_shrd_cl", X86FlowKind::Sequential);
        }
    }

    // Standard ALU / MOV / LEA / TEST / CMP / XCHG with ModRM
    if ((op <= 0x3B && (op & 0x07) < 4) ||
        op == 0x84 || op == 0x85 || op == 0x86 || op == 0x87 ||
        (op >= 0x88 && op <= 0x8D) || op == 0x8F) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        if (op == 0x8B && !op16) {
            if (m.is_mem) cpp << "cpu." << Reg32Name(m.reg) << "() = cpu.read32(" << m.addr_expr << ");";
            else cpp << "cpu." << Reg32Name(m.reg) << "() = cpu." << Reg32Name(m.rm) << "();";
        } else if (op == 0x89 && !op16) {
            if (m.is_mem) cpp << "cpu.write32(" << m.addr_expr << ", cpu." << Reg32Name(m.reg) << "());";
            else cpp << "cpu." << Reg32Name(m.rm) << "() = cpu." << Reg32Name(m.reg) << "();";
        } else if (op == 0x8D && m.is_mem && !op16) {
            cpp << "cpu." << Reg32Name(m.reg) << "() = (" << m.addr_expr << ");";
        } else {
            cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        }
        return finish(cur, "alu_mov", X86FlowKind::Sequential);
    }

    // Immediate ALU to AL/EAX
    if ((op <= 0x3D && ((op & 0x07) == 4 || (op & 0x07) == 5)) || op == 0xA8 || op == 0xA9) {
        bool is8 = (op & 1) == 0;
        cur += is8 ? 1 : (op16 ? 2 : 4);
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "alu_acc_imm", X86FlowKind::Sequential);
    }

    // Group 1 (80..83)
    if (op >= 0x80 && op <= 0x83) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        cur += (op == 0x81) ? (op16 ? 2 : 4) : 1;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "grp1_alu", X86FlowKind::Sequential);
    }

    // Mov moffs (A0..A3)
    if (op >= 0xA0 && op <= 0xA3) {
        cur += addr16 ? 2 : 4;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "mov_moffs", X86FlowKind::Sequential);
    }

    // String ops (A4..A7, AA..AF)
    if ((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF)) {
        (void)rep;
        (void)repne;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "string_op", X86FlowKind::Sequential);
    }

    // Shifts (C0, C1, D0..D3)
    if (op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD3)) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        if (op == 0xC0 || op == 0xC1) cur += 1;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "shift", X86FlowKind::Sequential);
    }

    // C6 / C7 mov r/m, imm
    if (op == 0xC6 || op == 0xC7) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        cur += (op == 0xC6) ? 1 : (op16 ? 2 : 4);
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "mov_rm_imm", X86FlowKind::Sequential);
    }

    // F6 / F7 test/not/neg/mul/imul/div/idiv
    if (op == 0xF6 || op == 0xF7) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        if (m.reg == 0 || m.reg == 1) {
            cur += (op == 0xF6) ? 1 : (op16 ? 2 : 4);
        }
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "grp3_f6_f7", X86FlowKind::Sequential);
    }

    // FF Group 5: inc/dec/call/jmp/push
    if (op == 0xFF) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        if (m.reg == 2) {
            cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
            return finish(cur, "call_indirect", X86FlowKind::CallIndirect);
        }
        if (m.reg == 4) {
            cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u); return;";
            return finish(cur, "jmp_indirect", X86FlowKind::JumpIndirect);
        }
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "grp5_ff", X86FlowKind::Sequential);
    }

    // FE inc/dec r/m8
    if (op == 0xFE) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "grp4_fe", X86FlowKind::Sequential);
    }

    // x87 FPU (D8..DF)
    if (op >= 0xD8 && op <= 0xDF) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "x87_fpu", X86FlowKind::Sequential);
    }

    // INC / DEC r32 (40..4F)
    if (op >= 0x40 && op <= 0x4F) {
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "inc_dec_r32", X86FlowKind::Sequential);
    }

    // IN / OUT (E4..E7, EC..EF)
    if ((op >= 0xE4 && op <= 0xE7) || (op >= 0xEC && op <= 0xEF)) {
        if (op <= 0xE7) cur += 1;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "port_io", X86FlowKind::Sequential);
    }

    // IMUL r32, r/m32, imm (69 / 6B)
    if (op == 0x69 || op == 0x6B) {
        ModRM m = DecodeModRM32(img, cur, addr16, seg_ovr);
        cur += m.consumed + (op == 0x69 ? (op16 ? 2 : 4) : 1);
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "imul_imm", X86FlowKind::Sequential);
    }

    // LOOP / JECXZ (E0..E3)
    if (op >= 0xE0 && op <= 0xE3) {
        int32_t rel = static_cast<int8_t>(FetchU8(img, cur++));
        uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(cur) + rel);
        insn.branch_target = target;
        cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
        return finish(cur, "loop_jecxz", X86FlowKind::JumpCond);
    }

    // Fallback single-byte advance for unmapped opcodes (runtime interpreter executes exact opcode)
    cpp << "recomp_exec_at(cpu, " << HexAddr(addr) << "u);";
    return finish(cur, "unmapped_op", X86FlowKind::Unknown);
}

bool X86StaticLifter::AnalyzeAndLift(const LELoadedImage& image,
                                     std::map<uint32_t, LiftedFunction>& out_functions,
                                     LifterStats& out_stats) {
    out_functions.clear();
    out_stats = LifterStats{};

    std::set<uint32_t> func_seeds;
    if (IsExecutableAddr(image, image.entry_linear_eip)) {
        func_seeds.insert(image.entry_linear_eip);
    }
    for (uint32_t target : image.code_fixup_targets) {
        if (IsExecutableAddr(image, target)) {
            func_seeds.insert(target);
        }
    }

    std::set<uint32_t> visited_funcs;
    std::queue<uint32_t> func_queue;
    for (uint32_t s : func_seeds) {
        func_queue.push(s);
    }

    constexpr uint32_t kMaxFunctions = 4096;
    constexpr uint32_t kMaxInsnsPerBlock = 512;

    while (!func_queue.empty() && visited_funcs.size() < kMaxFunctions) {
        uint32_t fn_entry = func_queue.front();
        func_queue.pop();
        if (!visited_funcs.insert(fn_entry).second) {
            continue;
        }
        if (!IsExecutableAddr(image, fn_entry)) {
            continue;
        }

        LiftedFunction fn;
        fn.entry_addr = fn_entry;
        fn.name = "sub_" + HexAddr(fn_entry).substr(2);

        std::set<uint32_t> visited_blocks;
        std::queue<uint32_t> block_queue;
        block_queue.push(fn_entry);

        while (!block_queue.empty()) {
            uint32_t bb_start = block_queue.front();
            block_queue.pop();
            if (!visited_blocks.insert(bb_start).second || !IsExecutableAddr(image, bb_start)) {
                continue;
            }

            BasicBlock bb;
            bb.start_addr = bb_start;
            uint32_t pc = bb_start;
            bool terminate_bb = false;

            for (uint32_t step = 0; step < kMaxInsnsPerBlock && !terminate_bb; ++step) {
                if (!IsExecutableAddr(image, pc)) {
                    break;
                }
                DecodedInsn insn = DecodeInstruction(image, pc);
                out_stats.instructions_decoded++;
                if (insn.flow == X86FlowKind::Unknown) {
                    out_stats.unknown_opcodes++;
                }
                if (insn.flow == X86FlowKind::Interrupt) {
                    out_stats.interrupts_found++;
                }

                uint32_t next_pc = pc + insn.length;
                if (insn.flow == X86FlowKind::CallDirect && IsExecutableAddr(image, insn.branch_target)) {
                    if (visited_funcs.find(insn.branch_target) == visited_funcs.end()) {
                        func_queue.push(insn.branch_target);
                    }
                } else if (insn.flow == X86FlowKind::JumpUncond) {
                    if (IsExecutableAddr(image, insn.branch_target)) {
                        bb.successors.push_back(insn.branch_target);
                        block_queue.push(insn.branch_target);
                    }
                    terminate_bb = true;
                } else if (insn.flow == X86FlowKind::JumpCond) {
                    if (IsExecutableAddr(image, insn.branch_target)) {
                        bb.successors.push_back(insn.branch_target);
                        block_queue.push(insn.branch_target);
                    }
                    if (IsExecutableAddr(image, next_pc)) {
                        bb.successors.push_back(next_pc);
                        block_queue.push(next_pc);
                    }
                    terminate_bb = true;
                } else if (insn.flow == X86FlowKind::Return ||
                           insn.flow == X86FlowKind::JumpIndirect ||
                           insn.flow == X86FlowKind::Halt ||
                           insn.flow == X86FlowKind::Unknown) {
                    terminate_bb = true;
                }

                bb.insns.push_back(std::move(insn));
                pc = next_pc;
            }

            bb.end_addr = pc;
            out_stats.basic_blocks_discovered++;
            fn.blocks.emplace(bb_start, std::move(bb));
        }

        out_stats.functions_discovered++;
        out_functions.emplace(fn_entry, std::move(fn));
    }

    return !out_functions.empty();
}

bool X86StaticLifter::EmitCppSource(const std::map<uint32_t, LiftedFunction>& functions,
                                    const LELoadedImage& image,
                                    const std::string& out_cpp_path,
                                    std::string& out_error) {
    std::ofstream ofs(out_cpp_path);
    if (!ofs) {
        out_error = "Cannot open output C++ path: " + out_cpp_path;
        return false;
    }

    ofs << "// Auto-generated by gp2_lift (Static x86->C++ Recompiler)\n"
        << "// Entry EIP: " << HexAddr(image.entry_linear_eip) << "\n"
        << "#include \"recomp_runtime.h\"\n\n"
        << "namespace gp2::recomp::lifted {\n\n";

    // Forward declarations
    for (const auto& [addr, fn] : functions) {
        ofs << "void " << fn.name << "(X86CPUState& cpu);\n";
    }
    ofs << "\n";

    // Function bodies
    for (const auto& [addr, fn] : functions) {
        ofs << "void " << fn.name << "(X86CPUState& cpu) {\n";
        for (const auto& [bb_addr, bb] : fn.blocks) {
            ofs << "bb_" << std::hex << bb_addr << ":\n";
            for (const auto& insn : bb.insns) {
                ofs << "    /* " << HexAddr(insn.address) << " " << insn.mnemonic << " */ "
                    << insn.cpp_stmt << "\n";
            }
        }
        ofs << "}\n\n";
    }

    // Dispatch table registration
    ofs << "void RegisterAllLiftedFunctions(RecompRuntime& rt) {\n";
    for (const auto& [addr, fn] : functions) {
        ofs << "    rt.RegisterLiftedFunction(" << HexAddr(addr) << "u, &" << fn.name << ");\n";
    }
    ofs << "}\n\n} // namespace gp2::recomp::lifted\n";

    return true;
}

} // namespace gp2::recomp
