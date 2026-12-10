#include "vision_avx2.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <immintrin.h>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace maaend_lite {

using Microsoft::WRL::ComPtr;

namespace {

struct WicThreadCache {
    bool com_owned = false;
    ComPtr<IWICImagingFactory> factory;
    ~WicThreadCache() {
        factory.Reset();
        if (com_owned) CoUninitialize();
    }
};

IWICImagingFactory* GetWicFactory() {
    thread_local WicThreadCache cache;
    if (!cache.factory) {
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&cache.factory));
        if (hr == CO_E_NOTINITIALIZED) {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                cache.com_owned = true;
            }
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&cache.factory));
        }
    }
    return cache.factory.Get();
}

inline int HorizontalSum256Epi32(__m256i v) noexcept {
    __m128i lo = _mm256_castsi256_si128(v);
    __m128i hi = _mm256_extracti128_si256(v, 1);
    __m128i s = _mm_add_epi32(lo, hi);
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
    return _mm_cvtsi128_si32(s);
}

float EvalZnccUnmaskedAVX2(
    const uint8_t* scene_gray, int scene_stride, int sx, int sy,
    const uint8_t* tpl_gray, int tw, int th,
    double tpl_sum, double tpl_var_n) noexcept {
    int64_t sum_i = 0;
    int64_t sum_ii = 0;
    int64_t sum_it = 0;

    const __m256i ones16 = _mm256_set1_epi16(1);

    for (int y = 0; y < th; ++y) {
        const uint8_t* srow = scene_gray + (sy + y) * scene_stride + sx;
        const uint8_t* trow = tpl_gray + y * tw;

        __m256i row_i = _mm256_setzero_si256();
        __m256i row_ii = _mm256_setzero_si256();
        __m256i row_it = _mm256_setzero_si256();

        int x = 0;
        for (; x + 16 <= tw; x += 16) {
            __m128i s8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(srow + x));
            __m128i t8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(trow + x));

            __m256i s16 = _mm256_cvtepu8_epi16(s8);
            __m256i t16 = _mm256_cvtepu8_epi16(t8);

            row_i = _mm256_add_epi32(row_i, _mm256_madd_epi16(s16, ones16));
            row_ii = _mm256_add_epi32(row_ii, _mm256_madd_epi16(s16, s16));
            row_it = _mm256_add_epi32(row_it, _mm256_madd_epi16(s16, t16));
        }

        int32_t tail_i = 0, tail_ii = 0, tail_it = 0;
        for (; x < tw; ++x) {
            int32_t sv = srow[x];
            int32_t tv = trow[x];
            tail_i += sv;
            tail_ii += sv * sv;
            tail_it += sv * tv;
        }

        sum_i += HorizontalSum256Epi32(row_i) + tail_i;
        sum_ii += HorizontalSum256Epi32(row_ii) + tail_ii;
        sum_it += HorizontalSum256Epi32(row_it) + tail_it;
    }

    const double n = static_cast<double>(tw) * static_cast<double>(th);
    const double si = static_cast<double>(sum_i);
    const double sii = static_cast<double>(sum_ii);
    const double sit = static_cast<double>(sum_it);

    const double var_i_n = n * sii - si * si;
    if (var_i_n <= 1.0 || tpl_var_n <= 1.0) {
        return 0.0f;
    }
    const double cov_n = n * sit - si * tpl_sum;
    return static_cast<float>(cov_n / std::sqrt(var_i_n * tpl_var_n));
}

