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

void ButtonMessagesForContact(int contact, UINT& msg_down, UINT& msg_up, WPARAM& mk_mask,
                              DWORD& ev_down, DWORD& ev_up) noexcept {
    if (contact == 1) {
        msg_down = WM_RBUTTONDOWN;
        msg_up = WM_RBUTTONUP;
        mk_mask = MK_RBUTTON;
        ev_down = MOUSEEVENTF_RIGHTDOWN;
        ev_up = MOUSEEVENTF_RIGHTUP;
    } else if (contact == 2) {
        msg_down = WM_MBUTTONDOWN;
        msg_up = WM_MBUTTONUP;
        mk_mask = MK_MBUTTON;
        ev_down = MOUSEEVENTF_MIDDLEDOWN;
        ev_up = MOUSEEVENTF_MIDDLEUP;
    } else {
        msg_down = WM_LBUTTONDOWN;
        msg_up = WM_LBUTTONUP;
        mk_mask = MK_LBUTTON;
        ev_down = MOUSEEVENTF_LEFTDOWN;
        ev_up = MOUSEEVENTF_LEFTUP;
    }
}

} // namespace

std::vector<GameWindowInfo> Win32Controller::EnumerateEndfieldWindows() {
    std::vector<GameWindowInfo> out;
    EnumWindows([](HWND hwnd, LPARAM lparam) -> BOOL {
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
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

bool Win32Controller::IsWindowOccluded() const noexcept {
    HWND h = reinterpret_cast<HWND>(hwnd_);
    if (!h || !IsWindow(h)) return true;
    if (IsIconic(h) || !IsWindowVisible(h)) return true;
    return false;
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

void Win32Controller::ToClientPoint(int x720, int y720, int& cx, int& cy) const noexcept {
    cx = (x720 * std::max(1, info_.client_w)) / kWorkWidth;
    cy = (y720 * std::max(1, info_.client_h)) / kWorkHeight;
}

bool Win32Controller::Capture720p(ImageBuffer& out_frame) {
    return CaptureFrame(out_frame, kWorkWidth, kWorkHeight);
}

bool Win32Controller::Capture1080p(ImageBuffer& out_frame) {
    return CaptureFrame(out_frame, 1920, 1080);
}

bool Win32Controller::CaptureFrame(ImageBuffer& out_frame, int target_w, int target_h) {
    if (!RefreshClientMetrics() || target_w <= 0 || target_h <= 0) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    const int cw = info_.client_w;
    const int ch = info_.client_h;
    if (cw <= 1 || ch <= 1) return false;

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
    BOOL ok = FALSE;
    if (backend_ == InputBackend::ForegroundSendInput) {
        ok = BitBlt(hdc_src, 0, 0, cw, ch, hdc_win, 0, 0, SRCCOPY);
    }
    if (!ok) {
        ok = PrintWindow(h, hdc_src, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
    }
    if (!ok) {
        ok = BitBlt(hdc_src, 0, 0, cw, ch, hdc_win, 0, 0, SRCCOPY);
    }

    VisionEngine::ResizeBgraBilinear(
        static_cast<const uint8_t*>(src_bits), cw, ch, cw * 4,
        target_w, target_h, out_frame);

    SelectObject(hdc_src, old_src);
    DeleteObject(hbm_src);
    DeleteDC(hdc_src);
    ReleaseDC(h, hdc_win);
    return ok != FALSE && !out_frame.Empty();
}

bool Win32Controller::Click(int x720, int y720) {
    return ClickContact(x720, y720, 0, 35, false);
}

bool Win32Controller::ClickContact(int x720, int y720, int contact, uint32_t hold_ms, bool only_hover) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int cx = 0, cy = 0;
    ToClientPoint(x720, y720, cx, cy);
    last_touch_cx_ = cx;
    last_touch_cy_ = cy;

    UINT msg_down = 0, msg_up = 0;
    WPARAM mk = 0;
    DWORD ev_down = 0, ev_up = 0;
    ButtonMessagesForContact(contact, msg_down, msg_up, mk, ev_down, ev_up);

    if (backend_ == InputBackend::BackgroundMessage) {
        const LPARAM lp = MAKELPARAM(cx, cy);
        PostMessageW(h, WM_MOUSEMOVE, 0, lp);
        if (!only_hover) {
            PostMessageW(h, msg_down, mk, lp);
            if (hold_ms > 0) Sleep(hold_ms);
            PostMessageW(h, msg_up, 0, lp);
        }
        return true;
    }

    SetCursorPos(info_.screen_x + cx, info_.screen_y + cy);
    if (!only_hover) {
        INPUT down{};
        down.type = INPUT_MOUSE;
        down.mi.dwFlags = ev_down;
        SendInput(1, &down, sizeof(INPUT));
        if (hold_ms > 0) Sleep(hold_ms);
        INPUT up{};
        up.type = INPUT_MOUSE;
        up.mi.dwFlags = ev_up;
        SendInput(1, &up, sizeof(INPUT));
    }
    return true;
}

bool Win32Controller::LongPress(int x720, int y720, uint32_t duration_ms, int contact) {
    return ClickContact(x720, y720, contact, duration_ms, false);
}

bool Win32Controller::Swipe(
    int x0, int y0, int x1, int y1,
    uint32_t duration_ms, uint32_t end_hold_ms, bool only_hover, int contact) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    ToClientPoint(x0, y0, cx0, cy0);
    ToClientPoint(x1, y1, cx1, cy1);
    last_touch_cx_ = cx1;
    last_touch_cy_ = cy1;

    UINT msg_down = 0, msg_up = 0;
    WPARAM mk = 0;
    DWORD ev_down = 0, ev_up = 0;
    ButtonMessagesForContact(contact, msg_down, msg_up, mk, ev_down, ev_up);

    const int steps = std::max<int>(8, duration_ms / 16);
    const DWORD step_sleep = std::max<DWORD>(4, duration_ms / steps);

    if (backend_ == InputBackend::BackgroundMessage) {
        PostMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(cx0, cy0));
        if (!only_hover) {
            PostMessageW(h, msg_down, mk, MAKELPARAM(cx0, cy0));
        }
        for (int i = 1; i <= steps; ++i) {
            int ix = cx0 + ((cx1 - cx0) * i) / steps;
            int iy = cy0 + ((cy1 - cy0) * i) / steps;
            PostMessageW(h, WM_MOUSEMOVE, only_hover ? 0 : mk, MAKELPARAM(ix, iy));
            Sleep(step_sleep);
        }
        if (end_hold_ms > 0) Sleep(end_hold_ms);
        if (!only_hover) {
            PostMessageW(h, msg_up, 0, MAKELPARAM(cx1, cy1));
        }
        return true;
    }

    SetCursorPos(info_.screen_x + cx0, info_.screen_y + cy0);
    if (!only_hover) {
        INPUT down{};
        down.type = INPUT_MOUSE;
        down.mi.dwFlags = ev_down;
        SendInput(1, &down, sizeof(INPUT));
    }
    for (int i = 1; i <= steps; ++i) {
        int ix = cx0 + ((cx1 - cx0) * i) / steps;
        int iy = cy0 + ((cy1 - cy0) * i) / steps;
        SetCursorPos(info_.screen_x + ix, info_.screen_y + iy);
        Sleep(step_sleep);
    }
    if (end_hold_ms > 0) Sleep(end_hold_ms);
    if (!only_hover) {
        INPUT up{};
        up.type = INPUT_MOUSE;
        up.mi.dwFlags = ev_up;
        SendInput(1, &up, sizeof(INPUT));
    }
    return true;
}

bool Win32Controller::TouchDown(int contact, int x720, int y720) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int cx = 0, cy = 0;
    ToClientPoint(x720, y720, cx, cy);
    last_touch_cx_ = cx;
    last_touch_cy_ = cy;

    UINT msg_down = 0, msg_up = 0;
    WPARAM mk = 0;
    DWORD ev_down = 0, ev_up = 0;
    ButtonMessagesForContact(contact, msg_down, msg_up, mk, ev_down, ev_up);

    if (backend_ == InputBackend::BackgroundMessage) {
        const LPARAM lp = MAKELPARAM(cx, cy);
        PostMessageW(h, WM_MOUSEMOVE, 0, lp);
        PostMessageW(h, msg_down, mk, lp);
        return true;
    }
    SetCursorPos(info_.screen_x + cx, info_.screen_y + cy);
    INPUT down{};
    down.type = INPUT_MOUSE;
    down.mi.dwFlags = ev_down;
    SendInput(1, &down, sizeof(INPUT));
    return true;
}

bool Win32Controller::TouchMove(int contact, int x720, int y720) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int cx = 0, cy = 0;
    ToClientPoint(x720, y720, cx, cy);
    last_touch_cx_ = cx;
    last_touch_cy_ = cy;

    UINT msg_down = 0, msg_up = 0;
    WPARAM mk = 0;
    DWORD ev_down = 0, ev_up = 0;
    ButtonMessagesForContact(contact, msg_down, msg_up, mk, ev_down, ev_up);

    if (backend_ == InputBackend::BackgroundMessage) {
        PostMessageW(h, WM_MOUSEMOVE, mk, MAKELPARAM(cx, cy));
        return true;
    }
    SetCursorPos(info_.screen_x + cx, info_.screen_y + cy);
    return true;
}

