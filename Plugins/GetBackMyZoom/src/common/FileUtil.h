// FileUtil.h - file and JSON helpers shared by Auto My Aim, Pick My Loot and Get
// Back My Zoom (the three copies are identical).
#pragma once

#include <Windows.h>
#include <io.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

#include "../../lib/nlohmann/json.hpp"

namespace PfIo {

enum class ReadStatus { Ok, Missing, Unreadable };

// Ok: `out` holds the whole file. Missing: there is no file (or folder) at the
// path. Unreadable: something is there but could not be read in full (opened
// exclusively by a backup or sync tool, a folder, a read error, larger than any
// config can be); a caller must not treat it as "no settings yet".
inline ReadStatus ReadTextFileChecked(const std::filesystem::path& path, std::string& out) {
    out.clear();
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
        const DWORD attrs = ::GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return ReadStatus::Missing;
        }
        return ReadStatus::Unreadable;
    }
    char buf[16384];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
        if (out.size() > (64u << 20)) {  // a config is never this large: refuse garbage
            std::fclose(f);
            out.clear();
            return ReadStatus::Unreadable;
        }
    }
    const bool failed = std::ferror(f) != 0;
    std::fclose(f);
    if (failed) {
        out.clear();
        return ReadStatus::Unreadable;
    }
    return ReadStatus::Ok;
}

inline bool ReadTextFile(const std::filesystem::path& path, std::string& out) {
    return ReadTextFileChecked(path, out) == ReadStatus::Ok;
}

// Copies a file that could not be parsed to "<name>.corrupt" next to it (an
// older copy is replaced), so the user can recover it by hand.
inline bool KeepCorruptCopy(const std::filesystem::path& path) {
    std::filesystem::path copy = path;
    copy += L".corrupt";
    return ::CopyFileW(path.c_str(), copy.c_str(), FALSE) != FALSE;
}

// How loading a settings file went.
enum class LoadStatus {
    Missing,     // no file yet: the defaults are used and may be written
    Loaded,      // read and parsed (a single bad field falls back on its own)
    Unreadable,  // the file exists but could not be read: kept untouched
    Corrupt,     // read but not valid JSON: copied to .corrupt, kept untouched
};

// Renames a file that cannot be read to "<name>.unreadable" (an older one is
// replaced), so its place is free for a new one. False while another program holds it.
inline bool MoveAside(const std::filesystem::path& path) {
    std::filesystem::path aside = path;
    aside += L".unreadable";
    return ::MoveFileExW(path.c_str(), aside.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

// Write gate for a settings file. After an Unreadable or Corrupt load the plugin
// runs on the defaults, but writing them would replace the user's file (the host
// saves every plugin every minute, on disable and on exit).
//  - Corrupt (a copy was kept): held until the user changes a setting.
//  - Unreadable (the file may be fine and only held by another program): it is read
//    again every second until that works; a change does not release it. Only when
//    there is one to save and several reads failed is the file moved aside.
// The rule of Follow Bot's guard; SaveSettingsFile below carries it out.
class SaveGuard {
public:
    static constexpr unsigned long long kReadAgainMs = 1000;
    static constexpr int kReadsBeforeAside = 5;

    void OnLoad(LoadStatus s, unsigned long long nowMs) {
        m_reason = s;
        m_hold = s == LoadStatus::Unreadable || s == LoadStatus::Corrupt;
        m_failedReads = s == LoadStatus::Unreadable ? m_failedReads + 1 : 0;
        m_nextReadMs = nowMs + kReadAgainMs;
    }
    void OnUserChange() {
        if (m_reason == LoadStatus::Corrupt) m_hold = false;
    }
    bool MayWrite() const { return !m_hold; }
    bool Holding() const { return m_hold; }
    LoadStatus Reason() const { return m_reason; }
    bool ShouldRetryLoad() const { return m_hold && m_reason == LoadStatus::Unreadable; }
    // The next read is due: asked every frame.
    bool RetryDue(unsigned long long nowMs) const { return ShouldRetryLoad() && nowMs >= m_nextReadMs; }
    // It could not be read for a while: a change to save may take its place.
    bool MayMoveAside() const { return ShouldRetryLoad() && m_failedReads >= kReadsBeforeAside; }

private:
    LoadStatus m_reason = LoadStatus::Missing;
    bool m_hold = false;
    int m_failedReads = 0;   // in a row
    unsigned long long m_nextReadMs = 0;
};

// When a changed settings file is written: once the last change is `settleMs`
// old (not on every step of a slider drag), and after a write that failed (file
// read-only, or held open by another program) not again before kRetryMs, so a
// file that cannot be written never costs disk work on every frame. The host's
// own saves (every minute, on disable, on exit) ask only Dirty(): an unchanged
// file is not written again.
class SaveTimer {
public:
    static constexpr unsigned long long kRetryMs = 5000;

    void OnChange(unsigned long long nowMs) {
        m_dirty = true;
        m_changedAt = nowMs;
    }
    bool Dirty() const { return m_dirty; }
    bool Due(unsigned long long nowMs, unsigned long long settleMs) const {
        return m_dirty && nowMs >= m_retryAt && nowMs - m_changedAt > settleMs;
    }
    // After a write. True for the first failure in a row: the one to report.
    bool OnWritten(bool ok, unsigned long long nowMs) {
        if (ok) {
            *this = SaveTimer{};
            return false;
        }
        m_retryAt = nowMs + kRetryMs;
        const bool first = !m_failing;
        m_failing = true;
        return first;
    }

private:
    bool m_dirty = false;
    bool m_failing = false;
    unsigned long long m_changedAt = 0;
    unsigned long long m_retryAt = 0;
};

// Writes "<name>.tmp" next to the target and swaps it in: a crash mid-write leaves
// the previous file intact. `error`, when given, gets the Windows error code of a
// failure. `flushData` also forces the new content to the disk before the swap, so
// a power cut cannot leave the renamed file empty.
inline bool WriteTextFileAtomic(const std::filesystem::path& path, const std::string& text, DWORD* error = nullptr,
                                bool flushData = false) {
    const auto failed = [error](DWORD code) {
        if (error) *error = code;
        return false;
    };
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::filesystem::path tmp = path;
    tmp += L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f) return failed(::GetLastError());
    const bool written = std::fwrite(text.data(), 1, text.size(), f) == text.size() && std::fflush(f) == 0;
    const DWORD writeError = written ? 0 : ::GetLastError();
    if (written && flushData) ::FlushFileBuffers(reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(f))));
    std::fclose(f);
    if (!written) {
        ::DeleteFileW(tmp.c_str());
        return failed(writeError);
    }
    if (!::MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD moveError = ::GetLastError();
        ::DeleteFileW(tmp.c_str());
        return failed(moveError);
    }
    return true;
}

