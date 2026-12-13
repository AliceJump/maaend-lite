#include "zipline_dialog.h"
#include "ui_theme.h"
#include "../vision_avx2.h"

#include <dwmapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>

namespace maaend_lite::ui {

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kZiplineWndClass[] = L"MaaEndLiteZiplineDlg";

std::string ReadClipboardUtf8(HWND owner) {
    if (!OpenClipboard(owner)) return {};
    std::string out;
    HANDLE h_data = GetClipboardData(CF_UNICODETEXT);
    if (h_data) {
        const wchar_t* wptr = static_cast<const wchar_t*>(GlobalLock(h_data));
        if (wptr) {
            out = WideToUtf8(wptr);
            GlobalUnlock(h_data);
        }
    }
    CloseClipboard();
    return out;
}

} // namespace

ZiplineDialog::ZiplineDialog(const SklandZiplineClient& client) : client_(client) {}

ZiplineDialog::~ZiplineDialog() {
    Close();
    if (dwrite_factory_) {
        static_cast<IDWriteFactory*>(dwrite_factory_)->Release();
        dwrite_factory_ = nullptr;
    }
    if (d2d_factory_) {
        static_cast<ID2D1Factory*>(d2d_factory_)->Release();
        d2d_factory_ = nullptr;
    }
}

bool ZiplineDialog::EnsureFactories() {
    if (!d2d_factory_) {
        ID2D1Factory* f = nullptr;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &f))) return false;
        d2d_factory_ = f;
    }
    if (!dwrite_factory_) {
        IDWriteFactory* dw = nullptr;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(&dw)))) return false;
        dwrite_factory_ = dw;
    }
    return true;
}

void ZiplineDialog::Show(void* hinstance, uintptr_t parent_hwnd) {
    if (hwnd_ && IsWindow(reinterpret_cast<HWND>(hwnd_))) {
        ShowWindow(reinterpret_cast<HWND>(hwnd_), SW_SHOWNORMAL);
        SetForegroundWindow(reinterpret_cast<HWND>(hwnd_));
        return;
    }
    if (!EnsureFactories()) return;

    HINSTANCE hinst = static_cast<HINSTANCE>(hinstance);
    HICON hIconLg = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    HICON hIconSm = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = reinterpret_cast<WNDPROC>(StaticWndProc);
    wc.hInstance = hinst;
    wc.hIcon = hIconLg ? hIconLg : LoadIconW(hinst, MAKEINTRESOURCEW(1));
    wc.hIconSm = hIconSm ? hIconSm : wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kZiplineWndClass;
    RegisterClassExW(&wc);

    const UINT dpi = parent_hwnd ? GetDpiForWindow(reinterpret_cast<HWND>(parent_hwnd)) : GetDpiForSystem();
    const int w = MulDiv(700, static_cast<int>(dpi), 96);
    const int h = MulDiv(460, static_cast<int>(dpi), 96);

    int pos_x = CW_USEDEFAULT;
    int pos_y = CW_USEDEFAULT;
    if (parent_hwnd) {
        RECT prc{};
        if (GetWindowRect(reinterpret_cast<HWND>(parent_hwnd), &prc)) {
            pos_x = prc.left + ((prc.right - prc.left) - w) / 2;
            pos_y = prc.top + ((prc.bottom - prc.top) - h) / 2;
        }
    }

    HWND wnd = CreateWindowExW(
        0, kZiplineWndClass, L"森空岛滑索坐标同步器 (WinHTTP 原生 · 零 WebView2)",
        WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX,
        pos_x, pos_y, w, h,
        reinterpret_cast<HWND>(parent_hwnd), nullptr, hinst, this);
    if (!wnd) return;
    if (wc.hIcon) SendMessageW(wnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    if (wc.hIconSm) SendMessageW(wnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));

    BOOL dark = TRUE;
    DwmSetWindowAttribute(wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));

    hwnd_ = reinterpret_cast<uintptr_t>(wnd);
    ShowWindow(wnd, SW_SHOWNORMAL);
    UpdateWindow(wnd);
}

