#define WIN32_LEAN_AND_MEAN
#define SECURITY_WIN32
#include <windows.h>
#include <security.h>
#include <shlwapi.h>
#include <sddl.h>
#include <secext.h>
#include <taskschd.h>
#include <wrl/client.h>

#include <array>
#include <sstream>
#include <string>
#include <vector>

#include "autostart.h"

namespace chaos {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kTaskName[] = L"ChaosCPU Autostart";
constexpr HRESULT kTaskNotFound = static_cast<HRESULT>(0x8004130F);

void SetError(std::wstring& errorOut, const wchar_t* action, HRESULT hr) {
    std::wostringstream message;
    message << action << L" (HRESULT 0x" << std::hex << std::uppercase
            << static_cast<unsigned long>(hr) << L").";
    errorOut = message.str();
}

class Bstr {
public:
    explicit Bstr(const wchar_t* value) : value_(SysAllocString(value)) {}
    ~Bstr() { SysFreeString(value_); }

    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;

    operator BSTR() const { return value_; }
    bool valid() const { return value_ != nullptr; }

private:
    BSTR value_;
};

class TaskSchedulerContext {
public:
    ~TaskSchedulerContext() {
        folder_.Reset();
        service_.Reset();
        if (uninitializeCom_) CoUninitialize();
    }

    bool Initialize(std::wstring& errorOut) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (SUCCEEDED(hr)) {
            uninitializeCom_ = true;
        } else if (hr != RPC_E_CHANGED_MODE) {
            SetError(errorOut, L"Could not initialize Task Scheduler", hr);
            return false;
        }

        hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                              IID_ITaskService,
                              reinterpret_cast<void**>(service_.GetAddressOf()));
        if (FAILED(hr)) {
            SetError(errorOut, L"Could not connect to Task Scheduler", hr);
            return false;
        }

        VARIANT empty;
        VariantInit(&empty);
        hr = service_->Connect(empty, empty, empty, empty);
        if (FAILED(hr)) {
            SetError(errorOut, L"Could not connect to Task Scheduler", hr);
            return false;
        }

        Bstr rootPath(L"\\");
        if (!rootPath.valid()) {
            SetError(errorOut, L"Could not allocate Task Scheduler path", E_OUTOFMEMORY);
            return false;
        }
        hr = service_->GetFolder(rootPath, folder_.GetAddressOf());
        if (FAILED(hr)) {
            SetError(errorOut, L"Could not access the Task Scheduler root folder", hr);
            return false;
        }
        return true;
    }

    ITaskFolder* Folder() const { return folder_.Get(); }
    ITaskService* Service() const { return service_.Get(); }

private:
    bool uninitializeCom_ = false;
    ComPtr<ITaskService> service_;
    ComPtr<ITaskFolder> folder_;
};

bool IsTaskNotFound(HRESULT hr) {
    return hr == kTaskNotFound || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
}

bool GetExecutablePath(std::wstring& pathOut, std::wstring& errorOut) {
    std::wstring path(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) {
        errorOut = L"Could not get the ChaosCPU executable path (Win32 " +
                   std::to_wstring(GetLastError()) + L").";
        return false;
    }
    path.resize(length);
    pathOut = std::move(path);
    return true;
}

bool GetCurrentUser(std::wstring& userOut, std::wstring& errorOut) {
    ULONG length = 0;
    GetUserNameExW(NameSamCompatible, nullptr, &length);
    DWORD error = GetLastError();
    if (error != ERROR_MORE_DATA || length == 0) {
        errorOut = L"Could not determine the current Windows user (Win32 " +
                   std::to_wstring(error) + L").";
        return false;
    }
    std::vector<wchar_t> buffer(length);
    if (!GetUserNameExW(NameSamCompatible, buffer.data(), &length)) {
        errorOut = L"Could not determine the current Windows user (Win32 " +
                   std::to_wstring(GetLastError()) + L").";
        return false;
    }
    if (length > 0 && buffer[length - 1] == L'\0') --length;
    userOut.assign(buffer.data(), length);
    return true;
}

