// Chaos CPU Tray — lightweight C++ tray app for Ryzen 5800H/5600H (Cezanne).
// Stays in the tray; the settings window is created on demand and destroyed
// when closed. The SMU is driven in-process through temporary PawnIO sessions.
// No subprocesses.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <winsvc.h>
#include <winver.h>
#include <dbghelp.h>
#include <exception>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "profiles.h"
#include "toast.h"
#include "app_controller.h"
#include "autostart.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "dbghelp.lib")

namespace {

using namespace chaos;

constexpr UINT WM_TRAYICON = WM_USER + 1;
constexpr UINT WM_APP_TOAST = WM_APP + 10;
constexpr UINT WM_APP_STATUS = WM_APP + 11;
constexpr UINT WM_APP_LENOVO_STATUS = WM_APP + 12;
constexpr UINT WM_APP_LENOVO_MODE = WM_APP + 13;
constexpr UINT WM_APP_PROFILE_TITLE = WM_APP + 14;
constexpr UINT WM_APP_TOOLTIP_RECHECK = WM_APP + 15;
constexpr UINT_PTR kTrayId = 1;
constexpr UINT_PTR kTrayRetryTimer = 1;
constexpr UINT kTrayRetryIntervalMs = 5000;
constexpr UINT_PTR kMenuOpen = 4001;
constexpr UINT_PTR kMenuExit = 4003;
constexpr UINT_PTR kMenuProfileBase = 5000;
const UINT kTaskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");

constexpr COLORREF kWindowColor = RGB(43, 45, 48);
constexpr COLORREF kCardColor = RGB(52, 55, 59);
constexpr COLORREF kFieldColor = RGB(39, 41, 44);
constexpr COLORREF kBorderColor = RGB(69, 73, 78);
constexpr COLORREF kTextColor = RGB(220, 220, 220);
constexpr COLORREF kMutedColor = RGB(155, 162, 170);
constexpr COLORREF kAccentColor = RGB(204, 120, 50);
constexpr COLORREF kAccentHoverColor = RGB(224, 139, 68);
constexpr COLORREF kSuccessColor = RGB(106, 176, 124);
constexpr int kWindowWidth = 1040;
constexpr int kWindowHeight = 688;

enum CtrlId : int {
    IDC_DRIVER_LABEL = 1000,
    IDC_BTN_DOWNLOAD,
    IDC_BTN_ADMIN,
    IDC_PROFILE_COMBO,
    IDC_BTN_PROFILE_ACTION,
    IDC_BTN_REVERT,
    IDC_BTN_NEW,
    IDC_BTN_RENAME,
    IDC_BTN_DELETE,
    IDC_SET_CHK = 1100, // + index
    IDC_SET_EDIT = 1200, // + index
    IDC_AUTO_CHK = 1300,
    IDC_AC_COMBO,
    IDC_BAT_COMBO,
    IDC_POWER_LABEL,
    IDC_REAPPLY_CHK = 1400,
    IDC_REAPPLY_EDIT,
    IDC_LENOVO_LISTENER_LABEL = 1600,
    IDC_AUTOSTART_CHK = 1700,
};
struct PowerInfo {
    bool ac = false;
    bool charging = false;
    int percent = -1;
};

PowerInfo ReadPower() {
    SYSTEM_POWER_STATUS s{};
    PowerInfo p;
    if (GetSystemPowerStatus(&s)) {
        p.ac = s.ACLineStatus == 1;
        p.percent = s.BatteryLifePercent == 255 ? -1 : (int)s.BatteryLifePercent;
        p.charging = (s.BatteryFlag & 8) != 0;
    }
    return p;
}

// Logging flavors (compile-time, CMake option CHAOS_ENABLE_LOGGING,
// set by build-debug.bat; default build.bat = OFF):
//  - ON (debug build): full log code, always enabled.
//  - OFF (default build): no logging code exists at all. LOG_LINE /
//    LOG_LINE_FORCE expand to nothing — call-site arguments are never
//    evaluated — and
//    DebugEnabled() is a constant false so any remaining guards fold
//    away. Crash minidumps are still written (crash-only path), just
//    without log lines.
// Call sites must use LOG_LINE / LOG_LINE_FORCE, never LogLine directly.
#ifdef CHAOS_DEBUG_LOGGING
bool DebugEnabled() { return true; }

void LogLineImpl(const std::string& msg) {
    static std::mutex logMtx;
    static std::wstring logPath;
    std::lock_guard lock(logMtx);
    if (logPath.empty()) {
        std::wstring ini = ProfileStore::DefaultPath();
        size_t pos = ini.find_last_of(L"\\/");
        logPath = (pos == std::wstring::npos ? ini : ini.substr(0, pos)) + L"\\chaos-cpu.log";
    }
    std::ofstream f(logPath, std::ios::app);
    if (!f) return;
    std::time_t t = std::time(nullptr);
    char ts[32]{};
    std::tm tmv{};
    localtime_s(&tmv, &t);
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);
    f << ts << " " << msg << "\n";
}

void LogLine(const std::string& msg) {
    if (!DebugEnabled()) return;
    LogLineImpl(msg);
}

void LogLineForce(const std::string& msg) { LogLineImpl(msg); }

#define LOG_LINE(msg) LogLine(msg)
#define LOG_LINE_FORCE(msg) LogLineForce(msg)
#else
inline bool DebugEnabled() { return false; }
inline void LogLineImpl(const std::string&) {}
inline void LogLine(const std::string&) {}
inline void LogLineForce(const std::string&) {}
#define LOG_LINE(msg) ((void)0)
#define LOG_LINE_FORCE(msg) ((void)0)
#endif

void TrimProcessWorkingSet() {
    if (!SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1))) {
        LOG_LINE("Could not trim process working set, error=" + std::to_string(GetLastError()));
    }
}

// ------------------------------- crash diagnostics -------------------------------
// Best-effort: on std::terminate/abort or a fatal SEH exception, write a
// symbolized stack trace to chaos-cpu.log and a minidump next to it, then let
// the process die as it would have anyway. (Needs a PDB next to the exe for
// symbol names — CMake generates one via /Zi + /DEBUG.)
std::atomic<bool> g_crashInHandler{false};

std::string HexU64(uint64_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)v);
    return buf;
}

std::string SymbolizeFrames(void** frames, unsigned count) {
    std::string out;
    HANDLE proc = GetCurrentProcess();
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir = exePath;
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash + 1);
    char dirA[MAX_PATH]{};
    WideCharToMultiByte(CP_ACP, 0, dir.c_str(), -1, dirA, (int)sizeof(dirA), nullptr, nullptr);
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS);
    if (!SymInitialize(proc, dirA, TRUE)) return out;
    char symStorage[sizeof(SYMBOL_INFO) + 512]{};
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(symStorage);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 512;
    IMAGEHLP_LINE64 line{};
    line.SizeOfStruct = sizeof(line);
    DWORD disp = 0;
    for (unsigned i = 0; i < count; ++i) {
        DWORD64 addr = reinterpret_cast<DWORD64>(frames[i]);
        std::string s = "  #" + std::to_string(i) + " " + HexU64(addr);
        DWORD64 disp64 = 0;
        if (SymFromAddr(proc, addr, &disp64, sym)) {
            s += " ";
            s += sym->Name;
            s += "+";
            s += HexU64(disp64);
        }
        if (SymGetLineFromAddr64(proc, addr, &disp, &line)) {
            s += " (";
            s += line.FileName;
            s += ":";
            s += std::to_string(line.LineNumber);
            s += ")";
        }
        out += s;
        out += "\n";
    }
    SymCleanup(proc);
    return out;
}

void WriteMinidumpFile(EXCEPTION_POINTERS* ep) {
    std::wstring ini = ProfileStore::DefaultPath();
    size_t pos = ini.find_last_of(L"\\/");
    std::wstring dir = (pos == std::wstring::npos ? ini : ini.substr(0, pos));
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[48]{};
    std::swprintf(name, std::size(name), L"crash-%04u%02u%02u-%02u%02u%02u.dmp",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring path = dir + L"\\" + name;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers = FALSE;
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), h,
                      (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                      ep ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(h);
    LOG_LINE_FORCE("crash dump written: " + ToUtf8(path));
}

void TerminateHandler() {
    if (g_crashInHandler.exchange(true)) ExitProcess(3);
    try {
        void* frames[48]{};
        USHORT n = CaptureStackBackTrace(0, 48, frames, nullptr);
        std::string stack = SymbolizeFrames(frames, n);
        WriteMinidumpFile(nullptr);
        LOG_LINE_FORCE("CRASH std::terminate/abort thread=" + std::to_string(GetCurrentThreadId()) +
                "\nstack:\n" + stack);
    } catch (...) {
    }
    // Returning from a terminate handler calls abort().
}

LONG WINAPI VecHandler(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Only dump for fatal faults; let C++ EH / handled exceptions through.
    bool fatal = code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW ||
                 code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION ||
                 code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_IN_PAGE_ERROR ||
                 code == 0xC0000409 /* STATUS_STACK_BUFFER_OVERRUN / fastfail */;
    if (!fatal) return EXCEPTION_CONTINUE_SEARCH;
    if (g_crashInHandler.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;
    try {
        WriteMinidumpFile(ep);
        LOG_LINE_FORCE("CRASH SEH exception=" + HexU64(code) + " address=" +
                HexU64(reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress)) +
                " thread=" + std::to_string(GetCurrentThreadId()));
    } catch (...) {
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void InstallCrashHandler() {
    std::set_terminate(TerminateHandler);
    AddVectoredExceptionHandler(1, VecHandler);
}

bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev{};
    DWORD size = sizeof(elev);
    bool ok = GetTokenInformation(token, TokenElevation, &elev, size, &size) != FALSE;
    CloseHandle(token);
    return ok && elev.TokenIsElevated != 0;
}

bool CmdLineHas(const wchar_t* cmdline, const wchar_t* token) {
    return cmdline && token && std::wcsstr(cmdline, token) != nullptr;
}

bool ProbeSingletonExists() {
    HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\ChaosCpuTraySingleton");
    if (!h) return false;
    bool exists = GetLastError() == ERROR_ALREADY_EXISTS;
    CloseHandle(h);
    return exists;
}

// Spawn an elevated copy of ourselves. Returns true if the elevated
// instance was launched (caller should then exit); false if UAC was
// cancelled/denied (caller continues non-elevated).
bool TrySelfElevate() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    HINSTANCE r = ShellExecuteW(nullptr, L"runas", exe, L"--elevated-restart", nullptr, SW_SHOWNORMAL);
    return (INT_PTR)r > 32;
}

// App icon from the embedded .ico resource (id 1 in src/app.rc);
// falls back to the generic application icon if the resource is missing.
HICON LoadAppIcon(int size = 0) {
    HICON h = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1),
                                IMAGE_ICON, size, size, LR_SHARED);
    return h ? h : LoadIconW(nullptr, IDI_APPLICATION);
}

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p = buf;
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

std::wstring FindModulePath() {
    std::wstring dir = ExeDir();
    std::wstring a = dir + L"\\RyzenSMU.bin";
    if (GetFileAttributesW(a.c_str()) != INVALID_FILE_ATTRIBUTES) return a;
    return dir + L"\\assets\\modules\\RyzenSMU.bin";
}

struct DriverCheck {
    bool serviceExists = false;
    bool serviceRunning = false;
    std::wstring version;
    bool modulePresent = false;
};

