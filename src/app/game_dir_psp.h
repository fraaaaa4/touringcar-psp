// Where the disc image and the saves are: the folder the game was started from, whatever its name.
#pragma once
#include <pspiofilemgr.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace supra::psp {

// The .chd files of a folder (`dir` ends with '/' or is empty): the likely names first.
inline std::vector<std::string> discs_in(const std::string& dir) {
    std::vector<std::string> out;
    const SceUID d = sceIoDopen(dir.empty() ? "." : dir.substr(0, dir.size() - 1).c_str());
    if (d < 0) return out;
    SceIoDirent e;
    std::memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        std::string n = e.d_name;
        if (n.size() > 4 && n[0] != '.') {
            std::string low = n;
            for (char& c : low) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
            if (low.compare(low.size() - 4, 4, ".chd") == 0) {
                const bool likely = low.find("tour") != std::string::npos || low.find("stcc") != std::string::npos ||
                                    low.find("supra") != std::string::npos;
                out.insert(likely ? out.begin() : out.end(), dir + n);
            }
        }
        std::memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    return out;
}

// `argv0`: the EBOOT's own path, as the PSP starts it; else the current folder. `dir` ends with '/' or is empty.
inline std::vector<std::string> find_discs(const char* argv0, std::string& dir) {
    dir.clear();
    if (argv0) {
        const std::string self = argv0;
        const std::size_t slash = self.rfind('/');
        if (slash != std::string::npos) dir = self.substr(0, slash + 1);
    }
    std::vector<std::string> found = discs_in(dir);
    if (found.empty() && !dir.empty()) found = discs_in("");
    return found;
}

inline bool read_file(const std::string& path, std::vector<std::uint8_t>& out, std::size_t limit) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out.resize(limit);
    out.resize(std::fread(out.data(), 1, limit, f));
    std::fclose(f);
    return !out.empty();
}

// First whole into a second file, then into its place: a battery that dies in between costs no records.
inline bool write_file_safe(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    const std::string fresh = path + ".new";
    std::FILE* f = std::fopen(fresh.c_str(), "wb");
    if (!f) return false;
    bool good = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    good = std::fclose(f) == 0 && good;
    if (!good) return false;
    std::remove(path.c_str());
    return std::rename(fresh.c_str(), path.c_str()) == 0;
}

}  // namespace supra::psp
