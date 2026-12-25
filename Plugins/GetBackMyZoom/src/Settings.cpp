#include "Settings.h"

#include <algorithm>
#include <cmath>

namespace GetBackMyZoomConfig {

bool Settings::FromJson(const std::string& text) {
    const nlohmann::json j = PfIo::ParseJson(text);
    if (!j.is_object()) return false;

    if (const auto it = j.find("light_radius"); it != j.end() && it->is_number()) {
        const float v = it->get<float>();
        if (std::isfinite(v)) lightRadius = std::clamp(v, kLightMin, kLightMax);
    }
    if (const auto it = j.find("active"); it != j.end() && it->is_object()) {
        const auto& defs = Gbmz::Definitions();
        for (size_t i = 0; i < defs.size(); ++i) {
            const auto e = it->find(defs[i].id);
            if (e != it->end() && e->is_boolean()) want[i] = e->get<bool>();
        }
    }
    // The original plugin's master switch: "enabled": false meant every change undone.
    // Here the host's Enabled box does that job, so the key is read and never written.
    if (const auto it = j.find("enabled"); it != j.end() && it->is_boolean() && !it->get<bool>())
        want.fill(false);
    return true;
}

std::string Settings::ToJson() const {
    nlohmann::json j;
    j["version"] = 2;
    j["light_radius"] = lightRadius;
    nlohmann::json a = nlohmann::json::object();
    const auto& defs = Gbmz::Definitions();
    for (size_t i = 0; i < defs.size(); ++i) a[defs[i].id] = want[i];
    j["active"] = std::move(a);
    return PfIo::DumpJson(j);
}

PfIo::LoadStatus Settings::Load(const std::filesystem::path& pluginDir) {
    const auto path = FilePath(pluginDir);
    std::string text;
    switch (PfIo::ReadTextFileChecked(path, text)) {
        case PfIo::ReadStatus::Missing:    return PfIo::LoadStatus::Missing;
        case PfIo::ReadStatus::Unreadable: return PfIo::LoadStatus::Unreadable;
        case PfIo::ReadStatus::Ok:         break;
    }
    if (FromJson(text)) return PfIo::LoadStatus::Loaded;
    PfIo::KeepCorruptCopy(path);
    return PfIo::LoadStatus::Corrupt;
}

bool Settings::Save(const std::filesystem::path& pluginDir, DWORD* error) const {
    if (pluginDir.empty()) return false;
    return PfIo::WriteTextFileAtomic(FilePath(pluginDir), ToJson(), error, /*flushData=*/true);
}

} // namespace GetBackMyZoomConfig