DriverCheck QueryDriver(const std::wstring& modulePath) {
    DriverCheck dc;
    dc.modulePresent = GetFileAttributesW(modulePath.c_str()) != INVALID_FILE_ATTRIBUTES;
    SC_HANDLE sc = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!sc) return dc;
    SC_HANDLE svc = OpenServiceW(sc, L"PawnIO", SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS);
    if (svc) {
        dc.serviceExists = true;
        SERVICE_STATUS_PROCESS ssp{};
        DWORD needed = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &needed)) {
            dc.serviceRunning = ssp.dwCurrentState == SERVICE_RUNNING;
        }
        DWORD bufSize = 0;
        QueryServiceConfigW(svc, nullptr, 0, &bufSize);
        if (bufSize) {
            std::vector<BYTE> buf(bufSize);
            auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
            if (QueryServiceConfigW(svc, cfg, bufSize, &bufSize) && cfg->lpBinaryPathName) {
                std::wstring path = cfg->lpBinaryPathName;
                // Strip quotes / trailing args; keep up to ".sys".
                size_t end = path.find(L".sys");
                if (end != std::wstring::npos) path.resize(end + 4);
                path.erase(std::remove(path.begin(), path.end(), L'"'), path.end());
                size_t sp = path.find(L' ');
                if (sp != std::wstring::npos) path.resize(sp);
                DWORD handle = 0;
                DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &handle);
                if (sz) {
                    std::vector<BYTE> data(sz);
                    if (GetFileVersionInfoW(path.c_str(), 0, sz, data.data())) {
                        void* ptr = nullptr;
                        UINT len = 0;
                        if (VerQueryValueW(data.data(), L"\\", &ptr, &len) && len >= sizeof(VS_FIXEDFILEINFO)) {
                            auto* ff = static_cast<VS_FIXEDFILEINFO*>(ptr);
                            WORD a = HIWORD(ff->dwFileVersionMS), b = LOWORD(ff->dwFileVersionMS);
                            WORD c = HIWORD(ff->dwFileVersionLS), d = LOWORD(ff->dwFileVersionLS);
                            dc.version = std::to_wstring(a) + L"." + std::to_wstring(b) + L"." + std::to_wstring(c);
                            if (d) dc.version += L"." + std::to_wstring(d);
                        }
                    }
                }
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(sc);
    return dc;
}

// ------------------------------- GUI state -------------------------------
struct App {
    std::unique_ptr<AppController> controller;
    HWND hwnd = nullptr;
    bool trayIconAdded = false;
    HWND window = nullptr;
    HINSTANCE hInstance = nullptr;
    HWND driverLabel = nullptr;
    HWND downloadBtn = nullptr;
    HWND adminBtn = nullptr;
    HWND profileCombo = nullptr;
    HWND profileActionBtn = nullptr;
    HWND revertBtn = nullptr;
    HWND deleteBtn = nullptr;
    size_t profileActionTooltipIndex = static_cast<size_t>(-1);
    size_t driverTooltipIndex = static_cast<size_t>(-1);
    HWND acCombo = nullptr;
    HWND batCombo = nullptr;
    HWND powerLabel = nullptr;
    HWND autoChk = nullptr;
    HWND reapplyChk = nullptr;
    HWND reapplyEdit = nullptr;
    HWND autostartChk = nullptr;
    HWND lenovoListenerLabel = nullptr;
    HWND toolTip = nullptr;
    HFONT uiFont = nullptr;
    HFONT titleFont = nullptr;
    HFONT sectionFont = nullptr;
    HBRUSH windowBrush = nullptr;
    HBRUSH cardBrush = nullptr;
    HBRUSH fieldBrush = nullptr;
    std::array<std::wstring, 64> toolTipTexts{};
    size_t toolTipTextCount = 0;
    UINT_PTR nextToolTipRectId = 1;
    TOOLINFOW pendingToolTip{};
    bool pendingToolTipRecheck = false;
    TOOLINFOW lastShownToolTip{};
    bool hasLastShownToolTip = false;
    HWND setChk[kSettingCount]{};
    HWND setEdit[kSettingCount]{};
    bool setEnabled[kSettingCount]{};
    bool autoSwitchEnabled = false;
    bool heartbeatEnabled = false;
    bool autostartEnabled = false;
    bool loadingProfile = false;
    bool hasLoadedProfile = false;
    Profile loadedProfile;
    COLORREF driverColor = kMutedColor;
    COLORREF lenovoListenerColor = kSuccessColor;
    COLORREF powerColor = kSuccessColor;
};

void DrawPanel(HDC dc, RECT rect) {
    HBRUSH brush = CreateSolidBrush(kCardColor);
    HPEN pen = CreatePen(PS_SOLID, 1, kBorderColor);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, 12, 12);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);
}

void DrawLabel(HDC dc, const wchar_t* text, int x, int y, int width, int height,
               HFONT font, COLORREF color, UINT format = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
    RECT rect{x, y, x + width, y + height};
    HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, text, -1, &rect, format);
    if (oldFont) SelectObject(dc, oldFont);
}

void PaintSettingsSurface(App& app, HDC dc) {
    RECT client{};
    GetClientRect(app.window, &client);
    FillRect(dc, &client, app.windowBrush);

    DrawLabel(dc, L"ChaosCPU", 24, 18, 300, 34, app.titleFont, kTextColor);
    DrawLabel(dc, L"RYZEN PERFORMANCE CONTROL", 26, 49, 320, 18,
              app.sectionFont, kMutedColor);

    DrawPanel(dc, RECT{24, 80, 1016, 160});
    DrawPanel(dc, RECT{24, 178, 624, 550});
    DrawPanel(dc, RECT{644, 178, 1016, 414});
    DrawPanel(dc, RECT{644, 430, 1016, 550});
    DrawPanel(dc, RECT{24, 568, 1016, 628});

    DrawLabel(dc, L"ACTIVE PROFILE", 42, 105, 128, 30,
              app.sectionFont, kAccentColor);
    DrawLabel(dc, L"PROFILE LIMITS", 42, 194, 300, 20,
              app.sectionFont, kTextColor);
    DrawLabel(dc, L"POWER SOURCE", 662, 194, 300, 20,
              app.sectionFont, kTextColor);
    DrawLabel(dc, L"Choose profiles for AC and battery", 662, 215, 330, 18,
              nullptr, kMutedColor);
    DrawLabel(dc, L"REAPPLY SAFEGUARD", 662, 446, 300, 20,
              app.sectionFont, kTextColor);
}

LRESULT CALLBACK DarkEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                              UINT_PTR subclassId, DWORD_PTR) {
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, DarkEditProc, subclassId);
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }
    if (message == WM_CHAR && (wParam == L'\r' || wParam == L'\n')) return 0;
    LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
    if (message == WM_PAINT) {
        HDC dc = GetDC(hwnd);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        HPEN pen = CreatePen(PS_SOLID, 1,
                             GetFocus() == hwnd ? kAccentColor : kBorderColor);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, 0, 0, rect.right, rect.bottom);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
        ReleaseDC(hwnd, dc);
    } else if (message == WM_SETFOCUS || message == WM_KILLFOCUS) {
        InvalidateRect(hwnd, nullptr, TRUE);
    }
    return result;
}

void SetEditTextInsets(HWND hwnd, int left, int top, int right, int bottom) {
    RECT rect{};
    GetClientRect(hwnd, &rect);
    rect.left = left;
    rect.top = top;
    rect.right -= right;
    rect.bottom -= bottom;
    SendMessageW(hwnd, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&rect));
}

LRESULT CALLBACK DarkComboProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                               UINT_PTR subclassId, DWORD_PTR) {
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, DarkComboProc, subclassId);
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }
    LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
    if (message == WM_PAINT) {
        HDC dc = GetDC(hwnd);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        HBRUSH background = CreateSolidBrush(kFieldColor);
        FillRect(dc, &rect, background);
        DeleteObject(background);

        HPEN pen = CreatePen(PS_SOLID, 1,
                             GetFocus() == hwnd ? kAccentColor : kBorderColor);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, 0, 0, rect.right, rect.bottom);
        int arrowLeft = rect.right - 28;
        MoveToEx(dc, arrowLeft, 1, nullptr);
        LineTo(dc, arrowLeft, rect.bottom - 1);
        int centerX = rect.right - 14;
        int centerY = rect.bottom / 2;
        MoveToEx(dc, centerX - 4, centerY - 2, nullptr);
        LineTo(dc, centerX, centerY + 2);
        LineTo(dc, centerX + 4, centerY - 2);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(pen);

        std::array<wchar_t, 512> text{};
        LRESULT selection = SendMessageW(hwnd, CB_GETCURSEL, 0, 0);
        if (selection == CB_ERR)
            GetWindowTextW(hwnd, text.data(), static_cast<int>(text.size()));
        else
            SendMessageW(hwnd, CB_GETLBTEXT, static_cast<WPARAM>(selection),
                         reinterpret_cast<LPARAM>(text.data()));
        HFONT font = reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0));
        HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, IsWindowEnabled(hwnd) ? kTextColor : kMutedColor);
        RECT textRect{10, 0, rect.right - 32, rect.bottom};
        DrawTextW(dc, text.data(), -1, &textRect,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (font) SelectObject(dc, oldFont);
        ReleaseDC(hwnd, dc);
    } else if (message == WM_SETFOCUS || message == WM_KILLFOCUS ||
               message == CB_SHOWDROPDOWN || message == CB_SETCURSEL) {
        InvalidateRect(hwnd, nullptr, TRUE);
    }
    return result;
}

void DrawActionButton(const DRAWITEMSTRUCT& item) {
    const bool primary = item.CtlID == IDC_BTN_PROFILE_ACTION || item.CtlID == IDOK;
    const bool danger = item.CtlID == IDYES;
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    const bool hot = (item.itemState & ODS_HOTLIGHT) != 0;
    COLORREF fill = primary ? (hot ? kAccentHoverColor : kAccentColor) : kFieldColor;
    if (danger) fill = hot ? RGB(202, 82, 76) : RGB(173, 62, 58);
    if (!primary && !danger && hot) fill = RGB(62, 65, 69);
    if (pressed) fill = primary ? RGB(177, 98, 36)
                                : danger ? RGB(145, 48, 44) : RGB(47, 50, 54);
    if (disabled) fill = RGB(47, 49, 52);

    RECT rect = item.rcItem;
    InflateRect(&rect, -1, -1);
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, (primary || danger) ? fill : kBorderColor);
    HGDIOBJ oldBrush = SelectObject(item.hDC, brush);
    HGDIOBJ oldPen = SelectObject(item.hDC, pen);
    RoundRect(item.hDC, rect.left, rect.top, rect.right, rect.bottom, 8, 8);
    SelectObject(item.hDC, oldPen);
    SelectObject(item.hDC, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);

    std::array<wchar_t, 256> text{};
    GetWindowTextW(item.hwndItem, text.data(), static_cast<int>(text.size()));
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
    oldBrush = font ? SelectObject(item.hDC, font) : nullptr;
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, disabled ? kMutedColor : kTextColor);
    RECT textRect = item.rcItem;
    DrawTextW(item.hDC, text.data(), -1, &textRect,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (font) SelectObject(item.hDC, oldBrush);
    if (item.itemState & ODS_FOCUS) {
        RECT focusRect = item.rcItem;
        InflateRect(&focusRect, -5, -5);
        DrawFocusRect(item.hDC, &focusRect);
    }
}

bool IsCheckboxControlId(UINT id) {
    return (id >= IDC_SET_CHK && id < IDC_SET_CHK + kSettingCount) ||
           id == IDC_AUTO_CHK || id == IDC_REAPPLY_CHK || id == IDC_AUTOSTART_CHK;
}

bool CheckboxIsChecked(const App& app, UINT id) {
    if (id >= IDC_SET_CHK && id < IDC_SET_CHK + kSettingCount)
        return app.setEnabled[id - IDC_SET_CHK];
    if (id == IDC_AUTO_CHK) return app.autoSwitchEnabled;
    if (id == IDC_REAPPLY_CHK) return app.heartbeatEnabled;
    return id == IDC_AUTOSTART_CHK && app.autostartEnabled;
}

