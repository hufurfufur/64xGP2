#include "le_loader.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace gp2::recomp {

namespace {

inline uint16_t ReadU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline int16_t ReadI16(const uint8_t* p) {
    return static_cast<int16_t>(ReadU16(p));
}

inline uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void WriteU16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void WriteU32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

bool FindBoundLEHeader(const std::vector<uint8_t>& bytes,
                       uint32_t& out_payload_base,
                       uint32_t& out_le_offset,
                       std::string& out_error) {
    if (bytes.size() < 0x40) {
        out_error = "File too small for MZ header";
        return false;
    }
    if (bytes[0] != 'M' || bytes[1] != 'Z') {
        out_error = "Missing MZ signature";
        return false;
    }

    // 1. Check direct PE/LE e_lfanew first
    const uint32_t lfanew = ReadU32(&bytes[0x3C]);
    if (lfanew + 0xB0 <= bytes.size() && bytes[lfanew] == 'L' && bytes[lfanew + 1] == 'E') {
        out_payload_base = 0;
        out_le_offset = lfanew;
        return true;
    }

    // 2. Check Rational/Tenberry DOS/4GW 'BW' stub header right after MZ image
    const uint16_t e_cblp = ReadU16(&bytes[2]);
    const uint16_t e_cp = ReadU16(&bytes[4]);
    uint32_t mz_size = static_cast<uint32_t>(e_cp) * 512u;
    if (e_cblp != 0 && mz_size >= 512u) {
        mz_size = (static_cast<uint32_t>(e_cp) - 1u) * 512u + e_cblp;
    }

    if (mz_size + 0x20 <= bytes.size() && bytes[mz_size] == 'B' && bytes[mz_size + 1] == 'W') {
        const uint32_t payload_base = ReadU32(&bytes[mz_size + 0x1C]);
        if (payload_base + 0x40 <= bytes.size() &&
            bytes[payload_base] == 'M' && bytes[payload_base + 1] == 'Z') {
            const uint32_t inner_lfanew = ReadU32(&bytes[payload_base + 0x3C]);
            const uint32_t le_off = payload_base + inner_lfanew;
            if (le_off + 0xB0 <= bytes.size() && bytes[le_off] == 'L' && bytes[le_off + 1] == 'E') {
                out_payload_base = payload_base;
                out_le_offset = le_off;
                return true;
            }
        }
    }

    // 3. Fallback scan for bound LE header
    const size_t scan_limit = std::min<size_t>(bytes.size() - 0xB0, 0x200000);
    for (size_t i = 0; i < scan_limit; ++i) {
        if (bytes[i] == 'L' && bytes[i + 1] == 'E' && bytes[i + 2] == 0 && bytes[i + 3] == 0) {
            const uint16_t cpu = ReadU16(&bytes[i + 0x08]);
            const uint32_t page_sz = ReadU32(&bytes[i + 0x28]);
            if (cpu >= 1 && cpu <= 5 && page_sz == 4096) {
                out_payload_base = 0;
                out_le_offset = static_cast<uint32_t>(i);
                return true;
            }
        }
    }

    out_error = "Could not locate Linear Executable (LE) header";
    return false;
}

} // namespace

