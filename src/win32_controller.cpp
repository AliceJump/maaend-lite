#include "win32_controller.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cwctype>

namespace maaend_lite {

namespace {

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

bool ContainsCaseInsensitive(const std::wstring& hay, const wchar_t* needle) {
    if (!needle || !*needle) return false;
    std::wstring low_h = hay;
    std::wstring low_n = needle;
    for (auto& ch : low_h) ch = static_cast<wchar_t>(std::towlower(ch));
    for (auto& ch : low_n) ch = static_cast<wchar_t>(std::towlower(ch));
    return low_h.find(low_n) != std::wstring::npos;
}

} // namespace

std::vector<GameWindowInfo> Win32Controller::EnumerateEndfieldWindows() {
    std::vector<GameWindowInfo> out;
    EnumWindows([](HWND hwnd, LPARAM lparam) -> BOOL {
        if (!IsWindowVisible(hwnd)) return TRUE;
        wchar_t cls[128]{};
        wchar_t title[256]{};
        GetClassNameW(hwnd, cls, 127);
        GetWindowTextW(hwnd, title, 255);
        std::wstring wcls(cls);
        std::wstring wtitle(title);

        const bool title_match = ContainsCaseInsensitive(wtitle, L"endfield") ||
                                 wtitle.find(L"终末地") != std::wstring::npos;
        if (!title_match) return TRUE;

        if (wcls == L"MaaEndLiteMainWnd" || ContainsCaseInsensitive(wcls, L"Chrome_WidgetWin")) {
            if (wcls != L"UnityWndClass") return TRUE;
        }

        RECT rc{};
        if (!GetClientRect(hwnd, &rc)) return TRUE;
        const int cw = rc.right - rc.left;
        const int ch = rc.bottom - rc.top;
        if (cw < 640 || ch < 360) return TRUE;

        POINT pt{0, 0};
        ClientToScreen(hwnd, &pt);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);

        auto* vec = reinterpret_cast<std::vector<GameWindowInfo>*>(lparam);
        vec->push_back(GameWindowInfo{
            reinterpret_cast<uintptr_t>(hwnd),
            static_cast<uint32_t>(pid),
            cw, ch, pt.x, pt.y, wtitle
        });
        return TRUE;
    }, reinterpret_cast<LPARAM>(&out));
    return out;
}

bool Win32Controller::Attach(uintptr_t hwnd, InputBackend backend) {
    HWND h = reinterpret_cast<HWND>(hwnd);
    if (!h || !IsWindow(h)) return false;
    hwnd_ = hwnd;
    backend_ = backend;
    return RefreshClientMetrics();
}

bool Win32Controller::AutoAttach(InputBackend backend) {
    auto list = EnumerateEndfieldWindows();
    if (list.empty()) return false;
    return Attach(list.front().hwnd, backend);
}

bool Win32Controller::IsAttached() const noexcept {
    return hwnd_ != 0 && IsWindow(reinterpret_cast<HWND>(hwnd_));
}

bool Win32Controller::RefreshClientMetrics() {
    HWND h = reinterpret_cast<HWND>(hwnd_);
    if (!h || !IsWindow(h)) return false;
    RECT rc{};
    if (!GetClientRect(h, &rc)) return false;
    POINT pt{0, 0};
    ClientToScreen(h, &pt);
    wchar_t title[256]{};
    GetWindowTextW(h, title, 255);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);

    info_.hwnd = hwnd_;
    info_.pid = pid;
    info_.client_w = std::max<int>(1, rc.right - rc.left);
    info_.client_h = std::max<int>(1, rc.bottom - rc.top);
    info_.screen_x = pt.x;
    info_.screen_y = pt.y;
    info_.title = title;
    return true;
}

void Win32Controller::ToClientPoint(int x1080, int y1080, int& cx, int& cy) const noexcept {
    cx = (x1080 * std::max(1, info_.client_w)) / 1920;
    cy = (y1080 * std::max(1, info_.client_h)) / 1080;
}