void DrawCheckbox(const App& app, const DRAWITEMSTRUCT& item) {
    const bool enabled = (item.itemState & ODS_DISABLED) == 0;
    const bool checked = CheckboxIsChecked(app, item.CtlID);
    FillRect(item.hDC, &item.rcItem, app.cardBrush);

    const int boxTop = item.rcItem.top + (item.rcItem.bottom - item.rcItem.top - 16) / 2;
    RECT box{item.rcItem.left + 2, boxTop, item.rcItem.left + 18, boxTop + 16};
    HBRUSH boxBrush = CreateSolidBrush(kFieldColor);
    HPEN boxPen = CreatePen(PS_SOLID, 1, enabled ? kBorderColor : RGB(61, 63, 66));
    HGDIOBJ oldBrush = SelectObject(item.hDC, boxBrush);
    HGDIOBJ oldPen = SelectObject(item.hDC, boxPen);
    RoundRect(item.hDC, box.left, box.top, box.right, box.bottom, 4, 4);
    SelectObject(item.hDC, oldPen);
    SelectObject(item.hDC, oldBrush);
    DeleteObject(boxPen);
    DeleteObject(boxBrush);

    if (checked) {
        HPEN checkPen = CreatePen(PS_SOLID, 2, enabled ? kAccentColor : kMutedColor);
        oldPen = SelectObject(item.hDC, checkPen);
        MoveToEx(item.hDC, box.left + 4, box.top + 8, nullptr);
        LineTo(item.hDC, box.left + 7, box.top + 11);
        LineTo(item.hDC, box.left + 13, box.top + 4);
        SelectObject(item.hDC, oldPen);
        DeleteObject(checkPen);
    }

    std::array<wchar_t, 512> text{};
    GetWindowTextW(item.hwndItem, text.data(), static_cast<int>(text.size()));
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
    HGDIOBJ oldFont = font ? SelectObject(item.hDC, font) : nullptr;
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, enabled ? kTextColor : kMutedColor);
    RECT textRect{item.rcItem.left + 27, item.rcItem.top,
                  item.rcItem.right, item.rcItem.bottom};
    DrawTextW(item.hDC, text.data(), -1, &textRect,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (font) SelectObject(item.hDC, oldFont);

    if ((item.itemState & ODS_FOCUS) != 0) {
        HPEN focusPen = CreatePen(PS_SOLID, 1, kAccentColor);
        oldPen = SelectObject(item.hDC, focusPen);
        oldBrush = SelectObject(item.hDC, GetStockObject(NULL_BRUSH));
        Rectangle(item.hDC, box.left - 2, box.top - 2, box.right + 2, box.bottom + 2);
        SelectObject(item.hDC, oldBrush);
        SelectObject(item.hDC, oldPen);
        DeleteObject(focusPen);
    }
}

void DrawComboItem(const DRAWITEMSTRUCT& item) {
    HBRUSH background = CreateSolidBrush((item.itemState & ODS_SELECTED)
            ? RGB(73, 62, 52) : kFieldColor);
    FillRect(item.hDC, &item.rcItem, background);
    DeleteObject(background);

    std::array<wchar_t, 512> text{};
    if (item.itemID == static_cast<UINT>(-1)) {
        GetWindowTextW(item.hwndItem, text.data(), static_cast<int>(text.size()));
    } else {
        SendMessageW(item.hwndItem, CB_GETLBTEXT, item.itemID,
                     reinterpret_cast<LPARAM>(text.data()));
    }
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
    HGDIOBJ oldFont = font ? SelectObject(item.hDC, font) : nullptr;
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, (item.itemState & ODS_DISABLED) ? kMutedColor : kTextColor);
    RECT textRect = item.rcItem;
    textRect.left += 10;
    if (item.itemID == static_cast<UINT>(-1)) textRect.right -= 24;
    DrawTextW(item.hDC, text.data(), -1, &textRect,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (item.itemID == static_cast<UINT>(-1)) {
        int centerX = item.rcItem.right - 14;
        int centerY = (item.rcItem.top + item.rcItem.bottom) / 2;
        HPEN pen = CreatePen(PS_SOLID, 2, kMutedColor);
        HGDIOBJ oldPen = SelectObject(item.hDC, pen);
        MoveToEx(item.hDC, centerX - 4, centerY - 2, nullptr);
        LineTo(item.hDC, centerX, centerY + 2);
        LineTo(item.hDC, centerX + 4, centerY - 2);
        SelectObject(item.hDC, oldPen);
        DeleteObject(pen);
    }
    if (font) SelectObject(item.hDC, oldFont);
}

const Profile* FindProfile(const std::vector<Profile>& v, const std::string& name) {
    for (const auto& p : v) if (p.name == name) return &p;
    return nullptr;
}

void PostToast(HWND hwnd, std::wstring text) {
    auto* p = new std::wstring(std::move(text));
    if (!PostMessageW(hwnd, WM_APP_TOAST, 0, reinterpret_cast<LPARAM>(p))) delete p;
}

void UpdateTrayTooltip(App& app) {
    if (!app.controller || !app.trayIconAdded) return;
    AppSnapshot state = app.controller->Snapshot();
    std::wstring title = L"ChaosCPU - " + ToWide(state.config.activeProfile);
    if (state.appliedProfile == state.config.activeProfile && !state.lastAppliedTime.empty())
        title += L" (" + ToWide(state.lastAppliedTime) + L")";
#ifdef CHAOS_DEBUG_LOGGING
    title += L" (Debug build)";
#endif
    if (app.window) SetWindowTextW(app.window, title.c_str());

    std::wstring text = L"ChaosCPU - " + ToWide(state.config.activeProfile);
    if (state.appliedProfile == state.config.activeProfile && !state.lastAppliedTime.empty())
        text += L" (" + ToWide(state.lastAppliedTime) + L")";
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = app.hwnd;
    nid.uID = static_cast<UINT>(kTrayId);
    nid.uFlags = NIF_TIP;
    wcsncpy_s(nid.szTip, _countof(nid.szTip), text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

bool AddTrayIcon(App& app) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = app.hwnd;
    nid.uID = static_cast<UINT>(kTrayId);
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYICON;
    nid.hIcon = LoadAppIcon(16);
    wcscpy_s(nid.szTip, L"Chaos CPU");
    if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
        app.trayIconAdded = false;
        return false;
    }
    app.trayIconAdded = true;
    UpdateTrayTooltip(app);
    return true;
}

void DeleteTrayIcon(HWND hwnd) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = static_cast<UINT>(kTrayId);
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

// ------------------------------- UI helpers -------------------------------
std::string GetTextUtf8(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring w((size_t)n, L'\0');
    GetWindowTextW(h, w.data(), n + 1);
    return ToUtf8(w);
}
int GetEditInt(HWND h, int fallback) {
    std::string s = GetTextUtf8(h);
    try {
        size_t pos = 0;
        int v = std::stoi(s, &pos);
        return pos > 0 ? v : fallback;
    } catch (...) {
        return fallback;
    }
}
void SetEditInt(HWND h, int v) {
    SetWindowTextW(h, std::to_wstring(v).c_str());
}
int ClampFor(const SettingDef& d, int v) {
    std::string id = d.id;
    if (id == "Temp" || id == "SkinTemp") return std::max(0, std::min(150, v));
    if (id == "StapmLimit" || id == "FastLimit" || id == "SlowLimit") return std::max(0, std::min(1000, v));
    return std::max(0, std::min(3600, v));
}
std::string ComboSelected(HWND h) {
    int sel = (int)SendMessageW(h, CB_GETCURSEL, 0, 0);
    if (sel < 0) return {};
    int n = (int)SendMessageW(h, CB_GETLBTEXTLEN, sel, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    SendMessageW(h, CB_GETLBTEXT, sel, (LPARAM)w.data());
    return ToUtf8(w);
}
void FillCombo(HWND h, const std::vector<Profile>& profiles, const std::string& selected) {
    SendMessageW(h, CB_RESETCONTENT, 0, 0);
    for (const auto& p : profiles) SendMessageW(h, CB_ADDSTRING, 0, (LPARAM)ToWide(p.name).c_str());
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i].name == selected) {
            SendMessageW(h, CB_SETCURSEL, (WPARAM)i, 0);
            break;
        }
    }
    if (SendMessageW(h, CB_GETCURSEL, 0, 0) < 0 && !profiles.empty())
        SendMessageW(h, CB_SETCURSEL, 0, 0);
}
void ReloadAllCombos(App& app) {
    if (!app.window || !app.controller) return;
    AppSnapshot state = app.controller->Snapshot();
    FillCombo(app.profileCombo, state.profiles, state.config.activeProfile);
    FillCombo(app.acCombo, state.profiles, state.config.acProfile);
    FillCombo(app.batCombo, state.profiles, state.config.batteryProfile);
    if (app.deleteBtn) EnableWindow(app.deleteBtn, state.profiles.size() > 1);
}
void UpdateProfileActionButtons(App& app);

