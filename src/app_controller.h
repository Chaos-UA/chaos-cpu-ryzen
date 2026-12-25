#pragma once

#include "lenovo_thermal_listener.h"
#include "profiles.h"
#include "smu_service.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace chaos {

struct AppSnapshot {
    std::vector<Profile> profiles;
    AppConfig config;
    std::string lastStatus;
    std::string appliedProfile;
    std::string lastAppliedTime;
    bool lenovoListenerActive = false;
};

struct AppControllerEvents {
    std::function<void(std::wstring)> toastRequested;
    std::function<void(std::string)> statusChanged;
    std::function<void()> activeProfileChanged;
    std::function<void(bool)> lenovoListenerStatusChanged;
    std::function<void(int)> lenovoThermalModeChanged;
    std::function<void(const std::string&)> log;
};

enum class ProfileMutationResult {
    Success,
    Duplicate,
    Missing,
    LastProfile,
    Unchanged
};

class AppController {
public:
    AppController(std::wstring configPath, std::wstring modulePath, AppControllerEvents events);
    ~AppController();

    AppController(const AppController&) = delete;
    AppController& operator=(const AppController&) = delete;

    void Start();
    void Stop();

    [[nodiscard]] AppSnapshot Snapshot() const;
    bool EnsureConnected(std::string& errorOut);

    void NotifyPowerSourceChanged();
    void NotifySystemResumed();
    void NotifyLenovoThermalModeChanged();
    void SettingsWindowClosed();
    void SetAutoSwitch(bool enabled);
    void SetPowerProfile(bool onAc, const std::string& profileName);
    void SetHeartbeat(bool enabled, int seconds);
    void SetHeartbeatSeconds(int seconds);
    bool ApplyAndSaveProfile(Profile profile);
    bool SaveProfile(Profile profile);
    ProfileMutationResult CreateProfile(Profile profile);
    ProfileMutationResult RenameProfile(const std::string& oldName, const std::string& newName);
    ProfileMutationResult DeleteProfile(const std::string& name);
    bool SelectAndApplyProfile(const std::string& name);

private:
    void Wake(unsigned reason);
    void WorkerMain() noexcept;
    void WorkerMainImpl();
    void TrimWorkingSet();
    void Log(const std::string& message) const;
    bool SaveLocked();

    ProfileStore store_;
    std::vector<Profile> profiles_;
    AppConfig config_;
    std::unique_ptr<SmuService> smu_;
    AppControllerEvents events_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    bool started_ = false;
    bool wake_ = false;
    unsigned wakeReasons_ = 0;
    bool firstRun_ = true;
    std::optional<Profile> pendingManual_;
    std::string appliedProfile_;
    std::string lastStatus_;
    std::string lastAppliedTime_;
    std::optional<std::chrono::steady_clock::time_point> safeguardDeadline_;
    std::vector<std::chrono::steady_clock::time_point> memoryTrimDeadlines_;
    std::atomic<bool> lenovoListenerActive_{false};
    std::thread worker_;
    std::unique_ptr<LenovoThermalModeListener> lenovoListener_;
};

} // namespace chaos
