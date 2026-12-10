#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace maaend_lite {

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

class VisionEngine {
public:
    static bool DecodePngFromMemory(std::span<const uint8_t> png_bytes, ImageBuffer& out, std::string* err = nullptr);
    static bool SaveBgraToPng(const wchar_t* out_path, const uint8_t* bgra, int width, int height, int stride);
    static void BgraToGray(const uint8_t* bgra, int width, int height, int stride, std::vector<uint8_t>& out_gray);

    static MatchResult MatchTemplateZNCC(
        const ImageBuffer& scene,
        const ImageBuffer& templ,
        int roi_x, int roi_y, int roi_w, int roi_h,
        float threshold = 0.80f);

    static MatchResult MatchColorROI(
        const ImageBuffer& scene,
        int roi_x, int roi_y, int roi_w, int roi_h,
        uint8_t r_min, uint8_t g_min, uint8_t b_min,
        uint8_t r_max, uint8_t g_max, uint8_t b_max,
        float min_ratio = 0.15f);
};

} // namespace maaend_lite
