#include "hud_overlay.h"
#include "ui_theme.h"
#include "../vision_avx2.h"

#include <wincodec.h>
#include <wrl/client.h>
#include <cstdio>
#include <vector>

namespace maaend_lite::ui {

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kHudClass[] = L"MaaEndLiteHudOverlay";
constexpr float kHudDipW = 468.0f;
constexpr float kHudDipH = 56.0f;

LRESULT CALLBACK HudWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

HudOverlayWindow::~HudOverlayWindow() {
    Destroy();
}

bool HudOverlayWindow::Create(void* hinstance) {
    if (hwnd_) return true;
    HINSTANCE hinst = static_cast<HINSTANCE>(hinstance);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HudWndProc;
    wc.hInstance = hinst;
    wc.lpszClassName = kHudClass;
    RegisterClassExW(&wc);

    const UINT sys_dpi = GetDpiForSystem();
    dpi_ = static_cast<float>(sys_dpi > 0 ? sys_dpi : 96u);
    px_w_ = MulDiv(static_cast<int>(kHudDipW), static_cast<int>(dpi_), 96);
    px_h_ = MulDiv(static_cast<int>(kHudDipH), static_cast<int>(dpi_), 96);

    const int screen_w = GetSystemMetrics(SM_CXSCREEN);
    const int pos_x = (screen_w - px_w_) / 2;
    const int pos_y = MulDiv(20, static_cast<int>(dpi_), 96);

    HWND h = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kHudClass, L"MaaEnd-Lite HUD", WS_POPUP,
        pos_x, pos_y, px_w_, px_h_,
        nullptr, nullptr, hinst, nullptr);
    if (!h) return false;
    hwnd_ = reinterpret_cast<uintptr_t>(h);
    RenderLayeredPill();
    return true;
}

void HudOverlayWindow::Destroy() {
    if (hwnd_) {
        DestroyWindow(reinterpret_cast<HWND>(hwnd_));
        hwnd_ = 0;
    }
    visible_ = false;
}

void HudOverlayWindow::SetVisible(bool visible) {
    if (!hwnd_) return;
    visible_ = visible;
    HWND h = reinterpret_cast<HWND>(hwnd_);
    if (visible) {
        RenderLayeredPill();
        ShowWindow(h, SW_SHOWNOACTIVATE);
    } else {
        ShowWindow(h, SW_HIDE);
    }
}

void HudOverlayWindow::UpdateStatus(bool running,
                                    const std::string& task_label,
                                    const std::string& node_name,
                                    double match_ms,
                                    bool companion_mode) {
    running_ = running;
    task_label_ = task_label;
    node_name_ = node_name;
    match_ms_ = match_ms;
    companion_mode_ = companion_mode;
    if (visible_ && hwnd_) {
        RenderLayeredPill();
    }
}

void HudOverlayWindow::DrawPillContent(void* d2d_rt, void* dw_factory, float dip_w, float dip_h) {
    auto* rt = static_cast<ID2D1RenderTarget*>(d2d_rt);
    auto* dw = static_cast<IDWriteFactory*>(dw_factory);

    ComPtr<ID2D1SolidColorBrush> br_bg, br_border, br_dot, br_text, br_sub, br_badge_bg, br_amber, br_cyan;
    rt->CreateSolidColorBrush(Rgba(palette::kBgHeader, 0.93f), &br_bg);
    rt->CreateSolidColorBrush(Rgba(companion_mode_ ? palette::kStatusCyan : (running_ ? palette::kAccentAmber : palette::kBorderStrong), 0.90f), &br_border);
    rt->CreateSolidColorBrush(Rgba(running_ ? palette::kStatusGreen : (companion_mode_ ? palette::kStatusCyan : palette::kAccentAmber), 1.0f), &br_dot);
    rt->CreateSolidColorBrush(Rgba(palette::kTextPrimary, 0.98f), &br_text);
    rt->CreateSolidColorBrush(Rgba(palette::kTextSecondary, 0.92f), &br_sub);
    rt->CreateSolidColorBrush(Rgba(companion_mode_ ? palette::kStatusCyan : palette::kAccentAmber, 0.16f), &br_badge_bg);
    rt->CreateSolidColorBrush(Rgba(palette::kAccentAmber, 0.98f), &br_amber);
    rt->CreateSolidColorBrush(Rgba(palette::kStatusCyan, 0.98f), &br_cyan);

    auto tf_main = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.8f, true);
    auto tf_sub  = MakeTextFormat(dw, L"Consolas", DWRITE_FONT_WEIGHT_NORMAL, 10.8f, true, L"en-US");
    auto tf_tag  = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 10.2f, true);

    D2D1_ROUNDED_RECT pill{D2D1::RectF(1.5f, 1.5f, dip_w - 1.5f, dip_h - 1.5f), 12.0f, 12.0f};
    rt->FillRoundedRectangle(pill, br_bg.Get());
    rt->DrawRoundedRectangle(pill, br_border.Get(), 1.2f);

    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(20.0f, dip_h * 0.5f), 5.0f, 5.0f), br_dot.Get());

    const std::wstring right_tag = companion_mode_ ? L"开荒伴随 · F8拼图 F9气球 F10停" : L"托管队列 · F10 急停";
    const auto tag_ext = MeasureTextExtent(dw, tf_tag.Get(), right_tag, 240.0f);
    const float tag_w = tag_ext.width + 14.0f;
    const D2D1_RECT_F tag_rc = D2D1::RectF(dip_w - 12.0f - tag_w, 8.5f, dip_w - 12.0f, 26.5f);
    rt->FillRoundedRectangle(D2D1::RoundedRect(tag_rc, 5.0f, 5.0f), br_badge_bg.Get());
    if (tf_tag) {
        tf_tag->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tf_tag->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DrawTextClipped(rt, right_tag, tf_tag.Get(), tag_rc, companion_mode_ ? br_cyan.Get() : br_amber.Get());
    }

    std::wstring line1 = Utf8ToWide(CleanRichText(task_label_, true));
    char sub_buf[180]{};
    std::snprintf(sub_buf, sizeof(sub_buf), "NODE: %s  ·  AVX2 %.2f ms", node_name_.c_str(), match_ms_);
    std::wstring line2 = Utf8ToWide(sub_buf);

    DrawTextClipped(rt, line1, tf_main.Get(), D2D1::RectF(34.0f, 8.0f, tag_rc.left - 8.0f, 27.5f), br_text.Get());
    DrawTextClipped(rt, line2, tf_sub.Get(), D2D1::RectF(34.0f, 30.0f, dip_w - 14.0f, 48.0f), br_sub.Get());
}