float EvalZnccMasked(
    const uint8_t* scene_gray, int scene_stride, int sx, int sy,
    const uint8_t* tpl_gray, const uint8_t* mask, int tw, int th,
    int valid_n, double tpl_sum, double tpl_var_n) noexcept {
    int64_t sum_i = 0;
    int64_t sum_ii = 0;
    int64_t sum_it = 0;

    for (int y = 0; y < th; ++y) {
        const uint8_t* srow = scene_gray + (sy + y) * scene_stride + sx;
        const uint8_t* trow = tpl_gray + y * tw;
        const uint8_t* mrow = mask + y * tw;
        for (int x = 0; x < tw; ++x) {
            if (!mrow[x]) continue;
            int32_t sv = srow[x];
            int32_t tv = trow[x];
            sum_i += sv;
            sum_ii += sv * sv;
            sum_it += sv * tv;
        }
    }

    const double n = static_cast<double>(valid_n);
    const double si = static_cast<double>(sum_i);
    const double var_i_n = n * static_cast<double>(sum_ii) - si * si;
    if (var_i_n <= 1.0 || tpl_var_n <= 1.0) return 0.0f;
    const double cov_n = n * static_cast<double>(sum_it) - si * tpl_sum;
    return static_cast<float>(cov_n / std::sqrt(var_i_n * tpl_var_n));
}

void Downsample2xGray(const uint8_t* src, int sw, int sh, int sstride, std::vector<uint8_t>& dst, int& dw, int& dh) {
    dw = sw / 2;
    dh = sh / 2;
    dst.resize(static_cast<size_t>(dw) * dh);
    for (int y = 0; y < dh; ++y) {
        const uint8_t* r0 = src + (y * 2) * sstride;
        const uint8_t* r1 = r0 + sstride;
        uint8_t* out = dst.data() + y * dw;
        for (int x = 0; x < dw; ++x) {
            int sum = r0[x * 2] + r0[x * 2 + 1] + r1[x * 2] + r1[x * 2 + 1];
            out[x] = static_cast<uint8_t>((sum + 2) >> 2);
        }
    }
}

} // namespace

void VisionEngine::BgraToGray(const uint8_t* bgra, int width, int height, int stride, std::vector<uint8_t>& out_gray) {
    out_gray.resize(static_cast<size_t>(width) * height);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = bgra + y * stride;
        uint8_t* grow = out_gray.data() + y * width;
        for (int x = 0; x < width; ++x) {
            const uint32_t b = row[x * 4 + 0];
            const uint32_t g = row[x * 4 + 1];
            const uint32_t r = row[x * 4 + 2];
            grow[x] = static_cast<uint8_t>((29u * b + 150u * g + 77u * r + 128u) >> 8);
        }
    }
}

bool VisionEngine::DecodePngFromMemory(std::span<const uint8_t> png_bytes, ImageBuffer& out, std::string* err) {
    out = {};
    if (png_bytes.empty()) {
        if (err) *err = "Empty PNG buffer";
        return false;
    }
    IWICImagingFactory* factory = GetWicFactory();
    if (!factory) {
        if (err) *err = "WIC factory unavailable";
        return false;
    }

    ComPtr<IStream> mem_stream;
    mem_stream.Attach(SHCreateMemStream(png_bytes.data(), static_cast<UINT>(png_bytes.size())));
    if (!mem_stream) {
        if (err) *err = "SHCreateMemStream failed";
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(mem_stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        if (err) *err = "CreateDecoderFromStream failed";
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) {
        if (err) *err = "GetFrame(0) failed";
        return false;
    }

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) {
        if (err) *err = "Invalid image dimensions";
        return false;
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0f, WICBitmapPaletteTypeCustom))) {
        if (err) *err = "WIC 32bppBGRA conversion failed";
        return false;
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    const UINT stride = w * 4;
    out.bgra.resize(static_cast<size_t>(stride) * h);
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(out.bgra.size()), out.bgra.data()))) {
        if (err) *err = "CopyPixels failed";
        return false;
    }

    out.gray.resize(static_cast<size_t>(w) * h);
    size_t transparent_cnt = 0;
    for (size_t i = 0, n = static_cast<size_t>(w) * h; i < n; ++i) {
        const uint32_t b = out.bgra[i * 4 + 0];
        const uint32_t g = out.bgra[i * 4 + 1];
        const uint32_t r = out.bgra[i * 4 + 2];
        const uint8_t a = out.bgra[i * 4 + 3];
        out.gray[i] = static_cast<uint8_t>((29u * b + 150u * g + 77u * r + 128u) >> 8);
        if (a < 200) ++transparent_cnt;
    }

    if (transparent_cnt > 0 && transparent_cnt < out.gray.size()) {
        out.has_mask = true;
        out.mask.resize(out.gray.size());
        for (size_t i = 0; i < out.gray.size(); ++i) {
            out.mask[i] = (out.bgra[i * 4 + 3] >= 200) ? 255u : 0u;
        }
    }
    return true;
}

