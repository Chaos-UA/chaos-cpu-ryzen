#include "smu_service.h"
#include <fstream>
#include <algorithm>

namespace chaos {
namespace {
// RyzenSMU module codename enum (PawnIO.Modules/src RyzenSMU.p order).
constexpr int kCodenameRenoir = 1;
constexpr int kCodenamePicasso = 2;
constexpr int kCodenameCezanne = 13;
constexpr int kCodenameLucienne = 22;
// MP1_C2PMSG_*_1 mailbox (Renoir/Cezanne/Lucienne) — RyzenAdj lib/nb_smu_ops.c
constexpr uint32_t kMp1Msg = 0x3B10528;
constexpr uint32_t kMp1Rsp = 0x3B10564;
constexpr uint32_t kMp1Args = 0x3B10998;
constexpr int kPollLimit = 50000;

template <typename F>
class ScopeExit {
public:
    explicit ScopeExit(F action) : action_(std::move(action)) {}
    ~ScopeExit() { action_(); }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

private:
    F action_;
};

template <typename F>
ScopeExit(F) -> ScopeExit<F>;
} // namespace

SmuService::SmuService(std::wstring modulePath) : modulePath_(std::move(modulePath)) {
    accessMutex_ = CreateMutexW(nullptr, FALSE, L"Global\\Access_PCI");
    if (!accessMutex_) accessMutex_ = CreateMutexW(nullptr, FALSE, L"Local\\Access_PCI");
}
SmuService::~SmuService() {
    if (accessMutex_) CloseHandle(accessMutex_);
}

std::string SmuService::CodeNameFriendly(int codename) {
    // Full RyzenSMU module enum (PawnIO.Modules/RyzenSMU.p).
    // NOTE: friendly names for all codenames; only Renoir/Cezanne/Lucienne
    // are *supported by this app* (see ConnectLocked).
    switch (codename) {
        case -1: return "Undefined";
        case 0: return "Colfax";
        case 1: return "Renoir";
        case 2: return "Picasso";
        case 3: return "Matisse";
        case 4: return "Threadripper";
        case 5: return "CastlePeak";
        case 6: return "RavenRidge";
        case 7: return "RavenRidge2";
        case 8: return "SummitRidge";
        case 9: return "PinnacleRidge";
        case 10: return "Rembrandt";
        case 11: return "Vermeer";
        case 12: return "Vangogh";
        case 13: return "Cezanne";
        case 14: return "Milan";
        case 15: return "Dali";
        case 16: return "Raphael";
        case 17: return "GraniteRidge";
        case 18: return "Naples";
        case 19: return "FireFlight";
        case 20: return "Rome";
        case 21: return "Chagall";
        case 22: return "Lucienne";
        case 23: return "Phoenix";
        case 24: return "Phoenix2";
        case 25: return "Mendocino";
        case 26: return "Genoa";
        case 27: return "StormPeak";
        case 28: return "DragonRange";
        case 29: return "Mero";
        case 30: return "HawkPoint";
        case 31: return "StrixPoint";
        case 32: return "StrixHalo";
        case 33: return "KrackanPoint";
        case 34: return "KrackanPoint2";
        case 35: return "Turin";
        case 36: return "TurinD";
        case 37: return "Bergamo";
        case 38: return "ShimadaPeak";
        case 39: return "Carrizo";
        case 40: return "BristolRidge";
        case 41: return "StoneyRidge";
        default: return "Unknown(" + std::to_string(codename) + ")";
    }
}

bool SmuService::EnsureConnected(std::string& errorOut) {
    std::lock_guard lock(mutex_);
    bool accessLocked = false;
    if (accessMutex_) {
        DWORD wait = WaitForSingleObject(accessMutex_, 2000);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            errorOut = "SMU is busy (another tool is accessing it)";
            return false;
        }
        accessLocked = true;
    }
    ScopeExit cleanup([&] {
        DisconnectLocked();
        if (accessLocked) ReleaseMutex(accessMutex_);
    });
    return ConnectLocked(errorOut);
}