void ZiplineDialog::Close() {
    if (render_target_) {
        static_cast<ID2D1HwndRenderTarget*>(render_target_)->Release();
        render_target_ = nullptr;
    }
    if (hwnd_) {
        HWND w = reinterpret_cast<HWND>(hwnd_);
        hwnd_ = 0;
        if (IsWindow(w)) DestroyWindow(w);
    }
}

intptr_t __stdcall ZiplineDialog::StaticWndProc(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
    HWND w = static_cast<HWND>(hwnd);
    ZiplineDialog* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<ZiplineDialog*>(cs->lpCreateParams);
        SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ZiplineDialog*>(GetWindowLongPtrW(w, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(w, msg, wp, lp);
}

intptr_t ZiplineDialog::HandleMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
    HWND w = static_cast<HWND>(hwnd);
    switch (msg) {
        case WM_GETMINMAXINFO: {
            const UINT dpi = GetDpiForWindow(w);
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = MulDiv(620, static_cast<int>(dpi), 96);
            mmi->ptMinTrackSize.y = MulDiv(380, static_cast<int>(dpi), 96);
            return 0;
        }
        case WM_SIZE: {
            if (render_target_) {
                auto* rt = static_cast<ID2D1HwndRenderTarget*>(render_target_);
                rt->Resize(D2D1::SizeU(std::max<UINT>(1, LOWORD(lp)), std::max<UINT>(1, HIWORD(lp))));
            }
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_DPICHANGED: {
            if (render_target_) {
                auto* rt = static_cast<ID2D1HwndRenderTarget*>(render_target_);
                const UINT dpi = HIWORD(wp);
                rt->SetDpi(static_cast<FLOAT>(dpi), static_cast<FLOAT>(dpi));
            }
            auto* prc = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(w, nullptr, prc->left, prc->top,
                         prc->right - prc->left, prc->bottom - prc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(w, &ps);
            Render();
            EndPaint(w, &ps);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            scroll_y_ = std::clamp(scroll_y_ - (delta / 120.0f) * 48.0f, 0.0f, max_scroll_y_);
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dpi = static_cast<float>(GetDpiForWindow(w));
            const float mx = GET_X_LPARAM(lp) * 96.0f / dpi;
            const float my = GET_Y_LPARAM(lp) * 96.0f / dpi;
            int nh = -1;
            for (int i = 0; i < 3; ++i) {
                D2D1_RECT_F r = D2D1::RectF(btn_rects_[i][0], btn_rects_[i][1], btn_rects_[i][2], btn_rects_[i][3]);
                if (PointInRect(mx, my, r)) { nh = i; break; }
            }
            if (nh != hover_btn_) {
                hover_btn_ = nh;
                InvalidateRect(w, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dpi = static_cast<float>(GetDpiForWindow(w));
            const float mx = GET_X_LPARAM(lp) * 96.0f / dpi;
            const float my = GET_Y_LPARAM(lp) * 96.0f / dpi;
            for (int i = 0; i < 3; ++i) {
                D2D1_RECT_F r = D2D1::RectF(btn_rects_[i][0], btn_rects_[i][1], btn_rects_[i][2], btn_rects_[i][3]);
                if (!PointInRect(mx, my, r)) continue;
                if (i == 0) ImportFromClipboard();
                else if (i == 1) SyncWithClipboardToken();
                else ImportSampleMarkers();
                scroll_y_ = 0.0f;
                InvalidateRect(w, nullptr, FALSE);
                break;
            }
            return 0;
        }
        case WM_CLOSE: {
            if (render_target_) {
                static_cast<ID2D1HwndRenderTarget*>(render_target_)->Release();
                render_target_ = nullptr;
            }
            DestroyWindow(w);
            hwnd_ = 0;
            return 0;
        }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void ZiplineDialog::ImportFromClipboard() {
    std::string clip = ReadClipboardUtf8(reinterpret_cast<HWND>(hwnd_));
    auto r = client_.ParseMarkerPayload(clip);
    status_line_ = r.status_message;
    if (r.ok) {
        imported_nodes_ = std::move(r.nodes);
        if (on_synced_) on_synced_(imported_nodes_.size());
    }
}

void ZiplineDialog::SyncWithClipboardToken() {
    std::string token = ReadClipboardUtf8(reinterpret_cast<HWND>(hwnd_));
    while (!token.empty() && (token.back() == '\r' || token.back() == '\n' || token.back() == ' ')) token.pop_back();
    auto r = client_.FetchFromSklandWinHttp(token);
    status_line_ = r.status_message;
    if (r.ok) {
        imported_nodes_ = std::move(r.nodes);
        if (on_synced_) on_synced_(imported_nodes_.size());
    }
}

void ZiplineDialog::ImportSampleMarkers() {
    static constexpr const char* kSample = R"([
        {"id":"zl_hub_01","name":"四号谷地·枢纽北塔滑索","mapId":"valley_04","x":412.5,"y":288.0,"z":42.2},
        {"id":"zl_mine_02","name":"源石矿脉·东侧高架滑索","mapId":"valley_04","x":618.0,"y":504.5,"z":58.6},
        {"id":"zl_port_03","name":"武陵外港·货运索道中继","mapId":"wuling_01","x":890.2,"y":332.8,"z":31.0},
        {"id":"zl_ridge_04","name":"断崖观测站·速降滑索","mapId":"valley_04","x":524.0,"y":712.0,"z":77.4}
    ])";
    auto r = client_.ParseMarkerPayload(kSample);
    status_line_ = r.status_message + "（示例数据演示已加载）";
    if (r.ok) {
        imported_nodes_ = std::move(r.nodes);
        if (on_synced_) on_synced_(imported_nodes_.size());
    }
}

void ZiplineDialog::LoadSampleForPreview() {
    ImportSampleMarkers();
}

void ZiplineDialog::DrawToTarget(void* d2d_rt, float width, float height) {
    auto* rt = static_cast<ID2D1RenderTarget*>(d2d_rt);
    auto* dw = static_cast<IDWriteFactory*>(dwrite_factory_);

    ComPtr<ID2D1SolidColorBrush> br_bg, br_hdr, br_card, br_row_alt, br_hover, br_amber, br_amber_dim, br_border, br_txt, br_sub, br_muted, br_dark;
    rt->CreateSolidColorBrush(Rgba(palette::kBgCanvas), &br_bg);
    rt->CreateSolidColorBrush(Rgba(palette::kBgHeader), &br_hdr);
    rt->CreateSolidColorBrush(Rgba(palette::kBgCard), &br_card);
    rt->CreateSolidColorBrush(Rgba(palette::kBgCardSubtle), &br_row_alt);
    rt->CreateSolidColorBrush(Rgba(palette::kBgCardHover), &br_hover);
    rt->CreateSolidColorBrush(Rgba(palette::kAccentAmber), &br_amber);
    rt->CreateSolidColorBrush(Rgba(palette::kAccentAmber, 0.15f), &br_amber_dim);
    rt->CreateSolidColorBrush(Rgba(palette::kBorderSubtle), &br_border);
    rt->CreateSolidColorBrush(Rgba(palette::kTextPrimary), &br_txt);
    rt->CreateSolidColorBrush(Rgba(palette::kTextSecondary), &br_sub);
    rt->CreateSolidColorBrush(Rgba(palette::kTextMuted), &br_muted);
    rt->CreateSolidColorBrush(Rgba(0x0B0D11), &br_dark);

    auto tf_h1       = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_BOLD, 15.5f, true);
    auto tf_btn      = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.5f, true);
    auto tf_body     = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL, 12.0f, true);
    auto tf_body_wrp = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL, 12.0f, false);
    auto tf_mono     = MakeTextFormat(dw, L"Consolas", DWRITE_FONT_WEIGHT_NORMAL, 12.0f, true, L"en-US");

    rt->Clear(Rgba(palette::kBgCanvas));

    rt->FillRectangle(D2D1::RectF(0, 0, width, 68.0f), br_hdr.Get());
    rt->DrawLine(D2D1::Point2F(0, 68.0f), D2D1::Point2F(width, 68.0f), br_border.Get(), 1.0f);
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(20, 16, 24, 52), 2.0f, 2.0f), br_amber.Get());

    DrawTextClipped(rt, L"森空岛 / SKPort 滑索坐标原生同步", tf_h1.Get(),
                    D2D1::RectF(34, 13, width - 20, 36), br_txt.Get());

    char sub_info[256]{};
    std::snprintf(sub_info, sizeof(sub_info),
                  "已从 maaend.pak 零拷贝载入底图基准锚点 %zu 处  ·  零 WebView2 运行时依赖",
                  client_.AnchorCount());
    DrawTextClipped(rt, Utf8ToWide(sub_info), tf_body.Get(),
                    D2D1::RectF(34, 39, width - 20, 58), br_sub.Get());

    const float pad_x = 20.0f;
    const float gap = 10.0f;
    const float btn_w = (width - pad_x * 2.0f - gap * 2.0f) / 3.0f;
    const wchar_t* labels[3] = {
        L"粘贴剪贴板标点 JSON",
        L"用剪贴板 Cred 直连拉取",
        L"载入示例滑索点位校验",
    };

    if (tf_btn) {
        tf_btn->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tf_btn->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    for (int i = 0; i < 3; ++i) {
        const float x0 = pad_x + i * (btn_w + gap);
        const D2D1_RECT_F r = D2D1::RectF(x0, 82.0f, x0 + btn_w, 118.0f);
        btn_rects_[i][0] = r.left; btn_rects_[i][1] = r.top;
        btn_rects_[i][2] = r.right; btn_rects_[i][3] = r.bottom;

        D2D1_ROUNDED_RECT rr{r, 6.0f, 6.0f};
        if (i == 0) {
            rt->FillRoundedRectangle(rr, br_amber.Get());
            DrawTextClipped(rt, labels[i], tf_btn.Get(), r, br_dark.Get());
        } else {
            rt->FillRoundedRectangle(rr, (hover_btn_ == i) ? br_hover.Get() : br_card.Get());
            rt->DrawRoundedRectangle(rr, br_border.Get(), 1.0f);
            DrawTextClipped(rt, labels[i], tf_btn.Get(), r, br_txt.Get());
        }
    }

    std::wstring wstatus = Utf8ToWide(CleanRichText(status_line_, false));
    const D2D1_RECT_F st_box = D2D1::RectF(pad_x, 128.0f, width - pad_x, 166.0f);
    rt->FillRoundedRectangle(D2D1::RoundedRect(st_box, 6.0f, 6.0f), br_amber_dim.Get());
    DrawTextClipped(rt, wstatus, tf_body_wrp.Get(),
                    D2D1::RectF(st_box.left + 12.0f, st_box.top + 6.0f, st_box.right - 12.0f, st_box.bottom - 4.0f),
                    br_amber.Get());

    const D2D1_RECT_F list_box = D2D1::RectF(pad_x, 176.0f, width - pad_x, height - 18.0f);
    rt->FillRoundedRectangle(D2D1::RoundedRect(list_box, 8.0f, 8.0f), br_card.Get());
    rt->DrawRoundedRectangle(D2D1::RoundedRect(list_box, 8.0f, 8.0f), br_border.Get(), 1.0f);

    DrawTextClipped(rt, L"点位名称 / 所属区域", tf_body.Get(),
                    D2D1::RectF(list_box.left + 16.0f, list_box.top + 8.0f, list_box.right - 250.0f, list_box.top + 28.0f),
                    br_muted.Get());
    DrawTextClipped(rt, L"三维世界坐标 (X / Y / Z)", tf_body.Get(),
                    D2D1::RectF(list_box.right - 242.0f, list_box.top + 8.0f, list_box.right - 16.0f, list_box.top + 28.0f),
                    br_muted.Get());
    rt->DrawLine(D2D1::Point2F(list_box.left + 1.0f, list_box.top + 32.0f),
                 D2D1::Point2F(list_box.right - 1.0f, list_box.top + 32.0f), br_border.Get(), 1.0f);

    const D2D1_RECT_F rows_clip = D2D1::RectF(list_box.left + 2.0f, list_box.top + 34.0f,
                                              list_box.right - 2.0f, list_box.bottom - 2.0f);
    const float row_h = 32.0f;
    const float content_h = static_cast<float>(imported_nodes_.size()) * row_h;
    max_scroll_y_ = std::max(0.0f, content_h - (rows_clip.bottom - rows_clip.top));
    scroll_y_ = std::clamp(scroll_y_, 0.0f, max_scroll_y_);

    rt->PushAxisAlignedClip(rows_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (imported_nodes_.empty()) {
        std::wstring hint = L"暂无已导入的自定义滑索标点。\n点击上方「载入示例滑索点位校验」，或复制森空岛导出的标点 JSON 后点击导入即可实时注入局部体素烘焙核。";
        DrawTextClipped(rt, hint, tf_body_wrp.Get(),
                        D2D1::RectF(rows_clip.left + 16.0f, rows_clip.top + 14.0f, rows_clip.right - 16.0f, rows_clip.bottom - 10.0f),
                        br_sub.Get());
    } else {
        float y = rows_clip.top - scroll_y_;
        for (size_t i = 0; i < imported_nodes_.size(); ++i) {
            const D2D1_RECT_F rrc = D2D1::RectF(rows_clip.left + 4.0f, y, rows_clip.right - 8.0f, y + row_h);
            y += row_h;
            if (rrc.bottom < rows_clip.top || rrc.top > rows_clip.bottom) continue;
            if (i % 2 == 1) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(rrc, 4.0f, 4.0f), br_row_alt.Get());
            }
            const auto& n = imported_nodes_[i];
            std::wstring wname = Utf8ToWide(n.name + "  [" + n.region_id + "]");
            DrawTextClipped(rt, wname, tf_body.Get(),
                            D2D1::RectF(rrc.left + 12.0f, rrc.top + 6.0f, rrc.right - 246.0f, rrc.bottom - 4.0f),
                            br_txt.Get());

            char cbuf[96]{};
            std::snprintf(cbuf, sizeof(cbuf), "X:%6.1f  Y:%6.1f  Z:%5.1f", n.x, n.y, n.z);
            DrawTextClipped(rt, Utf8ToWide(cbuf), tf_mono.Get(),
                            D2D1::RectF(rrc.right - 238.0f, rrc.top + 7.0f, rrc.right - 10.0f, rrc.bottom - 4.0f),
                            br_sub.Get());
        }
    }
    rt->PopAxisAlignedClip();
}

