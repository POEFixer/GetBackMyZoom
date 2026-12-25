// Plugin settings: which changes the player wants and the light radius value.
// File: <plugin folder>/config/settings.json with the original plugin's keys, so its
// users keep their choices: never rename a key.
#pragma once

#include "common/FileUtil.h"
#include "patch/PatchDefs.h"

#include <array>
#include <filesystem>
#include <string>

namespace GetBackMyZoomConfig {

inline constexpr float kLightMin = 100.0f;
inline constexpr float kLightMax = 50000.0f;
inline constexpr float kLightDefault = 2000.0f;

struct Settings {
    std::array<bool, Gbmz::kPatchCount> want{};
    float lightRadius = kLightDefault;

    // Anything but Loaded leaves the defaults in place. After Unreadable or Corrupt
    // the caller must hold its writes (PfIo::SaveGuard).
    PfIo::LoadStatus Load(const std::filesystem::path& pluginDir);
    // Atomic. `error`: the Windows error code when it returns false.
    bool Save(const std::filesystem::path& pluginDir, DWORD* error = nullptr) const;

    static std::filesystem::path FilePath(const std::filesystem::path& pluginDir) {
        return pluginDir / "config" / "settings.json";
    }
    std::string ToJson() const;
    // False, and nothing changed, when `text` is not a JSON object.
    bool FromJson(const std::string& text);
};

} // namespace GetBackMyZoomConfig
