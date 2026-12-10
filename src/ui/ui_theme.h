#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

namespace maaend_lite::ui {

inline D2D1_COLOR_F Rgba(uint32_t hex_rgb, float alpha = 1.0f) noexcept {
    const float r = static_cast<float>((hex_rgb >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((hex_rgb >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(hex_rgb & 0xFFu) / 255.0f;
    return D2D1::ColorF(r, g, b, alpha);
}

// Industrial dark slate + Endfield safety amber palette (clear hierarchy, high contrast)
namespace palette {
inline constexpr uint32_t kBgCanvas      = 0x0E1116;
inline constexpr uint32_t kBgHeader      = 0x141922;
inline constexpr uint32_t kBgSidebar     = 0x12161E;
inline constexpr uint32_t kBgCard        = 0x181E28;
inline constexpr uint32_t kBgCardSubtle  = 0x141923;
inline constexpr uint32_t kBgCardHover   = 0x202836;
inline constexpr uint32_t kBgCardActive  = 0x242E3F;
inline constexpr uint32_t kBgPopover     = 0x1A212D;
inline constexpr uint32_t kBorderSubtle  = 0x283244;
inline constexpr uint32_t kBorderStrong  = 0x38465E;
inline constexpr uint32_t kBorderFocus   = 0xF5B638;
inline constexpr uint32_t kAccentAmber   = 0xF5B638;
inline constexpr uint32_t kAccentAmberDk = 0xC98F1E;
inline constexpr uint32_t kTextPrimary   = 0xF1F5F9;
inline constexpr uint32_t kTextSecondary = 0x9FB0C7;
inline constexpr uint32_t kTextMuted     = 0x6B7C93;
inline constexpr uint32_t kStatusGreen   = 0x22C55E;
inline constexpr uint32_t kStatusRed     = 0xEF4444;
inline constexpr uint32_t kStatusCyan    = 0x38BDF8;
} // namespace palette

inline std::wstring Utf8ToWide(std::string_view sv) {
    if (sv.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()), out.data(), len);
    return out;
}

inline std::string WideToUtf8(std::wstring_view wv) {
    if (wv.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wv.data(), static_cast<int>(wv.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wv.data(), static_cast<int>(wv.size()), out.data(), len, nullptr, nullptr);
    return out;
}

// Strips HTML tags/entities, Markdown markers, and normalizes leading emoji spacing + line breaks.
inline std::string CleanRichText(std::string_view raw, bool single_line) {
    if (raw.empty()) return {};

    std::string s;
    s.reserve(raw.size() + 8);

    size_t i = 0;
    const size_t n = raw.size();
    while (i < n) {
        if (raw[i] == '\r') {
            ++i;
            continue;
        }
        if (raw[i] == '<') {
            size_t close = raw.find('>', i + 1);
            if (close != std::string_view::npos && close - i <= 96) {
                std::string_view tag = raw.substr(i + 1, close - i - 1);
                if (tag.starts_with("br") || tag.starts_with("BR") || tag.starts_with("/p") || tag.starts_with("p ")) {
                    s.push_back('\n');
                }
                i = close + 1;
                continue;
            }
        }
        if (raw[i] == '&') {
            if (raw.substr(i).starts_with("&#42;")) { s.push_back('*'); i += 5; continue; }
            if (raw.substr(i).starts_with("&nbsp;")) { s.push_back(' '); i += 6; continue; }
            if (raw.substr(i).starts_with("&amp;")) { s.push_back('&'); i += 5; continue; }
            if (raw.substr(i).starts_with("&lt;")) { s.push_back('<'); i += 4; continue; }
            if (raw.substr(i).starts_with("&gt;")) { s.push_back('>'); i += 4; continue; }
            if (raw.substr(i).starts_with("&quot;")) { s.push_back('"'); i += 6; continue; }
        }
        if (i + 1 < n && raw[i] == '*' && raw[i + 1] == '*') {
            i += 2;
            continue;
        }
        if (raw[i] == '#' && (s.empty() || s.back() == '\n')) {
            while (i < n && raw[i] == '#') ++i;
            while (i < n && raw[i] == ' ') ++i;
            continue;
        }
        if (raw[i] == '[') {
            size_t rb = raw.find(']', i + 1);
            if (rb != std::string_view::npos && rb + 1 < n && raw[rb + 1] == '(') {
                size_t rp = raw.find(')', rb + 2);
                if (rp != std::string_view::npos && rp - rb <= 200) {
                    s.append(raw.substr(i + 1, rb - i - 1));
                    i = rp + 1;
                    continue;
                }
            }
        }
        s.push_back(raw[i]);
        ++i;
    }

    if (s.size() >= 4) {
        size_t pos = 0;
        const auto b0 = static_cast<uint8_t>(s[0]);
        const auto b1 = static_cast<uint8_t>(s[1]);
        if (b0 == 0xF0 && b1 == 0x9F && s.size() >= 4) {
            pos = 4;
        } else if (b0 == 0xE2 && s.size() >= 6 &&
                   static_cast<uint8_t>(s[3]) == 0xEF &&
                   static_cast<uint8_t>(s[4]) == 0xB8 &&
                   static_cast<uint8_t>(s[5]) == 0x8F) {
            pos = 6;
        }
        if (pos > 0) {
            while (pos + 3 <= s.size() &&
                   static_cast<uint8_t>(s[pos]) == 0xEF &&
                   static_cast<uint8_t>(s[pos + 1]) == 0xB8 &&
                   static_cast<uint8_t>(s[pos + 2]) == 0x8F) {
                pos += 3;
            }
            if (pos < s.size() && s[pos] != ' ' && s[pos] != '\n' && s[pos] != '\t') {
                s.insert(pos, " ");
            }
        }
    }

    if (single_line) {
        std::string flat;
        flat.reserve(s.size() + 4);
        bool pending_sep = false;
        bool last_space = true;
        for (size_t k = 0; k < s.size(); ++k) {
            char c = s[k];
            if (c == '\n') {
                if (!flat.empty()) pending_sep = true;
                continue;
            }
            if (c == '\t') c = ' ';
            if (c == ' ') {
                if (!last_space && !pending_sep) {
                    flat.push_back(' ');
                    last_space = true;
                }
                continue;
            }
            if (pending_sep) {
                while (!flat.empty() && flat.back() == ' ') flat.pop_back();
                if (c == '-' && k + 1 < s.size() && s[k + 1] == ' ') {
                    ++k;
                    flat.append(" · ");
                    pending_sep = false;
                    last_space = true;
                    continue;
                }
                flat.append("  ");
                pending_sep = false;
            }
            flat.push_back(c);
            last_space = false;
        }
        while (!flat.empty() && flat.back() == ' ') flat.pop_back();
        return flat;
    }

    std::string multi;
    multi.reserve(s.size());
    int nl_run = 0;
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\n' || s[start] == '\t')) ++start;
    for (size_t k = start; k < s.size(); ++k) {
        char c = s[k];
        if (c == '\n') {
            while (!multi.empty() && multi.back() == ' ') multi.pop_back();
            ++nl_run;
            if (nl_run <= 2) multi.push_back('\n');
        } else {
            if (nl_run > 0 && c == ' ') continue;
            nl_run = 0;
            multi.push_back(c);
        }
    }
    while (!multi.empty() && (multi.back() == ' ' || multi.back() == '\n' || multi.back() == '\t')) {
        multi.pop_back();
    }
    return multi;
}

inline Microsoft::WRL::ComPtr<IDWriteTextFormat> MakeTextFormat(
    IDWriteFactory* dw,
    const wchar_t* family,
    DWRITE_FONT_WEIGHT weight,
    float size_dip,
    bool single_line_ellipsis = true,
    const wchar_t* locale = L"zh-CN") {
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt;
    if (!dw) return fmt;
    if (FAILED(dw->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL, size_dip, locale, &fmt)) || !fmt) {
        return {};
    }
    if (single_line_ellipsis) {
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trim{};
        trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(fmt.Get(), &ellipsis)) && ellipsis) {
            fmt->SetTrimming(&trim, ellipsis.Get());
        } else {
            fmt->SetTrimming(&trim, nullptr);
        }
    } else {
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    }
    return fmt;
}

struct TextExtent {
    float width = 0.0f;
    float height = 0.0f;
};

inline TextExtent MeasureTextExtent(IDWriteFactory* dw,
                                    IDWriteTextFormat* fmt,
                                    std::wstring_view text,
                                    float max_width = 4096.0f,
                                    float max_height = 4096.0f) {
    if (!dw || !fmt || text.empty() || max_width <= 1.0f) return {};
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()),
                                    fmt, max_width, max_height, &layout)) || !layout) {
        return {};
    }
    DWRITE_TEXT_METRICS m{};
    if (FAILED(layout->GetMetrics(&m))) return {};
    return {m.widthIncludingTrailingWhitespace, m.height};
}

inline void DrawTextClipped(ID2D1RenderTarget* rt,
                            std::wstring_view text,
                            IDWriteTextFormat* fmt,
                            const D2D1_RECT_F& rect,
                            ID2D1Brush* brush) {
    if (!rt || !fmt || !brush || text.empty()) return;
    if (rect.right <= rect.left + 2.0f || rect.bottom <= rect.top + 2.0f) return;
    constexpr auto kOpts = static_cast<D2D1_DRAW_TEXT_OPTIONS>(
        D2D1_DRAW_TEXT_OPTIONS_CLIP | 0x00000004u /*D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT*/);
    rt->DrawTextW(text.data(), static_cast<UINT32>(text.size()), fmt, rect, brush, kOpts);
}

inline bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

inline float ApproachSmooth(float current, float target, float dt_sec, float speed = 18.0f) noexcept {
    const float diff = target - current;
    if (std::fabs(diff) < 0.002f) return target;
    return current + diff * (1.0f - std::exp(-speed * dt_sec));
}

} // namespace maaend_lite::ui
