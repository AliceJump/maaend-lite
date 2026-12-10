#pragma once

#include "../algos/skland_zipline.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace maaend_lite::ui {

class ZiplineDialog {
public:
    using SyncCallback = std::function<void(size_t imported_count)>;

    explicit ZiplineDialog(const SklandZiplineClient& client);
    ~ZiplineDialog();

    void SetSyncCallback(SyncCallback cb) { on_synced_ = std::move(cb); }
    void Show(void* hinstance, uintptr_t parent_hwnd);
    void Close();

    void LoadSampleForPreview();
    bool RenderOffscreenPreviewPng(const wchar_t* out_png_path, int dip_w = 700, int dip_h = 460, float dpi = 120.0f);

private:
    static intptr_t __stdcall StaticWndProc(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp);
    intptr_t HandleMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp);

    bool EnsureFactories();
    void DrawToTarget(void* d2d_rt, float width, float height);
    void Render();
    void ImportFromClipboard();
    void ImportSampleMarkers();
    void SyncWithClipboardToken();

    const SklandZiplineClient& client_;
    SyncCallback on_synced_;
    uintptr_t hwnd_ = 0;
    void* d2d_factory_ = nullptr;
    void* dwrite_factory_ = nullptr;
    void* render_target_ = nullptr;

    int hover_btn_ = -1;
    float scroll_y_ = 0.0f;
    float max_scroll_y_ = 0.0f;
    float btn_rects_[3][4]{};
    std::string status_line_ = "就绪：支持直接粘贴森空岛标点 JSON，或粘贴 Cred 令牌由 WinHTTP 原生拉取（零 WebView2）";
    std::vector<ZiplineNode> imported_nodes_;
};

} // namespace maaend_lite::ui
