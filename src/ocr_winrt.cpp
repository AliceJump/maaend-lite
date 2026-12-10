#include "ocr_winrt.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <mutex>
#include <queue>
#include <thread>

namespace maaend_lite {

namespace {

std::string HStringToUtf8(winrt::hstring const& hs) {
    if (hs.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, hs.c_str(), static_cast<int>(hs.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, hs.c_str(), static_cast<int>(hs.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// Removes spurious spaces inserted by Windows.Media.Ocr between adjacent CJK characters while keeping ASCII word spaces.
std::string CompactCjkSpaces(std::string_view s) {
    auto is_ascii_alnum = [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == ' ') {
            const bool prev_ascii = (i > 0) && is_ascii_alnum(static_cast<unsigned char>(s[i - 1]));
            size_t next_idx = i + 1;
            while (next_idx < s.size() && s[next_idx] == ' ') ++next_idx;
            const bool next_ascii = (next_idx < s.size()) && is_ascii_alnum(static_cast<unsigned char>(s[next_idx]));
            if (prev_ascii && next_ascii) {
                out.push_back(' ');
            }
            i = next_idx - 1;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

struct PreparedCrop {
    std::vector<uint8_t> bgra;
    int width = 0;
    int height = 0;
    int pad = 0;
    int scale = 1;
    int origin_x = 0;
    int origin_y = 0;
};

PreparedCrop PrepareOcrBitmap(const ImageBuffer& scene, RectI roi, bool invert_luma) {
    PreparedCrop out{};
    if (scene.bgra.empty() || scene.width <= 0 || scene.height <= 0) return out;

    if (roi.w <= 0 || roi.h <= 0) {
        roi = {0, 0, scene.width, scene.height};
    }
    const int x0 = std::clamp(roi.x, 0, scene.width - 1);
    const int y0 = std::clamp(roi.y, 0, scene.height - 1);
    const int cw = std::min(roi.w, scene.width - x0);
    const int ch = std::min(roi.h, scene.height - y0);
    if (cw <= 0 || ch <= 0) return out;

    int scale = 1;
    if (ch < 44 || cw < 44) {
        scale = 3;
    } else if (ch < 110) {
        scale = 2;
    }

    const int sw = cw * scale;
    const int sh = ch * scale;
    const int pad = 20;

    ImageBuffer cropped{};
    cropped.width = cw;
    cropped.height = ch;
    cropped.bgra.resize(static_cast<size_t>(cw) * ch * 4);
    uint64_t border_b = 0, border_g = 0, border_r = 0, border_n = 0;
    for (int y = 0; y < ch; ++y) {
        const uint8_t* srow = scene.bgra.data() + (static_cast<size_t>(y0 + y) * scene.width + x0) * 4;
        uint8_t* drow = cropped.bgra.data() + static_cast<size_t>(y) * cw * 4;
        for (int x = 0; x < cw; ++x) {
            uint8_t b = srow[x * 4 + 0];
            uint8_t g = srow[x * 4 + 1];
            uint8_t r = srow[x * 4 + 2];
            if (invert_luma) {
                b = static_cast<uint8_t>(255 - b);
                g = static_cast<uint8_t>(255 - g);
                r = static_cast<uint8_t>(255 - r);
            }
            drow[x * 4 + 0] = b;
            drow[x * 4 + 1] = g;
            drow[x * 4 + 2] = r;
            drow[x * 4 + 3] = 255;
            if (x == 0 || y == 0 || x == cw - 1 || y == ch - 1) {
                border_b += b;
                border_g += g;
                border_r += r;
                ++border_n;
            }
        }
    }

    ImageBuffer scaled{};
    if (scale > 1) {
        VisionEngine::ResizeBgraBilinear(cropped.bgra.data(), cw, ch, cw * 4, sw, sh, scaled);
    } else {
        scaled = std::move(cropped);
    }

    const uint8_t fill_b = border_n ? static_cast<uint8_t>(border_b / border_n) : (invert_luma ? 240 : 18);
    const uint8_t fill_g = border_n ? static_cast<uint8_t>(border_g / border_n) : (invert_luma ? 240 : 18);
    const uint8_t fill_r = border_n ? static_cast<uint8_t>(border_r / border_n) : (invert_luma ? 240 : 18);

    out.width = sw + pad * 2;
    out.height = sh + pad * 2;
    out.pad = pad;
    out.scale = scale;
    out.origin_x = x0;
    out.origin_y = y0;
    out.bgra.resize(static_cast<size_t>(out.width) * out.height * 4);

    for (size_t i = 0, n = static_cast<size_t>(out.width) * out.height; i < n; ++i) {
        out.bgra[i * 4 + 0] = fill_b;
        out.bgra[i * 4 + 1] = fill_g;
        out.bgra[i * 4 + 2] = fill_r;
        out.bgra[i * 4 + 3] = 255;
    }

    for (int y = 0; y < sh; ++y) {
        const uint8_t* srow = scaled.bgra.data() + static_cast<size_t>(y) * sw * 4;
        uint8_t* drow = out.bgra.data() + (static_cast<size_t>(y + pad) * out.width + pad) * 4;
        std::copy(srow, srow + static_cast<size_t>(sw) * 4, drow);
    }
    return out;
}

RectI MapBackRect(double rx, double ry, double rw, double rh, const PreparedCrop& crop, int max_w, int max_h) {
    const double ux0 = (rx - crop.pad) / static_cast<double>(crop.scale);
    const double uy0 = (ry - crop.pad) / static_cast<double>(crop.scale);
    const double uw = std::max(1.0, rw / static_cast<double>(crop.scale));
    const double uh = std::max(1.0, rh / static_cast<double>(crop.scale));

    int x = crop.origin_x + static_cast<int>(std::floor(ux0));
    int y = crop.origin_y + static_cast<int>(std::floor(uy0));
    int w = std::max(1, static_cast<int>(std::ceil(uw)));
    int h = std::max(1, static_cast<int>(std::ceil(uh)));

    x = std::clamp(x, 0, std::max(0, max_w - 1));
    y = std::clamp(y, 0, std::max(0, max_h - 1));
    w = std::min(w, std::max(1, max_w - x));
    h = std::min(h, std::max(1, max_h - y));
    return {x, y, w, h};
}

} // namespace

struct WinRtOcrEngine::Impl {
    struct Job {
        const ImageBuffer* scene = nullptr;
        RectI roi{};
        std::promise<OcrResult> promise;
    };

    std::mutex mu;
    std::condition_variable cv;
    std::queue<Job*> jobs;
    bool stop = false;
    bool init_done = false;
    bool available = false;
    std::string lang_tag;
    std::thread worker;

    Impl() {
        worker = std::thread([this]() { WorkerLoop(); });
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [this]() { return init_done; });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lk(mu);
            stop = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }

    void WorkerLoop() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        winrt::Windows::Media::Ocr::OcrEngine engine{nullptr};

        try {
            using winrt::Windows::Globalization::Language;
            using winrt::Windows::Media::Ocr::OcrEngine;

            const wchar_t* preferred_tags[] = {L"zh-Hans-CN", L"zh-Hans", L"zh-CN", L"zh-Hant", L"en-US"};
            for (const wchar_t* tag : preferred_tags) {
                Language lang{tag};
                if (OcrEngine::IsLanguageSupported(lang)) {
                    engine = OcrEngine::TryCreateFromLanguage(lang);
                    if (engine) break;
                }
            }
            if (!engine) {
                engine = OcrEngine::TryCreateFromUserProfileLanguages();
            }
            if (!engine) {
                auto langs = OcrEngine::AvailableRecognizerLanguages();
                if (langs.Size() > 0) {
                    engine = OcrEngine::TryCreateFromLanguage(langs.GetAt(0));
                }
            }
            if (engine) {
                lang_tag = HStringToUtf8(engine.RecognizerLanguage().LanguageTag());
            }
        } catch (...) {
            engine = nullptr;
        }

        {
            std::lock_guard<std::mutex> lk(mu);
            available = static_cast<bool>(engine);
            init_done = true;
        }
        cv.notify_all();

        for (;;) {
            Job* job = nullptr;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [this]() { return stop || !jobs.empty(); });
                if (stop && jobs.empty()) break;
                job = jobs.front();
                jobs.pop();
            }

            OcrResult res{};
            const auto t0 = std::chrono::steady_clock::now();
            if (engine && job->scene && !job->scene->bgra.empty()) {
                res = RunEngineOnScene(engine, *job->scene, job->roi, false);
                if (res.lines.empty() && job->roi.w > 0 && job->roi.h > 0 && job->roi.w * job->roi.h <= 240000) {
                    auto inv = RunEngineOnScene(engine, *job->scene, job->roi, true);
                    if (!inv.lines.empty()) {
                        res = std::move(inv);
                    }
                }
            }
            res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            job->promise.set_value(std::move(res));
        }

        engine = nullptr;
        winrt::uninit_apartment();
    }

    static OcrResult RunEngineOnScene(
        winrt::Windows::Media::Ocr::OcrEngine const& engine,
        const ImageBuffer& scene,
        RectI roi,
        bool invert) {
        OcrResult out{};
        try {
            using namespace winrt::Windows::Graphics::Imaging;
            using namespace winrt::Windows::Storage::Streams;

            const uint32_t max_dim = engine.MaxImageDimension();
            PreparedCrop crop = PrepareOcrBitmap(scene, roi, invert);
            if (crop.bgra.empty() || crop.width <= 0 || crop.height <= 0) return out;
            if (static_cast<uint32_t>(crop.width) > max_dim || static_cast<uint32_t>(crop.height) > max_dim) {
                return out;
            }

            DataWriter writer;
            writer.WriteBytes(winrt::array_view<const uint8_t>(
                crop.bgra.data(), crop.bgra.data() + crop.bgra.size()));
            IBuffer ibuf = writer.DetachBuffer();

            SoftwareBitmap sbmp = SoftwareBitmap::CreateCopyFromBuffer(
                ibuf, BitmapPixelFormat::Bgra8, crop.width, crop.height, BitmapAlphaMode::Ignore);

            auto ocr_res = engine.RecognizeAsync(sbmp).get();
            if (!ocr_res) return out;

            out.ok = true;
            for (auto const& line : ocr_res.Lines()) {
                std::string line_txt = CompactCjkSpaces(HStringToUtf8(line.Text()));
                if (line_txt.empty()) continue;

                double min_x = 1e9, min_y = 1e9, max_x = -1e9, max_y = -1e9;
                for (auto const& word : line.Words()) {
                    auto wr = word.BoundingRect();
                    min_x = std::min<double>(min_x, wr.X);
                    min_y = std::min<double>(min_y, wr.Y);
                    max_x = std::max<double>(max_x, wr.X + wr.Width);
                    max_y = std::max<double>(max_y, wr.Y + wr.Height);

                    std::string wtxt = CompactCjkSpaces(HStringToUtf8(word.Text()));
                    if (!wtxt.empty()) {
                        out.words.push_back(OcrTextItem{
                            MapBackRect(wr.X, wr.Y, wr.Width, wr.Height, crop, scene.width, scene.height),
                            std::move(wtxt),
                            0.95f
                        });
                    }
                }

                RectI lbox = (min_x <= max_x)
                    ? MapBackRect(min_x, min_y, max_x - min_x, max_y - min_y, crop, scene.width, scene.height)
                    : RectI{crop.origin_x, crop.origin_y, 1, 1};

                if (!out.full_text.empty()) out.full_text.push_back('\n');
                out.full_text.append(line_txt);
                out.lines.push_back(OcrTextItem{lbox, std::move(line_txt), 0.96f});
            }
        } catch (...) {
            out.ok = false;
        }
        return out;
    }
};

WinRtOcrEngine& WinRtOcrEngine::Instance() {
    static WinRtOcrEngine inst;
    return inst;
}

WinRtOcrEngine::WinRtOcrEngine() : impl_(new Impl()) {}
WinRtOcrEngine::~WinRtOcrEngine() { delete impl_; }

bool WinRtOcrEngine::IsAvailable() {
    return impl_ && impl_->available;
}

std::string WinRtOcrEngine::LanguageTag() {
    return impl_ ? impl_->lang_tag : std::string{};
}

OcrResult WinRtOcrEngine::Recognize(const ImageBuffer& scene, RectI roi) {
    if (!impl_ || !impl_->available) return {};
    Impl::Job job{&scene, roi, {}};
    auto fut = job.promise.get_future();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->jobs.push(&job);
    }
    impl_->cv.notify_one();
    return fut.get();
}

} // namespace maaend_lite