bool IsCurrentUserPrincipal(const wchar_t* taskUser, const std::wstring& currentUser,
                           bool& isCurrentUser, std::wstring& errorOut) {
    isCurrentUser = false;
    if (!taskUser) return true;
    if (CompareStringOrdinal(taskUser, -1, currentUser.c_str(), -1, TRUE) == CSTR_EQUAL) {
        isCurrentUser = true;
        return true;
    }

    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        errorOut = L"Could not inspect the current Windows user (Win32 " +
                   std::to_wstring(GetLastError()) + L").";
        return false;
    }
    DWORD tokenSize = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &tokenSize);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        DWORD error = GetLastError();
        CloseHandle(token);
        errorOut = L"Could not inspect the current Windows user (Win32 " +
                   std::to_wstring(error) + L").";
        return false;
    }
    std::vector<DWORD> tokenData((tokenSize + sizeof(DWORD) - 1) / sizeof(DWORD));
    if (!GetTokenInformation(token, TokenUser, tokenData.data(), tokenSize, &tokenSize)) {
        DWORD error = GetLastError();
        CloseHandle(token);
        errorOut = L"Could not inspect the current Windows user (Win32 " +
                   std::to_wstring(error) + L").";
        return false;
    }
    CloseHandle(token);
    PSID currentSid = reinterpret_cast<TOKEN_USER*>(tokenData.data())->User.Sid;

    PSID taskSid = nullptr;
    if (ConvertStringSidToSidW(taskUser, &taskSid)) {
        isCurrentUser = EqualSid(currentSid, taskSid) != FALSE;
        LocalFree(taskSid);
        return true;
    }

    std::wstring lookupName(taskUser);
    if (lookupName.find(L'\\') == std::wstring::npos &&
        lookupName.find(L'@') == std::wstring::npos) {
        size_t separator = currentUser.find(L'\\');
        if (separator != std::wstring::npos)
            lookupName = currentUser.substr(0, separator + 1) + lookupName;
    }

    DWORD sidSize = 0;
    DWORD domainSize = 0;
    SID_NAME_USE nameUse = SidTypeUnknown;
    LookupAccountNameW(nullptr, lookupName.c_str(), nullptr, &sidSize, nullptr,
                       &domainSize, &nameUse);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return true;
    std::vector<BYTE> sidData(sidSize);
    std::vector<wchar_t> domain(domainSize);
    if (!LookupAccountNameW(nullptr, lookupName.c_str(), sidData.data(), &sidSize,
                            domain.data(), &domainSize, &nameUse))
        return true;
    isCurrentUser = EqualSid(currentSid, sidData.data()) != FALSE;
    return true;
}

struct ExistingTaskState {
    bool exists = false;
    bool checked = false;
};

bool DeleteTaskIfPresent(ITaskFolder* folder, BSTR taskName, std::wstring& errorOut) {
    HRESULT hr = folder->DeleteTask(taskName, 0);
    if (IsTaskNotFound(hr)) return true;
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not remove the stale ChaosCPU startup task", hr);
        return false;
    }
    return true;
}