void LoadProfileToUI(App& app, const Profile& p) {
    if (!app.window) return;
    app.loadedProfile = p;
    app.hasLoadedProfile = true;
    app.loadingProfile = true;
    for (size_t i = 0; i < kSettingCount; ++i) {
        SettingValue v = p.Get(kSettingDefs[i].id);
        app.setEnabled[i] = v.enabled;
        SetEditInt(app.setEdit[i], v.value);
        EnableWindow(app.setEdit[i], v.enabled);
        InvalidateRect(app.setChk[i], nullptr, TRUE);
    }
    app.loadingProfile = false;
    UpdateProfileActionButtons(app);
}
Profile SnapshotUI(App& app, const std::string& name) {
    Profile p;
    p.name = name;
    for (size_t i = 0; i < kSettingCount; ++i) {
        int v = ClampFor(kSettingDefs[i], GetEditInt(app.setEdit[i], kSettingDefs[i].defaultValue));
        p.Set(kSettingDefs[i].id, app.setEnabled[i], v);
    }
    return p;
}
bool ProfileMatchesUI(const App& app, const Profile& profile) {
    for (size_t i = 0; i < kSettingCount; ++i) {
        SettingValue saved = profile.Get(kSettingDefs[i].id);
        if (GetWindowTextLengthW(app.setEdit[i]) == 0) return false;
        int edited = GetEditInt(app.setEdit[i], kSettingDefs[i].defaultValue);
        if (app.setEnabled[i] != saved.enabled || edited != saved.value) return false;
    }
    return true;
}
void UpdateToolTipText(App& app, HWND target, size_t textIndex, const wchar_t* newText) {
    if (!app.toolTip || !target || textIndex >= app.toolTipTextCount) return;
    std::wstring& text = app.toolTipTexts[textIndex];
    if (text == newText) return;
    text = newText;
    TOOLINFOW info{};
    info.cbSize = TTTOOLINFOW_V2_SIZE;
    info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    info.hwnd = app.window;
    info.uId = reinterpret_cast<UINT_PTR>(target);
    info.lpszText = text.data();
    SendMessageW(app.toolTip, TTM_UPDATETIPTEXTW, 0,
                 reinterpret_cast<LPARAM>(&info));
    SendMessageW(app.toolTip, TTM_UPDATE, 0, 0);
}
void UpdateProfileActionButtons(App& app) {
    if (!app.profileActionBtn || !app.revertBtn) return;
    bool dirty = app.hasLoadedProfile && !ProfileMatchesUI(app, app.loadedProfile);
    SetWindowTextW(app.profileActionBtn, dirty ? L"Save" : L"Apply");
    InvalidateRect(app.profileActionBtn, nullptr, TRUE);
    UpdateToolTipText(app, app.profileActionBtn, app.profileActionTooltipIndex,
                      dirty
                              ? L"Save these changes to the selected profile. If it is active, they will be applied too."
                              : L"Apply the selected profile's saved settings now.");
    EnableWindow(app.revertBtn, dirty);
    InvalidateRect(app.revertBtn, nullptr, TRUE);
}
void RefreshPowerLabel(App& app) {
    PowerInfo pw = ReadPower();
    std::wstring t;
    if (pw.ac) {
        t = L"AC connected";
        if (pw.charging) t += L" · charging";
        else t += L" · not charging";
        if (pw.percent >= 0) t += L" · " + std::to_wstring(pw.percent) + L"%";
    } else {
        t = L"On battery";
        if (pw.percent >= 0) t += L" · " + std::to_wstring(pw.percent) + L"%";
    }
    app.powerColor = pw.ac ? kSuccessColor : kAccentColor;
    if (app.powerLabel) SetWindowTextW(app.powerLabel, t.c_str());
    if (app.powerLabel) InvalidateRect(app.powerLabel, nullptr, TRUE);
}
void RefreshDriverUI(App& app) {
    std::wstring modulePath = FindModulePath();
    DriverCheck dc = QueryDriver(modulePath);
    bool elevated = IsElevated();
    std::wstring text;
    const wchar_t* tooltip = L"PawnIO status is unavailable.";
    COLORREF color = kSuccessColor;
    if (!dc.serviceExists) {
        text = L"PawnIO driver not installed";
        tooltip = L"PawnIO is not installed, so ChaosCPU cannot apply settings.";
        color = RGB(224, 112, 100);
    } else if (!dc.serviceRunning) {
        text = L"PawnIO service is stopped";
        tooltip = L"PawnIO is installed but not running, so ChaosCPU cannot apply settings.";
        color = kAccentColor;
    } else if (!dc.modulePresent) {
        text = L"RyzenSMU.bin is missing";
        tooltip = L"RyzenSMU.bin is missing, so ChaosCPU cannot apply settings.";
        color = kAccentColor;
    } else {
        std::string err;
        bool connected = app.controller->EnsureConnected(err);
        if (connected) {
            text = L"PawnIO driver installed";
            tooltip = L"The driver is installed and ChaosCPU is working.";
        } else if (!elevated) {
            text = L"Restart as administrator";
            tooltip = L"Run ChaosCPU as administrator to apply settings.";
            color = kAccentColor;
        } else {
            text = L"PawnIO connection failed";
            tooltip = L"ChaosCPU could not connect to the PawnIO driver.";
            color = RGB(224, 112, 100);
            if (!err.empty()) LOG_LINE("PawnIO connection failed: " + err);
        }
    }
    UpdateToolTipText(app, app.driverLabel, app.driverTooltipIndex, tooltip);
    app.driverColor = color;
    if (app.driverLabel) SetWindowTextW(app.driverLabel, text.c_str());
    if (app.driverLabel) {
        ShowWindow(app.driverLabel, SW_SHOW);
        InvalidateRect(app.driverLabel, nullptr, TRUE);
    }
    if (app.downloadBtn) ShowWindow(app.downloadBtn, dc.serviceExists && dc.serviceRunning ? SW_HIDE : SW_SHOW);
    if (app.adminBtn) ShowWindow(app.adminBtn, elevated ? SW_HIDE : SW_SHOW);
}
HWND CreateMainWindow(App& app);
void ShowMainWindow(App& app);

void AddToolTip(App& app, HWND target, const wchar_t* text) {
    if (!app.toolTip || !target) return;
    if (app.toolTipTextCount >= app.toolTipTexts.size()) {
        LOG_LINE("Could not register a settings tooltip: tooltip text storage is full");
        return;
    }
    std::wstring& savedText = app.toolTipTexts[app.toolTipTextCount++];
    savedText = text;
    TOOLINFOW info{};
    info.cbSize = TTTOOLINFOW_V2_SIZE;
    info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    info.hwnd = app.window;
    info.uId = reinterpret_cast<UINT_PTR>(target);
    info.lpszText = savedText.data();
    if (!SendMessageW(app.toolTip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info))) {
        LOG_LINE("Could not register a tooltip for a settings control");
        return;
    }
}

void AddToolTipRect(App& app, const RECT& rect, const wchar_t* text) {
    if (!app.toolTip || !app.window) return;
    if (app.toolTipTextCount >= app.toolTipTexts.size()) {
        LOG_LINE("Could not register a settings tooltip: tooltip text storage is full");
        return;
    }
    std::wstring& savedText = app.toolTipTexts[app.toolTipTextCount++];
    savedText = text;
    TOOLINFOW info{};
    info.cbSize = TTTOOLINFOW_V2_SIZE;
    info.uFlags = TTF_SUBCLASS;
    info.hwnd = app.window;
    info.uId = app.nextToolTipRectId++;
    info.rect = rect;
    info.lpszText = savedText.data();
    if (!SendMessageW(app.toolTip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info))) {
        LOG_LINE("Could not register a tooltip for a settings label");
    }
}

void RefreshOptionalControls(App& app) {
    EnableWindow(app.acCombo, app.autoSwitchEnabled);
    EnableWindow(app.batCombo, app.autoSwitchEnabled);
    EnableWindow(app.reapplyEdit, app.heartbeatEnabled);
    InvalidateRect(app.autoChk, nullptr, TRUE);
    InvalidateRect(app.reapplyChk, nullptr, TRUE);
}

HBRUSH InputWindowBrush() {
    static HBRUSH brush = CreateSolidBrush(kWindowColor);
    return brush;
}

HBRUSH InputCardBrush() {
    static HBRUSH brush = CreateSolidBrush(kCardColor);
    return brush;
}

HBRUSH InputFieldBrush() {
    static HBRUSH brush = CreateSolidBrush(kFieldColor);
    return brush;
}

void SetDarkTitleBar(HWND hwnd) {
    BOOL dark = TRUE;
    HRESULT result = DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    if (FAILED(result)) DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
}

void CenterDialogOnOwner(HWND dialog, HWND owner, int width, int height) {
    RECT client{};
    GetClientRect(owner, &client);
    POINT origin{0, 0};
    ClientToScreen(owner, &origin);
    int x = origin.x + (client.right - width) / 2;
    int y = origin.y + (client.bottom - height) / 2;
    MONITORINFO monitor{sizeof(monitor)};
    if (GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor)) {
        x = std::clamp(x, static_cast<int>(monitor.rcWork.left),
                       static_cast<int>(monitor.rcWork.right) - width);
        y = std::clamp(y, static_cast<int>(monitor.rcWork.top),
                       static_cast<int>(monitor.rcWork.bottom) - height);
    }
    SetWindowPos(dialog, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

HFONT DialogFont() {
    static HFONT font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    return font;
}

void RestoreDialogOwner(HWND owner) {
    EnableWindow(owner, TRUE);
    if (IsIconic(owner)) ShowWindow(owner, SW_RESTORE);
    else if (!IsWindowVisible(owner)) ShowWindow(owner, SW_SHOW);
    if (GetForegroundWindow() != owner) SetForegroundWindow(owner);
    SetActiveWindow(owner);
}

struct ProfileNameDialogState {
    std::wstring title;
    std::wstring initialName;
    std::wstring action;
    std::optional<std::wstring> result;
};

LRESULT CALLBACK InputDlgProcEx(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND: {
        RECT rect{};
        GetClientRect(hwnd, &rect);
        FillRect(reinterpret_cast<HDC>(wParam), &rect, InputWindowBrush());
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        FillRect(dc, &rect, InputWindowBrush());
        DrawPanel(dc, RECT{4, 4, rect.right - 4, rect.bottom - 4});
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_CREATE: {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto* state = static_cast<ProfileNameDialogState*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        CreateWindowW(L"STATIC", L"PROFILE NAME", WS_CHILD | WS_VISIBLE | SS_LEFT,
                      20, 15, 180, 18, hwnd, nullptr, nullptr, nullptr);
        HWND edit = CreateWindowExW(
                0, L"EDIT", state->initialName.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                        ES_MULTILINE | ES_AUTOHSCROLL,
                20, 38, 364, 34, hwnd, (HMENU)(INT_PTR)2001, nullptr, nullptr);
        SetWindowTheme(edit, L"", L"");
        SetWindowSubclass(edit, DarkEditProc, 2, 0);
        SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(DialogFont()), TRUE);
        SetEditTextInsets(edit, 10, 8, 6, 7);
        CreateWindowW(L"BUTTON", state->action.c_str(),
                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                      220, 92, 82, 34, hwnd, (HMENU)(INT_PTR)IDOK, nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                      312, 92, 82, 34, hwnd, (HMENU)(INT_PTR)IDCANCEL, nullptr, nullptr);
        EnumChildWindows(hwnd, [](HWND child, LPARAM font) -> BOOL {
            SendMessageW(child, WM_SETFONT, font, TRUE);
            return TRUE;
        }, reinterpret_cast<LPARAM>(DialogFont()));
        SetEditTextInsets(edit, 10, 8, 6, 7);
        SetFocus(edit);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetTextColor(dc, kTextColor);
        SetBkColor(dc, kFieldColor);
        return reinterpret_cast<LRESULT>(InputFieldBrush());
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode(reinterpret_cast<HDC>(wParam), TRANSPARENT);
        SetTextColor(reinterpret_cast<HDC>(wParam), kTextColor);
        SetBkColor(reinterpret_cast<HDC>(wParam), kCardColor);
        return reinterpret_cast<LRESULT>(InputCardBrush());
    case WM_CTLCOLORBTN:
        SetTextColor(reinterpret_cast<HDC>(wParam), kTextColor);
        SetBkColor(reinterpret_cast<HDC>(wParam), kWindowColor);
        return reinterpret_cast<LRESULT>(InputWindowBrush());
    case WM_DRAWITEM: {
        auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (item && item->CtlType == ODT_BUTTON) {
            DrawActionButton(*item);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL) {
            auto* state = reinterpret_cast<ProfileNameDialogState*>(
                    GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (state && LOWORD(wParam) == IDOK) {
                HWND edit = GetDlgItem(hwnd, 2001);
                int length = GetWindowTextLengthW(edit);
                std::wstring text(static_cast<size_t>(length) + 1, L'\0');
                GetWindowTextW(edit, text.data(), length + 1);
                text.resize(static_cast<size_t>(length));
                state->result = std::move(text);
            }
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
std::optional<std::string> PromptProfileName(HWND owner, const wchar_t* title,
                                             const wchar_t* action,
                                             const std::string& initialName = {}) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = InputDlgProcEx;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ChaosCpuInputDlgEx";
        wc.hbrBackground = InputWindowBrush();
        registered = RegisterClassW(&wc) != 0;
    }
    ProfileNameDialogState state{title, ToWide(initialName), action, std::nullopt};
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"ChaosCpuInputDlgEx", state.title.c_str(),
                               WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, 420, 190,
                               owner, nullptr, GetModuleHandleW(nullptr), &state);
    if (!dlg) return std::nullopt;
    SetDarkTitleBar(dlg);
    CenterDialogOnOwner(dlg, owner, 420, 190);
    EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    HWND edit = GetDlgItem(dlg, 2001);
    SetFocus(edit);
    LRESULT textLength = GetWindowTextLengthW(edit);
    SendMessageW(edit, EM_SETSEL, static_cast<WPARAM>(textLength),
                 static_cast<LPARAM>(textLength));
    MSG m;
    while (IsWindow(dlg)) {
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_KEYDOWN && (m.wParam == VK_RETURN || m.wParam == VK_ESCAPE)) {
                PostMessageW(dlg, WM_COMMAND, m.wParam == VK_RETURN ? IDOK : IDCANCEL, 0);
                continue;
            }
            TranslateMessage(&m);
            DispatchMessageW(&m);
            if (!IsWindow(dlg)) break;
        }
        if (IsWindow(dlg)) WaitMessage();
    }
    RestoreDialogOwner(owner);
    if (!state.result) return std::nullopt;
    std::string name = ToUtf8(*state.result);
    // Trim.
    size_t a = name.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::nullopt;
    size_t b = name.find_last_not_of(" \t\r\n");
    name = name.substr(a, b - a + 1);
    if (name.empty() || name.find_first_of("[]\r\n") != std::string::npos) return std::nullopt;
    return name;
}

struct DeleteConfirmationState {
    std::wstring message;
    bool confirmed = false;
};

LRESULT CALLBACK DeleteConfirmDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<DeleteConfirmationState*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = static_cast<DeleteConfirmationState*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        CreateWindowW(L"STATIC", state->message.c_str(),
                      WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                      22, 30, 420, 58, hwnd, nullptr, nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Delete",
                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                      280, 116, 82, 34, hwnd, (HMENU)(INT_PTR)IDYES, nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Cancel",
                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                      372, 116, 82, 34, hwnd, (HMENU)(INT_PTR)IDCANCEL, nullptr, nullptr);
        EnumChildWindows(hwnd, [](HWND child, LPARAM font) -> BOOL {
            SendMessageW(child, WM_SETFONT, font, TRUE);
            return TRUE;
        }, reinterpret_cast<LPARAM>(DialogFont()));
        return 0;
    }
    case WM_ERASEBKGND: {
        RECT rect{};
        GetClientRect(hwnd, &rect);
        FillRect(reinterpret_cast<HDC>(wParam), &rect, InputWindowBrush());
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        FillRect(dc, &rect, InputWindowBrush());
        DrawPanel(dc, RECT{4, 4, rect.right - 4, rect.bottom - 4});
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode(reinterpret_cast<HDC>(wParam), TRANSPARENT);
        SetTextColor(reinterpret_cast<HDC>(wParam), kTextColor);
        SetBkColor(reinterpret_cast<HDC>(wParam), kCardColor);
        return reinterpret_cast<LRESULT>(InputCardBrush());
    case WM_DRAWITEM: {
        auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (item && item->CtlType == ODT_BUTTON) {
            DrawActionButton(*item);
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_COMMAND:
        if (state && (LOWORD(wParam) == IDYES || LOWORD(wParam) == IDCANCEL)) {
            state->confirmed = LOWORD(wParam) == IDYES;
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;
    case WM_CLOSE:
        if (state) state->confirmed = false;
        DestroyWindow(hwnd);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

bool ConfirmDeleteProfile(HWND owner, const std::string& name) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DeleteConfirmDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ChaosCpuDeleteConfirmDlg";
        wc.hbrBackground = InputWindowBrush();
        registered = RegisterClassW(&wc) != 0;
    }
    if (!registered) {
        MessageBoxW(owner, L"Could not open the delete confirmation dialog.",
                    L"ChaosCPU", MB_ICONERROR);
        return false;
    }

    DeleteConfirmationState state{
        L"Delete profile '" + ToWide(name) + L"'? This cannot be undone.", false};
    HWND dlg = CreateWindowExW(
            WS_EX_DLGMODALFRAME, L"ChaosCpuDeleteConfirmDlg", L"Confirm profile deletion",
            WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, 480, 210,
            owner, nullptr, GetModuleHandleW(nullptr), &state);
    if (!dlg) {
        MessageBoxW(owner, L"Could not open the delete confirmation dialog.",
                    L"ChaosCPU", MB_ICONERROR);
        return false;
    }
    SetDarkTitleBar(dlg);
    CenterDialogOnOwner(dlg, owner, 480, 210);
    EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);

    MSG message{};
    while (IsWindow(dlg)) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_KEYDOWN &&
                (message.wParam == VK_RETURN || message.wParam == VK_ESCAPE)) {
                PostMessageW(dlg, WM_COMMAND,
                             message.wParam == VK_RETURN ? IDYES : IDCANCEL, 0);
                continue;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if (!IsWindow(dlg)) break;
        }
        if (IsWindow(dlg)) WaitMessage();
    }
    RestoreDialogOwner(owner);
    return state.confirmed;
}