// What SaveSettingsFile did, for the plugin's log and its own "settings changed" step.
struct SaveReport {
    bool adopted = false;       // the file could be read now: its settings are in `settings`
    bool corrupt = false;       // it could be read now but is no JSON: kept as .corrupt
    bool movedAside = false;    // it still cannot be read: kept as .unreadable, a new one takes its place
    bool writeFailed = false;   // the first failed write in a row, `error` is Windows' code
    DWORD error = 0;
};

// The plugin's SaveSettings: writes a changed settings file, and never over one that could not be read. That one is
// read again first; what it holds replaces what was changed on the defaults meanwhile.
template <typename Settings>
SaveReport SaveSettingsFile(Settings& settings, const std::filesystem::path& pluginDir, const std::filesystem::path& file,
                            SaveGuard& guard, SaveTimer& save, unsigned long long nowMs) {
    SaveReport report;
    if (guard.ShouldRetryLoad()) {
        Settings fresh;
        const LoadStatus st = fresh.Load(pluginDir);
        guard.OnLoad(st, nowMs);
        if (st == LoadStatus::Loaded) {
            settings = std::move(fresh);
            save = SaveTimer{};
            report.adopted = true;
            return report;
        }
        report.corrupt = st == LoadStatus::Corrupt;
        if (save.Dirty()) guard.OnUserChange();   // Corrupt, its copy kept: the change may be saved
    }
    if (!save.Dirty()) return report;
    if (guard.MayMoveAside() && MoveAside(file)) {
        guard.OnLoad(LoadStatus::Missing, nowMs);
        report.movedAside = true;
    }
    if (!guard.MayWrite()) return report;
    const bool written = settings.Save(pluginDir, &report.error);
    report.writeFailed = save.OnWritten(written, nowMs);
    return report;
}

// Parses without throwing; a parse error gives null.
inline nlohmann::json ParseJson(const std::string& text) {
    nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_discarded()) return nlohmann::json();
    return j;
}

inline std::string DumpJson(const nlohmann::json& j, int indent = 2) {
    return j.dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
}

// A missing key or a wrong type gives the fallback, so one bad field never discards
// the rest of a config.
template <typename T>
T JsonGet(const nlohmann::json& obj, const char* key, T fallback) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    const nlohmann::json& v = *it;
    if constexpr (std::is_same_v<T, bool>) {
        if (v.is_boolean()) return v.get<bool>();
        if (v.is_number_integer()) return v.get<long long>() != 0;
        return fallback;
    } else if constexpr (std::is_integral_v<T>) {
        if (v.is_number_integer()) return static_cast<T>(v.get<long long>());
        if (v.is_number_float()) {
            const double d = v.get<double>();
            return std::isfinite(d) ? static_cast<T>(d) : fallback;
        }
        return fallback;
    } else if constexpr (std::is_floating_point_v<T>) {
        if (!v.is_number()) return fallback;
        const double d = v.get<double>();
        return std::isfinite(d) ? static_cast<T>(d) : fallback;
    } else if constexpr (std::is_same_v<T, std::string>) {
        return v.is_string() ? v.get<std::string>() : fallback;
    } else {
        static_assert(sizeof(T) == 0, "JsonGet: unsupported type");
    }
}

inline void ColorFromJson(const nlohmann::json& j, float dst[4]) {
    if (!j.is_array()) return;
    for (size_t i = 0; i < 4 && i < j.size(); ++i) {
        if (!j[i].is_number()) continue;
        const double d = j[i].get<double>();
        if (!std::isfinite(d)) continue;
        dst[i] = static_cast<float>(d < 0.0 ? 0.0 : (d > 1.0 ? 1.0 : d));
    }
}

inline nlohmann::json ColorToJson(const float c[4]) {
    return nlohmann::json::array({c[0], c[1], c[2], c[3]});
}

}  // namespace PfIo