bool InspectExistingTask(ITaskFolder* folder, const std::wstring& executable,
                         const std::wstring& currentUser, ExistingTaskState& state,
                         std::wstring& errorOut) {
    Bstr taskName(kTaskName);
    if (!taskName.valid()) {
        SetError(errorOut, L"Could not allocate Task Scheduler task name", E_OUTOFMEMORY);
        return false;
    }
    ComPtr<IRegisteredTask> task;
    HRESULT hr = folder->GetTask(taskName, task.GetAddressOf());
    if (IsTaskNotFound(hr)) return true;
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not query the ChaosCPU startup task", hr);
        return false;
    }
    state.exists = true;

    VARIANT_BOOL isEnabled = VARIANT_FALSE;
    hr = task->get_Enabled(&isEnabled);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not query the ChaosCPU startup task", hr);
        return false;
    }

    ComPtr<ITaskDefinition> definition;
    hr = task->get_Definition(definition.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not inspect the ChaosCPU startup task", hr);
        return false;
    }
    ComPtr<IPrincipal> principal;
    hr = definition->get_Principal(principal.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not inspect the ChaosCPU startup task", hr);
        return false;
    }
    BSTR taskUser = nullptr;
    hr = principal->get_UserId(&taskUser);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not inspect the ChaosCPU startup task", hr);
        return false;
    }
    bool sameUser = false;
    bool userChecked = IsCurrentUserPrincipal(taskUser, currentUser, sameUser, errorOut);
    SysFreeString(taskUser);
    if (!userChecked) return false;
    if (!sameUser) return true;

    ComPtr<IActionCollection> actions;
    hr = definition->get_Actions(actions.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not inspect the ChaosCPU startup task", hr);
        return false;
    }
    long actionCount = 0;
    hr = actions->get_Count(&actionCount);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not inspect the ChaosCPU startup task", hr);
        return false;
    }
    if (actionCount != 1) return true;

    ComPtr<IAction> action;
    hr = actions->get_Item(1, action.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not inspect the ChaosCPU startup task", hr);
        return false;
    }
    ComPtr<IExecAction> execAction;
    hr = action.As(&execAction);
    if (FAILED(hr)) return true;
    BSTR taskPath = nullptr;
    hr = execAction->get_Path(&taskPath);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not inspect the ChaosCPU startup task", hr);
        return false;
    }
    std::wstring path = taskPath ? taskPath : L"";
    SysFreeString(taskPath);
    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"')
        path = path.substr(1, path.size() - 2);
    if (path.empty() || PathIsRelativeW(path.c_str())) return true;

    DWORD expandedSize = ExpandEnvironmentStringsW(path.c_str(), nullptr, 0);
    if (expandedSize == 0) return true;
    std::wstring expandedPath(expandedSize, L'\0');
    DWORD expandedLength = ExpandEnvironmentStringsW(
            path.c_str(), expandedPath.data(), expandedSize);
    if (expandedLength == 0 || expandedLength > expandedSize) return true;
    expandedPath.resize(expandedLength - 1);
    if (expandedPath.find(L'%') != std::wstring::npos) return true;

    DWORD attributes = GetFileAttributesW(expandedPath.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            if (!DeleteTaskIfPresent(folder, taskName, errorOut)) return false;
            state = {};
            return true;
        }
        return true;
    }
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) return true;

    state.checked = isEnabled != VARIANT_FALSE &&
            CompareStringOrdinal(expandedPath.c_str(), -1,
                                 executable.c_str(), -1, TRUE) == CSTR_EQUAL;
    return true;
}

