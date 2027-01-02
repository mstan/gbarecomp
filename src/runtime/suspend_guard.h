#pragma once

#include "../gba/sha1.h"
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace gbarecomp {
inline std::string suspend_battery_fingerprint(const std::string& path) {
    if (path.empty()) return "disabled";
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) return {};
    if (!exists) return "missing";
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > 16u * 1024u * 1024u) return {};
    std::ifstream file(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!file || !file.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return {};
    return gba::sha1(bytes.data(), bytes.size()).hex();
}

inline bool write_suspend_marker(const std::string& marker, const std::string& save,
                                 std::uint64_t frame) {
    const auto fingerprint = suspend_battery_fingerprint(save);
    if (fingerprint.empty()) return false;
    // Through a temporary file: an app killed in the middle would otherwise
    // leave a cut marker, and the state beside it would not be resumed.
    const std::string temporary = marker + ".tmp";
    std::error_code ec;
    {
        std::ofstream file(temporary, std::ios::trunc);
        file << frame << '\n' << fingerprint << '\n';
        file.close();
        if (!file) {
            std::filesystem::remove(temporary, ec);
            return false;
        }
    }
    std::filesystem::rename(temporary, marker, ec);
    if (!ec) return true;
    std::filesystem::remove(temporary, ec);
    return false;
}

inline bool suspend_marker_matches_battery(const std::string& marker,
                                           const std::string& save) {
    std::ifstream file(marker);
    std::uint64_t frame = 0;
    std::string recorded;
    if (!(file >> frame >> recorded)) return false;
    const auto fingerprint = suspend_battery_fingerprint(save);
    return !fingerprint.empty() && recorded == fingerprint;
}
} // namespace gbarecomp
