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
#include <cctype>
#include <queue>
#include <random>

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

RectI ClampRoiToScene(RectI roi, int sw, int sh) noexcept {
    if (sw <= 0 || sh <= 0) return {};
    if (roi.w <= 0 || roi.h <= 0) {
        return {0, 0, sw, sh};
    }
    int x = std::clamp(roi.x, 0, sw - 1);
    int y = std::clamp(roi.y, 0, sh - 1);
    int w = std::min(roi.w, sw - x);
    int h = std::min(roi.h, sh - y);
    return {x, y, std::max(0, w), std::max(0, h)};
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

// MaaFramework method 10001 / 3: RGB color-sensitive 1.0 - normalized squared difference
float EvalSqDiffNormedBgr(
    const uint8_t* scene_bgra, int scene_w, int sx, int sy,
    const uint8_t* tpl_bgra, const uint8_t* mask, int tw, int th,
    double tpl_energy) noexcept {
    if (scene_bgra == nullptr || tpl_bgra == nullptr) return 0.0f;
    uint64_t diff_sq = 0;
    uint64_t scene_sq = 0;

    for (int y = 0; y < th; ++y) {
        const uint8_t* srow = scene_bgra + (static_cast<size_t>(sy + y) * scene_w + sx) * 4;
        const uint8_t* trow = tpl_bgra + static_cast<size_t>(y) * tw * 4;
        const uint8_t* mrow = mask ? (mask + y * tw) : nullptr;
        for (int x = 0; x < tw; ++x) {
            if (mrow && !mrow[x]) continue;
            int db = static_cast<int>(srow[x * 4 + 0]) - static_cast<int>(trow[x * 4 + 0]);
            int dg = static_cast<int>(srow[x * 4 + 1]) - static_cast<int>(trow[x * 4 + 1]);
            int dr = static_cast<int>(srow[x * 4 + 2]) - static_cast<int>(trow[x * 4 + 2]);
            diff_sq += static_cast<uint64_t>(db * db + dg * dg + dr * dr);

            int sb = srow[x * 4 + 0];
            int sg = srow[x * 4 + 1];
            int sr = srow[x * 4 + 2];
            scene_sq += static_cast<uint64_t>(sb * sb + sg * sg + sr * sr);
        }
    }

    const double denom = std::sqrt(static_cast<double>(scene_sq) * tpl_energy);
    if (denom <= 1.0) return 0.0f;
    const double norm = std::min(1.0, static_cast<double>(diff_sq) / denom);
    return static_cast<float>(1.0 - norm);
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

float BoxIoU(const RectI& a, const RectI& b) noexcept {
    const int ix0 = std::max(a.x, b.x);
    const int iy0 = std::max(a.y, b.y);
    const int ix1 = std::min(a.x + a.w, b.x + b.w);
    const int iy1 = std::min(a.y + a.h, b.y + b.h);
    if (ix1 <= ix0 || iy1 <= iy0) return 0.0f;
    const float inter = static_cast<float>(ix1 - ix0) * static_cast<float>(iy1 - iy0);
    const float uni = static_cast<float>(a.w * a.h + b.w * b.h) - inter;
    return uni > 0.0f ? (inter / uni) : 0.0f;
}

void BgrToOpenCvHsv(uint8_t b, uint8_t g, uint8_t r, int& out_h, int& out_s, int& out_v) noexcept {
    const int cmax = std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
    const int cmin = std::min({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
    const int diff = cmax - cmin;
    out_v = cmax;
    out_s = (cmax == 0) ? 0 : ((diff * 255 + (cmax >> 1)) / cmax);
    if (diff == 0) {
        out_h = 0;
        return;
    }
    int h = 0;
    if (cmax == r) {
        h = (30 * (static_cast<int>(g) - static_cast<int>(b))) / diff;
    } else if (cmax == g) {
        h = 60 + (30 * (static_cast<int>(b) - static_cast<int>(r))) / diff;
    } else {
        h = 120 + (30 * (static_cast<int>(r) - static_cast<int>(g))) / diff;
    }
    if (h < 0) h += 180;
    out_h = h;
}

void ComputeSobelMag(const uint8_t* gray, int w, int h, int stride, std::vector<uint8_t>& out_mag) {
    out_mag.assign(static_cast<size_t>(w) * h, 0);
    for (int y = 1; y + 1 < h; ++y) {
        const uint8_t* r0 = gray + (y - 1) * stride;
        const uint8_t* r1 = gray + y * stride;
        const uint8_t* r2 = gray + (y + 1) * stride;
        uint8_t* drow = out_mag.data() + y * w;
        for (int x = 1; x + 1 < w; ++x) {
            int gx = -r0[x - 1] + r0[x + 1] - 2 * r1[x - 1] + 2 * r1[x + 1] - r2[x - 1] + r2[x + 1];
            int gy = -r0[x - 1] - 2 * r0[x] - r0[x + 1] + r2[x - 1] + 2 * r2[x] + r2[x + 1];
            int mag = (std::abs(gx) + std::abs(gy)) >> 2;
            drow[x] = static_cast<uint8_t>(std::min(255, mag));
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

void VisionEngine::ResizeBgraBilinear(
    const uint8_t* src_bgra, int sw, int sh, int sstride,
    int dw, int dh, ImageBuffer& out) {
    out = {};
    if (!src_bgra || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    out.width = dw;
    out.height = dh;
    out.bgra.resize(static_cast<size_t>(dw) * dh * 4);

    if (sw == dw && sh == dh && sstride == dw * 4) {
        std::copy(src_bgra, src_bgra + out.bgra.size(), out.bgra.begin());
        BgraToGray(out.bgra.data(), dw, dh, dw * 4, out.gray);
        return;
    }

    for (int y = 0; y < dh; ++y) {
        const float fy = ((y + 0.5f) * static_cast<float>(sh) / static_cast<float>(dh)) - 0.5f;
        int y0 = static_cast<int>(std::floor(fy));
        const int wy = static_cast<int>((fy - y0) * 256.0f);
        const int y1 = std::clamp(y0 + 1, 0, sh - 1);
        y0 = std::clamp(y0, 0, sh - 1);

        const uint8_t* r0 = src_bgra + static_cast<size_t>(y0) * sstride;
        const uint8_t* r1 = src_bgra + static_cast<size_t>(y1) * sstride;
        uint8_t* drow = out.bgra.data() + static_cast<size_t>(y) * dw * 4;

        for (int x = 0; x < dw; ++x) {
            const float fx = ((x + 0.5f) * static_cast<float>(sw) / static_cast<float>(dw)) - 0.5f;
            int x0 = static_cast<int>(std::floor(fx));
            const int wx = static_cast<int>((fx - x0) * 256.0f);
            const int x1 = std::clamp(x0 + 1, 0, sw - 1);
            x0 = std::clamp(x0, 0, sw - 1);

            const int w00 = (256 - wx) * (256 - wy);
            const int w10 = wx * (256 - wy);
            const int w01 = (256 - wx) * wy;
            const int w11 = wx * wy;

            for (int c = 0; c < 3; ++c) {
                int v = r0[x0 * 4 + c] * w00 + r0[x1 * 4 + c] * w10 +
                        r1[x0 * 4 + c] * w01 + r1[x1 * 4 + c] * w11;
                drow[x * 4 + c] = static_cast<uint8_t>((v + 32768) >> 16);
            }
            drow[x * 4 + 3] = 255;
        }
    }
    BgraToGray(out.bgra.data(), dw, dh, dw * 4, out.gray);
}

OrderByKind VisionEngine::ParseOrderBy(std::string_view s) noexcept {
    std::string low(s);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (low == "vertical") return OrderByKind::Vertical;
    if (low == "score") return OrderByKind::Score;
    if (low == "area" || low == "length") return OrderByKind::Area;
    if (low == "random") return OrderByKind::Random;
    if (low == "expected") return OrderByKind::Expected;
    return OrderByKind::Horizontal;
}

void VisionEngine::SortCandidates(std::vector<MatchCandidate>& cands, OrderByKind order_by) {
    if (cands.size() <= 1) return;
    switch (order_by) {
        case OrderByKind::Horizontal:
            std::sort(cands.begin(), cands.end(), [](const MatchCandidate& a, const MatchCandidate& b) {
                if (a.box.x != b.box.x) return a.box.x < b.box.x;
                return a.box.y < b.box.y;
            });
            break;
        case OrderByKind::Vertical:
            std::sort(cands.begin(), cands.end(), [](const MatchCandidate& a, const MatchCandidate& b) {
                if (a.box.y != b.box.y) return a.box.y < b.box.y;
                return a.box.x < b.box.x;
            });
            break;
        case OrderByKind::Score:
            std::sort(cands.begin(), cands.end(), [](const MatchCandidate& a, const MatchCandidate& b) {
                return a.score > b.score;
            });
            break;
        case OrderByKind::Area:
            std::sort(cands.begin(), cands.end(), [](const MatchCandidate& a, const MatchCandidate& b) {
                return (a.box.w * a.box.h) > (b.box.w * b.box.h);
            });
            break;
        case OrderByKind::Random: {
            static thread_local std::mt19937 rng{std::random_device{}()};
            std::shuffle(cands.begin(), cands.end(), rng);
            break;
        }
        case OrderByKind::Expected:
            break;
    }
}

int VisionEngine::ResolveCandidateIndex(size_t count, int index) noexcept {
    if (count == 0) return -1;
    int resolved = (index >= 0) ? index : (static_cast<int>(count) + index);
    if (resolved < 0 || resolved >= static_cast<int>(count)) return -1;
    return resolved;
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

std::vector<MatchCandidate> VisionEngine::MatchTemplateMulti(
    const ImageBuffer& scene,
    const ImageBuffer& templ,
    RectI roi,
    float threshold,
    int method,
    bool green_mask,
    OrderByKind order_by,
    int max_results) {
    std::vector<MatchCandidate> out;
    if (scene.Empty() || templ.Empty()) return out;

    roi = ClampRoiToScene(roi, scene.width, scene.height);
    const int tw = templ.width;
    const int th = templ.height;
    if (roi.w < tw || roi.h < th) return out;

    std::vector<uint8_t> combined_mask;
    const uint8_t* active_mask = templ.has_mask ? templ.mask.data() : nullptr;
    if (green_mask && !templ.bgra.empty()) {
        combined_mask.resize(templ.gray.size(), 255u);
        size_t valid_cnt = 0;
        for (size_t i = 0; i < templ.gray.size(); ++i) {
            const uint8_t b = templ.bgra[i * 4 + 0];
            const uint8_t g = templ.bgra[i * 4 + 1];
            const uint8_t r = templ.bgra[i * 4 + 2];
            const bool is_green = (g >= 235 && r <= 25 && b <= 25);
            const bool alpha_ok = !templ.has_mask || templ.mask[i] != 0;
            if (!alpha_ok || is_green) {
                combined_mask[i] = 0;
            } else {
                ++valid_cnt;
            }
        }
        if (valid_cnt > 0 && valid_cnt < templ.gray.size()) {
            active_mask = combined_mask.data();
        }
    }

    const bool use_sqdiff = (method == 10001 || method == 3 || method == 1) &&
                            !scene.bgra.empty() && !templ.bgra.empty();

    double tpl_sum = 0.0;
    double tpl_sq = 0.0;
    double tpl_bgr_energy = 0.0;
    int valid_n = 0;

    if (use_sqdiff) {
        for (size_t i = 0; i < templ.gray.size(); ++i) {
            if (active_mask && !active_mask[i]) continue;
            double b = templ.bgra[i * 4 + 0];
            double g = templ.bgra[i * 4 + 1];
            double r = templ.bgra[i * 4 + 2];
            tpl_bgr_energy += b * b + g * g + r * r;
            ++valid_n;
        }
        if (valid_n <= 0 || tpl_bgr_energy <= 1.0) return out;
    } else {
        if (active_mask) {
            for (size_t i = 0; i < templ.gray.size(); ++i) {
                if (!active_mask[i]) continue;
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
        if (valid_n <= 0 || (static_cast<double>(valid_n) * tpl_sq - tpl_sum * tpl_sum) <= 1.0) {
            return out;
        }
    }

    const double tpl_var_n = static_cast<double>(valid_n) * tpl_sq - tpl_sum * tpl_sum;
    const int max_dx = roi.w - tw;
    const int max_dy = roi.h - th;

    auto eval_at = [&](int sx, int sy) -> float {
        if (use_sqdiff) {
            return EvalSqDiffNormedBgr(scene.bgra.data(), scene.width, sx, sy,
                                       templ.bgra.data(), active_mask, tw, th, tpl_bgr_energy);
        }
        if (active_mask) {
            return EvalZnccMasked(scene.gray.data(), scene.width, sx, sy,
                                  templ.gray.data(), active_mask, tw, th, valid_n, tpl_sum, tpl_var_n);
        }
        return EvalZnccUnmaskedAVX2(scene.gray.data(), scene.width, sx, sy,
                                    templ.gray.data(), tw, th, tpl_sum, tpl_var_n);
    };

    std::vector<MatchCandidate> raw_hits;

    // Coarse-to-fine pyramid acceleration for large unmasked search windows
    if (!use_sqdiff && !active_mask && tw >= 24 && th >= 24 && (max_dx + 1) * (max_dy + 1) > 1200) {
        std::vector<uint8_t> c_scene, c_tpl;
        int c_sw = 0, c_sh = 0, c_tw = 0, c_th = 0;
        Downsample2xGray(scene.gray.data() + roi.y * scene.width + roi.x, roi.w, roi.h, scene.width, c_scene, c_sw, c_sh);
        Downsample2xGray(templ.gray.data(), tw, th, tw, c_tpl, c_tw, c_th);

        double cs = 0.0, csq = 0.0;
        for (uint8_t g : c_tpl) {
            cs += g;
            csq += static_cast<double>(g) * g;
        }
        const double cn = static_cast<double>(c_tw) * c_th;
        const double cvar = cn * csq - cs * cs;
        const float coarse_gate = std::max(0.40f, threshold - 0.18f);

        struct CoarsePeak { int cx, cy; float sc; };
        std::vector<CoarsePeak> peaks;
        for (int cy = 0; cy <= c_sh - c_th; ++cy) {
            for (int cx = 0; cx <= c_sw - c_tw; ++cx) {
                float sc = EvalZnccUnmaskedAVX2(c_scene.data(), c_sw, cx, cy, c_tpl.data(), c_tw, c_th, cs, cvar);
                if (sc >= coarse_gate) {
                    peaks.push_back({cx, cy, sc});
                }
            }
        }
        std::sort(peaks.begin(), peaks.end(), [](const CoarsePeak& a, const CoarsePeak& b) { return a.sc > b.sc; });
        std::vector<CoarsePeak> nms_peaks;
        for (const auto& pk : peaks) {
            bool dup = false;
            for (const auto& kp : nms_peaks) {
                if (std::abs(pk.cx - kp.cx) < std::max(2, c_tw / 2) &&
                    std::abs(pk.cy - kp.cy) < std::max(2, c_th / 2)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                nms_peaks.push_back(pk);
                if (static_cast<int>(nms_peaks.size()) >= max_results * 2) break;
            }
        }

        for (const auto& pk : nms_peaks) {
            const int ref_x0 = std::max(0, pk.cx * 2 - 4);
            const int ref_x1 = std::min(max_dx, pk.cx * 2 + 4);
            const int ref_y0 = std::max(0, pk.cy * 2 - 4);
            const int ref_y1 = std::min(max_dy, pk.cy * 2 + 4);
            float local_best = -1.0f;
            int local_x = roi.x, local_y = roi.y;
            for (int dy = ref_y0; dy <= ref_y1; ++dy) {
                for (int dx = ref_x0; dx <= ref_x1; ++dx) {
                    float sc = eval_at(roi.x + dx, roi.y + dy);
                    if (sc > local_best) {
                        local_best = sc;
                        local_x = roi.x + dx;
                        local_y = roi.y + dy;
                    }
                }
            }
            if (local_best >= threshold) {
                raw_hits.push_back({{local_x, local_y, tw, th}, local_best});
            }
        }
    } else {
        const int stride_step = ((max_dx + 1) * (max_dy + 1) > 40000) ? 2 : 1;
        for (int dy = 0; dy <= max_dy; dy += stride_step) {
            for (int dx = 0; dx <= max_dx; dx += stride_step) {
                float sc = eval_at(roi.x + dx, roi.y + dy);
                if (sc >= (stride_step > 1 ? threshold - 0.08f : threshold)) {
                    if (stride_step > 1) {
                        float best_fine = sc;
                        int bx = roi.x + dx, by = roi.y + dy;
                        for (int oy = -1; oy <= 1; ++oy) {
                            for (int ox = -1; ox <= 1; ++ox) {
                                int ndx = std::clamp(dx + ox, 0, max_dx);
                                int ndy = std::clamp(dy + oy, 0, max_dy);
                                float fsc = eval_at(roi.x + ndx, roi.y + ndy);
                                if (fsc > best_fine) {
                                    best_fine = fsc;
                                    bx = roi.x + ndx;
                                    by = roi.y + ndy;
                                }
                            }
                        }
                        if (best_fine >= threshold) {
                            raw_hits.push_back({{bx, by, tw, th}, best_fine});
                        }
                    } else {
                        raw_hits.push_back({{roi.x + dx, roi.y + dy, tw, th}, sc});
                    }
                }
            }
        }
    }

    std::sort(raw_hits.begin(), raw_hits.end(),
              [](const MatchCandidate& a, const MatchCandidate& b) { return a.score > b.score; });

    for (const auto& cand : raw_hits) {
        bool overlaps = false;
        for (const auto& kept : out) {
            if (BoxIoU(cand.box, kept.box) > 0.35f) {
                overlaps = true;
                break;
            }
        }
        if (!overlaps) {
            out.push_back(cand);
            if (static_cast<int>(out.size()) >= max_results) break;
        }
    }

    SortCandidates(out, order_by);
    return out;
}

MatchResult VisionEngine::MatchTemplateZNCC(
    const ImageBuffer& scene,
    const ImageBuffer& templ,
    int roi_x, int roi_y, int roi_w, int roi_h,
    float threshold) {
    const auto t0 = std::chrono::steady_clock::now();
    MatchResult res{};
    auto hits = MatchTemplateMulti(scene, templ, {roi_x, roi_y, roi_w, roi_h}, threshold, 5, false, OrderByKind::Score, 1);
    res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!hits.empty()) {
        res.hit = true;
        res.x = hits[0].box.x;
        res.y = hits[0].box.y;
        res.w = hits[0].box.w;
        res.h = hits[0].box.h;
        res.score = hits[0].score;
    }
    return res;
}

std::vector<MatchCandidate> VisionEngine::MatchFeatureMulti(
    const ImageBuffer& scene,
    const ImageBuffer& templ,
    RectI roi,
    float threshold,
    OrderByKind order_by) {
    std::vector<MatchCandidate> all;
    if (scene.Empty() || templ.Empty()) return all;
    roi = ClampRoiToScene(roi, scene.width, scene.height);

    ImageBuffer scene_edge{};
    scene_edge.width = scene.width;
    scene_edge.height = scene.height;
    ComputeSobelMag(scene.gray.data(), scene.width, scene.height, scene.width, scene_edge.gray);

    const float scales[] = {1.00f, 0.90f, 1.10f, 0.80f, 1.25f};
    for (float sc : scales) {
        int sw = std::max(8, static_cast<int>(std::lround(templ.width * sc)));
        int sh = std::max(8, static_cast<int>(std::lround(templ.height * sc)));
        if (sw > roi.w || sh > roi.h) continue;

        ImageBuffer scaled_tpl;
        if (!templ.bgra.empty()) {
            ResizeBgraBilinear(templ.bgra.data(), templ.width, templ.height, templ.width * 4, sw, sh, scaled_tpl);
        } else {
            scaled_tpl = templ;
        }
        ImageBuffer tpl_edge{};
        tpl_edge.width = scaled_tpl.width;
        tpl_edge.height = scaled_tpl.height;
        ComputeSobelMag(scaled_tpl.gray.data(), scaled_tpl.width, scaled_tpl.height, scaled_tpl.width, tpl_edge.gray);

        auto hits = MatchTemplateMulti(scene_edge, tpl_edge, roi, threshold, 5, false, OrderByKind::Score, 4);
        for (const auto& h : hits) {
            bool dup = false;
            for (auto& existing : all) {
                if (BoxIoU(h.box, existing.box) > 0.35f) {
                    if (h.score > existing.score) existing = h;
                    dup = true;
                    break;
                }
            }
            if (!dup) all.push_back(h);
        }
    }
    SortCandidates(all, order_by);
    return all;
}

std::vector<MatchCandidate> VisionEngine::MatchColorMulti(
    const ImageBuffer& scene,
    RectI roi,
    int method,
    std::span<const ColorRange> ranges,
    int min_count,
    bool connected,
    OrderByKind order_by) {
    std::vector<MatchCandidate> out;
    if (scene.Empty() || ranges.empty()) return out;
    roi = ClampRoiToScene(roi, scene.width, scene.height);
    if (roi.Empty()) return out;
    min_count = std::max(1, min_count);

    std::vector<uint8_t> bin(static_cast<size_t>(roi.w) * roi.h, 0);
    int total_matched = 0;
    int min_x = roi.w, min_y = roi.h, max_x = -1, max_y = -1;

    for (int y = 0; y < roi.h; ++y) {
        const uint8_t* grow = scene.gray.data() + static_cast<size_t>(roi.y + y) * scene.width + roi.x;
        const uint8_t* brow = scene.bgra.empty()
            ? nullptr
            : (scene.bgra.data() + (static_cast<size_t>(roi.y + y) * scene.width + roi.x) * 4);

        for (int x = 0; x < roi.w; ++x) {
            int c0 = 0, c1 = 0, c2 = 0;
            if (method == 6 || !brow) {
                c0 = c1 = c2 = grow[x];
            } else if (method == 40) {
                BgrToOpenCvHsv(brow[x * 4 + 0], brow[x * 4 + 1], brow[x * 4 + 2], c0, c1, c2);
            } else {
                // Default method 4: RGB
                c0 = brow[x * 4 + 2];
                c1 = brow[x * 4 + 1];
                c2 = brow[x * 4 + 0];
            }

            bool ok = false;
            for (const auto& rg : ranges) {
                if (method == 6) {
                    if (c0 >= rg.lower[0] && c0 <= rg.upper[0]) { ok = true; break; }
                } else {
                    if (c0 >= rg.lower[0] && c0 <= rg.upper[0] &&
                        c1 >= rg.lower[1] && c1 <= rg.upper[1] &&
                        c2 >= rg.lower[2] && c2 <= rg.upper[2]) {
                        ok = true;
                        break;
                    }
                }
            }
            if (ok) {
                bin[static_cast<size_t>(y) * roi.w + x] = 1;
                ++total_matched;
                min_x = std::min(min_x, x);
                min_y = std::min(min_y, y);
                max_x = std::max(max_x, x);
                max_y = std::max(max_y, y);
            }
        }
    }

    if (total_matched < min_count) return out;

    if (!connected) {
        RectI box{roi.x + min_x, roi.y + min_y, max_x - min_x + 1, max_y - min_y + 1};
        out.push_back({box, static_cast<float>(total_matched)});
        return out;
    }

    // 8-connected components BFS
    std::vector<int> q;
    q.reserve(1024);
    for (int y = 0; y < roi.h; ++y) {
        for (int x = 0; x < roi.w; ++x) {
            const size_t idx0 = static_cast<size_t>(y) * roi.w + x;
            if (bin[idx0] != 1) continue;

            bin[idx0] = 2;
            q.clear();
            q.push_back(static_cast<int>(idx0));
            int cx0 = x, cy0 = y, cx1 = x, cy1 = y;

            size_t head = 0;
            while (head < q.size()) {
                int cur = q[head++];
                int cy = cur / roi.w;
                int cx = cur % roi.w;
                cx0 = std::min(cx0, cx);
                cy0 = std::min(cy0, cy);
                cx1 = std::max(cx1, cx);
                cy1 = std::max(cy1, cy);

                for (int dy = -1; dy <= 1; ++dy) {
                    int ny = cy + dy;
                    if (ny < 0 || ny >= roi.h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        int nx = cx + dx;
                        if (nx < 0 || nx >= roi.w) continue;
                        size_t nidx = static_cast<size_t>(ny) * roi.w + nx;
                        if (bin[nidx] == 1) {
                            bin[nidx] = 2;
                            q.push_back(static_cast<int>(nidx));
                        }
                    }
                }
            }

            const int comp_cnt = static_cast<int>(q.size());
            if (comp_cnt >= min_count) {
                out.push_back({
                    {roi.x + cx0, roi.y + cy0, cx1 - cx0 + 1, cy1 - cy0 + 1},
                    static_cast<float>(comp_cnt)
                });
            }
        }
    }

    SortCandidates(out, order_by);
    return out;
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

    RectI roi = ClampRoiToScene({roi_x, roi_y, roi_w, roi_h}, scene.width, scene.height);
    const int min_cnt = std::max(1, static_cast<int>(std::ceil(roi.w * roi.h * min_ratio)));
    ColorRange rg{{r_min, g_min, b_min}, {r_max, g_max, b_max}};
    auto hits = MatchColorMulti(scene, roi, 4, std::span<const ColorRange>(&rg, 1), 1, false);
    res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    res.x = roi.x;
    res.y = roi.y;
    res.w = roi.w;
    res.h = roi.h;
    if (!hits.empty()) {
        res.score = hits[0].score / static_cast<float>(roi.w * roi.h);
        res.hit = (hits[0].score >= static_cast<float>(min_cnt));
    }
    return res;
}

float VisionEngine::ComputeRoiSimilarity(const ImageBuffer& a, const ImageBuffer& b, RectI roi) noexcept {
    if (a.Empty() || b.Empty() || a.width != b.width || a.height != b.height) return 0.0f;
    roi = ClampRoiToScene(roi, a.width, a.height);
    if (roi.Empty()) return 0.0f;

    uint64_t diff_sum = 0;
    for (int y = 0; y < roi.h; ++y) {
        const uint8_t* ra = a.gray.data() + static_cast<size_t>(roi.y + y) * a.width + roi.x;
        const uint8_t* rb = b.gray.data() + static_cast<size_t>(roi.y + y) * b.width + roi.x;
        for (int x = 0; x < roi.w; ++x) {
            diff_sum += static_cast<uint64_t>(std::abs(static_cast<int>(ra[x]) - static_cast<int>(rb[x])));
        }
    }
    const double mean_diff = static_cast<double>(diff_sum) / (static_cast<double>(roi.w) * roi.h * 255.0);
    return static_cast<float>(std::clamp(1.0 - mean_diff, 0.0, 1.0));
}

} // namespace maaend_lite