// ------------------------------- main window -------------------------------
void CreateControls(App& app) {
    HWND hwnd = app.window;
    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
        return CreateWindowExW(0, cls, text, style, x, y, w, h, hwnd, (HMENU)(INT_PTR)id, nullptr, nullptr);
    };
    auto btn = [&](const wchar_t* text, int x, int y, int w, int id) {
        return mk(L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  x, y, w, 34, id);
    };
    auto checkbox = [&](const wchar_t* text, int x, int y, int w, int h, int id) {
        return mk(L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                  x, y, w, h, id);
    };
    auto combo = [&](int x, int y, int w, int id) {
        HWND control = CreateWindowExW(
                0, L"COMBOBOX", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED |
                        CBS_HASSTRINGS | WS_VSCROLL,
                x, y, w, 220, hwnd, (HMENU)(INT_PTR)id, nullptr, nullptr);
        if (control) {
            SetWindowTheme(control, L"", L"");
            if (!SetWindowSubclass(control, DarkComboProc, 3, 0))
                LOG_LINE("Could not install dark combo renderer");
            SendMessageW(control, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), 30);
            SendMessageW(control, CB_SETITEMHEIGHT, 0, 30);
        }
        return control;
    };
    app.windowBrush = CreateSolidBrush(kWindowColor);
    app.cardBrush = CreateSolidBrush(kCardColor);
    app.fieldBrush = CreateSolidBrush(kFieldColor);
    app.toolTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                                  WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX | TTS_BALLOON,
                                  CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                  hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (app.toolTip) {
        SetWindowTheme(app.toolTip, L"", L"");
        SendMessageW(app.toolTip, TTM_ACTIVATE, TRUE, 0);
        SendMessageW(app.toolTip, TTM_SETMAXTIPWIDTH, 0, 360);
        SendMessageW(app.toolTip, TTM_SETDELAYTIME, TTDT_INITIAL, 0);
        SendMessageW(app.toolTip, TTM_SETDELAYTIME, TTDT_RESHOW, 0);
        SendMessageW(app.toolTip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 0x7fffffff);
        SendMessageW(app.toolTip, TTM_SETTIPBKCOLOR, kCardColor, 0);
        SendMessageW(app.toolTip, TTM_SETTIPTEXTCOLOR, kTextColor, 0);
    } else {
        LOG_LINE("Could not create settings tooltip control");
    }

    AddToolTipRect(app, RECT{42, 105, 168, 135},
                   L"Choose which saved set of settings to use or change.");
    AddToolTipRect(app, RECT{42, 194, 342, 214},
                   L"Turn each option on or off with its checkbox, then enter the limit you want. Only enabled options affect the processor.");
    AddToolTipRect(app, RECT{662, 194, 962, 214},
                   L"Choose which saved settings to use when plugged in and when running on battery.");
    AddToolTipRect(app, RECT{662, 215, 992, 233},
                   L"When automatic switching is on, the app changes profiles as you plug in or unplug the computer.");
    AddToolTipRect(app, RECT{662, 446, 962, 466},
                   L"Periodically apply the current profile again in case another app changes these settings.");
    app.driverLabel = mk(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOTIFY,
                         690, 27, 310, 30, IDC_DRIVER_LABEL);
    app.driverTooltipIndex = app.toolTipTextCount;
    AddToolTip(app, app.driverLabel,
               L"The driver is installed and ChaosCPU is working.");

    app.profileCombo = combo(180, 105, 260, IDC_PROFILE_COMBO);
    AddToolTip(app, app.profileCombo, L"Choose which saved set of settings to view or change.");
    app.profileActionBtn = btn(L"Apply", 458, 103, 100, IDC_BTN_PROFILE_ACTION);
    app.profileActionTooltipIndex = app.toolTipTextCount;
    AddToolTip(app, app.profileActionBtn,
               L"Apply the selected profile's saved settings now.");
    app.revertBtn = btn(L"Revert", 570, 103, 80, IDC_BTN_REVERT);
    AddToolTip(app, app.revertBtn,
               L"Discard changes you have not saved and restore this profile's saved settings.");
    AddToolTip(app, btn(L"New", 662, 103, 94, IDC_BTN_NEW),
               L"Create a new profile using the settings shown here.");
    HWND renameBtn = btn(L"Rename", 768, 103, 94, IDC_BTN_RENAME);
    AddToolTip(app, renameBtn, L"Change the name of this profile.");
    app.deleteBtn = btn(L"Delete", 874, 103, 94, IDC_BTN_DELETE);
    AddToolTip(app, app.deleteBtn, L"Delete the selected profile.");

    for (size_t i = 0; i < kSettingCount; ++i) {
        int y = 244 + static_cast<int>(i) * 38;
        std::wstring label = ToWide(kSettingDefs[i].label) + L" (" + ToWide(kSettingDefs[i].unit) + L")";
        app.setChk[i] = checkbox(label.c_str(), 42, y, 440, 26, IDC_SET_CHK + static_cast<int>(i));
        app.setEdit[i] = CreateWindowExW(0, L"EDIT", L"",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER |
                                                 ES_MULTILINE | ES_AUTOHSCROLL,
                                         510, y - 3, 92, 32,
                                         hwnd, (HMENU)(INT_PTR)(IDC_SET_EDIT + (int)i), nullptr, nullptr);
        SetWindowTheme(app.setEdit[i], L"", L"");
        if (!SetWindowSubclass(app.setEdit[i], DarkEditProc, 2, 0))
            LOG_LINE("Could not install dark edit renderer");
    }
    const wchar_t* settingToolTips[] = {
        L"Sets the maximum temperature for the processor's surface. The computer may reduce power to keep it below this limit.",
        L"Sets the maximum CPU temperature. If the CPU reaches it, it slows down to cool itself and stay near the limit.",
        L"Limits the power the processor can use over a longer period. Lower values reduce heat; higher values allow more sustained performance.",
        L"Sets the processor's short-term power limit. Higher values can improve performance briefly, but use more power and create more heat.",
        L"Sets the processor's long-term power limit. Higher values let it maintain performance longer, but use more power and create more heat.",
        L"Sets how long the computer averages the processor's longer-term power use. Longer times make the limit respond more slowly.",
        L"Sets the time window used for the processor's long-term power limit. Longer times smooth out brief changes in power use."
    };
    for (size_t i = 0; i < kSettingCount; ++i) {
        AddToolTip(app, app.setChk[i], settingToolTips[i]);
        AddToolTip(app, app.setEdit[i], settingToolTips[i]);
    }

    app.autoChk = checkbox(L"Auto-switch profiles", 662, 261, 300, 26, IDC_AUTO_CHK);
    AddToolTip(app, app.autoChk,
               L"Automatically switch to the matching profile when you plug in or unplug the computer.");
    app.powerLabel = mk(L"STATIC", L"Power: —", WS_CHILD | WS_VISIBLE | SS_NOTIFY,
                        662, 232, 330, 22, IDC_POWER_LABEL);
    AddToolTip(app, app.powerLabel, L"Shows whether the computer is plugged in or using its battery.");
    HWND acLabel = mk(L"STATIC", L"On AC", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOTIFY,
                      662, 305, 82, 24, 0);
    AddToolTip(app, acLabel, L"Profile to use while the computer is plugged in.");
    app.acCombo = combo(752, 298, 238, IDC_AC_COMBO);
    AddToolTip(app, app.acCombo, L"Choose which profile to use while plugged in.");
    HWND batteryLabel = mk(L"STATIC", L"On battery", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOTIFY,
                           662, 347, 82, 24, 0);
    AddToolTip(app, batteryLabel, L"Profile to use when the computer is unplugged.");
    app.batCombo = combo(752, 340, 238, IDC_BAT_COMBO);
    AddToolTip(app, app.batCombo, L"Choose which profile to use on battery.");

    app.reapplyChk = checkbox(L"Enable periodic re-apply", 662, 480, 218, 26, IDC_REAPPLY_CHK);
    AddToolTip(app, app.reapplyChk,
               L"Periodically apply the current profile again in case another app changes the processor settings.");
    app.reapplyEdit = CreateWindowExW(0, L"EDIT", L"10",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER |
                                              ES_MULTILINE | ES_AUTOHSCROLL,
                                      872, 477, 52, 32,
                                      hwnd, (HMENU)(INT_PTR)IDC_REAPPLY_EDIT, nullptr, nullptr);
    SetWindowTheme(app.reapplyEdit, L"", L"");
    if (!SetWindowSubclass(app.reapplyEdit, DarkEditProc, 2, 0))
        LOG_LINE("Could not install dark edit renderer");
    AddToolTip(app, app.reapplyEdit, L"How often to reapply the profile, in seconds. The shortest interval is 1 second.");
    HWND secondsLabel = mk(L"STATIC", L"sec", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOTIFY,
                           932, 482, 48, 20, 0);
    AddToolTip(app, secondsLabel, L"The interval is measured in seconds.");
    app.lenovoListenerLabel = mk(L"STATIC", L"Lenovo thermal mode listener active",
                                 WS_CHILD | SS_LEFT | SS_NOTIFY, 662, 518, 330, 20,
                                 IDC_LENOVO_LISTENER_LABEL);
    AddToolTip(app, app.lenovoListenerLabel,
               L"Notices when your Lenovo Legion changes thermal mode and reapplies the current profile's settings.");

    app.autostartChk = checkbox(L"Start with Windows", 42, 585, 300, 26,
                                IDC_AUTOSTART_CHK);
    AddToolTip(app, app.autostartChk,
               L"Start ChaosCPU automatically when you sign in to Windows and use the current profile.");
    app.downloadBtn = btn(L"Get PawnIO driver", 688, 581, 142, IDC_BTN_DOWNLOAD);
    AddToolTip(app, app.downloadBtn, L"Download the driver ChaosCPU needs to change processor power and temperature settings.");
    app.adminBtn = btn(L"Restart as admin", 842, 581, 148, IDC_BTN_ADMIN);
    AddToolTip(app, app.adminBtn,
               L"Restart ChaosCPU with permission to change processor settings.");

    app.uiFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             DEFAULT_PITCH, L"Segoe UI");
    app.titleFont = CreateFontW(-25, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH, L"Segoe UI");
    app.sectionFont = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  DEFAULT_PITCH, L"Segoe UI");
    EnumChildWindows(hwnd, [](HWND child, LPARAM lp) -> BOOL {
        SendMessageW(child, WM_SETFONT, lp, TRUE);
        return TRUE;
    }, (LPARAM)app.uiFont);
    for (size_t i = 0; i < kSettingCount; ++i)
        SetEditTextInsets(app.setEdit[i], 8, 7, 5, 5);
    SetEditTextInsets(app.reapplyEdit, 8, 7, 4, 5);
    InvalidateRect(hwnd, nullptr, TRUE);
    (void)app.downloadBtn;
}

