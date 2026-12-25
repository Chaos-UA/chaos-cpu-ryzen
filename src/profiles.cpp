#include "profiles.h"
#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace chaos {

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

std::string ToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

Profile Profile::MakeDefault(const std::string& name, int watts) {
    Profile p;
    p.name = name;
    for (const auto& d : kSettingDefs) {
        int v = d.defaultValue;
        std::string id = d.id;
        if (id == "StapmLimit" || id == "FastLimit" || id == "SlowLimit") v = watts;
        p.Set(id, id == "Temp" || id == "SkinTemp", v);
    }
    return p;
}

std::wstring ProfileStore::DefaultPath() {
    std::wstring exePath(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, exePath.data(),
                                      static_cast<DWORD>(exePath.size()));
    if (length == 0 || length >= exePath.size())
        throw std::runtime_error("Could not determine the ChaosCPU executable path (Win32 " +
                                 std::to_string(GetLastError()) + ").");
    exePath.resize(length);
    size_t separator = exePath.find_last_of(L"\\/");
    if (separator == std::wstring::npos)
        throw std::runtime_error("The ChaosCPU executable path has no parent directory.");
    return exePath.substr(0, separator + 1) + L"settings.ini";
}

namespace {
std::wstring ReadString(const std::wstring& path, const wchar_t* section, const wchar_t* key,
                        const wchar_t* fallback) {
    wchar_t buf[512]{};
    GetPrivateProfileStringW(section, key, fallback, buf, (DWORD)std::size(buf), path.c_str());
    return buf;
}
int ReadInt(const std::wstring& path, const wchar_t* section, const wchar_t* key, int fallback) {
    return (int)GetPrivateProfileIntW(section, key, fallback, path.c_str());
}
bool ReadBool(const std::wstring& path, const wchar_t* section, const wchar_t* key,
              bool fallback) {
    std::wstring value = ReadString(path, section, key, L"");
    if (CompareStringOrdinal(value.c_str(), -1, L"true", -1, TRUE) == CSTR_EQUAL) return true;
    if (CompareStringOrdinal(value.c_str(), -1, L"false", -1, TRUE) == CSTR_EQUAL) return false;
    return ReadInt(path, section, key, fallback ? 1 : 0) != 0;
}
bool WriteString(const std::wstring& path, const wchar_t* section, const wchar_t* key, const wchar_t* v) {
    return WritePrivateProfileStringW(section, key, v, path.c_str()) != FALSE;
}
bool WriteInt(const std::wstring& path, const wchar_t* section, const wchar_t* key, int v) {
    return WriteString(path, section, key, std::to_wstring(v).c_str());
}
bool WriteBool(const std::wstring& path, const wchar_t* section, const wchar_t* key, bool value) {
    return WriteString(path, section, key, value ? L"true" : L"false");
}

bool SeparateIniSections(const std::wstring& path) {
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());

    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::string contents(std::istreambuf_iterator<char>(input), {});
    if (input.bad()) return false;
    input.close();

    const std::string newline = contents.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::vector<std::string> lines;
    for (size_t start = 0; start < contents.size();) {
        size_t end = contents.find('\n', start);
        if (end == std::string::npos) end = contents.size();
        std::string line = contents.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        start = end == contents.size() ? end : end + 1;
    }

    std::vector<std::string> normalizedLines;
    normalizedLines.reserve(lines.size() + 8);
    for (auto& line : lines) {
        if (!line.empty() && line.front() == '[') {
            while (!normalizedLines.empty() && normalizedLines.back().empty())
                normalizedLines.pop_back();
            if (!normalizedLines.empty()) normalizedLines.emplace_back();
        }
        normalizedLines.push_back(std::move(line));
    }
    while (!normalizedLines.empty() && normalizedLines.back().empty())
        normalizedLines.pop_back();

    std::string formatted;
    for (const auto& line : normalizedLines) {
        formatted += line;
        formatted += newline;
    }
    if (formatted == contents) return true;

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(formatted.data(), static_cast<std::streamsize>(formatted.size()));
    output.flush();
    return output.good();
}
} // namespace

