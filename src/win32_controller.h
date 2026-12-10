#pragma once

#include "vision_avx2.h"
#include <cstdint>
#include <string>
#include <vector>

namespace maaend_lite {

struct GameWindowInfo {
    uintptr_t hwnd = 0;
    uint32_t pid = 0;
    int client_w = 0;
    int client_h = 0;
    int screen_x = 0;
    int screen_y = 0;
    std::wstring title;
};

enum class InputBackend : uint8_t {
    BackgroundMessage = 0,
    ForegroundSendInput = 1
};

// MaaFramework v5 standard coordinate system for MaaEnd is 1280x720.
class Win32Controller {
public:
    static constexpr int kWorkWidth  = 1280;
    static constexpr int kWorkHeight = 720;

    static std::vector<GameWindowInfo> EnumerateEndfieldWindows();

    bool Attach(uintptr_t hwnd, InputBackend backend = InputBackend::BackgroundMessage);
    bool AutoAttach(InputBackend backend = InputBackend::BackgroundMessage);
    void Detach() noexcept { hwnd_ = 0; info_ = {}; }

    bool IsAttached() const noexcept;
    bool IsWindowOccluded() const noexcept;
    const GameWindowInfo& Info() const noexcept { return info_; }
    InputBackend Backend() const noexcept { return backend_; }
    void SetBackend(InputBackend b) noexcept { backend_ = b; }

    // Captures and bilinearly normalizes the client area into MaaFramework v5 canonical 1280x720.
    bool Capture720p(ImageBuffer& out_frame);
    bool Capture1080p(ImageBuffer& out_frame);
    bool CaptureFrame(ImageBuffer& out_frame, int target_w, int target_h);

    // Coordinates are in 1280x720 canonical space; contact: 0=Left, 1=Right, 2=Middle.
    bool Click(int x720, int y720);
    bool ClickContact(int x720, int y720, int contact = 0, uint32_t hold_ms = 35, bool only_hover = false);
    bool LongPress(int x720, int y720, uint32_t duration_ms, int contact = 0);
    bool Swipe(int x0, int y0, int x1, int y1, uint32_t duration_ms,
               uint32_t end_hold_ms = 0, bool only_hover = false, int contact = 0);

    bool TouchDown(int contact, int x720, int y720);
    bool TouchMove(int contact, int x720, int y720);
    bool TouchUp(int contact);

    bool Scroll(int x720, int y720, int dx, int dy);
    bool RelativeMove(int dx, int dy);

    bool KeyDown(uint16_t vk_code);
    bool KeyUp(uint16_t vk_code);
    bool PressKey(uint16_t vk_code, uint32_t hold_ms = 40);
    bool ModifierClick(uint16_t mod_vk, int x720, int y720, uint32_t hold_ms = 40);
    bool ModifierSwipe(uint16_t mod_vk, int x0, int y0, int x1, int y1, uint32_t duration_ms);
    bool InputTextUtf8(const std::string& text);
    bool CloseGameWindow();

    static bool IsEmergencyStopPressed() noexcept;

private:
    bool RefreshClientMetrics();
    void ToClientPoint(int x720, int y720, int& cx, int& cy) const noexcept;

    uintptr_t hwnd_ = 0;
    GameWindowInfo info_{};
    InputBackend backend_ = InputBackend::BackgroundMessage;
    int last_touch_cx_ = 640;
    int last_touch_cy_ = 360;
};

} // namespace maaend_lite
