#pragma once
#include "pawnio_client.h"
#include "profiles.h"
#include <atomic>
#include <mutex>
#include <string>

namespace chaos {

struct ApplyResult {
    int ok = 0;
    int fail = 0;
    std::vector<std::string> failedSettings;
    std::string error; // connection-level error, empty on success
    bool busy = false; // could not get Access_PCI mutex
};

// Opens PawnIO only while probing or applying a profile, then closes the
// device handle so other hardware tools can access it while idle. The module
// image is cached in memory; all public methods are serialized by mutex_.
class SmuService {
public:
    explicit SmuService(std::wstring modulePath);
    ~SmuService();

    SmuService(const SmuService&) = delete;
    SmuService& operator=(const SmuService&) = delete;

    // Temporarily opens PawnIO, loads the module, and probes the CPU.
    // The device is closed before returning.
    bool EnsureConnected(std::string& errorOut);

    [[nodiscard]] bool IsConnected() const { return connected_.load(); }
    [[nodiscard]] int CodeName() const { return codeName_.load(); }
    [[nodiscard]] const std::wstring& ModulePath() const { return modulePath_; }
    [[nodiscard]] static std::string CodeNameFriendly(int codename);

    ApplyResult ApplyProfile(const Profile& profile);

private:
    bool ConnectLocked(std::string& errorOut); // caller holds mutex_
    void DisconnectLocked(); // caller holds mutex_
    bool ReadRegLocked(uint32_t addr, uint32_t& value);
    bool WriteRegLocked(uint32_t addr, uint32_t value);
    // Returns SMU response (1=OK, 0xFC busy, 0xFD prereq, 0xFE unknown, 0xFF failed) or -1 transport error.
    int SendMp1Locked(uint32_t msg, uint32_t arg0);
    bool SendPsmuLocked(uint32_t msg, uint32_t arg0);

    std::wstring modulePath_;
    std::vector<uint8_t> moduleBlob_;
    PawnIoClient pawnio_;
    std::mutex mutex_;
    HANDLE accessMutex_ = nullptr; // Global\Access_PCI (fallback Local\)
    std::atomic<bool> connected_{false};
    std::atomic<int> codeName_{-2}; // -2 unknown, else RyzenSMU codename enum
    uint32_t mp1Msg_ = 0, mp1Rsp_ = 0, mp1Args_ = 0;
    uint64_t inBuf_[7]{};
    uint64_t outBuf_[6]{};
};

} // namespace chaos
