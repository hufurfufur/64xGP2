#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gp2::recomp {

struct LEObjectInfo {
    uint32_t index = 0;          // 1-based object index
    uint32_t virtual_size = 0;
    uint32_t reloc_base = 0;     // Guest linear address (e.g., 0x00010000, 0x000B0000, 0x000C0000)
    uint32_t flags = 0;
    uint32_t page_map_index = 0; // 1-based page map index
    uint32_t page_count = 0;

    bool is_executable() const { return (flags & 0x0004u) != 0; }
    bool is_writable() const { return (flags & 0x0002u) != 0; }
    bool is_big_32() const { return (flags & 0x2000u) != 0; }
};

struct LEFixupStats {
    uint32_t total_records = 0;
    uint32_t total_sites = 0;
    uint32_t target_obj1 = 0;
    uint32_t target_obj2 = 0;
    uint32_t target_obj3 = 0;
    uint32_t src_type_02 = 0;
    uint32_t src_type_05 = 0;
    uint32_t src_type_06 = 0;
    uint32_t src_type_07 = 0;
};

struct LELoadedImage {
    uint32_t le_header_offset = 0;
    uint32_t payload_base_offset = 0;
    uint32_t data_pages_abs_offset = 0;
    uint32_t data_pages_end_offset = 0;

    uint32_t page_size = 4096;
    uint32_t last_page_size = 0;
    uint32_t num_pages = 0;

    uint32_t start_obj = 0;
    uint32_t entry_rel_eip = 0;
    uint32_t entry_linear_eip = 0;

    uint32_t stack_obj = 0;
    uint32_t stack_rel_esp = 0;
    uint32_t stack_linear_esp = 0;

    std::vector<LEObjectInfo> objects;
    LEFixupStats fixups;

    // Linear addresses referenced by Obj #1 fixups (useful as static CFG entry seeds)
    std::vector<uint32_t> code_fixup_targets;

    // Optional trailing overlay bytes after LE data pages (if present in patched/alternate EXEs)
    std::vector<uint8_t> trailing_overlay;

    // Flat guest virtual memory (default 32 MB)
    std::vector<uint8_t> memory;

    // Selectors mapped into flat memory
    static constexpr uint16_t FLAT_CS = 0x0008;
    static constexpr uint16_t FLAT_DS = 0x0010;
    static constexpr uint16_t FLAT_SS = 0x0010;
};

class LELoader {
public:
    static constexpr uint32_t DEFAULT_GUEST_MEM_SIZE = 32u * 1024u * 1024u; // 32 MB

    static bool LoadFromFile(const std::string& exe_path, LELoadedImage& out_image, std::string& out_error);
    static bool LoadFromBytes(const std::vector<uint8_t>& file_bytes, LELoadedImage& out_image, std::string& out_error);
};

} // namespace gp2::recomp