bool Win32Controller::TouchUp(int contact) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);

    UINT msg_down = 0, msg_up = 0;
    WPARAM mk = 0;
    DWORD ev_down = 0, ev_up = 0;
    ButtonMessagesForContact(contact, msg_down, msg_up, mk, ev_down, ev_up);

    if (backend_ == InputBackend::BackgroundMessage) {
        PostMessageW(h, msg_up, 0, MAKELPARAM(last_touch_cx_, last_touch_cy_));
        return true;
    }
    INPUT up{};
    up.type = INPUT_MOUSE;
    up.mi.dwFlags = ev_up;
    SendInput(1, &up, sizeof(INPUT));
    return true;
}

bool Win32Controller::Scroll(int x720, int y720, int dx, int dy) {
    if (!RefreshClientMetrics()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    int cx = 0, cy = 0;
    ToClientPoint(x720, y720, cx, cy);
    const int sx = info_.screen_x + cx;
    const int sy = info_.screen_y + cy;

    if (backend_ == InputBackend::BackgroundMessage) {
        PostMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(cx, cy));
        if (dy != 0) {
            PostMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<short>(dy)), MAKELPARAM(sx, sy));
        }
        if (dx != 0) {
            PostMessageW(h, WM_MOUSEHWHEEL, MAKEWPARAM(0, static_cast<short>(dx)), MAKELPARAM(sx, sy));
        }
        return true;
    }

    SetCursorPos(sx, sy);
    if (dy != 0) {
        INPUT wh{};
        wh.type = INPUT_MOUSE;
        wh.mi.dwFlags = MOUSEEVENTF_WHEEL;
        wh.mi.mouseData = static_cast<DWORD>(dy);
        SendInput(1, &wh, sizeof(INPUT));
    }
    if (dx != 0) {
        INPUT hwh{};
        hwh.type = INPUT_MOUSE;
        hwh.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        hwh.mi.mouseData = static_cast<DWORD>(dx);
        SendInput(1, &hwh, sizeof(INPUT));
    }
    return true;
}

