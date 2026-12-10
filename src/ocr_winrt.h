#pragma once

#include "vision_avx2.h"

#include <string>
#include <vector>

namespace maaend_lite {

struct OcrTextItem {
    RectI box{};       // Bounding box in full-frame (e.g. 1280x720) coordinates
    std::string text;  // UTF-8 recognized text
    float score = 0.95f;
};

struct OcrResult {
    bool ok = false;
    std::string full_text;
    std::vector<OcrTextItem> lines;
    std::vector<OcrTextItem> words;
    double elapsed_ms = 0.0;
};

// Zero-DLL Windows Native OCR Engine backed by Windows.Media.Ocr on an isolated MTA worker thread
// so calling Recognize() from STA UI threads or worker threads never deadlocks or conflicts with COM.
class WinRtOcrEngine {
public:
    static WinRtOcrEngine& Instance();

    bool IsAvailable();
    std::string LanguageTag();

    OcrResult Recognize(const ImageBuffer& scene, RectI roi);

private:
    WinRtOcrEngine();
    ~WinRtOcrEngine();

    WinRtOcrEngine(const WinRtOcrEngine&) = delete;
    WinRtOcrEngine& operator=(const WinRtOcrEngine&) = delete;

    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace maaend_lite
