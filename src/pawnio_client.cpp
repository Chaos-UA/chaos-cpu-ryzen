#include "pawnio_client.h"
#include <winioctl.h>
#include <cstring>
#include <algorithm>

namespace chaos {
namespace {
constexpr ULONG kDeviceType = 41394;
constexpr ULONG kIoctlLoad = CTL_CODE(kDeviceType, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr ULONG kIoctlExecute = CTL_CODE(kDeviceType, 0x841, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr size_t kFnNameLength = 32;
} // namespace

PawnIoClient::PawnIoClient() = default;
PawnIoClient::~PawnIoClient() { Close(); }

bool PawnIoClient::Open() {
    if (handle_) return true;
    handle_ = CreateFileW(L"\\\\.\\PawnIO", GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!handle_) {
        lastError_ = GetLastError();
        return false;
    }
    return true;
}

void PawnIoClient::Close() {
    if (handle_) {
        CloseHandle(handle_);
        handle_ = nullptr;
    }
}

bool PawnIoClient::LoadModule(const uint8_t* blob, size_t size) {
    if (!handle_ || !blob || size == 0 || size > 0xFFFFFFFFull) {
        lastError_ = ERROR_INVALID_PARAMETER;
        return false;
    }
    DWORD written = 0;
    BOOL ok = DeviceIoControl(handle_, kIoctlLoad, const_cast<uint8_t*>(blob),
                              static_cast<DWORD>(size), nullptr, 0, &written, nullptr);
    if (!ok) lastError_ = GetLastError();
    return ok != FALSE;
}

bool PawnIoClient::Execute(const char* fnName, const uint64_t* in, size_t inCount,
                           uint64_t* out, size_t outCount, size_t* written) {
    if (written) *written = 0;
    if (!handle_ || !fnName || std::strlen(fnName) >= kFnNameLength) {
        lastError_ = ERROR_INVALID_PARAMETER;
        return false;
    }
    const size_t allocSize = kFnNameLength + inCount * sizeof(uint64_t);
    buffer_.assign(allocSize, 0);
    std::memcpy(buffer_.data(), fnName, std::min(std::strlen(fnName), kFnNameLength - 1));
    if (in && inCount) {
        std::memcpy(buffer_.data() + kFnNameLength, in, inCount * sizeof(uint64_t));
    }
    DWORD bytesReturned = 0;
    BOOL ok = DeviceIoControl(handle_, kIoctlExecute, buffer_.data(),
                              static_cast<DWORD>(buffer_.size()), out,
                              static_cast<DWORD>(outCount * sizeof(uint64_t)),
                              &bytesReturned, nullptr);
    if (!ok) {
        lastError_ = GetLastError();
        return false;
    }
    if (written) *written = bytesReturned / sizeof(uint64_t);
    return true;
}

std::string PawnIoClient::LastErrorText() const {
    char buf[256]{};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, lastError_, 0, buf, sizeof(buf), nullptr);
    // Trim trailing newline.
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s + " (Win32 " + std::to_string(lastError_) + ")";
}

} // namespace chaos