HBRUSH StaticControlBrush(App& app, HWND control) {
    RECT rect{};
    GetWindowRect(control, &rect);
    MapWindowPoints(nullptr, app.window, reinterpret_cast<POINT*>(&rect), 2);
    const int y = rect.top;
    if ((y >= 80 && y < 160) || (y >= 178 && y < 550) || (y >= 568 && y < 628))
        return app.cardBrush;
    return app.windowBrush;
}

bool PositionTooltipAtTool(HWND tooltip) {
    TOOLINFOW tool{};
    tool.cbSize = TTTOOLINFOW_V2_SIZE;
    if (!SendMessageW(tooltip, TTM_GETCURRENTTOOLW, 0,
                      reinterpret_cast<LPARAM>(&tool)))
        return false;

    RECT anchor{};
    if (tool.uFlags & TTF_IDISHWND) {
        HWND target = reinterpret_cast<HWND>(tool.uId);
        if (!IsWindow(target) || !GetWindowRect(target, &anchor)) return false;
    } else {
        anchor = tool.rect;
        MapWindowPoints(tool.hwnd, nullptr,
                        reinterpret_cast<POINT*>(&anchor), 2);
    }

    RECT tooltipRect{};
    if (!GetWindowRect(tooltip, &tooltipRect)) return false;
    int width = tooltipRect.right - tooltipRect.left;
    int height = tooltipRect.bottom - tooltipRect.top;
    HMONITOR monitor = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (!GetMonitorInfoW(monitor, &monitorInfo)) return false;
    const RECT& work = monitorInfo.rcWork;

    int x = anchor.left;
    int y = anchor.top - height - 4;
    if (y < work.top) y = anchor.top + 4;
    x = std::clamp(x, static_cast<int>(work.left),
                   std::max(static_cast<int>(work.left),
                            static_cast<int>(work.right) - width));
    y = std::clamp(y, static_cast<int>(work.top),
                   std::max(static_cast<int>(work.top),
                            static_cast<int>(work.bottom) - height));
    return SetWindowPos(tooltip, nullptr, x, y, 0, 0,
                        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}

bool CursorOverTool(const TOOLINFOW& tool, POINT cursor) {
    RECT bounds{};
    if (tool.uFlags & TTF_IDISHWND) {
        HWND target = reinterpret_cast<HWND>(tool.uId);
        if (!IsWindow(target) || !GetWindowRect(target, &bounds)) return false;
    } else {
        bounds = tool.rect;
        MapWindowPoints(tool.hwnd, nullptr, reinterpret_cast<POINT*>(&bounds), 2);
    }
    return PtInRect(&bounds, cursor) != FALSE;
}

void RelayMouseMoveToToolTip(App& app, HWND target, POINT screenCursor) {
    if (!app.toolTip || !target) return;
    POINT clientCursor = screenCursor;
    ScreenToClient(target, &clientCursor);
    MSG mouse{};
    mouse.hwnd = target;
    mouse.message = WM_MOUSEMOVE;
    mouse.lParam = MAKELPARAM(clientCursor.x, clientCursor.y);
    mouse.time = GetMessageTime();
    mouse.pt = screenCursor;
    SendMessageW(app.toolTip, TTM_RELAYEVENT, 0, reinterpret_cast<LPARAM>(&mouse));
}

void RecheckTooltipAfterPop(App& app) {
    if (!app.pendingToolTipRecheck || !app.toolTip) return;
    app.pendingToolTipRecheck = false;
    POINT cursor{};
    if (!GetCursorPos(&cursor) || !CursorOverTool(app.pendingToolTip, cursor)) return;
    HWND target = (app.pendingToolTip.uFlags & TTF_IDISHWND)
            ? reinterpret_cast<HWND>(app.pendingToolTip.uId)
            : app.pendingToolTip.hwnd;
    RelayMouseMoveToToolTip(app, target, cursor);
}

LRESULT CALLBACK SettingsWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    // A throw escaping a window procedure unwinds into user32 (no handler)
    // and aborts the process — catch everything here and drop the message.
    try {
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)app);
        app->window = hwnd;
        CreateControls(*app);
        return 0;
    }
    case WM_ERASEBKGND:
    if (app && app->windowBrush) {
        RECT rect{};
        GetClientRect(hwnd, &rect);
        FillRect(reinterpret_cast<HDC>(wParam), &rect, app->windowBrush);
        return 1;
    }
    return 0;
    case WM_PAINT:
    if (app && app->windowBrush) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        PaintSettingsSurface(*app, dc);
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
    case WM_NOTIFY: {
        auto* notification = reinterpret_cast<NMHDR*>(lParam);
        if (app && notification && notification->hwndFrom == app->toolTip) {
            if (notification->code == TTN_SHOW) {
                app->lastShownToolTip = {};
                app->lastShownToolTip.cbSize = TTTOOLINFOW_V2_SIZE;
                app->hasLastShownToolTip =
                        SendMessageW(app->toolTip, TTM_GETCURRENTTOOLW, 0,
                                     reinterpret_cast<LPARAM>(&app->lastShownToolTip)) != FALSE;
                return PositionTooltipAtTool(app->toolTip) ? TRUE : FALSE;
            }
            if (notification->code == TTN_POP && app->hasLastShownToolTip) {
                app->pendingToolTip = app->lastShownToolTip;
                app->pendingToolTipRecheck = true;
                PostMessageW(hwnd, WM_APP_TOOLTIP_RECHECK, 0, 0);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_APP_TOOLTIP_RECHECK:
        if (app) RecheckTooltipAfterPop(*app);
        return 0;
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    case WM_CLOSE:
        if (app && app->controller) app->controller->SettingsWindowClosed();
        if (DebugEnabled()) LOG_LINE("settings window destroyed");
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (app && app->window == hwnd) {
            if (app->toolTip && IsWindow(app->toolTip)) DestroyWindow(app->toolTip);
            if (app->uiFont) DeleteObject(app->uiFont);
            if (app->titleFont) DeleteObject(app->titleFont);
            if (app->sectionFont) DeleteObject(app->sectionFont);
            if (app->windowBrush) DeleteObject(app->windowBrush);
            if (app->cardBrush) DeleteObject(app->cardBrush);
            if (app->fieldBrush) DeleteObject(app->fieldBrush);
            app->window = nullptr;
            app->driverLabel = nullptr;
            app->downloadBtn = nullptr;
            app->adminBtn = nullptr;
            app->profileCombo = nullptr;
            app->profileActionBtn = nullptr;
            app->revertBtn = nullptr;
            app->deleteBtn = nullptr;
            app->acCombo = nullptr;
            app->batCombo = nullptr;
            app->powerLabel = nullptr;
            app->autoChk = nullptr;
            app->reapplyChk = nullptr;
            app->reapplyEdit = nullptr;
            app->autostartChk = nullptr;
            app->lenovoListenerLabel = nullptr;
            app->toolTip = nullptr;
            app->uiFont = nullptr;
            app->titleFont = nullptr;
            app->sectionFont = nullptr;
            app->windowBrush = nullptr;
            app->cardBrush = nullptr;
            app->fieldBrush = nullptr;
            app->toolTipTextCount = 0;
            app->pendingToolTipRecheck = false;
            app->hasLastShownToolTip = false;
            app->loadingProfile = false;
            app->hasLoadedProfile = false;
            for (auto& text : app->toolTipTexts) std::wstring().swap(text);
            for (size_t i = 0; i < kSettingCount; ++i) {
                app->setChk[i] = nullptr;
                app->setEdit[i] = nullptr;
            }
        }
        return 0;
    case WM_CTLCOLORSTATIC: {
        if (!app) return DefWindowProcW(hwnd, msg, wParam, lParam);
        HDC hdc = (HDC)wParam;
        HWND control = reinterpret_cast<HWND>(lParam);
        COLORREF color = kMutedColor;
        if (control == app->driverLabel) color = app->driverColor;
        else if (control == app->lenovoListenerLabel) color = app->lenovoListenerColor;
        else if (control == app->powerLabel) color = app->powerColor;
        SetTextColor(hdc, color);
        SetBkMode(hdc, TRANSPARENT);
        return reinterpret_cast<LRESULT>(StaticControlBrush(*app, control));
    }
    case WM_CTLCOLOREDIT: {
        if (!app) return DefWindowProcW(hwnd, msg, wParam, lParam);
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, IsWindowEnabled(reinterpret_cast<HWND>(lParam))
                ? kTextColor : kMutedColor);
        SetBkColor(hdc, kFieldColor);
        return reinterpret_cast<LRESULT>(app->fieldBrush);
    }
    case WM_CTLCOLORLISTBOX: {
        if (!app) return DefWindowProcW(hwnd, msg, wParam, lParam);
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, IsWindowEnabled(reinterpret_cast<HWND>(lParam))
                ? kTextColor : kMutedColor);
        SetBkColor(hdc, kFieldColor);
        return reinterpret_cast<LRESULT>(app->fieldBrush);
    }
    case WM_CTLCOLORBTN: {
        if (!app) return DefWindowProcW(hwnd, msg, wParam, lParam);
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, IsWindowEnabled(reinterpret_cast<HWND>(lParam))
                ? kTextColor : kMutedColor);
        SetBkColor(hdc, kCardColor);
        return reinterpret_cast<LRESULT>(app->cardBrush);
    }
    case WM_MEASUREITEM: {
        auto* item = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (item && item->CtlType == ODT_COMBOBOX) {
            item->itemHeight = 30;
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_DRAWITEM: {
        auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (item && item->CtlType == ODT_BUTTON) {
            if (app && IsCheckboxControlId(item->CtlID))
                DrawCheckbox(*app, *item);
            else
                DrawActionButton(*item);
            return TRUE;
        }
        if (item && item->CtlType == ODT_COMBOBOX) {
            DrawComboItem(*item);
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_COMMAND: {
        if (!app) return 0;
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        // Setting checkboxes toggle their edit box.
        for (size_t i = 0; i < kSettingCount; ++i) {
            if (id == IDC_SET_CHK + (int)i && code == BN_CLICKED) {
                app->setEnabled[i] = !app->setEnabled[i];
                bool on = app->setEnabled[i];
                InvalidateRect(app->setChk[i], nullptr, TRUE);
                EnableWindow(app->setEdit[i], on);
                if (on) SetFocus(app->setEdit[i]);
                UpdateProfileActionButtons(*app);
                return 0;
            }
        }
        if (code == EN_CHANGE && id >= IDC_SET_EDIT &&
            id < IDC_SET_EDIT + static_cast<int>(kSettingCount)) {
            if (!app->loadingProfile) UpdateProfileActionButtons(*app);
            return 0;
        }
        if (code == CBN_SELCHANGE && id == IDC_PROFILE_COMBO) {
            std::string name = ComboSelected(app->profileCombo);
            AppSnapshot state = app->controller->Snapshot();
            if (const Profile* p = FindProfile(state.profiles, name)) LoadProfileToUI(*app, *p);
            return 0;
        }
        if (code == CBN_SELCHANGE && (id == IDC_AC_COMBO || id == IDC_BAT_COMBO)) {
            app->controller->SetPowerProfile(id == IDC_AC_COMBO, ComboSelected(
                    id == IDC_AC_COMBO ? app->acCombo : app->batCombo));
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_AUTO_CHK) {
            app->autoSwitchEnabled = !app->autoSwitchEnabled;
            bool on = app->autoSwitchEnabled;
            app->controller->SetAutoSwitch(on);
            RefreshOptionalControls(*app);
            LOG_LINE("ui auto-switch checkbox on=" + std::string(on ? "1" : "0") + ", worker woken");
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_REAPPLY_CHK) {
            app->heartbeatEnabled = !app->heartbeatEnabled;
            bool on = app->heartbeatEnabled;
            int secs = std::max(1, GetEditInt(app->reapplyEdit, 10));
            SetEditInt(app->reapplyEdit, secs);
            app->controller->SetHeartbeat(on, secs);
            RefreshOptionalControls(*app);
            LOG_LINE("ui reapply checkbox on=" + std::string(on ? "1" : "0") + " secs=" +
                    std::to_string(secs) + ", worker woken");
            return 0;
        }
        if (code == EN_KILLFOCUS && id == IDC_REAPPLY_EDIT) {
            int secs = std::max(1, GetEditInt(app->reapplyEdit, 10));
            SetEditInt(app->reapplyEdit, secs);
            app->controller->SetHeartbeatSeconds(secs);
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_AUTOSTART_CHK) {
            app->autostartEnabled = !app->autostartEnabled;
            bool enabled = app->autostartEnabled;
            InvalidateRect(app->autostartChk, nullptr, TRUE);
            std::wstring error;
            if (!SetAutostartEnabled(enabled, error)) {
                AutostartState state;
                std::wstring queryError;
                if (QueryAutostartState(state, queryError)) {
                    app->autostartEnabled = state.checked;
                    EnableWindow(app->autostartChk, TRUE);
                } else {
                    app->autostartEnabled = false;
                    EnableWindow(app->autostartChk, FALSE);
                }
                InvalidateRect(app->autostartChk, nullptr, TRUE);
                MessageBoxW(hwnd, error.c_str(), L"Chaos CPU", MB_ICONWARNING);
            }
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_BTN_PROFILE_ACTION) {
            std::string name = ComboSelected(app->profileCombo);
            if (name.empty()) return 0;
            bool dirty = app->hasLoadedProfile &&
                    app->loadedProfile.name == name &&
                    !ProfileMatchesUI(*app, app->loadedProfile);
            if (dirty) {
                Profile snap = SnapshotUI(*app, name);
                bool activeProfile = app->controller->Snapshot().config.activeProfile == name;
                bool saved = activeProfile
                        ? app->controller->ApplyAndSaveProfile(snap)
                        : app->controller->SaveProfile(snap);
                if (!saved) {
                    MessageBoxW(hwnd, L"The selected profile no longer exists.",
                                L"Chaos CPU", MB_ICONWARNING);
                } else {
                    LoadProfileToUI(*app, snap);
                    if (!activeProfile)
                        ShowToast(hwnd, L"ChaosCPU - '" + ToWide(name) + L"' updated");
                }
            } else {
                if (!app->controller->SelectAndApplyProfile(name))
                    MessageBoxW(hwnd, L"The selected profile no longer exists.",
                                L"Chaos CPU", MB_ICONWARNING);
                UpdateProfileActionButtons(*app);
            }
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_BTN_REVERT) {
            if (app->hasLoadedProfile) {
                Profile saved = app->loadedProfile;
                LoadProfileToUI(*app, saved);
            }
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_BTN_NEW) {
            auto nameOpt = PromptProfileName(hwnd, L"New profile name", L"Create");
            if (!nameOpt) return 0;
            Profile snap = SnapshotUI(*app, *nameOpt);
            if (app->controller->CreateProfile(std::move(snap)) == ProfileMutationResult::Duplicate) {
                MessageBoxW(hwnd, L"A profile with this name already exists.", L"Chaos CPU", MB_ICONWARNING);
                return 0;
            }
            ReloadAllCombos(*app);
            AppSnapshot state = app->controller->Snapshot();
            if (const Profile* profile = FindProfile(state.profiles, *nameOpt)) LoadProfileToUI(*app, *profile);
            UpdateTrayTooltip(*app);
            ShowToast(hwnd, L"ChaosCPU - '" + ToWide(*nameOpt) + L"' created");
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_BTN_RENAME) {
            std::string oldName = ComboSelected(app->profileCombo);
            if (oldName.empty()) return 0;
            auto nameOpt = PromptProfileName(hwnd, L"Rename profile", L"Rename", oldName);
            if (!nameOpt) return 0;
            if (*nameOpt == oldName) return 0;

            ProfileMutationResult result = app->controller->RenameProfile(oldName, *nameOpt);
            if (result == ProfileMutationResult::Duplicate) {
                MessageBoxW(hwnd, L"A profile with this name already exists.",
                            L"Chaos CPU", MB_ICONWARNING);
                return 0;
            }
            if (result == ProfileMutationResult::Missing) {
                MessageBoxW(hwnd, L"The selected profile no longer exists.",
                            L"Chaos CPU", MB_ICONWARNING);
                return 0;
            }
            if (result == ProfileMutationResult::Unchanged) return 0;
            ReloadAllCombos(*app);
            AppSnapshot state = app->controller->Snapshot();
            FillCombo(app->profileCombo, state.profiles, *nameOpt);
            if (app->hasLoadedProfile) app->loadedProfile.name = *nameOpt;
            UpdateProfileActionButtons(*app);
            UpdateTrayTooltip(*app);
            ShowToast(hwnd, L"ChaosCPU - '" + ToWide(oldName) + L"' renamed to '" +
                             ToWide(*nameOpt) + L"'");
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_BTN_DELETE) {
            std::string name = ComboSelected(app->profileCombo);
            if (name.empty()) return 0;
            if (app->controller->Snapshot().profiles.size() <= 1) {
                MessageBoxW(hwnd, L"At least one profile is required.", L"Chaos CPU", MB_ICONWARNING);
                return 0;
            }
            if (!ConfirmDeleteProfile(hwnd, name)) return 0;
            ProfileMutationResult result = app->controller->DeleteProfile(name);
            if (result == ProfileMutationResult::LastProfile) {
                MessageBoxW(hwnd, L"At least one profile is required.", L"Chaos CPU", MB_ICONWARNING);
                return 0;
            }
            if (result == ProfileMutationResult::Missing) {
                MessageBoxW(hwnd, L"The selected profile no longer exists.", L"Chaos CPU", MB_ICONWARNING);
                return 0;
            }
            ReloadAllCombos(*app);
            AppSnapshot state = app->controller->Snapshot();
            if (const Profile* profile = FindProfile(state.profiles, state.config.activeProfile))
                LoadProfileToUI(*app, *profile);
            UpdateTrayTooltip(*app);
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_BTN_DOWNLOAD) {
            ShellExecuteW(hwnd, L"open",
                          L"https://github.com/namazso/PawnIO.Setup/releases/latest",
                          nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (code == BN_CLICKED && id == IDC_BTN_ADMIN) {
            wchar_t exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            HINSTANCE r = ShellExecuteW(hwnd, L"runas", exe, L"--elevated-restart", nullptr, SW_SHOWNORMAL);
            if ((INT_PTR)r > 32) {
                // Exit this (non-elevated) instance; the elevated copy takes over.
                PostQuitMessage(0);
            } else {
                MessageBoxW(hwnd, L"Elevation was cancelled. The app needs Administrator rights to talk to the PawnIO driver.",
                            L"Chaos CPU", MB_ICONWARNING);
            }
            return 0;
        }
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    } catch (const std::exception& e) {
        (void)e;
        LOG_LINE(std::string("exception in SettingsWindowProc, message dropped: ") + e.what());
        return 0;
    } catch (...) {
        LOG_LINE("unknown exception in SettingsWindowProc, message dropped");
        return 0;
    }
}

HWND CreateMainWindow(App& app) {
#ifdef CHAOS_DEBUG_LOGGING
    const wchar_t* windowTitle = L"Chaos CPU (Debug build)";
#else
    const wchar_t* windowTitle = L"Chaos CPU";
#endif
    HWND hwnd = CreateWindowExW(0, L"ChaosCpuTrayMain", windowTitle,
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                CW_USEDEFAULT, CW_USEDEFAULT, kWindowWidth, kWindowHeight,
                                nullptr, nullptr, app.hInstance, &app);
    if (!hwnd) {
        DWORD error = GetLastError();
        LOG_LINE("Could not create settings window, error=" + std::to_string(error));
        std::wstring message = L"Could not create the settings window (Win32 " +
                               std::to_wstring(error) + L").";
        MessageBoxW(app.hwnd, message.c_str(), L"Chaos CPU", MB_ICONERROR);
        return nullptr;
    }
    SetDarkTitleBar(hwnd);
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)LoadAppIcon(32));
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)LoadAppIcon(16));

    AppSnapshot state = app.controller->Snapshot();
    FillCombo(app.profileCombo, state.profiles, state.config.activeProfile);
    FillCombo(app.acCombo, state.profiles, state.config.acProfile);
    FillCombo(app.batCombo, state.profiles, state.config.batteryProfile);
    if (app.deleteBtn) EnableWindow(app.deleteBtn, state.profiles.size() > 1);
    if (const Profile* profile = FindProfile(state.profiles, state.config.activeProfile))
        LoadProfileToUI(app, *profile);
    app.autoSwitchEnabled = state.config.autoSwitch;
    app.heartbeatEnabled = state.config.reapplyEnabled;
    InvalidateRect(app.autoChk, nullptr, TRUE);
    InvalidateRect(app.reapplyChk, nullptr, TRUE);
    RefreshOptionalControls(app);
    SetEditInt(app.reapplyEdit, state.config.reapplySeconds);
    AutostartState autostartState;
    std::wstring autostartError;
    if (QueryAutostartState(autostartState, autostartError)) {
        app.autostartEnabled = autostartState.checked;
        EnableWindow(app.autostartChk, TRUE);
    } else {
        app.autostartEnabled = false;
        EnableWindow(app.autostartChk, FALSE);
        MessageBoxW(hwnd, autostartError.c_str(), L"Chaos CPU", MB_ICONWARNING);
    }
    InvalidateRect(app.autostartChk, nullptr, TRUE);
    if (state.lenovoListenerActive && app.lenovoListenerLabel) {
        SetWindowTextW(app.lenovoListenerLabel, L"Lenovo Thermal Mode Listener Active");
        ShowWindow(app.lenovoListenerLabel, SW_SHOW);
    }
    UpdateTrayTooltip(app);
    return hwnd;
}

void ShowMainWindow(App& app) {
    HWND hwnd = app.window ? app.window : CreateMainWindow(app);
    if (!hwnd) return;
    RefreshDriverUI(app);
    RefreshPowerLabel(app);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    if (DebugEnabled()) LOG_LINE("settings window opened");
}

LRESULT CALLBACK TrayHostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    try {
        if (msg == kTaskbarCreatedMessage) {
            if (app) {
                app->trayIconAdded = false;
                if (AddTrayIcon(*app)) {
                    KillTimer(hwnd, kTrayRetryTimer);
                } else if (!SetTimer(hwnd, kTrayRetryTimer, kTrayRetryIntervalMs, nullptr)) {
                    LOG_LINE("Could not schedule tray icon retry, error=" +
                             std::to_string(GetLastError()));
                }
            }
            return 0;
        }
        switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            app = static_cast<App*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
            app->hwnd = hwnd;
            return 0;
        }
        case WM_TIMER:
            if (wParam == kTrayRetryTimer && app) {
                if (AddTrayIcon(*app)) KillTimer(hwnd, kTrayRetryTimer);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        case WM_POWERBROADCAST:
            if (app && wParam == PBT_APMRESUMEAUTOMATIC) {
                app->controller->NotifySystemResumed();
                if (app->window && app->powerLabel && IsWindowVisible(app->window))
                    RefreshPowerLabel(*app);
            } else if (wParam == PBT_APMPOWERSTATUSCHANGE && app) {
                app->controller->NotifyPowerSourceChanged();
                if (app->window && app->powerLabel && IsWindowVisible(app->window))
                    RefreshPowerLabel(*app);
            }
            return TRUE;
        case WM_TRAYICON: {
            if (!app) return 0;
            UINT mouse = LOWORD(lParam);
            if (mouse == WM_RBUTTONUP || mouse == WM_CONTEXTMENU) {
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, kMenuOpen, L"Open");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                HMENU profilesMenu = CreatePopupMenu();
                if (profilesMenu) {
                    AppSnapshot state = app->controller->Snapshot();
                    for (size_t i = 0; i < state.profiles.size() && kMenuProfileBase + i <= 0xFFFF; ++i) {
                        UINT flags = MF_STRING;
                        if (state.profiles[i].name == state.config.activeProfile) flags |= MF_CHECKED;
                        AppendMenuW(profilesMenu, flags, static_cast<UINT>(kMenuProfileBase + i),
                                    ToWide(state.profiles[i].name).c_str());
                    }
                    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(profilesMenu), L"Profiles");
                }
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit");
                POINT pt{};
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
                PostMessageW(hwnd, WM_NULL, 0, 0);
                DestroyMenu(menu);
            } else if (mouse == WM_LBUTTONDBLCLK) {
                ShowMainWindow(*app);
            }
            return 0;
        }
        case WM_APP_TOAST: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            if (text) {
                ShowToast(hwnd, *text);
                delete text;
            }
            return 0;
        }
        case WM_APP_STATUS: {
            if (app) UpdateTrayTooltip(*app);
            return 0;
        }
        case WM_APP_LENOVO_STATUS:
            if (app && app->lenovoListenerLabel) {
                if (wParam) {
                    SetWindowTextW(app->lenovoListenerLabel, L"Lenovo Thermal Mode Listener Active");
                    ShowWindow(app->lenovoListenerLabel, SW_SHOW);
                } else {
                    ShowWindow(app->lenovoListenerLabel, SW_HIDE);
                }
                InvalidateRect(app->lenovoListenerLabel, nullptr, TRUE);
            }
            return 0;
        case WM_APP_LENOVO_MODE:
            if (app && app->controller) {
                LOG_LINE("Lenovo thermal mode changed: " + std::to_string(static_cast<int>(wParam)));
                app->controller->NotifyLenovoThermalModeChanged();
            }
            return 0;
        case WM_APP_PROFILE_TITLE:
            if (app) UpdateTrayTooltip(*app);
            return 0;
        case WM_COMMAND: {
            if (!app) return 0;
            int id = LOWORD(wParam);
            if (id >= static_cast<int>(kMenuProfileBase)) {
                size_t index = static_cast<size_t>(id - static_cast<int>(kMenuProfileBase));
                AppSnapshot state = app->controller->Snapshot();
                if (index >= state.profiles.size()) return 0;
                app->controller->SelectAndApplyProfile(state.profiles[index].name);
                ReloadAllCombos(*app);
                if (app->window) {
                    AppSnapshot updated = app->controller->Snapshot();
                    if (const Profile* profile = FindProfile(updated.profiles, updated.config.activeProfile))
                        LoadProfileToUI(*app, *profile);
                }
                UpdateTrayTooltip(*app);
                return 0;
            }
            if (id == static_cast<int>(kMenuOpen)) {
                ShowMainWindow(*app);
            } else if (id == static_cast<int>(kMenuExit)) {
                PostQuitMessage(0);
            }
            return 0;
        }
        case WM_DESTROY:
            if (app && app->window) DestroyWindow(app->window);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    } catch (const std::exception& e) {
        (void)e;
        LOG_LINE(std::string("exception in TrayHostProc, message dropped: ") + e.what());
        return 0;
    } catch (...) {
        LOG_LINE("unknown exception in TrayHostProc, message dropped");
        return 0;
    }
}

} // namespace

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR lpCmdLine, int) {
    InstallCrashHandler();
    SetProcessDPIAware();
    InitCommonControls();

    // Self-elevate on start (unless already elevated, or launched with
    // --no-elevate / CHAOS_CPU_NO_ELEVATE=1 for tests). If another instance
    // is already running we simply exit; if UAC is cancelled we continue
    // non-elevated (the UI will show the orange driver warning).
    const bool elevatedRestart = CmdLineHas(lpCmdLine, L"--elevated-restart");
    {
        wchar_t envBuf[8]{};
        bool envNoElevate = GetEnvironmentVariableW(L"CHAOS_CPU_NO_ELEVATE", envBuf, (DWORD)std::size(envBuf)) > 0 &&
                            std::wcscmp(envBuf, L"0") != 0;
        bool noElevate = envNoElevate || CmdLineHas(lpCmdLine, L"--no-elevate");
        if (!IsElevated() && !elevatedRestart && !noElevate) {
            if (ProbeSingletonExists()) return 0; // already running
            if (TrySelfElevate()) return 0;       // elevated copy takes over
        }
    }

    HANDLE single = nullptr;
    for (int attempt = 0;; ++attempt) {
        single = CreateMutexW(nullptr, FALSE, L"Local\\ChaosCpuTraySingleton");
        if (!single) break;
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) break;
        // Elevated-restart child: the parent instance is still exiting —
        // wait briefly for it to release the singleton, then take over.
        if (!elevatedRestart || attempt >= 100) {
            CloseHandle(single);
            MessageBoxW(nullptr, L"Chaos CPU is already running (see tray icon).", L"Chaos CPU", MB_ICONINFORMATION);
            return 0;
        }
        CloseHandle(single);
        single = nullptr;
        Sleep(100);
    }

    App app;
    app.hInstance = hInstance;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsWindowProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"ChaosCpuTrayMain";
    wc.hbrBackground = nullptr;
    wc.hIcon = LoadAppIcon(32);
    wc.hIconSm = LoadAppIcon(16);
    if (!RegisterClassExW(&wc)) return 1;

    WNDCLASSEXW hostClass{};
    hostClass.cbSize = sizeof(hostClass);
    hostClass.lpfnWndProc = TrayHostProc;
    hostClass.hInstance = hInstance;
    hostClass.lpszClassName = L"ChaosCpuTrayHost";
    if (!RegisterClassExW(&hostClass)) return 1;

    HWND host = CreateWindowExW(WS_EX_TOOLWINDOW, L"ChaosCpuTrayHost", L"Chaos CPU", WS_POPUP,
                                0, 0, 0, 0, nullptr, nullptr, hInstance, &app);
    if (!host) return 1;

    if (!AddTrayIcon(app) &&
        !SetTimer(host, kTrayRetryTimer, kTrayRetryIntervalMs, nullptr)) {
        LOG_LINE("Could not schedule tray icon retry, error=" +
                 std::to_string(GetLastError()));
    }

    AppControllerEvents events;
    events.toastRequested = [&app](std::wstring text) {
        if (app.hwnd) PostToast(app.hwnd, std::move(text));
    };
    events.statusChanged = [&app](std::string) {
        if (app.hwnd) PostMessageW(app.hwnd, WM_APP_STATUS, 0, 0);
    };
    events.activeProfileChanged = [&app]() {
        if (app.hwnd) PostMessageW(app.hwnd, WM_APP_PROFILE_TITLE, 0, 0);
    };
    events.lenovoListenerStatusChanged = [&app](bool active) {
        if (app.hwnd) PostMessageW(app.hwnd, WM_APP_LENOVO_STATUS, active ? TRUE : FALSE, 0);
    };
    events.lenovoThermalModeChanged = [&app](int mode) {
        if (app.hwnd) PostMessageW(app.hwnd, WM_APP_LENOVO_MODE, static_cast<WPARAM>(mode), 0);
    };
