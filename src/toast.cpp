#include "toast.h"
#include <algorithm>

namespace chaos {
namespace {
HWND g_toast = nullptr;
ATOM g_toastClass = 0;

struct ToastState {
    std::wstring text;
    ULONGLONG startTick = 0;
};
ToastState* StateOf(HWND hwnd) {
    return reinterpret_cast<ToastState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

void SetAlpha(HWND hwnd, BYTE alpha) {
    SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
}

LRESULT CALLBACK ToastProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        auto* st = new ToastState();
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st->text = reinterpret_cast<const wchar_t*>(cs->lpCreateParams);
        st->startTick = GetTickCount64();
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        SetTimer(hwnd, 1, 16, nullptr);
        SetAlpha(hwnd, 0);
        return 0;
    }
    case WM_TIMER: {
        ToastState* st = StateOf(hwnd);
        if (!st) return 0;
        ULONGLONG elapsed = GetTickCount64() - st->startTick;
        constexpr ULONGLONG kFadeIn = 250, kHold = 2600, kFadeOut = 450;
        if (elapsed < kFadeIn) {
            BYTE a = (BYTE)(235 * elapsed / kFadeIn);
            SetAlpha(hwnd, a);
        } else if (elapsed < kFadeIn + kHold) {
            SetAlpha(hwnd, 235);
        } else if (elapsed < kFadeIn + kHold + kFadeOut) {
            ULONGLONG t = elapsed - kFadeIn - kHold;
            BYTE a = (BYTE)(235 * (1.0 - (double)t / (double)kFadeOut));
            SetAlpha(hwnd, a);
        } else {
            DestroyWindow(hwnd);
        }
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(28, 28, 34));
        HPEN border = CreatePen(PS_SOLID, 1, RGB(90, 90, 110));
        HGDIOBJ oldBrush = SelectObject(hdc, bg);
        HGDIOBJ oldPen = SelectObject(hdc, border);
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 12, 12);
        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(bg);
        DeleteObject(border);
        ToastState* st = StateOf(hwnd);
        if (st) {
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(245, 245, 245));
            HFONT font = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            HGDIOBJ oldFont = SelectObject(hdc, font);
            RECT tr = rc;
            tr.left += 16; tr.right -= 16;
            DrawTextW(hdc, st->text.c_str(), -1, &tr,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            SelectObject(hdc, oldFont);
            DeleteObject(font);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY: {
        delete StateOf(hwnd);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (g_toast == hwnd) g_toast = nullptr;
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void EnsureClass() {
    if (g_toastClass) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ToastProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ChaosCpuToast";
    wc.hbrBackground = nullptr;
    g_toastClass = RegisterClassExW(&wc);
}
} // namespace

void ShowToast(HWND owner, std::wstring text) {
    EnsureClass();
    if (g_toast) DestroyWindow(g_toast);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int availableWidth = static_cast<int>(work.right - work.left) - 32;
    const int w = std::max(320, std::min(520, availableWidth)), h = 58;
    int x = work.left + ((work.right - work.left) - w) / 2;
    int y = work.bottom - h - 98;
    g_toast = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                              L"ChaosCpuToast", text.c_str(), WS_POPUP,
                              x, y, w, h, owner, nullptr, GetModuleHandleW(nullptr),
                              const_cast<wchar_t*>(text.c_str()));
    if (g_toast) ShowWindow(g_toast, SW_SHOWNOACTIVATE);
}

} // namespace chaos
