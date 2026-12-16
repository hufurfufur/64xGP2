#pragma once

#include "../recomp/le_loader.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace gp2::byoa {

struct BYOARequirement {
    std::string relative_path;
    bool is_directory = false;
    bool required = true;
    bool present = false;
};

struct BYOAManifest {
    std::string root_dir;
    std::string save_dir;
    uint32_t indexed_file_count = 0;
    uint64_t total_bytes = 0;
    bool valid = false;
    std::vector<BYOARequirement> requirements;
    std::string summary;
};

class BYOALoader {
public:
    // Indexes the user-provided BYOA directory and optional writable save overlay directory.
    bool Initialize(const std::string& root_dir,
                    const std::string& writable_save_dir,
                    BYOAManifest& out_manifest);

    // Convenience overload using root_dir for both assets and saves
    bool SetRootDirectory(const std::string& root_dir, BYOAManifest& out_manifest);

    const std::string& root_dir() const { return root_dir_; }
    const std::string& save_dir() const { return save_dir_; }
    const BYOAManifest& manifest() const { return manifest_; }

    // Resolves a DOS path (e.g., "C:\\GP2\\SOUND\\SAMPLE.CAT") for reading (checks save_dir first, then BYOA root)
    std::string ResolveDosPath(const std::string& dos_path) const;

    // Resolves a DOS path for writing (routes saves/configs to writable save_dir)
    std::string ResolveDosWritePath(const std::string& dos_path) const;

    // Loads user's GP2.EXE into the relocated LE image
    bool LoadGameExecutable(gp2::recomp::LELoadedImage& out_image, std::string& out_error) const;

    // Reads any BYOA asset file into memory
    bool ReadAssetFile(const std::string& dos_path, std::vector<uint8_t>& out_bytes) const;

    // Enumerates files in a DOS directory for INT 21h FindFirst/FindNext
    std::vector<std::string> ListDirectory(const std::string& dos_dir, const std::string& wildcard) const;

private:
    void IndexDirectoryTree();
    static std::string NormalizeDosRelPath(std::string p);

    std::string root_dir_;
    std::string save_dir_;
    BYOAManifest manifest_;
    // Lowercase normalized relative path (using '/') -> actual host absolute path
    std::unordered_map<std::string, std::string> path_index_;
};

} // namespace gp2::byoa