bool Win32Controller::RelativeMove(int dx, int dy) {
    if (!RefreshClientMetrics()) return false;
    const int scaled_dx = (dx * std::max(1, info_.client_w)) / kWorkWidth;
    const int scaled_dy = (dy * std::max(1, info_.client_h)) / kWorkHeight;

    if (backend_ == InputBackend::BackgroundMessage) {
        HWND h = reinterpret_cast<HWND>(hwnd_);
        last_touch_cx_ = std::clamp(last_touch_cx_ + scaled_dx, 0, info_.client_w);
        last_touch_cy_ = std::clamp(last_touch_cy_ + scaled_dy, 0, info_.client_h);
        PostMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(last_touch_cx_, last_touch_cy_));
        return true;
    }

    INPUT mv{};
    mv.type = INPUT_MOUSE;
    mv.mi.dx = scaled_dx;
    mv.mi.dy = scaled_dy;
    mv.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &mv, sizeof(INPUT));
    return true;
}

bool Win32Controller::KeyDown(uint16_t vk_code) {
    if (!IsAttached()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    if (backend_ == InputBackend::BackgroundMessage) {
        UINT scan = MapVirtualKeyW(vk_code, MAPVK_VK_TO_VSC);
        PostMessageW(h, WM_KEYDOWN, vk_code, (scan << 16) | 1u);
        return true;
    }
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk_code;
    SendInput(1, &in, sizeof(INPUT));
    return true;
}

bool Win32Controller::KeyUp(uint16_t vk_code) {
    if (!IsAttached()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    if (backend_ == InputBackend::BackgroundMessage) {
        UINT scan = MapVirtualKeyW(vk_code, MAPVK_VK_TO_VSC);
        PostMessageW(h, WM_KEYUP, vk_code, (scan << 16) | 0xC0000001u);
        return true;
    }
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk_code;
    in.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(INPUT));
    return true;
}

bool Win32Controller::PressKey(uint16_t vk_code, uint32_t hold_ms) {
    if (!KeyDown(vk_code)) return false;
    if (hold_ms > 0) Sleep(hold_ms);
    return KeyUp(vk_code);
}

bool Win32Controller::ModifierClick(uint16_t mod_vk, int x720, int y720, uint32_t hold_ms) {
    if (!KeyDown(mod_vk)) return false;
    Sleep(35);
    const bool ok = ClickContact(x720, y720, 0, hold_ms, false);
    Sleep(35);
    KeyUp(mod_vk);
    return ok;
}

bool Win32Controller::ModifierSwipe(uint16_t mod_vk, int x0, int y0, int x1, int y1, uint32_t duration_ms) {
    if (!KeyDown(mod_vk)) return false;
    Sleep(35);
    const bool ok = Swipe(x0, y0, x1, y1, duration_ms, 0, false, 0);
    Sleep(35);
    KeyUp(mod_vk);
    return ok;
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

bool Win32Controller::CloseGameWindow() {
    if (!IsAttached()) return false;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    PostMessageW(h, WM_CLOSE, 0, 0);
    return true;
}

bool Win32Controller::IsEmergencyStopPressed() noexcept {
    return (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
}

} // namespace maaend_lite