bool RegisterAutostartTask(ITaskService* service, ITaskFolder* folder,
                           std::wstring& errorOut) {
    std::wstring executable;
    std::wstring user;
    if (!GetExecutablePath(executable, errorOut) || !GetCurrentUser(user, errorOut))
        return false;

    ComPtr<ITaskDefinition> definition;
    HRESULT hr = service->NewTask(0, definition.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not create the ChaosCPU startup task", hr);
        return false;
    }

    ComPtr<IRegistrationInfo> registrationInfo;
    hr = definition->get_RegistrationInfo(registrationInfo.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup task", hr);
        return false;
    }
    Bstr description(L"Starts ChaosCPU at sign-in with highest privileges.");
    if (!description.valid()) {
        SetError(errorOut, L"Could not allocate Task Scheduler description", E_OUTOFMEMORY);
        return false;
    }
    hr = registrationInfo->put_Description(description);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup task", hr);
        return false;
    }

    ComPtr<IPrincipal> principal;
    hr = definition->get_Principal(principal.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup task", hr);
        return false;
    }
    Bstr userId(user.c_str());
    if (!userId.valid()) {
        SetError(errorOut, L"Could not allocate Task Scheduler user name", E_OUTOFMEMORY);
        return false;
    }
    hr = principal->put_UserId(userId);
    if (SUCCEEDED(hr)) hr = principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
    if (SUCCEEDED(hr)) hr = principal->put_RunLevel(TASK_RUNLEVEL_HIGHEST);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup task", hr);
        return false;
    }

    ComPtr<ITriggerCollection> triggers;
    hr = definition->get_Triggers(triggers.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup trigger", hr);
        return false;
    }
    ComPtr<ITrigger> trigger;
    hr = triggers->Create(TASK_TRIGGER_LOGON, trigger.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup trigger", hr);
        return false;
    }
    ComPtr<ILogonTrigger> logonTrigger;
    hr = trigger.As(&logonTrigger);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup trigger", hr);
        return false;
    }
    hr = logonTrigger->put_UserId(userId);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup trigger", hr);
        return false;
    }

    ComPtr<IActionCollection> actions;
    hr = definition->get_Actions(actions.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup action", hr);
        return false;
    }
    ComPtr<IAction> action;
    hr = actions->Create(TASK_ACTION_EXEC, action.GetAddressOf());
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup action", hr);
        return false;
    }
    ComPtr<IExecAction> execAction;
    hr = action.As(&execAction);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup action", hr);
        return false;
    }
    Bstr executablePath(executable.c_str());
    if (!executablePath.valid()) {
        SetError(errorOut, L"Could not allocate Task Scheduler executable path", E_OUTOFMEMORY);
        return false;
    }
    hr = execAction->put_Path(executablePath);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not configure the ChaosCPU startup action", hr);
        return false;
    }

    VARIANT userVariant;
    VARIANT passwordVariant;
    VARIANT securityDescriptor;
    VariantInit(&userVariant);
    VariantInit(&passwordVariant);
    VariantInit(&securityDescriptor);

    Bstr taskName(kTaskName);
    if (!taskName.valid()) {
        SetError(errorOut, L"Could not allocate Task Scheduler task name", E_OUTOFMEMORY);
        return false;
    }
    ComPtr<IRegisteredTask> registeredTask;
    hr = folder->RegisterTaskDefinition(
            taskName, definition.Get(), TASK_CREATE, userVariant,
            passwordVariant, TASK_LOGON_INTERACTIVE_TOKEN, securityDescriptor,
            registeredTask.GetAddressOf());
    VariantClear(&userVariant);
    VariantClear(&securityDescriptor);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not register the ChaosCPU startup task", hr);
        return false;
    }
    hr = registeredTask->put_Enabled(VARIANT_TRUE);
    if (FAILED(hr)) {
        SetError(errorOut, L"Could not enable the ChaosCPU startup task", hr);
        return false;
    }
    return true;
}

} // namespace

bool QueryAutostartState(AutostartState& state, std::wstring& errorOut) {
    state = {};
    errorOut.clear();
    TaskSchedulerContext context;
    if (!context.Initialize(errorOut)) return false;

    std::wstring executable;
    std::wstring user;
    if (!GetExecutablePath(executable, errorOut) || !GetCurrentUser(user, errorOut))
        return false;
    ExistingTaskState existing;
    if (!InspectExistingTask(context.Folder(), executable, user, existing, errorOut))
        return false;
    state.checked = existing.checked;
    return true;
}

bool SetAutostartEnabled(bool enabled, std::wstring& errorOut) {
    errorOut.clear();
    TaskSchedulerContext context;
    if (!context.Initialize(errorOut)) return false;

    std::wstring executable;
    std::wstring user;
    if (!GetExecutablePath(executable, errorOut) || !GetCurrentUser(user, errorOut))
        return false;
    ExistingTaskState existing;
    if (!InspectExistingTask(context.Folder(), executable, user, existing, errorOut))
        return false;
    Bstr taskName(kTaskName);
    if (!taskName.valid()) {
        SetError(errorOut, L"Could not allocate Task Scheduler task name", E_OUTOFMEMORY);
        return false;
    }
    if (!enabled) {
        if (!existing.exists) return true;
        HRESULT hr = context.Folder()->DeleteTask(taskName, 0);
        if (IsTaskNotFound(hr)) return true;
        if (FAILED(hr)) {
            SetError(errorOut, L"Could not remove the ChaosCPU startup task", hr);
            return false;
        }
        return true;
    }

    if (existing.exists && !DeleteTaskIfPresent(context.Folder(), taskName, errorOut))
        return false;
    return RegisterAutostartTask(context.Service(), context.Folder(), errorOut);
}

} // namespace chaos