void ZiplineDialog::Render() {
    HWND w = reinterpret_cast<HWND>(hwnd_);
    if (!w || !EnsureFactories()) return;

    RECT rc{};
    GetClientRect(w, &rc);
    const UINT dpi = GetDpiForWindow(w);
    auto* factory = static_cast<ID2D1Factory*>(d2d_factory_);
    auto* rt = static_cast<ID2D1HwndRenderTarget*>(render_target_);

    if (!rt) {
        D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties();
        rtp.dpiX = static_cast<float>(dpi);
        rtp.dpiY = static_cast<float>(dpi);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hrtp = D2D1::HwndRenderTargetProperties(
            w, D2D1::SizeU(std::max<LONG>(1, rc.right - rc.left), std::max<LONG>(1, rc.bottom - rc.top)));
        if (FAILED(factory->CreateHwndRenderTarget(rtp, hrtp, &rt))) return;
        render_target_ = rt;
    }

    const float dip_w = (rc.right - rc.left) * 96.0f / static_cast<float>(dpi);
    const float dip_h = (rc.bottom - rc.top) * 96.0f / static_cast<float>(dpi);

    rt->BeginDraw();
    DrawToTarget(rt, dip_w, dip_h);
    if (rt->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        rt->Release();
        render_target_ = nullptr;
    }
}

bool ZiplineDialog::RenderOffscreenPreviewPng(const wchar_t* out_png_path, int dip_w, int dip_h, float dpi) {
    if (!EnsureFactories() || dip_w <= 0 || dip_h <= 0) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }

    const int pw = static_cast<int>(std::lround(dip_w * dpi / 96.0f));
    const int ph = static_cast<int>(std::lround(dip_h * dpi / 96.0f));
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
    auto* factory = static_cast<ID2D1Factory*>(d2d_factory_);
    if (FAILED(factory->CreateWicBitmapRenderTarget(bmp.Get(), rtp, &rt))) return false;

    rt->BeginDraw();
    DrawToTarget(rt.Get(), static_cast<float>(dip_w), static_cast<float>(dip_h));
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