bool VisionEngine::SaveBgraToPng(const wchar_t* out_path, const uint8_t* bgra, int width, int height, int stride) {
    if (!out_path || !bgra || width <= 0 || height <= 0) return false;
    IWICImagingFactory* factory = GetWicFactory();
    if (!factory) return false;

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(out_path, GENERIC_WRITE))) {
        return false;
    }
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
        return false;
    }
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr))) {
        return false;
    }
    if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) {
        return false;
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) {
        return false;
    }
    if (FAILED(frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(stride),
                                  static_cast<UINT>(stride * height), const_cast<BYTE*>(bgra)))) {
        return false;
    }
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

MatchResult VisionEngine::MatchTemplateZNCC(
    const ImageBuffer& scene,
    const ImageBuffer& templ,
    int roi_x, int roi_y, int roi_w, int roi_h,
    float threshold) {
    const auto t0 = std::chrono::steady_clock::now();
    MatchResult res{};
    if (scene.Empty() || templ.Empty()) return res;

    if (roi_w <= 0 || roi_h <= 0) {
        roi_x = 0;
        roi_y = 0;
        roi_w = scene.width;
        roi_h = scene.height;
    }
    roi_x = std::clamp(roi_x, 0, scene.width - 1);
    roi_y = std::clamp(roi_y, 0, scene.height - 1);
    roi_w = std::min(roi_w, scene.width - roi_x);
    roi_h = std::min(roi_h, scene.height - roi_y);

    const int tw = templ.width;
    const int th = templ.height;
    if (roi_w < tw || roi_h < th) return res;

    double tpl_sum = 0.0;
    double tpl_sq = 0.0;
    int valid_n = 0;
    if (templ.has_mask) {
        for (size_t i = 0; i < templ.gray.size(); ++i) {
            if (!templ.mask[i]) continue;
            double v = templ.gray[i];
            tpl_sum += v;
            tpl_sq += v * v;
            ++valid_n;
        }
    } else {
        valid_n = tw * th;
        for (uint8_t g : templ.gray) {
            double v = g;
            tpl_sum += v;
            tpl_sq += v * v;
        }
    }
    const double tpl_var_n = static_cast<double>(valid_n) * tpl_sq - tpl_sum * tpl_sum;
    if (valid_n <= 0 || tpl_var_n <= 1.0) return res;

    const int max_dx = roi_w - tw;
    const int max_dy = roi_h - th;

    float best_score = -1.0f;
    int best_x = roi_x;
    int best_y = roi_y;

    if (!templ.has_mask && tw >= 24 && th >= 24 && (max_dx + 1) * (max_dy + 1) > 900) {
        std::vector<uint8_t> c_scene, c_tpl;
        int c_sw = 0, c_sh = 0, c_tw = 0, c_th = 0;
        Downsample2xGray(scene.gray.data() + roi_y * scene.width + roi_x, roi_w, roi_h, scene.width, c_scene, c_sw, c_sh);
        Downsample2xGray(templ.gray.data(), tw, th, tw, c_tpl, c_tw, c_th);

        double cs = 0.0, csq = 0.0;
        for (uint8_t g : c_tpl) {
            cs += g;
            csq += static_cast<double>(g) * g;
        }
        const double cn = static_cast<double>(c_tw) * c_th;
        const double cvar = cn * csq - cs * cs;

        int coarse_bx = 0, coarse_by = 0;
        float coarse_best = -1.0f;
        for (int cy = 0; cy <= c_sh - c_th; ++cy) {
            for (int cx = 0; cx <= c_sw - c_tw; ++cx) {
                float sc = EvalZnccUnmaskedAVX2(c_scene.data(), c_sw, cx, cy, c_tpl.data(), c_tw, c_th, cs, cvar);
                if (sc > coarse_best) {
                    coarse_best = sc;
                    coarse_bx = cx;
                    coarse_by = cy;
                }
            }
        }

        const int ref_x0 = std::max(0, coarse_bx * 2 - 4);
        const int ref_x1 = std::min(max_dx, coarse_bx * 2 + 4);
        const int ref_y0 = std::max(0, coarse_by * 2 - 4);
        const int ref_y1 = std::min(max_dy, coarse_by * 2 + 4);
        for (int dy = ref_y0; dy <= ref_y1; ++dy) {
            for (int dx = ref_x0; dx <= ref_x1; ++dx) {
                float sc = EvalZnccUnmaskedAVX2(scene.gray.data(), scene.width, roi_x + dx, roi_y + dy,
                                                templ.gray.data(), tw, th, tpl_sum, tpl_var_n);
                if (sc > best_score) {
                    best_score = sc;
                    best_x = roi_x + dx;
                    best_y = roi_y + dy;
                }
            }
        }
    } else {
        for (int dy = 0; dy <= max_dy; ++dy) {
            for (int dx = 0; dx <= max_dx; ++dx) {
                float sc = templ.has_mask
                    ? EvalZnccMasked(scene.gray.data(), scene.width, roi_x + dx, roi_y + dy,
                                     templ.gray.data(), templ.mask.data(), tw, th, valid_n, tpl_sum, tpl_var_n)
                    : EvalZnccUnmaskedAVX2(scene.gray.data(), scene.width, roi_x + dx, roi_y + dy,
                                           templ.gray.data(), tw, th, tpl_sum, tpl_var_n);
                if (sc > best_score) {
                    best_score = sc;
                    best_x = roi_x + dx;
                    best_y = roi_y + dy;
                }
            }
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    res.x = best_x;
    res.y = best_y;
    res.w = tw;
    res.h = th;
    res.score = best_score;
    res.hit = (best_score >= threshold);
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

MatchResult VisionEngine::MatchColorROI(
    const ImageBuffer& scene,
    int roi_x, int roi_y, int roi_w, int roi_h,
    uint8_t r_min, uint8_t g_min, uint8_t b_min,
    uint8_t r_max, uint8_t g_max, uint8_t b_max,
    float min_ratio) {
    const auto t0 = std::chrono::steady_clock::now();
    MatchResult res{};
    if (scene.bgra.empty() || scene.width <= 0 || scene.height <= 0) return res;

    if (roi_w <= 0 || roi_h <= 0) {
        roi_x = 0; roi_y = 0; roi_w = scene.width; roi_h = scene.height;
    }
    roi_x = std::clamp(roi_x, 0, scene.width - 1);
    roi_y = std::clamp(roi_y, 0, scene.height - 1);
    roi_w = std::min(roi_w, scene.width - roi_x);
    roi_h = std::min(roi_h, scene.height - roi_y);

    size_t matched = 0;
    for (int y = 0; y < roi_h; ++y) {
        const uint8_t* row = scene.bgra.data() + ((roi_y + y) * scene.width + roi_x) * 4;
        for (int x = 0; x < roi_w; ++x) {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];
            if (r >= r_min && r <= r_max && g >= g_min && g <= g_max && b >= b_min && b <= b_max) {
                ++matched;
            }
        }
    }
    const float ratio = static_cast<float>(matched) / static_cast<float>(roi_w * roi_h);
    res.x = roi_x;
    res.y = roi_y;
    res.w = roi_w;
    res.h = roi_h;
    res.score = ratio;
    res.hit = (ratio >= min_ratio);
    res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

} // namespace maaend_lite
