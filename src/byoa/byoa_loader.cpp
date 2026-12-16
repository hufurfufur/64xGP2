#include "byoa_loader.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace gp2::byoa {

namespace {

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool WildcardMatch(const std::string& pattern, const std::string& text) {
    size_t pi = 0, ti = 0, star = std::string::npos, match = 0;
    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti])) {
            pi++;
            ti++;
        } else if (pi < pattern.size() && pattern[pi] == '*') {
            star = pi++;
            match = ti;
        } else if (star != std::string::npos) {
            pi = star + 1;
            ti = ++match;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '*') {
        pi++;
    }
    return pi == pattern.size();
}

} // namespace

std::string BYOALoader::NormalizeDosRelPath(std::string p) {
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    p = ToLowerAscii(std::move(p));
    if (p.size() >= 2 && p[1] == ':') {
        p = p.substr(2);
    }
    while (!p.empty() && p[0] == '/') {
        p.erase(p.begin());
    }
    if (p.rfind("gp2/", 0) == 0) {
        p = p.substr(4);
    }
    if (p.rfind("./", 0) == 0) {
        p = p.substr(2);
    }
    return p;
}

bool BYOALoader::SetRootDirectory(const std::string& root_dir, BYOAManifest& out_manifest) {
    return Initialize(root_dir, root_dir, out_manifest);
}

bool BYOALoader::Initialize(const std::string& root_dir,
                            const std::string& writable_save_dir,
                            BYOAManifest& out_manifest) {
    out_manifest = BYOAManifest{};
    std::error_code ec;
    if (!fs::exists(root_dir, ec) || !fs::is_directory(root_dir, ec)) {
        out_manifest.summary = "BYOA directory not found or unreadable: " + root_dir;
        manifest_ = out_manifest;
        return false;
    }

    root_dir_ = fs::path(root_dir).lexically_normal().string();
    save_dir_ = writable_save_dir.empty()
                    ? root_dir_
                    : fs::path(writable_save_dir).lexically_normal().string();
    if (!save_dir_.empty()) {
        fs::create_directories(save_dir_, ec);
    }

    IndexDirectoryTree();

    out_manifest.root_dir = root_dir_;
    out_manifest.save_dir = save_dir_;
    out_manifest.indexed_file_count = static_cast<uint32_t>(path_index_.size());
    out_manifest.requirements = {
        {"gp2.exe", false, true, false},
        {"circuits/", true, true, false},
        {"gamejams/", true, true, false},
        {"sound/", true, true, false},
        {"bitmaps/", true, true, false},
        {"f1system.dat", false, false, false},
        {"modemlst.dat", false, false, false},
    };

    for (auto& req : out_manifest.requirements) {
        if (req.is_directory) {
            for (const auto& [rel, _] : path_index_) {
                if (rel.rfind(req.relative_path, 0) == 0) {
                    req.present = true;
                    break;
                }
            }
        } else {
            req.present = (path_index_.find(req.relative_path) != path_index_.end());
        }
    }

    bool all_required_ok = true;
    std::ostringstream ss;
    ss << "BYOA Root: " << root_dir_ << " (" << out_manifest.indexed_file_count << " files)";
    for (const auto& req : out_manifest.requirements) {
        if (req.required && !req.present) {
            all_required_ok = false;
        }
        ss << " | " << req.relative_path << "=" << (req.present ? "OK" : (req.required ? "MISSING" : "OPTIONAL"));
    }

    out_manifest.valid = all_required_ok;
    out_manifest.summary = ss.str();
    manifest_ = out_manifest;
    return out_manifest.valid;
}

void BYOALoader::IndexDirectoryTree() {
    path_index_.clear();
    std::error_code ec;
    fs::path root(root_dir_);
    for (fs::recursive_directory_iterator it(root, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) continue;
        if (!it->is_regular_file(ec)) continue;
        fs::path rel = fs::relative(it->path(), root, ec);
        if (ec) continue;
        std::string norm = NormalizeDosRelPath(rel.generic_string());
        path_index_[norm] = it->path().string();
    }
}

std::string BYOALoader::ResolveDosPath(const std::string& dos_path) const {
    const std::string norm = NormalizeDosRelPath(dos_path);
    if (norm.empty()) return {};

    // Check writable save overlay first (user saves / modified F1SYSTEM.DAT / F1GSTATE.SAV)
    if (!save_dir_.empty() && save_dir_ != root_dir_) {
        std::error_code ec;
        fs::path candidate = fs::path(save_dir_) / norm;
        if (fs::exists(candidate, ec)) {
            return candidate.string();
        }
    }

    auto it = path_index_.find(norm);
    if (it != path_index_.end()) {
        return it->second;
    }
    if (root_dir_.empty()) return {};
    return (fs::path(root_dir_) / norm).string();
}

std::string BYOALoader::ResolveDosWritePath(const std::string& dos_path) const {
    const std::string norm = NormalizeDosRelPath(dos_path);
    if (norm.empty()) return {};
    const std::string& base = !save_dir_.empty() ? save_dir_ : root_dir_;
    if (base.empty()) return {};
    fs::path dst = fs::path(base) / norm;
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    return dst.string();
}

bool BYOALoader::LoadGameExecutable(gp2::recomp::LELoadedImage& out_image, std::string& out_error) const {
    const std::string exe_path = ResolveDosPath("GP2.EXE");
    if (exe_path.empty()) {
        out_error = "GP2.EXE not found in BYOA folder";
        return false;
    }
    return gp2::recomp::LELoader::LoadFromFile(exe_path, out_image, out_error);
}

bool BYOALoader::ReadAssetFile(const std::string& dos_path, std::vector<uint8_t>& out_bytes) const {
    const std::string host = ResolveDosPath(dos_path);
    if (host.empty()) return false;
    std::ifstream ifs(host, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    std::streamsize sz = ifs.tellg();
    if (sz < 0) return false;
    ifs.seekg(0, std::ios::beg);
    out_bytes.resize(static_cast<size_t>(sz));
    return sz == 0 || static_cast<bool>(ifs.read(reinterpret_cast<char*>(out_bytes.data()), sz));
}

std::vector<std::string> BYOALoader::ListDirectory(const std::string& dos_dir, const std::string& wildcard) const {
    std::vector<std::string> result;
    std::string prefix = NormalizeDosRelPath(dos_dir);
    if (!prefix.empty() && prefix.back() != '/') {
        prefix.push_back('/');
    }
    std::string pat = ToLowerAscii(wildcard.empty() ? "*.*" : wildcard);

    for (const auto& [rel, _] : path_index_) {
        if (!prefix.empty() && rel.rfind(prefix, 0) != 0) continue;
        std::string rest = rel.substr(prefix.size());
        if (rest.find('/') != std::string::npos) continue;
        if (WildcardMatch(pat, rest)) {
            result.push_back(rest);
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

} // namespace gp2::byoa