bool SmuService::ConnectLocked(std::string& errorOut) {
    if (connected_.load()) return true;
    if (!pawnio_.Open()) {
        errorOut = "Cannot open PawnIO device (is the driver installed? run elevated): " + pawnio_.LastErrorText();
        return false;
    }
    if (moduleBlob_.empty()) {
        std::ifstream f(modulePath_, std::ios::binary);
        if (!f) {
            errorOut = "RyzenSMU.bin module missing next to the exe (run scripts/download_modules.ps1)";
            pawnio_.Close();
            return false;
        }
        moduleBlob_.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (moduleBlob_.empty()) {
            errorOut = "RyzenSMU.bin module is empty";
            pawnio_.Close();
            return false;
        }
    }
    if (!pawnio_.LoadModule(moduleBlob_.data(), moduleBlob_.size())) {
        errorOut = "PawnIO rejected the RyzenSMU module: " + pawnio_.LastErrorText();
        pawnio_.Close();
        return false;
    }
    uint64_t in[1] = {0};
    uint64_t out[1] = {0};
    if (!pawnio_.Execute("ioctl_get_code_name", in, 0, out, 1)) {
        errorOut = "ioctl_get_code_name failed: " + pawnio_.LastErrorText();
        pawnio_.Close();
        return false;
    }
    int codename = (int)(int64_t)out[0];
    codeName_.store(codename);
    if (codename != kCodenameRenoir && codename != kCodenameCezanne && codename != kCodenameLucienne) {
        errorOut = "Unsupported CPU for this build: " + CodeNameFriendly(codename) +
                   " (supported: Renoir/Cezanne/Lucienne APUs, e.g. 5800H/5600H)";
        pawnio_.Close();
        connected_.store(false);
        return false;
    }
    mp1Msg_ = kMp1Msg;
    mp1Rsp_ = kMp1Rsp;
    mp1Args_ = kMp1Args;
    connected_.store(true);
    errorOut.clear();
    return true;
}

void SmuService::DisconnectLocked() {
    pawnio_.Close();
    connected_.store(false);
    codeName_.store(-2);
    mp1Msg_ = mp1Rsp_ = mp1Args_ = 0;
}

bool SmuService::ReadRegLocked(uint32_t addr, uint32_t& value) {
    inBuf_[0] = addr;
    if (!pawnio_.Execute("ioctl_read_smu_register", inBuf_, 1, outBuf_, 1)) return false;
    value = (uint32_t)outBuf_[0];
    return true;
}

bool SmuService::WriteRegLocked(uint32_t addr, uint32_t value) {
    inBuf_[0] = addr;
    inBuf_[1] = value;
    return pawnio_.Execute("ioctl_write_smu_register", inBuf_, 2, outBuf_, 0);
}

int SmuService::SendMp1Locked(uint32_t msg, uint32_t arg0) {
    // Wait until mailbox idle (response register non-zero), bounded.
    uint32_t rsp = 0;
    bool ready = false;
    for (int i = 0; i < kPollLimit; ++i) {
        if (!ReadRegLocked(mp1Rsp_, rsp)) return -1;
        if (rsp != 0) { ready = true; break; }
    }
    if (!ready) return 0xFC; // busy
    if (!WriteRegLocked(mp1Rsp_, 0)) return -1;
    for (uint32_t i = 0; i < 6; ++i) {
        if (!WriteRegLocked(mp1Args_ + 4 * i, i == 0 ? arg0 : 0)) return -1;
    }
    if (!WriteRegLocked(mp1Msg_, msg)) return -1;
    rsp = 0;
    for (int i = 0; i < kPollLimit; ++i) {
        if (!ReadRegLocked(mp1Rsp_, rsp)) return -1;
        if (rsp != 0) break;
    }
    if (rsp == 0) return 0xFC;
    return (int)rsp;
}

bool SmuService::SendPsmuLocked(uint32_t msg, uint32_t arg0) {
    // Kernel-side PSMU send provided by the module itself.
    inBuf_[0] = msg;
    inBuf_[1] = arg0;
    for (int i = 2; i < 7; ++i) inBuf_[i] = 0;
    return pawnio_.Execute("ioctl_send_smu_command", inBuf_, 7, outBuf_, 6);
}

ApplyResult SmuService::ApplyProfile(const Profile& profile) {
    ApplyResult result;
    std::lock_guard lock(mutex_);
    DWORD wait = WAIT_OBJECT_0;
    bool accessLocked = false;
    if (accessMutex_) {
        wait = WaitForSingleObject(accessMutex_, 2000);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            result.busy = true;
            result.error = "SMU is busy (another tool is applying settings), skipped";
            return result;
        }
        accessLocked = true;
    }
    ScopeExit cleanup([&] {
        DisconnectLocked();
        if (accessLocked) ReleaseMutex(accessMutex_);
    });

    std::string err;
    if (!ConnectLocked(err)) {
        result.error = err;
        return result;
    }

    for (const auto& def : kSettingDefs) {
        SettingValue v = profile.Get(def.id);
        if (!v.enabled) continue;
        uint32_t arg = (uint32_t)(v.value * def.multiplier);
        int rsp = SendMp1Locked(def.smuMsg, arg);
        bool ok = rsp == 1;
        // RyzenAdj fallback: STAPM also exists as PSMU msg 0x31 on Renoir/Cezanne.
        if (!ok && std::string(def.id) == "StapmLimit") {
            ok = SendPsmuLocked(0x31, arg);
        }
        if (ok) {
            ++result.ok;
        } else {
            ++result.fail;
            result.failedSettings.push_back(def.label);
        }
    }
    return result;
}

} // namespace chaos
