#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace chaos {

// Minimal Win32 client for the PawnIO kernel driver.
// Protocol constants taken from the official open-source PawnIOLib
// (namazso/PawnIO): device \Device\PawnIO, IOCTLs 0x821 (load) / 0x841 (execute).
// The handle is reused for the duration of one probe/apply operation.
class PawnIoClient {
public:
    PawnIoClient();
    ~PawnIoClient();

    PawnIoClient(const PawnIoClient&) = delete;
    PawnIoClient& operator=(const PawnIoClient&) = delete;

    bool Open();
    void Close();
    [[nodiscard]] bool IsOpen() const { return handle_ != nullptr; }

    bool LoadModule(const uint8_t* blob, size_t size);

    // Execute a named function from the loaded module.
    bool Execute(const char* fnName, const uint64_t* in, size_t inCount,
                 uint64_t* out, size_t outCount, size_t* written = nullptr);

    [[nodiscard]] DWORD LastError() const { return lastError_; }
    [[nodiscard]] std::string LastErrorText() const;

private:
    HANDLE handle_ = nullptr;
    DWORD lastError_ = 0;
    std::vector<uint8_t> buffer_; // reused execute input buffer (worker-thread only via SmuService mutex)
};

} // namespace chaos
