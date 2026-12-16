#pragma once

#include "le_loader.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace gp2::recomp {

enum class X86FlowKind {
    Sequential,
    JumpUncond,
    JumpCond,
    CallDirect,
    CallIndirect,
    JumpIndirect,
    Return,
    Interrupt,
    Halt,
    Unknown
};

struct DecodedInsn {
    uint32_t address = 0;
    uint8_t length = 0;
    std::vector<uint8_t> raw_bytes;
    std::string mnemonic;
    std::string cpp_stmt;
    X86FlowKind flow = X86FlowKind::Sequential;
    uint32_t branch_target = 0;
    uint8_t int_vector = 0;
    uint8_t cond_cc = 0; // 0..15 for Jcc
};

struct BasicBlock {
    uint32_t start_addr = 0;
    uint32_t end_addr = 0;
    std::vector<DecodedInsn> insns;
    std::vector<uint32_t> successors;
};

struct LiftedFunction {
    uint32_t entry_addr = 0;
    std::string name;
    std::map<uint32_t, BasicBlock> blocks;
};

struct LifterStats {
    uint32_t functions_discovered = 0;
    uint32_t basic_blocks_discovered = 0;
    uint32_t instructions_decoded = 0;
    uint32_t unknown_opcodes = 0;
    uint32_t interrupts_found = 0;
};

class X86StaticLifter {
public:
    // Decode a single x86-32 instruction at linear guest address `addr`
    static DecodedInsn DecodeInstruction(const LELoadedImage& image, uint32_t addr);

    // Run recursive-descent CFG discovery across Object #1 and Object #2
    static bool AnalyzeAndLift(const LELoadedImage& image,
                               std::map<uint32_t, LiftedFunction>& out_functions,
                               LifterStats& out_stats);

    // Emit C++ source file containing lifted functions + dispatch table
    static bool EmitCppSource(const std::map<uint32_t, LiftedFunction>& functions,
                              const LELoadedImage& image,
                              const std::string& out_cpp_path,
                              std::string& out_error);
};

} // namespace gp2::recomp