#ifdef CHAOS_DEBUG_LOGGING
    events.log = [](const std::string& message) { LOG_LINE(message); };
#endif
    app.controller = std::make_unique<AppController>(
            ProfileStore::DefaultPath(), FindModulePath(), std::move(events));
    UpdateTrayTooltip(app);

    AppSnapshot initialState = app.controller->Snapshot();
    LOG_LINE("Chaos CPU tray started, elevated=" + std::string(IsElevated() ? "yes" : "no") +
            " active=" + initialState.config.activeProfile);
    try {
        app.controller->Start();
    } catch (const std::exception&) {
        DeleteTrayIcon(host);
        DestroyWindow(host);
        if (single) CloseHandle(single);
        MessageBoxW(nullptr, L"Chaos CPU could not start its background controller.", L"Chaos CPU", MB_ICONERROR);
        return 1;
    } catch (...) {
        DeleteTrayIcon(host);
        DestroyWindow(host);
        if (single) CloseHandle(single);
        MessageBoxW(nullptr, L"Chaos CPU could not start its background controller.", L"Chaos CPU", MB_ICONERROR);
        return 1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    app.controller->Stop();
    DeleteTrayIcon(host);
    if (app.window) DestroyWindow(app.window);
    if (app.hwnd) DestroyWindow(app.hwnd);
    if (single) CloseHandle(single);
    return 0;
}
