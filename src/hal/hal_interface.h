#pragma once

#include <cstdint>

namespace gp2::recomp {
struct X86CPUState;
}

namespace gp2::hal {

class HALInterface {
public:
    virtual ~HALInterface() = default;

    // Software interrupts (INT 10h, 16h, 21h, 2Fh, 31h, 33h, etc.)
    virtual void OnInterrupt(uint8_t vector, gp2::recomp::X86CPUState& cpu) = 0;

    // Port I/O (VGA 0x3C0-0x3DF, PIT 0x40-0x43, Gameport 0x201, PIC 0x20/0xA0, Sound/MIDI)
    virtual uint32_t PortIn(uint16_t port, int width_bytes) = 0;
    virtual void PortOut(uint16_t port, uint32_t value, int width_bytes) = 0;

    // Video memory write notification (VGA 0xA0000..0xBFFFF or VESA LFB)
    virtual void OnVideoMemoryWrite(uint32_t guest_addr, uint32_t size) = 0;
    virtual void OnFrameTick(gp2::recomp::X86CPUState& cpu) = 0;

    // Periodic CPU step hook (for firing PIT IRQ0 / keyboard IRQ1 during execution)
    virtual void OnStepTick(gp2::recomp::X86CPUState& /*cpu*/) {}

    // Resolve DPMI selector base address (0 for flat CS/DS/SS selectors)
    virtual uint32_t ResolveSelectorBase(uint16_t /*selector*/) const { return 0; }
};

} // namespace gp2::hal