bool LELoader::LoadFromFile(const std::string& exe_path, LELoadedImage& out_image, std::string& out_error) {
    std::ifstream ifs(exe_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        out_error = "Failed to open executable: " + exe_path;
        return false;
    }
    const std::streamsize size = ifs.tellg();
    if (size <= 0) {
        out_error = "Empty executable file: " + exe_path;
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    if (!ifs.read(reinterpret_cast<char*>(buffer.data()), size)) {
        out_error = "Failed to read executable bytes: " + exe_path;
        return false;
    }
    return LoadFromBytes(buffer, out_image, out_error);
}

bool LELoader::LoadFromBytes(const std::vector<uint8_t>& file_bytes, LELoadedImage& out_image, std::string& out_error) {
    out_image = LELoadedImage{};

    uint32_t payload_base = 0;
    uint32_t le_off = 0;
    if (!FindBoundLEHeader(file_bytes, payload_base, le_off, out_error)) {
        return false;
    }
    if (le_off + 0xB0 > file_bytes.size()) {
        out_error = "Truncated LE header";
        return false;
    }

    const uint8_t* le = &file_bytes[le_off];
    out_image.le_header_offset = le_off;
    out_image.payload_base_offset = payload_base;

    const uint32_t mpages = ReadU32(le + 0x14);
    const uint32_t start_obj = ReadU32(le + 0x18);
    const uint32_t entry_eip = ReadU32(le + 0x1C);
    const uint32_t stack_obj = ReadU32(le + 0x20);
    const uint32_t stack_esp = ReadU32(le + 0x24);
    const uint32_t page_size = ReadU32(le + 0x28);
    const uint32_t last_page_size = ReadU32(le + 0x2C);

    const uint32_t obj_tab_rel = ReadU32(le + 0x40);
    const uint32_t obj_cnt = ReadU32(le + 0x44);
    const uint32_t obj_map_rel = ReadU32(le + 0x48);
    const uint32_t fpage_tab_rel = ReadU32(le + 0x68);
    const uint32_t frec_tab_rel = ReadU32(le + 0x6C);
    const uint32_t data_pages_rel = ReadU32(le + 0x80);

    if (mpages == 0 || page_size == 0 || obj_cnt == 0) {
        out_error = "Invalid LE geometry (zero pages or objects)";
        return false;
    }

    out_image.page_size = page_size;
    out_image.last_page_size = last_page_size;
    out_image.num_pages = mpages;
    out_image.start_obj = start_obj;
    out_image.entry_rel_eip = entry_eip;
    out_image.stack_obj = stack_obj;
    out_image.stack_rel_esp = stack_esp;

    // Validate object table & object page map bounds
    const uint64_t obj_tab_abs = static_cast<uint64_t>(le_off) + obj_tab_rel;
    const uint64_t obj_map_abs = static_cast<uint64_t>(le_off) + obj_map_rel;
    const uint64_t fpage_tab_abs = static_cast<uint64_t>(le_off) + fpage_tab_rel;
    const uint64_t frec_tab_abs = static_cast<uint64_t>(le_off) + frec_tab_rel;

    if (obj_tab_abs + obj_cnt * 24ull > file_bytes.size() ||
        obj_map_abs + mpages * 4ull > file_bytes.size() ||
        fpage_tab_abs + (mpages + 1ull) * 4ull > file_bytes.size()) {
        out_error = "LE tables extend beyond EOF";
        return false;
    }

    // Parse Object Table and relocate objects into extended memory (>= 0x00200000, 64KB-aligned)
    // so code/data never collide with conventional DOS memory (< 0xA0000) or VGA VRAM (0xA0000..0xBFFFF).
    out_image.objects.reserve(obj_cnt);
    uint32_t next_load_addr = 0x00200000u;
    uint32_t max_linear_end = 0;
    for (uint32_t i = 0; i < obj_cnt; ++i) {
        const uint8_t* eo = &file_bytes[obj_tab_abs + i * 24u];
        LEObjectInfo obj;
        obj.index = i + 1;
        obj.virtual_size = ReadU32(eo + 0);
        const uint32_t preferred_base = ReadU32(eo + 4);
        obj.flags = ReadU32(eo + 8);
        obj.page_map_index = ReadU32(eo + 12);
        obj.page_count = ReadU32(eo + 16);

        if (preferred_base < 0x00110000u || preferred_base < next_load_addr) {
            obj.reloc_base = next_load_addr;
        } else {
            obj.reloc_base = (preferred_base + 0xFFFFu) & ~0xFFFFu;
        }
        const uint32_t span = std::max(obj.virtual_size, obj.page_count * page_size);
        next_load_addr = (obj.reloc_base + span + 0xFFFFu) & ~0xFFFFu;

        out_image.objects.push_back(obj);

        const uint64_t obj_end = static_cast<uint64_t>(obj.reloc_base) + span;
        if (obj_end > max_linear_end) {
            max_linear_end = static_cast<uint32_t>(obj_end);
        }
    }

    const uint32_t mem_size = std::max(DEFAULT_GUEST_MEM_SIZE, (max_linear_end + 0x100000u) & ~0xFFFFFu);
    out_image.memory.assign(mem_size, 0);

    // Resolve DataPages absolute offset:
    // In DOS/4GW 'BW'-bound executables (like GP2.EXE), data_pages_rel is relative to payload_base.
    const uint32_t fixup_stream_size = ReadU32(&file_bytes[fpage_tab_abs + mpages * 4u]);
    const uint64_t fixup_end_abs = frec_tab_abs + fixup_stream_size;

    uint64_t data_pages_abs = static_cast<uint64_t>(payload_base) + data_pages_rel;
    if (payload_base == 0 || data_pages_abs < fixup_end_abs) {
        if (data_pages_rel >= fixup_end_abs) {
            data_pages_abs = data_pages_rel;
        }
    }
    out_image.data_pages_abs_offset = static_cast<uint32_t>(data_pages_abs);

    // Load each object's pages via the Object Page Map
    uint64_t max_file_data_end = data_pages_abs;
    for (const auto& obj : out_image.objects) {
        for (uint32_t p = 0; p < obj.page_count; ++p) {
            const uint32_t map_idx0 = (obj.page_map_index - 1u) + p;
            if (map_idx0 >= mpages) {
                out_error = "Object page map index out of range";
                return false;
            }
            const uint8_t* pm = &file_bytes[obj_map_abs + map_idx0 * 4u];
            // 24-bit big-endian physical page index (1-based) + 8-bit page type
            const uint32_t phys_page_1based =
                (static_cast<uint32_t>(pm[0]) << 16) |
                (static_cast<uint32_t>(pm[1]) << 8) |
                static_cast<uint32_t>(pm[2]);
            const uint8_t page_type = pm[3];

            const uint32_t dst_linear = obj.reloc_base + p * page_size;
            const uint32_t bytes_in_page = (map_idx0 == mpages - 1u && last_page_size > 0)
                                               ? last_page_size
                                               : page_size;
            const uint32_t max_copy = std::min(bytes_in_page, obj.virtual_size > p * page_size
                                                                  ? obj.virtual_size - p * page_size
                                                                  : 0u);

            if (page_type == 0 && phys_page_1based > 0) {
                const uint64_t src_off = data_pages_abs + static_cast<uint64_t>(phys_page_1based - 1u) * page_size;
                if (src_off + bytes_in_page > file_bytes.size()) {
                    out_error = "LE data page exceeds file size";
                    return false;
                }
                if (dst_linear + max_copy <= out_image.memory.size() && max_copy > 0) {
                    std::memcpy(&out_image.memory[dst_linear], &file_bytes[src_off], max_copy);
                }
                max_file_data_end = std::max(max_file_data_end, src_off + bytes_in_page);
            } else if (page_type == 3) {
                // Zero-filled page (already zeroed)
            }
        }
    }

    out_image.data_pages_end_offset = static_cast<uint32_t>(max_file_data_end);
    if (max_file_data_end < file_bytes.size()) {
        out_image.trailing_overlay.assign(
            file_bytes.begin() + static_cast<std::ptrdiff_t>(max_file_data_end),
            file_bytes.end());
    }

    // Apply all LE Fixup Records across every page of every object
    for (const auto& obj : out_image.objects) {
        for (uint32_t p = 0; p < obj.page_count; ++p) {
            const uint32_t page_idx0 = (obj.page_map_index - 1u) + p;
            const uint32_t f_start_rel = ReadU32(&file_bytes[fpage_tab_abs + page_idx0 * 4u]);
            const uint32_t f_end_rel = ReadU32(&file_bytes[fpage_tab_abs + (page_idx0 + 1u) * 4u]);
            if (frec_tab_abs + f_end_rel > file_bytes.size() || f_end_rel < f_start_rel) {
                out_error = "Invalid fixup record range";
                return false;
            }

            uint64_t fp = frec_tab_abs + f_start_rel;
            const uint64_t f_end = frec_tab_abs + f_end_rel;
            const uint32_t page_linear_base = obj.reloc_base + p * page_size;

            while (fp < f_end) {
                if (fp + 2 > f_end) {
                    out_error = "Truncated fixup record header";
                    return false;
                }
                const uint8_t src = file_bytes[fp];
                const uint8_t flags = file_bytes[fp + 1];
                fp += 2;
                out_image.fixups.total_records++;

                const uint8_t src_base = src & 0x0Fu;
                const bool is_list = (src & 0x20u) != 0;
                const uint8_t dst_type = flags & 0x03u;

                std::vector<int16_t> src_offsets;
                uint8_t list_count = 1;
                if (is_list) {
                    list_count = file_bytes[fp++];
                } else {
                    src_offsets.push_back(ReadI16(&file_bytes[fp]));
                    fp += 2;
                }

                const bool is_16_obj = (flags & 0x40u) != 0;
                const bool is_32_off = (flags & 0x10u) != 0;

                if (dst_type != 0) {
                    out_error = "Unsupported external LE fixup target type";
                    return false;
                }

                uint32_t target_obj = 0;
                if (is_16_obj) {
                    target_obj = ReadU16(&file_bytes[fp]);
                    fp += 2;
                } else {
                    target_obj = file_bytes[fp++];
                }

                uint32_t target_offset = 0;
                if (src_base != 2) {
                    if (is_32_off) {
                        target_offset = ReadU32(&file_bytes[fp]);
                        fp += 4;
                    } else {
                        target_offset = ReadU16(&file_bytes[fp]);
                        fp += 2;
                    }
                }

                if (is_list) {
                    src_offsets.reserve(list_count);
                    for (uint8_t li = 0; li < list_count; ++li) {
                        src_offsets.push_back(ReadI16(&file_bytes[fp]));
                        fp += 2;
                    }
                }

                if (target_obj == 0 || target_obj > out_image.objects.size()) {
                    out_error = "Fixup references invalid object index";
                    return false;
                }

                const auto& tgt = out_image.objects[target_obj - 1u];
                const uint32_t target_linear = tgt.reloc_base + target_offset;
                const uint16_t target_sel = tgt.is_executable() ? LELoadedImage::FLAT_CS : LELoadedImage::FLAT_DS;

                if (target_obj == 1) {
                    out_image.fixups.target_obj1 += static_cast<uint32_t>(src_offsets.size());
                    if (src_base == 0x07 || src_base == 0x06) {
                        out_image.code_fixup_targets.push_back(target_linear);
                    }
                } else if (target_obj == 2) {
                    out_image.fixups.target_obj2 += static_cast<uint32_t>(src_offsets.size());
                    if (src_base == 0x07 || src_base == 0x06) {
                        out_image.code_fixup_targets.push_back(target_linear);
                    }
                } else if (target_obj == 3) {
                    out_image.fixups.target_obj3 += static_cast<uint32_t>(src_offsets.size());
                }

                for (int16_t rel_off : src_offsets) {
                    out_image.fixups.total_sites++;
                    const int64_t patch_addr = static_cast<int64_t>(page_linear_base) + rel_off;
                    if (patch_addr < 0 || static_cast<uint64_t>(patch_addr) + 6u > out_image.memory.size()) {
                        continue; // Cross-page edge outside valid object range
                    }
                    uint8_t* patch_ptr = &out_image.memory[static_cast<size_t>(patch_addr)];

                    switch (src_base) {
                        case 0x02: // 16-bit selector
                            out_image.fixups.src_type_02++;
                            WriteU16(patch_ptr, target_sel);
                            break;
                        case 0x05: // 16-bit offset
                            out_image.fixups.src_type_05++;
                            WriteU16(patch_ptr, static_cast<uint16_t>(target_linear & 0xFFFFu));
                            break;
                        case 0x06: // 16:32 far pointer (4-byte offset + 2-byte selector)
                            out_image.fixups.src_type_06++;
                            WriteU32(patch_ptr, target_linear);
                            WriteU16(patch_ptr + 4, target_sel);
                            break;
                        case 0x07: // 32-bit offset
                            out_image.fixups.src_type_07++;
                            WriteU32(patch_ptr, target_linear);
                            break;
                        default:
                            break;
                    }
                }
            }
        }
    }

    // Deduplicate code fixup targets for CFG lifting
    std::sort(out_image.code_fixup_targets.begin(), out_image.code_fixup_targets.end());
    out_image.code_fixup_targets.erase(
        std::unique(out_image.code_fixup_targets.begin(), out_image.code_fixup_targets.end()),
        out_image.code_fixup_targets.end());

    // Compute entry & initial stack linear addresses
    if (start_obj >= 1 && start_obj <= out_image.objects.size()) {
        out_image.entry_linear_eip = out_image.objects[start_obj - 1u].reloc_base + entry_eip;
    }
    if (stack_obj >= 1 && stack_obj <= out_image.objects.size()) {
        out_image.stack_linear_esp = out_image.objects[stack_obj - 1u].reloc_base + stack_esp;
    }

    return true;
}

} // namespace gp2::recomp