void ProfileStore::LoadAll(std::vector<Profile>& profiles, AppConfig& config) {
    profiles.clear();
    // Enumerate sections: first call with nullptr key+section returns
    // null-separated section list.
    wchar_t buf[8192]{};
    DWORD n = GetPrivateProfileStringW(nullptr, nullptr, L"", buf, (DWORD)std::size(buf), path_.c_str());
    std::vector<std::string> profileNames;
    for (DWORD i = 0; i < n;) {
        std::wstring sec = &buf[i];
        i += (DWORD)sec.size() + 1;
        if (sec.rfind(L"Profile:", 0) == 0) profileNames.push_back(ToUtf8(sec.substr(8)));
    }
    for (const auto& name : profileNames) {
        Profile p;
        p.name = name;
        std::wstring sec = L"Profile:" + ToWide(name);
        for (const auto& d : kSettingDefs) {
            bool en = ReadBool(path_, sec.c_str(), ToWide(std::string(d.id) + "Enabled").c_str(), false);
            int v = ReadInt(path_, sec.c_str(), ToWide(std::string(d.id) + "Value").c_str(), d.defaultValue);
            p.Set(d.id, en, v);
        }
        profiles.push_back(std::move(p));
    }

    config.activeProfile = ToUtf8(ReadString(path_, L"App", L"ActiveProfile", L""));
    config.autoSwitch = ReadBool(path_, L"App", L"AutoSwitch", true);
    config.acProfile = ToUtf8(ReadString(path_, L"App", L"AcProfile", L""));
    config.batteryProfile = ToUtf8(ReadString(path_, L"App", L"BatteryProfile", L""));
    config.reapplyEnabled = ReadBool(path_, L"App", L"ReapplyEnabled", false);
    config.reapplySeconds = ReadInt(path_, L"App", L"ReapplySeconds", 10);
    if (config.reapplySeconds < 1) config.reapplySeconds = 1;

    if (profiles.empty()) {
        profiles.push_back(Profile::MakeDefault("AC", 35));
        profiles.push_back(Profile::MakeDefault("Battery", 15));
        config.activeProfile = "AC";
        config.acProfile = "AC";
        config.batteryProfile = "Battery";
        SaveAll(profiles, config);
    }
    auto legacyAc = std::find_if(profiles.begin(), profiles.end(),
                                 [](const Profile& profile) { return profile.name == "Plugged"; });
    if (legacyAc == profiles.end()) {
        legacyAc = std::find_if(profiles.begin(), profiles.end(),
                                [](const Profile& profile) { return profile.name == "ChargerPlugged"; });
    }
    if (legacyAc != profiles.end() &&
        std::none_of(profiles.begin(), profiles.end(),
                     [](const Profile& profile) { return profile.name == "AC"; })) {
        const std::string oldName = legacyAc->name;
        legacyAc->name = "AC";
        auto renameReference = [&](std::string& reference) {
            if (reference == oldName) reference = "AC";
        };
        renameReference(config.activeProfile);
        renameReference(config.acProfile);
        renameReference(config.batteryProfile);
        if (SaveAll(profiles, config)) {
            const std::wstring oldSection = L"Profile:" + ToWide(oldName);
            WritePrivateProfileStringW(oldSection.c_str(), nullptr, nullptr, path_.c_str());
            SeparateIniSections(path_);
        }
    }
    bool starterDefaultsUpdated = false;
    for (auto& profile : profiles) {
        if (profile.name != "AC" && profile.name != "Battery") continue;
        SettingValue skinTemp = profile.Get("SkinTemp");
        if (!skinTemp.enabled && skinTemp.value == 90) {
            profile.Set("SkinTemp", true, 85);
            starterDefaultsUpdated = true;
        }
        if (profile.name == "Battery") {
            for (const char* id : {"StapmLimit", "FastLimit", "SlowLimit"}) {
                SettingValue limit = profile.Get(id);
                if (!limit.enabled && limit.value == 10) {
                    profile.Set(id, false, 15);
                    starterDefaultsUpdated = true;
                }
            }
        }
    }
    if (starterDefaultsUpdated) SaveAll(profiles, config);
    auto exists = [&](const std::string& nm) {
        return std::any_of(profiles.begin(), profiles.end(),
                           [&](const Profile& p) { return p.name == nm; });
    };
    if (!exists(config.activeProfile)) config.activeProfile = profiles.front().name;
    if (!exists(config.acProfile)) config.acProfile = config.activeProfile;
    if (!exists(config.batteryProfile)) config.batteryProfile = config.activeProfile;
    SeparateIniSections(path_);
}

bool ProfileStore::SaveAll(const std::vector<Profile>& profiles, const AppConfig& config) {
    bool ok = true;
    ok &= WriteString(path_, L"App", L"ActiveProfile", ToWide(config.activeProfile).c_str());
    ok &= WriteBool(path_, L"App", L"AutoSwitch", config.autoSwitch);
    ok &= WriteString(path_, L"App", L"AcProfile", ToWide(config.acProfile).c_str());
    ok &= WriteString(path_, L"App", L"BatteryProfile", ToWide(config.batteryProfile).c_str());
    ok &= WriteBool(path_, L"App", L"ReapplyEnabled", config.reapplyEnabled);
    ok &= WriteInt(path_, L"App", L"ReapplySeconds", config.reapplySeconds);
    for (const auto& p : profiles) {
        std::wstring sec = L"Profile:" + ToWide(p.name);
        for (const auto& d : kSettingDefs) {
            SettingValue v = p.Get(d.id);
            ok &= WriteBool(path_, sec.c_str(), ToWide(std::string(d.id) + "Enabled").c_str(), v.enabled);
            ok &= WriteInt(path_, sec.c_str(), ToWide(std::string(d.id) + "Value").c_str(), v.value);
        }
    }
    return SeparateIniSections(path_) && ok;
}

bool ProfileStore::DeleteProfileSection(const std::string& name) {
    std::wstring section = L"Profile:" + ToWide(name);
    return WritePrivateProfileStringW(section.c_str(), nullptr, nullptr, path_.c_str()) != FALSE &&
           SeparateIniSections(path_);
}

} // namespace chaos
