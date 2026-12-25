#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace chaos {

class LenovoThermalModeListener {
public:
    using StatusCallback = std::function<void(bool, const std::string&)>;
    using ModeCallback = std::function<void(int)>;

    LenovoThermalModeListener(StatusCallback statusCallback, ModeCallback modeCallback);
    ~LenovoThermalModeListener();

    LenovoThermalModeListener(const LenovoThermalModeListener&) = delete;
    LenovoThermalModeListener& operator=(const LenovoThermalModeListener&) = delete;

    void Start();
    void Stop();

private:
    void Run();
    void RunImpl();
    void ReportStatus(bool active, const std::string& error) noexcept;

    StatusCallback statusCallback_;
    ModeCallback modeCallback_;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

} // namespace chaos