bool Win32Controller::Capture1080p(ImageBuffer& out_frame) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    const int cw = info_.client_w;
    const int ch = info_.client_h;

    HDC hdc_win = GetDC(h);
    if (!hdc_win) return false;
    HDC hdc_src = CreateCompatibleDC(hdc_win);

    BITMAPINFO bmi_src{};
    bmi_src.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi_src.bmiHeader.biWidth = cw;
    bmi_src.bmiHeader.biHeight = -ch;
    bmi_src.bmiHeader.biPlanes = 1;
    bmi_src.bmiHeader.biBitCount = 32;
    bmi_src.bmiHeader.biCompression = BI_RGB;

    void* src_bits = nullptr;
    HBITMAP hbm_src = CreateDIBSection(hdc_win, &bmi_src, DIB_RGB_COLORS, &src_bits, nullptr, 0);
    if (!hbm_src || !src_bits) {
        if (hbm_src) DeleteObject(hbm_src);
        DeleteDC(hdc_src);
        ReleaseDC(h, hdc_win);
        return false;
    }

    HGDIOBJ old_src = SelectObject(hdc_src, hbm_src);
    BOOL ok = PrintWindow(h, hdc_src, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
    if (!ok) {
        ok = BitBlt(hdc_src, 0, 0, cw, ch, hdc_win, 0, 0, SRCCOPY);
    }

    out_frame = {};
    out_frame.width = 1920;
    out_frame.height = 1080;
    out_frame.bgra.resize(1920u * 1080u * 4u);

    const auto* sbytes = static_cast<const uint8_t*>(src_bits);
    if (cw == 1920 && ch == 1080) {
        std::copy(sbytes, sbytes + out_frame.bgra.size(), out_frame.bgra.begin());
    } else {
        for (int y = 0; y < 1080; ++y) {
            const int sy = (y * ch) / 1080;
            const uint8_t* srow = sbytes + static_cast<size_t>(sy) * cw * 4;
            uint8_t* drow = out_frame.bgra.data() + static_cast<size_t>(y) * 1920 * 4;
            for (int x = 0; x < 1920; ++x) {
                const int sx = (x * cw) / 1920;
                drow[x * 4 + 0] = srow[sx * 4 + 0];
                drow[x * 4 + 1] = srow[sx * 4 + 1];
                drow[x * 4 + 2] = srow[sx * 4 + 2];
                drow[x * 4 + 3] = 255;
            }
        }
    }

    VisionEngine::BgraToGray(out_frame.bgra.data(), 1920, 1080, 1920 * 4, out_frame.gray);

    SelectObject(hdc_src, old_src);
    DeleteObject(hbm_src);
    DeleteDC(hdc_src);
    ReleaseDC(h, hdc_win);
    return ok != FALSE;
}

bool Win32Controller::Click(int x1080, int y1080) {
    return LongPress(x1080, y1080, 35);
}

bool Win32Controller::LongPress(int x1080, int y1080, uint32_t duration_ms) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int cx = 0, cy = 0;
    ToClientPoint(x1080, y1080, cx, cy);

    if (backend_ == InputBackend::BackgroundMessage) {
        const LPARAM lp = MAKELPARAM(cx, cy);
        PostMessageW(h, WM_MOUSEMOVE, 0, lp);
        PostMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, lp);
        Sleep(duration_ms);
        PostMessageW(h, WM_LBUTTONUP, 0, lp);
        return true;
    }

    SetCursorPos(info_.screen_x + cx, info_.screen_y + cy);
    INPUT down{};
    down.type = INPUT_MOUSE;
    down.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    SendInput(1, &down, sizeof(INPUT));
    Sleep(duration_ms);
    INPUT up{};
    up.type = INPUT_MOUSE;
    up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(1, &up, sizeof(INPUT));
    return true;
}

bool Win32Controller::Swipe(int x0, int y0, int x1, int y1, uint32_t duration_ms) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    ToClientPoint(x0, y0, cx0, cy0);
    ToClientPoint(x1, y1, cx1, cy1);

    const int steps = std::max<int>(8, duration_ms / 16);
    const DWORD step_sleep = std::max<DWORD>(4, duration_ms / steps);

    if (backend_ == InputBackend::BackgroundMessage) {
        PostMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(cx0, cy0));
        for (int i = 1; i <= steps; ++i) {
            int ix = cx0 + ((cx1 - cx0) * i) / steps;
            int iy = cy0 + ((cy1 - cy0) * i) / steps;
            PostMessageW(h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(ix, iy));
            Sleep(step_sleep);
        }
        PostMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(cx1, cy1));
        return true;
    }

    SetCursorPos(info_.screen_x + cx0, info_.screen_y + cy0);
    INPUT down{};
    down.type = INPUT_MOUSE;
    down.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    SendInput(1, &down, sizeof(INPUT));
    for (int i = 1; i <= steps; ++i) {
        int ix = cx0 + ((cx1 - cx0) * i) / steps;
        int iy = cy0 + ((cy1 - cy0) * i) / steps;
        SetCursorPos(info_.screen_x + ix, info_.screen_y + iy);
        Sleep(step_sleep);
    }
    INPUT up{};
    up.type = INPUT_MOUSE;
    up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(1, &up, sizeof(INPUT));
    return true;
}

bool Win32Controller::PressKey(uint16_t vk_code, uint32_t hold_ms) {
    if (!IsAttached()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    if (backend_ == InputBackend::BackgroundMessage) {
        UINT scan = MapVirtualKeyW(vk_code, MAPVK_VK_TO_VSC);
        PostMessageW(h, WM_KEYDOWN, vk_code, (scan << 16) | 1u);
        Sleep(hold_ms);
        PostMessageW(h, WM_KEYUP, vk_code, (scan << 16) | 0xC0000001u);
        return true;
    }

    INPUT in[2]{};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = vk_code;
    SendInput(1, &in[0], sizeof(INPUT));
    Sleep(hold_ms);
    in[1].type = INPUT_KEYBOARD;
    in[1].ki.wVk = vk_code;
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &in[1], sizeof(INPUT));
    return true;
}

bool Win32Controller::InputTextUtf8(const std::string& text) {
    if (!IsAttached() || text.empty()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring wstr(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wstr.data(), wlen);
    for (wchar_t ch : wstr) {
        PostMessageW(h, WM_CHAR, static_cast<WPARAM>(ch), 1);
    }
    return true;
}

bool Win32Controller::IsEmergencyStopPressed() noexcept {
    return (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
}

} // namespace maaend_lite
