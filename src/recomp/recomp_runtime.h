#pragma once

#include "le_loader.h"
#include "x86_cpu.h"
#include "../hal/hal_interface.h"

#include <cstdint>
#include <functional>
#include <unordered_map>

namespace gp2::recomp {

class RecompRuntime;
using LiftedFn = void (*)(X86CPUState&);

// Helpers called by statically lifted C++ code
void recomp_pushad(X86CPUState& cpu);
void recomp_popad(X86CPUState& cpu);
void recomp_call(X86CPUState& cpu, uint32_t target_eip);
void recomp_exec_at(X86CPUState& cpu, uint32_t insn_eip);

class RecompRuntime {
public:
    bool Initialize(LELoadedImage& image, gp2::hal::HALInterface* hal);

    void RegisterLiftedFunction(uint32_t entry_eip, LiftedFn fn);

    // Execute up to max_steps instructions/lifted calls; returns false when halted or exited
    bool RunSlice(uint32_t max_steps, bool call_frame_tick = true);

    // Execute a single x86-32 instruction at cpu.eip
    bool StepOne();

    X86CPUState& cpu() { return cpu_; }
    const X86CPUState& cpu() const { return cpu_; }

    static RecompRuntime* Current() { return s_current_; }

private:
    bool RunFastFlat32(uint32_t max_steps);

    X86CPUState cpu_;
    std::unordered_map<uint32_t, LiftedFn> lifted_funcs_;
    static thread_local RecompRuntime* s_current_;
};

} // namespace gp2::recomp
