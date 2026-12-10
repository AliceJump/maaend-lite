#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace maaend_lite {

struct RectI {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    bool Empty() const noexcept { return w <= 0 || h <= 0; }
    int CenterX() const noexcept { return x + w / 2; }
    int CenterY() const noexcept { return y + h / 2; }
};

struct ImageBuffer {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra;
    std::vector<uint8_t> gray;
    std::vector<uint8_t> mask;
    bool has_mask = false;

    bool Empty() const noexcept { return width <= 0 || height <= 0 || gray.empty(); }
};

struct MatchResult {
    bool hit = false;
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    float score = 0.0f;
    double elapsed_ms = 0.0;
};

struct MatchCandidate {
    RectI box{};
    float score = 0.0f;
};

enum class OrderByKind : uint8_t {
    Horizontal = 0,
    Vertical   = 1,
    Score      = 2,
    Area       = 3,
    Random     = 4,
    Expected   = 5,
};

struct ColorRange {
    int lower[3]{0, 0, 0};
    int upper[3]{255, 255, 255};
};

class VisionEngine {
public:
    static bool DecodePngFromMemory(std::span<const uint8_t> png_bytes, ImageBuffer& out, std::string* err = nullptr);
    static bool SaveBgraToPng(const wchar_t* out_path, const uint8_t* bgra, int width, int height, int stride);
    static void BgraToGray(const uint8_t* bgra, int width, int height, int stride, std::vector<uint8_t>& out_gray);
    static void ResizeBgraBilinear(const uint8_t* src_bgra, int sw, int sh, int sstride,
                                   int dw, int dh, ImageBuffer& out);

    static OrderByKind ParseOrderBy(std::string_view s) noexcept;
    static void SortCandidates(std::vector<MatchCandidate>& cands, OrderByKind order_by);
    static int ResolveCandidateIndex(size_t count, int index) noexcept;

    static MatchResult MatchTemplateZNCC(
        const ImageBuffer& scene,
        const ImageBuffer& templ,
        int roi_x, int roi_y, int roi_w, int roi_h,
        float threshold = 0.80f);

    // Full MaaFramework v5 multi-hit TemplateMatch supporting method=5 (ZNCC), method=10001/3 (1-SQDIFF_NORMED RGB),
    // green_mask=(0,255,0) key masking, NMS deduplication, and order_by sorting.
    static std::vector<MatchCandidate> MatchTemplateMulti(
        const ImageBuffer& scene,
        const ImageBuffer& templ,
        RectI roi,
        float threshold = 0.80f,
        int method = 5,
        bool green_mask = false,
        OrderByKind order_by = OrderByKind::Horizontal,
        int max_results = 32);

    // Multi-scale Sobel edge-gradient ZNCC for MaaFramework FeatureMatch nodes.
    static std::vector<MatchCandidate> MatchFeatureMulti(
        const ImageBuffer& scene,
        const ImageBuffer& templ,
        RectI roi,
        float threshold = 0.60f,
        OrderByKind order_by = OrderByKind::Score);

    static MatchResult MatchColorROI(
        const ImageBuffer& scene,
        int roi_x, int roi_y, int roi_w, int roi_h,
        uint8_t r_min, uint8_t g_min, uint8_t b_min,
        uint8_t r_max, uint8_t g_max, uint8_t b_max,
        float min_ratio = 0.15f);

    // Full MaaFramework v5 ColorMatch supporting method=4 (RGB), method=40 (OpenCV HSV H:0..180), method=6 (GRAY),
    // multiple [lower, upper] pairs, count threshold, and 8-connected component BFS.
    static std::vector<MatchCandidate> MatchColorMulti(
        const ImageBuffer& scene,
        RectI roi,
        int method,
        std::span<const ColorRange> ranges,
        int min_count = 1,
        bool connected = false,
        OrderByKind order_by = OrderByKind::Horizontal);

    // Returns normalized similarity in [0.0, 1.0] inside roi for wait_freezes & ListCompleteRecognition.
    static float ComputeRoiSimilarity(const ImageBuffer& a, const ImageBuffer& b, RectI roi) noexcept;
};

} // namespace maaend_lite
