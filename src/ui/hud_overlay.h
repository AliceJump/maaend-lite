#pragma once

#include <cstdint>
#include <string>

namespace maaend_lite::ui {

class HudOverlayWindow {
public:
    HudOverlayWindow() = default;
    ~HudOverlayWindow();

    bool Create(void* hinstance);
    void Destroy();

    void SetVisible(bool visible);
    bool IsVisible() const noexcept { return visible_; }
    void ToggleVisible() { SetVisible(!visible_); }

    void UpdateStatus(bool running,
                      const std::string& task_label,
                      const std::string& node_name,
                      double match_ms,
                      bool companion_mode = false);
    bool RenderOffscreenPreviewPng(const wchar_t* out_png_path, float dpi = 120.0f);

private:
    void DrawPillContent(void* d2d_rt, void* dw_factory, float dip_w, float dip_h);
    void RenderLayeredPill();

    uintptr_t hwnd_ = 0;
    int px_w_ = 468;
    int px_h_ = 56;
    float dpi_ = 96.0f;
    bool visible_ = false;
    bool running_ = false;
    bool companion_mode_ = false;
    std::string task_label_ = "就绪 · 等待指令";
    std::string node_name_ = "READY";
    double match_ms_ = 0.28;
};

} // namespace maaend_lite::ui