void HudOverlayWindow::RenderLayeredPill() {
    HWND h = reinterpret_cast<HWND>(hwnd_);
    if (!h) return;

    ComPtr<ID2D1Factory> d2d;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d)))) return;
    ComPtr<IDWriteFactory> dw;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return;

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi_, dpi_);

    ComPtr<ID2D1DCRenderTarget> rt;
    if (FAILED(d2d->CreateDCRenderTarget(&props, &rt))) return;

    HDC hdc_screen = GetDC(nullptr);
    HDC hdc_mem = CreateCompatibleDC(hdc_screen);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = px_w_;
    bmi.bmiHeader.biHeight = -px_h_;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(hdc_screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hbm) {
        DeleteDC(hdc_mem);
        ReleaseDC(nullptr, hdc_screen);
        return;
    }
    HGDIOBJ old_bm = SelectObject(hdc_mem, hbm);

    RECT rc{0, 0, px_w_, px_h_};
    if (SUCCEEDED(rt->BindDC(hdc_mem, &rc))) {
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0, 0, 0.0f));
        DrawPillContent(rt.Get(), dw.Get(), kHudDipW, kHudDipH);
        rt->EndDraw();

        POINT pt_src{0, 0};
        SIZE sz_wnd{px_w_, px_h_};
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(h, hdc_screen, nullptr, &sz_wnd, hdc_mem, &pt_src, 0, &bf, ULW_ALPHA);
    }

    SelectObject(hdc_mem, old_bm);
    DeleteObject(hbm);
    DeleteDC(hdc_mem);
    ReleaseDC(nullptr, hdc_screen);
}

bool HudOverlayWindow::RenderOffscreenPreviewPng(const wchar_t* out_png_path, float dpi) {
    ComPtr<ID2D1Factory> d2d;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d)))) return false;
    ComPtr<IDWriteFactory> dw;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }

    const int pw = static_cast<int>(std::lround(kHudDipW * dpi / 96.0f));
    const int ph = static_cast<int>(std::lround(kHudDipH * dpi / 96.0f));

    ComPtr<IWICBitmap> bmp;
    if (FAILED(wic->CreateBitmap(static_cast<UINT>(pw), static_cast<UINT>(ph),
                                 GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &bmp))) {
        return false;
    }

    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(d2d->CreateWicBitmapRenderTarget(bmp.Get(), rtp, &rt))) return false;

    rt->BeginDraw();
    rt->Clear(Rgba(palette::kBgCanvas, 1.0f));
    DrawPillContent(rt.Get(), dw.Get(), kHudDipW, kHudDipH);
    if (FAILED(rt->EndDraw())) return false;

    std::vector<uint8_t> pixels(static_cast<size_t>(pw) * ph * 4);
    WICRect lock_rc{0, 0, pw, ph};
    if (FAILED(bmp->CopyPixels(&lock_rc, static_cast<UINT>(pw * 4),
                               static_cast<UINT>(pixels.size()), pixels.data()))) {
        return false;
    }
    return VisionEngine::SaveBgraToPng(out_png_path, pixels.data(), pw, ph, pw * 4);
}

} // namespace maaend_lite::ui
