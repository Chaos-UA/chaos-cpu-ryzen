#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <windows.h>

namespace chaos {

struct SettingValue {
    bool enabled = false;
    int value = 0; // in UI units (see SettingDef::unit)
};

// One row of the settings grid. smuMsg is the MP1 mailbox message id for
// Renoir/Cezanne/Lucienne APUs, from FlyGoat/RyzenAdj lib/api.c.
// multiplier converts UI units to the raw SMU argument.
struct SettingDef {
    const char* id;
    const char* label;
    const char* unit;
    int defaultValue;
    uint32_t smuMsg;
    int multiplier;
};

inline const SettingDef kSettingDefs[] = {
    {"SkinTemp",   "APU skin temp limit",   "C",  85,  0x38, 256},
    {"Temp",       "Max CPU temp (Tctl)",   "C",  80,  0x19, 1},
    {"StapmLimit", "STAPM power limit",     "W",  35,  0x14, 1000},
    {"FastLimit",  "Fast PPT limit",        "W",  35,  0x15, 1000},
    {"SlowLimit",  "Slow PPT limit",        "W",  35,  0x16, 1000},
    {"StapmTime",  "STAPM time",            "s",  64,  0x18, 1},
    {"SlowTime",   "Slow PPT time",         "s",  128, 0x17, 1},
};
inline constexpr size_t kSettingCount = sizeof(kSettingDefs) / sizeof(kSettingDefs[0]);

struct Profile {
    std::string name;
    std::map<std::string, SettingValue> values; // keyed by SettingDef::id

    [[nodiscard]] SettingValue Get(const std::string& id) const {
        auto it = values.find(id);
        return it == values.end() ? SettingValue{} : it->second;
    }
    void Set(const std::string& id, bool enabled, int value) { values[id] = {enabled, value}; }

    static Profile MakeDefault(const std::string& name, int watts);
};

struct AppConfig {
    std::string activeProfile;
    bool autoSwitch = true;
    std::string acProfile;
    std::string batteryProfile;
    bool reapplyEnabled = false; // spec: disabled by default
    int reapplySeconds = 10;     // spec: 10 s default
};

// INI-backed store in settings.ini beside the executable (no external deps).
class ProfileStore {
public:
    explicit ProfileStore(std::wstring path) : path_(std::move(path)) {}

    [[nodiscard]] const std::wstring& Path() const { return path_; }
    static std::wstring DefaultPath();

    // Loads profiles+config; creates the two starter profiles if file absent/empty.
    void LoadAll(std::vector<Profile>& profiles, AppConfig& config);
    bool SaveAll(const std::vector<Profile>& profiles, const AppConfig& config);
    bool DeleteProfileSection(const std::string& name);

private:
    std::wstring path_;
};

std::wstring ToWide(const std::string& s);
std::string ToUtf8(const std::wstring& s);

} // namespace chaos
