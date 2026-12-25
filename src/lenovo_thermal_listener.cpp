#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <oleauto.h>
#include <wbemidl.h>
#include <wrl/client.h>

#include <cstdio>
#include <exception>
#include <limits>
#include <string>
#include <utility>

#include "lenovo_thermal_listener.h"

namespace chaos {
namespace {

using Microsoft::WRL::ComPtr;

std::string HResultText(const char* operation, HRESULT hr) {
    char text[96]{};
    std::snprintf(text, sizeof(text), "%s failed (HRESULT 0x%08lX)",
                  operation, static_cast<unsigned long>(hr));
    return text;
}

bool IsKnownMode(long mode) {
    return mode == 1 || mode == 2 || mode == 3 || mode == 224 || mode == 255;
}

} // namespace

LenovoThermalModeListener::LenovoThermalModeListener(
    StatusCallback statusCallback, ModeCallback modeCallback)
    : statusCallback_(std::move(statusCallback)), modeCallback_(std::move(modeCallback)) {}

LenovoThermalModeListener::~LenovoThermalModeListener() {
    Stop();
}

void LenovoThermalModeListener::Start() {
    if (thread_.joinable()) return;
    stopping_.store(false, std::memory_order_release);
    thread_ = std::thread(&LenovoThermalModeListener::Run, this);
}

void LenovoThermalModeListener::Stop() {
    stopping_.store(true, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
}

void LenovoThermalModeListener::ReportStatus(bool active, const std::string& error) noexcept {
    if (!statusCallback_) return;
    try {
        statusCallback_(active, error);
    } catch (...) {
    }
}

void LenovoThermalModeListener::Run() {
    try {
        RunImpl();
    } catch (const std::exception& e) {
        ReportStatus(false, std::string("listener exception: ") + e.what());
    } catch (...) {
        ReportStatus(false, "unknown listener exception");
    }
}

void LenovoThermalModeListener::RunImpl() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        ReportStatus(false, HResultText("CoInitializeEx", hr));
        return;
    }
    struct ComUninitializer {
        ~ComUninitializer() { CoUninitialize(); }
    } comUninitializer;

    hr = CoInitializeSecurity(nullptr, -1, nullptr, nullptr,
                              RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE,
                              nullptr, EOAC_NONE, nullptr);
    if (FAILED(hr) && hr != RPC_E_TOO_LATE) {
        ReportStatus(false, HResultText("CoInitializeSecurity", hr));
        return;
    }

    ComPtr<IWbemLocator> locator;
    hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                          IID_IWbemLocator, reinterpret_cast<void**>(locator.GetAddressOf()));
    if (FAILED(hr)) {
        ReportStatus(false, HResultText("CoCreateInstance(IWbemLocator)", hr));
        return;
    }

    BSTR nameSpace = SysAllocString(L"ROOT\\WMI");
    if (!nameSpace) {
        ReportStatus(false, "Could not allocate the WMI namespace string");
        return;
    }
    ComPtr<IWbemServices> services;
    hr = locator->ConnectServer(nameSpace, nullptr, nullptr, nullptr, 0, nullptr, nullptr,
                                services.GetAddressOf());
    SysFreeString(nameSpace);
    if (FAILED(hr)) {
        ReportStatus(false, HResultText("ConnectServer(ROOT\\WMI)", hr));
        return;
    }

    hr = CoSetProxyBlanket(services.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                           RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    if (FAILED(hr)) {
        ReportStatus(false, HResultText("CoSetProxyBlanket", hr));
        return;
    }

    BSTR language = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT * FROM LENOVO_GAMEZONE_THERMAL_MODE_EVENT");
    if (!language || !query) {
        if (language) SysFreeString(language);
        if (query) SysFreeString(query);
        ReportStatus(false, "Could not allocate the WMI event query");
        return;
    }
    ComPtr<IEnumWbemClassObject> events;
    hr = services->ExecNotificationQuery(language, query,
                                         WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                         nullptr, events.GetAddressOf());
    SysFreeString(language);
    SysFreeString(query);
    if (FAILED(hr)) {
        ReportStatus(false, HResultText("Subscribe to Lenovo thermal mode events", hr));
        return;
    }

    ReportStatus(true, {});
    long lastMode = std::numeric_limits<long>::min();
    while (!stopping_.load(std::memory_order_acquire)) {
        ComPtr<IWbemClassObject> event;
        ULONG count = 0;
        hr = events->Next(1000, 1, event.GetAddressOf(), &count);
        if (hr == WBEM_S_TIMEDOUT || (SUCCEEDED(hr) && count == 0)) continue;
        if (FAILED(hr)) {
            if (!stopping_.load(std::memory_order_acquire))
                ReportStatus(false, HResultText("Read Lenovo thermal mode event", hr));
            return;
        }
        if (count == 0) continue;

        VARIANT rawMode;
        VARIANT convertedMode;
        VariantInit(&rawMode);
        VariantInit(&convertedMode);
        HRESULT getHr = event->Get(L"mode", 0, &rawMode, nullptr, nullptr);
        HRESULT convertHr = FAILED(getHr) ? getHr : VariantChangeType(&convertedMode, &rawMode, 0, VT_I4);
        if (SUCCEEDED(convertHr)) {
            long mode = convertedMode.lVal;
            if (IsKnownMode(mode) && mode != lastMode) {
                lastMode = mode;
                if (modeCallback_) modeCallback_(static_cast<int>(mode));
            }
        }
        VariantClear(&convertedMode);
        VariantClear(&rawMode);
    }
}

} // namespace chaos
