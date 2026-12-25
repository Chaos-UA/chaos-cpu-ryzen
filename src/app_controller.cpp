#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <powrprof.h>

#include "app_controller.h"

#include <algorithm>
#include <ctime>

namespace chaos {
namespace {

struct PowerInfo {
    bool ac = false;
    bool charging = false;
    int percent = -1;
};

PowerInfo ReadPower() {
    SYSTEM_POWER_STATUS status{};
    PowerInfo power;
    if (GetSystemPowerStatus(&status)) {
        power.ac = status.ACLineStatus == 1;
        power.percent = status.BatteryLifePercent == 255 ? -1 : static_cast<int>(status.BatteryLifePercent);
        power.charging = (status.BatteryFlag & 8) != 0;
    }
    return power;
}

std::string NowHms() {
    std::time_t time = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &time);
    char text[16]{};
    std::strftime(text, sizeof(text), "%H:%M:%S", &local);
    return text;
}

const Profile* FindProfile(const std::vector<Profile>& profiles, const std::string& name) {
    for (const auto& profile : profiles) {
        if (profile.name == name) return &profile;
    }
    return nullptr;
}

bool ProfileNamesEqual(const std::string& left, const std::string& right) {
    std::wstring leftWide = ToWide(left);
    std::wstring rightWide = ToWide(right);
    return CompareStringOrdinal(leftWide.c_str(), -1, rightWide.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool ApplyPowerEfficiencyMode(std::string& errorOut) {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = state.ControlMask;
    BOOL ok = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
    if (!ok) {
        errorOut = "SetProcessInformation(eco) failed, Win32 " + std::to_string(GetLastError());
    }
    if (!SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS)) {
        DWORD error = GetLastError();
        if (!errorOut.empty()) errorOut += "; ";
        errorOut += "SetPriorityClass(idle) failed, Win32 " + std::to_string(error);
    }
    return ok != FALSE;
}

std::string PowerStateText() {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    BOOL ok = GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
    DWORD priority = GetPriorityClass(GetCurrentProcess());
    return "ecoControl=" + std::to_string(state.ControlMask) + " ecoState=" +
           std::to_string(state.StateMask) + " priority=" + std::to_string(priority) +
           (ok ? "" : " queryFailed");
}

constexpr unsigned kWakeManual = 1;
constexpr unsigned kWakePower = 2;
constexpr unsigned kWakeConfig = 4;
constexpr unsigned kWakeLenovo = 8;
constexpr unsigned kWakeResume = 16;
constexpr auto kMemoryTrimDelay = std::chrono::seconds(6);

} // namespace

AppController::AppController(std::wstring configPath, std::wstring modulePath, AppControllerEvents events)
    : store_(std::move(configPath)), smu_(std::make_unique<SmuService>(std::move(modulePath))),
      events_(std::move(events)) {
    store_.LoadAll(profiles_, config_);
}

AppController::~AppController() {
    Stop();
}

void AppController::Start() {
    {
        std::lock_guard lock(mutex_);
        if (started_ || stopping_) return;
        started_ = true;
        memoryTrimDeadlines_.push_back(std::chrono::steady_clock::now() + kMemoryTrimDelay);
    }

    std::string efficiencyError;
    bool efficient = ApplyPowerEfficiencyMode(efficiencyError);
    if (events_.log) {
        Log(std::string("power efficiency (EcoQoS): ") + (efficient ? "enabled" : "FAILED") +
            (efficiencyError.empty() ? "" : " (" + efficiencyError + ")") + " [" + PowerStateText() + "]");
    }

    lenovoListener_ = std::make_unique<LenovoThermalModeListener>(
        [this](bool active, const std::string& error) {
            lenovoListenerActive_.store(active);
            if (!active && !error.empty()) Log("Lenovo thermal mode listener unavailable: " + error);
            if (events_.lenovoListenerStatusChanged) events_.lenovoListenerStatusChanged(active);
        },
        [this](int mode) {
            if (events_.lenovoThermalModeChanged) events_.lenovoThermalModeChanged(mode);
        });
    try {
        lenovoListener_->Start();
    } catch (const std::exception& error) {
        Log(std::string("Could not start Lenovo thermal mode listener: ") + error.what());
    } catch (...) {
        Log("Could not start Lenovo thermal mode listener: unknown exception");
    }

    try {
        worker_ = std::thread(&AppController::WorkerMain, this);
    } catch (...) {
        if (lenovoListener_) lenovoListener_->Stop();
        throw;
    }
    Wake(kWakeConfig);
}

void AppController::Stop() {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        stopping_ = true;
    }
    if (lenovoListener_) lenovoListener_->Stop();
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

AppSnapshot AppController::Snapshot() const {
    std::lock_guard lock(mutex_);
    return {profiles_, config_, lastStatus_, appliedProfile_, lastAppliedTime_,
            lenovoListenerActive_.load()};
}

bool AppController::EnsureConnected(std::string& errorOut) {
    return smu_->EnsureConnected(errorOut);
}

void AppController::NotifyPowerSourceChanged() {
    Wake(kWakePower);
}

void AppController::NotifySystemResumed() {
    Wake(kWakeResume);
}

void AppController::NotifyLenovoThermalModeChanged() {
    Wake(kWakeLenovo);
}

void AppController::SettingsWindowClosed() {
    {
        std::lock_guard lock(mutex_);
        memoryTrimDeadlines_.push_back(std::chrono::steady_clock::now() + kMemoryTrimDelay);
    }
    cv_.notify_all();
}

void AppController::SetAutoSwitch(bool enabled) {
    {
        std::lock_guard lock(mutex_);
        config_.autoSwitch = enabled;
        SaveLocked();
    }
    Wake(kWakeConfig);
}

void AppController::SetPowerProfile(bool onAc, const std::string& profileName) {
    {
        std::lock_guard lock(mutex_);
        if (!FindProfile(profiles_, profileName)) return;
        if (onAc) config_.acProfile = profileName;
        else config_.batteryProfile = profileName;
        SaveLocked();
    }
    Wake(kWakeConfig);
}

void AppController::SetHeartbeat(bool enabled, int seconds) {
    {
        std::lock_guard lock(mutex_);
        config_.reapplyEnabled = enabled;
        config_.reapplySeconds = std::max(1, seconds);
        SaveLocked();
    }
    Wake(kWakeConfig);
}

void AppController::SetHeartbeatSeconds(int seconds) {
    {
        std::lock_guard lock(mutex_);
        config_.reapplySeconds = std::max(1, seconds);
        SaveLocked();
    }
    Wake(kWakeConfig);
}

bool AppController::ApplyAndSaveProfile(Profile profile) {
    {
        std::lock_guard lock(mutex_);
        auto found = std::find_if(profiles_.begin(), profiles_.end(),
                                  [&](const Profile& saved) { return saved.name == profile.name; });
        if (found == profiles_.end()) return false;
        *found = profile;
        config_.activeProfile = profile.name;
        pendingManual_ = std::move(profile);
        SaveLocked();
    }
    Wake(kWakeManual);
    return true;
}

bool AppController::SaveProfile(Profile profile) {
    std::lock_guard lock(mutex_);
    auto found = std::find_if(profiles_.begin(), profiles_.end(),
                              [&](const Profile& saved) { return saved.name == profile.name; });
    if (found == profiles_.end()) return false;
    *found = std::move(profile);
    SaveLocked();
    return true;
}

ProfileMutationResult AppController::CreateProfile(Profile profile) {
    std::lock_guard lock(mutex_);
    if (std::any_of(profiles_.begin(), profiles_.end(), [&](const Profile& existing) {
            return ProfileNamesEqual(existing.name, profile.name);
        }))
        return ProfileMutationResult::Duplicate;
    config_.activeProfile = profile.name;
    profiles_.push_back(std::move(profile));
    SaveLocked();
    return ProfileMutationResult::Success;
}

ProfileMutationResult AppController::RenameProfile(const std::string& oldName,
                                                   const std::string& newName) {
    std::lock_guard lock(mutex_);
    auto found = std::find_if(profiles_.begin(), profiles_.end(),
                              [&](const Profile& profile) { return profile.name == oldName; });
    if (found == profiles_.end()) return ProfileMutationResult::Missing;
    if (ProfileNamesEqual(oldName, newName)) return ProfileMutationResult::Unchanged;
    if (std::any_of(profiles_.begin(), profiles_.end(), [&](const Profile& existing) {
            return ProfileNamesEqual(existing.name, newName);
        }))
        return ProfileMutationResult::Duplicate;

    found->name = newName;
    auto renameReference = [&](std::string& reference) {
        if (reference == oldName) reference = newName;
    };
    renameReference(config_.activeProfile);
    renameReference(config_.acProfile);
    renameReference(config_.batteryProfile);
    if (pendingManual_ && pendingManual_->name == oldName)
        pendingManual_->name = newName;
    SaveLocked();
    store_.DeleteProfileSection(oldName);
    return ProfileMutationResult::Success;
}

ProfileMutationResult AppController::DeleteProfile(const std::string& name) {
    std::lock_guard lock(mutex_);
    if (profiles_.size() <= 1) return ProfileMutationResult::LastProfile;
    auto& profiles = profiles_;
    auto found = std::find_if(profiles.begin(), profiles.end(),
                              [&](const Profile& profile) { return profile.name == name; });
    if (found == profiles.end()) return ProfileMutationResult::Missing;
    profiles.erase(found);
    auto fix = [&](std::string& reference) {
        if (!FindProfile(profiles, reference)) reference = profiles.front().name;
    };
    fix(config_.activeProfile);
    fix(config_.acProfile);
    fix(config_.batteryProfile);
    SaveLocked();
    store_.DeleteProfileSection(name);
    return ProfileMutationResult::Success;
}

bool AppController::SelectAndApplyProfile(const std::string& name) {
    {
        std::lock_guard lock(mutex_);
        const Profile* profile = FindProfile(profiles_, name);
        if (!profile) return false;
        config_.activeProfile = profile->name;
        pendingManual_ = *profile;
        SaveLocked();
    }
    Wake(kWakeManual);
    return true;
}

void AppController::Wake(unsigned reason) {
    try {
        {
            std::lock_guard lock(mutex_);
            wake_ = true;
            wakeReasons_ |= reason;
        }
        cv_.notify_all();
    } catch (const std::exception& error) {
        Log(std::string("AppController wake failed: ") + error.what());
    } catch (...) {
        Log("AppController wake failed: unknown exception");
    }
}

void AppController::WorkerMain() noexcept {
    try {
        WorkerMainImpl();
    } catch (const std::exception& error) {
        Log(std::string("worker exception, thread exiting: ") + error.what());
    } catch (...) {
        Log("worker exception (unknown), thread exiting");
    }
}

void AppController::WorkerMainImpl() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (;;) {
        std::optional<Profile> manual;
        unsigned reasonFlags = 0;
        bool first = false;
        bool heartbeat = false;
        bool delayedRetry = false;
        bool memoryTrim = false;
        AppConfig config;
        std::string applied;
        {
            std::unique_lock lock(mutex_);
            auto heartbeatDeadline = std::chrono::steady_clock::now() +
                    std::chrono::seconds(std::max(1, config_.reapplySeconds));
            while (!stopping_ && !wake_) {
                auto now = std::chrono::steady_clock::now();
                auto dueTrim = std::remove_if(memoryTrimDeadlines_.begin(), memoryTrimDeadlines_.end(),
                                              [now](const auto& deadline) { return deadline <= now; });
                if (dueTrim != memoryTrimDeadlines_.end()) {
                    memoryTrim = true;
                    memoryTrimDeadlines_.erase(dueTrim, memoryTrimDeadlines_.end());
                }
                if (safeguardDeadline_ && now >= *safeguardDeadline_) {
                    delayedRetry = true;
                    safeguardDeadline_.reset();
                    break;
                }
                if (config_.reapplyEnabled && now >= heartbeatDeadline) {
                    heartbeat = true;
                    break;
                }
                if (memoryTrim) break;

                std::optional<std::chrono::steady_clock::time_point> nextDeadline;
                if (!memoryTrimDeadlines_.empty()) {
                    nextDeadline = *std::min_element(memoryTrimDeadlines_.begin(), memoryTrimDeadlines_.end());
                }
                if (safeguardDeadline_ &&
                    (!nextDeadline || *safeguardDeadline_ < *nextDeadline))
                    nextDeadline = safeguardDeadline_;
                if (config_.reapplyEnabled && (!nextDeadline || heartbeatDeadline < *nextDeadline))
                    nextDeadline = heartbeatDeadline;
                if (nextDeadline) cv_.wait_until(lock, *nextDeadline);
                else cv_.wait(lock);
            }
            auto now = std::chrono::steady_clock::now();
            auto dueTrim = std::remove_if(memoryTrimDeadlines_.begin(), memoryTrimDeadlines_.end(),
                                          [now](const auto& deadline) { return deadline <= now; });
            if (dueTrim != memoryTrimDeadlines_.end()) {
                memoryTrim = true;
                memoryTrimDeadlines_.erase(dueTrim, memoryTrimDeadlines_.end());
            }
            if (stopping_) break;
            if (wake_) {
                wake_ = false;
                reasonFlags = wakeReasons_;
                wakeReasons_ = 0;
            }
            first = firstRun_;
            firstRun_ = false;
            manual = std::move(pendingManual_);
            pendingManual_.reset();
            config = config_;
            applied = appliedProfile_;
        }

        if (memoryTrim) TrimWorkingSet();

        PowerInfo power = ReadPower();
        std::string desired = config.autoSwitch
                ? (power.ac ? config.acProfile : config.batteryProfile)
                : config.activeProfile;
        std::optional<Profile> target;
        std::string reason;
        bool doApply = false;
        if (manual) {
            desired = manual->name;
            target = std::move(*manual);
            reason = "Manual apply";
            doApply = true;
        } else {
            {
                std::lock_guard lock(mutex_);
                const Profile* profile = FindProfile(profiles_, desired);
                if (!profile) continue;
                target = *profile;
            }
            if (first) {
                reason = config.autoSwitch
                        ? (power.ac ? "Startup (AC profile)" : "Startup (battery profile)")
                        : "Startup apply";
                doApply = true;
            } else if (reasonFlags & kWakeResume) {
                reason = "System resume";
                doApply = true;
            } else if (reasonFlags & kWakeLenovo) {
                reason = "Lenovo thermal mode change";
                doApply = true;
            } else if (heartbeat) {
                reason = "Periodic re-apply";
                doApply = true;
            } else if (delayedRetry) {
                reason = "5-second safeguard";
                doApply = true;
            } else if ((reasonFlags & kWakePower) && config.autoSwitch && desired != applied) {
                reason = power.ac ? "Power connected — AC profile" : "On battery — battery profile";
                doApply = true;
            } else if ((reasonFlags & kWakeConfig) && desired != applied) {
                reason = "Profile switched";
                doApply = true;
            } else if (applied.empty()) {
                reason = "Apply";
                doApply = true;
            }
        }
        if (events_.log && (reasonFlags != 0 || manual || first)) {
            events_.log("worker wake kind=" + std::to_string(reasonFlags) + " desired=" + desired +
                        " applied=" + applied + " doApply=" + (doApply ? "1" : "0") +
                        " reason=" + reason +
                        (target ? std::string(" target=") + target->name : std::string(" target=<none>")));
        }
        if (!doApply || !target) continue;

        ApplyResult result = smu_->ApplyProfile(*target);
        bool silent = delayedRetry ||
                (reason == "Periodic re-apply" && result.fail == 0 && result.error.empty());
        bool activeProfileChanged = false;
        std::string status;
        const std::string appliedTime = NowHms();
        {
            std::lock_guard lock(mutex_);
            if (result.ok > 0 || result.fail == 0) {
                appliedProfile_ = target->name;
                lastAppliedTime_ = appliedTime;
            }
            if ((!manual && config.autoSwitch) || manual) {
                activeProfileChanged = config_.activeProfile != target->name;
                config_.activeProfile = target->name;
            }
            if (!heartbeat && !delayedRetry)
                safeguardDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            if (!silent || delayedRetry || heartbeat) {
                lastStatus_ = "Active: " + target->name + "  •  last apply " + appliedTime +
                              "  •  OK " + std::to_string(result.ok) + "/" +
                              std::to_string(result.ok + result.fail);
                if (!result.error.empty()) lastStatus_ += "  •  " + result.error;
                status = lastStatus_;
                if (activeProfileChanged) SaveLocked();
            }
        }
        if (activeProfileChanged && silent) {
            std::lock_guard lock(mutex_);
            SaveLocked();
        }
        if (!silent || delayedRetry || heartbeat) {
            if (events_.log) {
                events_.log("apply '" + target->name + "' reason=" + reason +
                            " ok=" + std::to_string(result.ok) + " fail=" +
                            std::to_string(result.fail) +
                            (result.error.empty() ? "" : " err=" + result.error));
            }
            if (events_.statusChanged) events_.statusChanged(status);

        }
        if (!silent) {
            std::wstring toast;
            const std::wstring reasonSuffix = reason == "Manual apply"
                    ? L"" : L" (" + ToWide(reason) + L")";
            if (reason == "Lenovo thermal mode change") {
                if (!result.error.empty() && result.ok == 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" failed to apply on Lenovo mode change";
                } else if (result.fail > 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" applied on Lenovo mode change with errors (" +
                            std::to_wstring(result.ok) + L" OK, " +
                            std::to_wstring(result.fail) + L" failed)";
                } else {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" applied on Lenovo mode change";
                }
            } else if (reason == "Power connected — AC profile" ||
                       reason == "On battery — battery profile") {
                const std::wstring mode = reason == "Power connected — AC profile"
                        ? L"AC" : L"Battery";
                if (!result.error.empty() && result.ok == 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" could not be activated on " + mode + L" mode";
                } else if (result.fail > 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" activated on " + mode + L" mode with errors (" +
                            std::to_wstring(result.ok) + L" OK, " +
                            std::to_wstring(result.fail) + L" failed)";
                } else {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" activated on " + mode + L" mode";
                }
            } else if (reason == "System resume") {
                const std::wstring mode = power.ac ? L"AC" : L"Battery";
                if (!result.error.empty() && result.ok == 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" could not be reapplied after resume on " + mode + L" mode";
                } else if (result.fail > 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" reapplied after resume on " + mode + L" mode with errors (" +
                            std::to_wstring(result.ok) + L" OK, " +
                            std::to_wstring(result.fail) + L" failed)";
                } else {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" reapplied after resume on " + mode + L" mode";
                }
            } else if (first) {
                const std::wstring mode = power.ac ? L"AC" : L"Battery";
                if (!result.error.empty() && result.ok == 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" failed to apply on startup on " + mode + L" mode";
                } else if (result.fail > 0) {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" applied on startup on " + mode + L" mode with errors (" +
                            std::to_wstring(result.ok) + L" OK, " +
                            std::to_wstring(result.fail) + L" failed)";
                } else {
                    toast = L"ChaosCPU - " + ToWide(target->name) +
                            L" applied";
                }
            } else if (!result.error.empty() && result.ok == 0) {
                toast = L"ChaosCPU - " + ToWide(target->name) +
                        L" not applied — PawnIO unavailable" + reasonSuffix;
            } else if (result.fail > 0) {
                toast = L"ChaosCPU - " + ToWide(target->name) + L" applied with errors (" +
                        std::to_wstring(result.ok) + L" OK, " +
                        std::to_wstring(result.fail) + L" failed)" + reasonSuffix;
            } else {
                toast = L"ChaosCPU - " + ToWide(target->name) +
                        L" applied" + reasonSuffix;
            }
            if (events_.toastRequested) events_.toastRequested(std::move(toast));
        } else if (activeProfileChanged && !heartbeat && !delayedRetry &&
                   events_.activeProfileChanged) {
            events_.activeProfileChanged();
        }
    }
}

void AppController::Log(const std::string& message) const {
    if (events_.log) events_.log(message);
}

bool AppController::SaveLocked() {
    return store_.SaveAll(profiles_, config_);
}

void AppController::TrimWorkingSet() {
    if (!SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                                  static_cast<SIZE_T>(-1))) {
        Log("Could not trim process working set, Win32 " + std::to_string(GetLastError()));
    }
}

} // namespace chaos
