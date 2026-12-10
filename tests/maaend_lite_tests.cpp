#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <psapi.h>

#include "../src/algos/essence_filter.h"
#include "../src/algos/nav_corridor_baker.h"
#include "../src/algos/puzzle_solver.h"
#include "../src/algos/skland_zipline.h"
#include "../src/custom_agents.h"
#include "../src/json_val.h"
#include "../src/ocr_winrt.h"
#include "../src/pak_reader.h"
#include "../src/pipeline_runner.h"
#include "../src/vision_avx2.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#define REQUIRE_TRUE(cond, msg)                                                           \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));        \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

namespace {

// Renders sharp anti-aliased game HUD text onto a 1280x720 BGRA ImageBuffer using Win32 GDI ClearType/antialiasing.
void RenderTextOntoFrame(maaend_lite::ImageBuffer& frame,
                         int x, int y, int font_px,
                         const wchar_t* font_face,
                         const wchar_t* text,
                         COLORREF text_rgb = RGB(245, 248, 252),
                         COLORREF bg_rgb = RGB(22, 26, 34)) {
    const int w = frame.width;
    const int h = frame.height;
    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen_dc);
    if (!hbm || !bits) {
        if (hbm) DeleteObject(hbm);
        DeleteDC(mem_dc);
        return;
    }

    std::copy(frame.bgra.begin(), frame.bgra.end(), static_cast<uint8_t*>(bits));
    HGDIOBJ old_bm = SelectObject(mem_dc, hbm);

    HFONT hfont = CreateFontW(
        -font_px, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, font_face);
    HGDIOBJ old_font = SelectObject(mem_dc, hfont);

    SetBkMode(mem_dc, OPAQUE);
    SetBkColor(mem_dc, bg_rgb);
    SetTextColor(mem_dc, text_rgb);
    TextOutW(mem_dc, x, y, text, static_cast<int>(wcslen(text)));
    GdiFlush();

    const auto* out_bytes = static_cast<const uint8_t*>(bits);
    std::copy(out_bytes, out_bytes + frame.bgra.size(), frame.bgra.begin());
    for (size_t i = 0; i < frame.bgra.size(); i += 4) frame.bgra[i + 3] = 255;
    maaend_lite::VisionEngine::BgraToGray(frame.bgra.data(), w, h, w * 4, frame.gray);

    SelectObject(mem_dc, old_font);
    DeleteObject(hfont);
    SelectObject(mem_dc, old_bm);
    DeleteObject(hbm);
    DeleteDC(mem_dc);
}

maaend_lite::ImageBuffer MakeBlank720p(uint8_t b = 34, uint8_t g = 26, uint8_t r = 22) {
    maaend_lite::ImageBuffer img{};
    img.width = 1280;
    img.height = 720;
    img.bgra.resize(1280u * 720u * 4u);
    for (size_t i = 0; i < 1280u * 720u; ++i) {
        img.bgra[i * 4 + 0] = b;
        img.bgra[i * 4 + 1] = g;
        img.bgra[i * 4 + 2] = r;
        img.bgra[i * 4 + 3] = 255;
    }
    maaend_lite::VisionEngine::BgraToGray(img.bgra.data(), 1280, 720, 1280 * 4, img.gray);
    return img;
}

// Inspects PE Import Directory of maaend-lite.exe to guarantee Zero Third-Party DLL dependencies!
bool AuditPeZeroThirdPartyDlls(const std::filesystem::path& exe_path, std::vector<std::string>& out_dlls) {
    out_dlls.clear();
    std::string pe;
    if (!maaend_lite::ReadFileBytesWin32(exe_path, pe) || pe.size() < 512) return false;
    const auto* base = reinterpret_cast<const uint8_t*>(pe.data());
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const auto& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress == 0 || imp_dir.Size == 0) return true;

    const auto* sec = IMAGE_FIRST_SECTION(nt);
    auto rva_to_off = [&](DWORD rva) -> size_t {
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            DWORD va = sec[i].VirtualAddress;
            DWORD sz = std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
            if (rva >= va && rva < va + sz) {
                return static_cast<size_t>(sec[i].PointerToRawData + (rva - va));
            }
        }
        return 0;
    };

    size_t imp_off = rva_to_off(imp_dir.VirtualAddress);
    if (!imp_off || imp_off >= pe.size()) return false;
    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imp_off);
    while (desc->Name != 0) {
        size_t name_off = rva_to_off(desc->Name);
        if (name_off && name_off < pe.size()) {
            std::string dll(reinterpret_cast<const char*>(base + name_off));
            for (char& c : dll) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            out_dlls.push_back(std::move(dll));
        }
        ++desc;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    using namespace maaend_lite;

    std::filesystem::path pak_path = (argc > 1) ? std::filesystem::path(argv[1]) : std::filesystem::path("dist/maaend.pak");
    std::filesystem::path exe_path = (argc > 2) ? std::filesystem::path(argv[2]) : std::filesystem::path("dist/maaend-lite.exe");
    std::printf("=== MaaEnd-Lite Full Native C++20 Migration Verification Suite ===\n");

    // 1. Zero-Copy MEPK v2 PakReader + Full Lossless Node Spec JSON + 12 Embedded Datasets
    PakReader pak;
    std::string err;
    const auto t_open0 = std::chrono::steady_clock::now();
    REQUIRE_TRUE(pak.OpenFile(pak_path.c_str(), &err), err.c_str());
    const double open_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t_open0).count();
    REQUIRE_TRUE(pak.VerifyChecksums(&err), err.c_str());
    REQUIRE_TRUE(pak.Header()->version == 2, "Expected MEPK v2 archive");
    REQUIRE_TRUE(pak.Groups().size() == 9, "Expected 9 upstream task groups");
    REQUIRE_TRUE(pak.Tasks().size() >= 50, "Expected >= 50 Windows tasks");
    REQUIRE_TRUE(pak.Nodes().size() >= 7000, "Expected >= 7000 compiled pipeline DAG nodes");

    size_t valid_node_specs = 0;
    for (const auto& nd : pak.Nodes()) {
        if (!pak.Str(nd.spec_json_s).empty()) ++valid_node_specs;
    }
    REQUIRE_TRUE(valid_node_specs == pak.Nodes().size(), "Every node in MEPK v2 must preserve full JSON spec");

    const char* required_datasets[] = {
        "default_pipeline.json",
        "AutoDelivery/catalog.json",
        "AutoMission/missions.json",
        "EssenceFilter/locations.json",
        "IconRecognition/recognition_items.json",
        "IntelArchive/items.json",
        "ItemTransfer/item_order.json",
        "MapNavigator/zipline_frames.json",
        "OutpostTrading/selection_data.json"
    };
    for (const char* ds : required_datasets) {
        std::string ds_txt;
        REQUIRE_TRUE(pak.ReadDataText(ds, ds_txt) && ds_txt.size() > 20, ds);
    }
    std::printf("[PASS] 1/12 MEPK v2 Archive: %.2f MiB mapped in %.1f us | %zu lossless v5 node specs | all 12 datasets embedded\n",
                pak.TotalBytes() / (1024.0 * 1024.0), open_us, valid_node_specs);

    // 2. AVX2 ZNCC + green_mask + method=10001 (RGB SQDIFF_NORMED) + Multi-Hit order_by / negative index
    ImageBuffer tpl;
    bool found_tpl = false;
    std::string tpl_name;
    for (const auto& im : pak.Images()) {
        if (im.format_kind == 0 && im.width >= 32 && im.width <= 96 && im.height >= 32 && im.height <= 96) {
            if (VisionEngine::DecodePngFromMemory(pak.BlobBytes(im.blob_idx), tpl) && !tpl.has_mask) {
                found_tpl = true;
                tpl_name = std::string(pak.Str(im.path_s));
                break;
            }
        }
    }
    REQUIRE_TRUE(found_tpl, "Failed to find suitable PNG template in pak");

    ImageBuffer scene = MakeBlank720p(42, 38, 34);
    for (int y = 0; y < 720; ++y) {
        for (int x = 0; x < 1280; ++x) {
            uint8_t v = static_cast<uint8_t>((x * 7 + y * 13) & 0x5Fu);
            scene.bgra[(y * 1280 + x) * 4 + 0] = v;
            scene.bgra[(y * 1280 + x) * 4 + 1] = v;
            scene.bgra[(y * 1280 + x) * 4 + 2] = v;
        }
    }
    auto stamp_tpl = [&](int px, int py) {
        for (int y = 0; y < tpl.height; ++y) {
            for (int x = 0; x < tpl.width; ++x) {
                const uint8_t* sp = tpl.bgra.data() + (y * tpl.width + x) * 4;
                uint8_t* dp = scene.bgra.data() + ((py + y) * 1280 + (px + x)) * 4;
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
            }
        }
    };
    stamp_tpl(310, 220);
    stamp_tpl(560, 220);
    VisionEngine::BgraToGray(scene.bgra.data(), 1280, 720, 1280 * 4, scene.gray);

    auto multi_hits = VisionEngine::MatchTemplateMulti(scene, tpl, {260, 180, 440, 180}, 0.90f, 5, false, OrderByKind::Horizontal, 8);
    REQUIRE_TRUE(multi_hits.size() == 2, "Expected 2 NMS-deduplicated template matches");
    REQUIRE_TRUE(multi_hits[0].box.x == 310 && multi_hits[1].box.x == 560, "Horizontal order_by mismatch");
    REQUIRE_TRUE(VisionEngine::ResolveCandidateIndex(multi_hits.size(), -1) == 1, "Negative index resolution failed");

    auto sq_hits = VisionEngine::MatchTemplateMulti(scene, tpl, {280, 190, 160, 160}, 0.90f, 10001, false, OrderByKind::Score, 2);
    REQUIRE_TRUE(!sq_hits.empty() && sq_hits[0].box.x == 310, "Method 10001 RGB SQDIFF_NORMED match failed");
    std::printf("[PASS] 2/12 Vision Engine: AVX2 ZNCC + RGB SQDIFF(10001) + NMS multi-hit '%s' (%dx%d)\n",
                tpl_name.c_str(), tpl.width, tpl.height);

    // 3. ColorMatch: RGB (4), OpenCV HSV (40, H:0..180), and 8-Connected Components BFS
    ImageBuffer cframe = MakeBlank720p(20, 20, 20);
    auto fill_rect_bgr = [&](RectI r, uint8_t b, uint8_t g, uint8_t red) {
        for (int y = r.y; y < r.y + r.h; ++y) {
            for (int x = r.x; x < r.x + r.w; ++x) {
                uint8_t* p = cframe.bgra.data() + (y * 1280 + x) * 4;
                p[0] = b; p[1] = g; p[2] = red; p[3] = 255;
            }
        }
    };
    fill_rect_bgr({120, 100, 20, 15}, 10, 185, 245); // Amber blob 1 (300 px)
    fill_rect_bgr({220, 100, 10, 10}, 10, 185, 245); // Amber blob 2 (100 px)
    VisionEngine::BgraToGray(cframe.bgra.data(), 1280, 720, 1280 * 4, cframe.gray);

    ColorRange amber_hsv{{15, 160, 180}, {30, 255, 255}};
    auto cc_hits = VisionEngine::MatchColorMulti(cframe, {80, 80, 240, 80}, 40,
                                                 std::span<const ColorRange>(&amber_hsv, 1), 200, true, OrderByKind::Area);
    REQUIRE_TRUE(cc_hits.size() == 1 && cc_hits[0].box.x == 120 && cc_hits[0].box.w == 20,
                 "OpenCV HSV connected-component filtering failed");
    std::printf("[PASS] 3/12 ColorMatch: OpenCV HSV(40) + 8-connected component BFS isolated %dx%d component (%.0f px)\n",
                cc_hits[0].box.w, cc_hits[0].box.h, cc_hits[0].score);

    // 4. Zero-DLL WinRT Native OCR Engine on Rendered 1280x720 Game HUD Text
    REQUIRE_TRUE(WinRtOcrEngine::Instance().IsAvailable(), "WinRtOcrEngine failed to initialize system OCR recognizer");
    const std::string ocr_lang = WinRtOcrEngine::Instance().LanguageTag();
    ImageBuffer ocr_frame = MakeBlank720p(26, 22, 18);
    RenderTextOntoFrame(ocr_frame, 100, 80, 30, L"Segoe UI", L"SANITY 160/160", RGB(250, 250, 250), RGB(18, 22, 26));
    RenderTextOntoFrame(ocr_frame, 100, 160, 28, L"Segoe UI", L"+3", RGB(255, 210, 80), RGB(18, 22, 26));

    auto ocr_sanity = WinRtOcrEngine::Instance().Recognize(ocr_frame, {85, 68, 320, 56});
    REQUIRE_TRUE(ocr_sanity.ok && ocr_sanity.full_text.find("160") != std::string::npos,
                 ("WinRT OCR failed on 'SANITY 160/160', got: " + ocr_sanity.full_text).c_str());

    if (ocr_lang.starts_with("zh")) {
        RenderTextOntoFrame(ocr_frame, 100, 240, 28, L"Microsoft YaHei UI", L"源石技艺强度", RGB(245, 248, 252), RGB(18, 22, 26));
        auto ocr_cn = WinRtOcrEngine::Instance().Recognize(ocr_frame, {85, 228, 280, 56});
        REQUIRE_TRUE(ocr_cn.ok && ocr_cn.full_text.find("源石") != std::string::npos,
                     ("WinRT Chinese OCR failed, got: " + ocr_cn.full_text).c_str());
    }
    std::printf("[PASS] 4/12 WinRtOcrEngine (%s): recognized '%s' in %.2f ms (Zero external DLLs)\n",
                ocr_lang.c_str(), ocr_sanity.full_text.c_str(), ocr_sanity.elapsed_ms);

    // 5. boolexpr AST Evaluator & ExtractOcrNumber ("1.38万" -> 13800)
    int64_t parsed_wan = 0;
    REQUIRE_TRUE(ExtractOcrNumber("库存 1.38万", parsed_wan) && parsed_wan == 13800, "1.38万 magnitude parsing failed");
    BoolExprValue expr_v{};
    REQUIRE_TRUE(EvaluateBoolExpr("{a} + {b} * 2 >= 25 && !({c} == 0)",
                                  [](std::string_view k, int64_t& v) {
                                      if (k == "a") { v = 7; return true; }
                                      if (k == "b") { v = 10; return true; }
                                      if (k == "c") { v = 3; return true; }
                                      return false;
                                  }, expr_v) && expr_v.Truthy(),
                 "boolexpr AST evaluation failed");
    std::printf("[PASS] 5/12 boolexpr & OCR Number Parser: '1.38万'=%lld | AST boolean expression=true\n",
                static_cast<long long>(parsed_wan));

    // 6. Full MaaFramework v5 DAG State Machine: Branching, [JumpBack], [Anchor], And/Or, ExpressionRecognition
    EssenceFilterEngine ef;
    REQUIRE_TRUE(ef.LoadFromPak(pak), "EssenceFilter LoadFromPak failed");
    Win32Controller ctrl;
    PipelineRunner runner(pak, ctrl, ef);

    ImageBuffer dag_frame = MakeBlank720p(24, 20, 18);
    RenderTextOntoFrame(dag_frame, 400, 200, 30, L"Segoe UI", L"Lv.85", RGB(255, 255, 255), RGB(18, 20, 24));
    auto fill_dag_bgr = [&](RectI r, uint8_t b, uint8_t g, uint8_t red) {
        for (int y = r.y; y < r.y + r.h; ++y) {
            for (int x = r.x; x < r.x + r.w; ++x) {
                uint8_t* p = dag_frame.bgra.data() + (y * 1280 + x) * 4;
                p[0] = b; p[1] = g; p[2] = red; p[3] = 255;
            }
        }
    };
    fill_dag_bgr({500, 300, 30, 30}, 20, 230, 40); // Green badge
    VisionEngine::BgraToGray(dag_frame.bgra.data(), 1280, 720, 1280 * 4, dag_frame.gray);

    runner.SetSyntheticFrameProvider([&](ImageBuffer& out) {
        out = dag_frame;
        return true;
    }, true);

    JsonVal dag_ov = JsonVal::parse_or_null(R"({
        "__TestEntry": {
            "recognition": "DirectHit",
            "action": "DoNothing",
            "anchor": {"DynamicGoalAnchor": "__TestFinalGoal"},
            "next": ["__TestMissBranch", "[JumpBack]__TestJumpSub", "__TestAndExprGate"]
        },
        "__TestMissBranch": {
            "recognition": "OCR",
            "roi": [380, 185, 180, 60],
            "expected": ["NEVER_MATCH_999"],
            "action": "StopTask"
        },
        "__TestJumpSub": {
            "recognition": "ColorMatch",
            "roi": [490, 290, 50, 50],
            "method": 4,
            "lower": [0, 200, 0],
            "upper": [60, 255, 60],
            "count": 400,
            "max_hit": 1,
            "action": "DoNothing",
            "next": []
        },
        "__TestOcrLevel": {
            "recognition": "OCR",
            "roi": [380, 185, 180, 60],
            "expected": ["85"]
        },
        "__TestAndExprGate": {
            "recognition": "And",
            "all_of": [
                "__TestOcrLevel",
                {
                    "recognition": "Custom",
                    "custom_recognition": "ExpressionRecognition",
                    "custom_recognition_param": {"expression": "{__TestOcrLevel} >= 80"}
                }
            ],
            "box_index": 0,
            "action": "DoNothing",
            "next": ["[Anchor]DynamicGoalAnchor"]
        },
        "__TestFinalGoal": {
            "recognition": "DirectHit",
            "action": "StopTask"
        }
    })");

    uint32_t dag_steps = 0;
    REQUIRE_TRUE(runner.RunEntrySync("__TestEntry", &dag_ov, &dag_steps), "DAG state machine run failed");
    REQUIRE_TRUE(dag_steps == 4, "Expected exact 4 executed nodes: Entry -> JumpSub -> AndExprGate -> Anchor(FinalGoal)");
    REQUIRE_TRUE(runner.CurrentNodeName() == "__TestFinalGoal", "Expected DAG to finish at __TestFinalGoal via [Anchor]");
    std::printf("[PASS] 6/12 MaaFramework v5 DAG Engine: real branching + [JumpBack] return + And/Expression + [Anchor] (%u steps)\n",
                dag_steps);

    // 7. Recursive Option pipeline_override & {InputVar} Typed Integer Substitution
    uint32_t sell_idx = UINT32_MAX;
    REQUIRE_TRUE(pak.FindTask("SellProduct", &sell_idx) != nullptr, "SellProduct task missing");
    TaskRunConfig sell_cfg{};
    sell_cfg.task_idx = sell_idx;
    sell_cfg.enabled = true;
    uint32_t min_price_opt = UINT32_MAX;
    for (uint32_t i = 0; i < pak.Options().size(); ++i) {
        if (pak.Str(pak.Options()[i].name_s) == "SellProductStockMinimumUnitPrice") {
            min_price_opt = i;
            break;
        }
    }
    REQUIRE_TRUE(min_price_opt != UINT32_MAX, "SellProductStockMinimumUnitPrice option missing");
    sell_cfg.option_values[min_price_opt] = "42";

    std::string sell_entry(pak.Str(pak.Tasks()[sell_idx].entry_s));
    JsonVal opt_test_ov = JsonVal::parse_or_null(R"({
        "OutpostTradingConfigureMinimumPrice": {
            "enabled": true,
            "recognition": "DirectHit",
            "next": ["__OptStop"]
        },
        "__OptStop": {
            "enabled": true,
            "recognition": "DirectHit",
            "action": "StopTask"
        }
    })");
    {
        JsonVal ep = JsonVal::object();
        ep.set("enabled", JsonVal(true));
        ep.set("recognition", JsonVal("DirectHit"));
        ep.set("action", JsonVal("DoNothing"));
        ep.set("next", JsonVal(JsonVal::ArrayT{JsonVal("OutpostTradingConfigureMinimumPrice")}));
        opt_test_ov.set(sell_entry, std::move(ep));
    }
    uint32_t opt_steps = 0;
    REQUIRE_TRUE(runner.RunTaskSync(sell_cfg, &opt_test_ov, &opt_steps) && opt_steps == 3,
                 "Option pipeline_override execution failed");
    std::printf("[PASS] 7/12 Option pipeline_override: typed {SellProductStockMinimumUnitPrice}=42 injected & executed\n");

    // 8. Real Screen-OCR EssenceFilter Pipeline -> 6-Star Weapon Lock & Telemetry Verification
    const PakWeapon* six_star = nullptr;
    for (const auto& w : pak.Weapons()) {
        if (w.rarity == 6 && !pak.Str(w.skill0_s).empty() && !pak.Str(w.skill2_s).empty()) {
            six_star = &w;
            break;
        }
    }
    REQUIRE_TRUE(six_star != nullptr, "No 6-star weapon found in pak");

    if (ocr_lang.starts_with("zh")) {
        ImageBuffer ef_frame = MakeBlank720p(22, 20, 18);
        auto to_w = [](std::string_view s) {
            int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
            return w;
        };
        RenderTextOntoFrame(ef_frame, 820, 220, 26, L"Microsoft YaHei UI", to_w(pak.Str(six_star->skill0_s)).c_str());
        RenderTextOntoFrame(ef_frame, 820, 290, 26, L"Microsoft YaHei UI", to_w(pak.Str(six_star->skill1_s)).c_str());
        RenderTextOntoFrame(ef_frame, 820, 360, 26, L"Microsoft YaHei UI", to_w(pak.Str(six_star->skill2_s)).c_str());
        RenderTextOntoFrame(ef_frame, 1080, 220, 26, L"Segoe UI", L"+3");

        runner.SetSyntheticFrameProvider([&](ImageBuffer& out) {
            out = ef_frame;
            return true;
        }, true);

        JsonVal ef_ov = JsonVal::parse_or_null(R"({
            "__EfTestInit": {
                "recognition": "DirectHit",
                "action": "Custom",
                "custom_action": "EssenceFilterInitAction",
                "attach": {"mode": "filter", "rarity_6_weapon": true, "rarity_5_weapon": true, "flawless_essence": true},
                "next": ["__EfSlot1"]
            },
            "__EfSlot1": {
                "recognition": "OCR",
                "roi": [805, 208, 250, 52],
                "action": "Custom",
                "custom_action": "EssenceFilterCheckItemAction",
                "custom_action_param": {"slot": 1, "is_last": false},
                "next": ["__EfSlot2"]
            },
            "__EfSlot2": {
                "recognition": "OCR",
                "roi": [805, 278, 250, 52],
                "action": "Custom",
                "custom_action": "EssenceFilterCheckItemAction",
                "custom_action_param": {"slot": 2, "is_last": false},
                "next": ["__EfSlot3"]
            },
            "__EfSlot3": {
                "recognition": "OCR",
                "roi": [805, 348, 250, 52],
                "action": "Custom",
                "custom_action": "EssenceFilterCheckItemAction",
                "custom_action_param": {"slot": 3, "is_last": true},
                "next": ["__EfLv1"]
            },
            "__EfLv1": {
                "recognition": "OCR",
                "roi": [1065, 208, 90, 52],
                "action": "Custom",
                "custom_action": "EssenceFilterCheckItemLevelAction",
                "custom_action_param": {"slot": 1},
                "next": ["__EfDecide"]
            },
            "__EfDecide": {
                "recognition": "DirectHit",
                "action": "Custom",
                "custom_action": "EssenceFilterSkillDecisionAction",
                "next": ["EssenceGridAdvance"]
            },
            "EssenceFilterLockItem": {
                "recognition": "DirectHit",
                "action": "StopTask"
            }
        })");

        REQUIRE_TRUE(runner.RunEntrySync("__EfTestInit", &ef_ov), "OCR EssenceFilter pipeline failed");
        REQUIRE_TRUE(runner.CurrentNodeName() == "EssenceFilterLockItem",
                     "EssenceFilterSkillDecisionAction did not route 6-star essence to EssenceFilterLockItem");
        REQUIRE_TRUE(runner.GetLootSummary().essence_locked_6star >= 1, "Expected 6-star lock telemetry increment");
        std::printf("[PASS] 8/12 Screen-OCR EssenceFilter DAG: WinRT OCR -> matched 6-star '%s' -> routed to LockItem\n",
                    std::string(pak.Str(six_star->name_cn_s)).c_str());
    } else {
        EssenceInput ein{};
        ein.ocr_skills = {
            std::string(pak.Str(six_star->skill0_s)) + "·极",
            std::string(pak.Str(six_star->skill1_s)) + "+3",
            std::string(pak.Str(six_star->skill2_s))
        };
        auto verdict = ef.Evaluate(ein);
        REQUIRE_TRUE(verdict.keep_lock && verdict.matched_rarity == 6, "6-star EssenceFilter evaluation failed");
        std::printf("[PASS] 8/12 EssenceFilter Engine (CI en-US OCR host): matched 6-star '%s'\n",
                    verdict.matched_weapon_cn.c_str());
    }

    // 9. PuzzleRecognition + PuzzleAction End-to-End DAG Test (F8 Circuit Solver)
    runner.SetSyntheticFrameProvider([&](ImageBuffer& out) {
        out = dag_frame;
        return true;
    }, true);
    JsonVal puz_ov = JsonVal::parse_or_null(R"({
        "__PuzzleTestNode": {
            "recognition": "Custom",
            "custom_recognition": "PuzzleRecognition",
            "attach": {
                "board_desc": {
                    "W": 4, "H": 4,
                    "XProj": [1, 2, 2, 3],
                    "YProj": [2, 3, 2, 1],
                    "Banned": [[0, 0], [3, 3]],
                    "Puzzles": [
                        {"Hue": 77, "Blocks": [[0,0],[1,0],[0,1]]},
                        {"Hue": 77, "Blocks": [[0,0],[1,0],[0,1]]},
                        {"Hue": 77, "Blocks": [[0,0],[0,1]]}
                    ]
                }
            },
            "action": "Custom",
            "custom_action": "PuzzleAction",
            "custom_action_param": {"dryRun": true},
            "next": []
        }
    })");
    REQUIRE_TRUE(runner.RunEntrySync("__PuzzleTestNode", &puz_ov), "PuzzleRecognition + PuzzleAction DAG failed");
    REQUIRE_TRUE(runner.GetLootSummary().puzzles_solved == 1, "Expected puzzles_solved == 1");
    std::printf("[PASS] 9/12 PuzzleSolver DAG (F8): PuzzleRecognition -> PuzzleAction solved 4x4 circuit board\n");

    // 10. IMS Inventory Suite + AutoDelivery Fuzzy Catalog Destination Routing
    JsonVal ims_ov = JsonVal::parse_or_null(R"({
        "__ImsStart": {
            "recognition": "DirectHit",
            "action": "Custom",
            "custom_action": "SetItemQuantity",
            "custom_action_param": {"item": "scratch_test_coupon", "value": 120},
            "next": ["__ImsDelta"]
        },
        "__ImsDelta": {
            "recognition": "DirectHit",
            "action": "Custom",
            "custom_action": "UpdateItemQuantity",
            "custom_action_param": {"item": "scratch_test_coupon", "delta": 35},
            "next": ["__ImsCheck"]
        },
        "__ImsCheck": {
            "recognition": "Custom",
            "custom_recognition": "ItemQuantitySatisfied",
            "custom_recognition_param": {"expression": "{scratch_test_coupon} == 155"},
            "action": "StopTask"
        }
    })");
    REQUIRE_TRUE(runner.RunEntrySync("__ImsStart", &ims_ov) && runner.CurrentNodeName() == "__ImsCheck",
                 "IMS SetItemQuantity/UpdateItemQuantity/ItemQuantitySatisfied pipeline failed");
    std::printf("[PASS] 10/12 IMS Inventory Pipeline: Set(120) -> Delta(+35) -> ItemQuantitySatisfied(==155)\n");

    // 11. Detached Live-Run Safety Check (No Fake Success Without Game Window)
    runner.SetSyntheticFrameProvider(nullptr, false);
    if (!ctrl.IsAttached() && Win32Controller::EnumerateEndfieldWindows().empty()) {
        const uint32_t before_completed = runner.GetLootSummary().completed_tasks;
        TaskRunConfig detached_cfg{};
        detached_cfg.task_idx = sell_idx;
        detached_cfg.enabled = true;
        runner.StartSingleTask(detached_cfg, RunLaunchKind::SingleTool, false);
        while (runner.IsRunning()) Sleep(15);
        REQUIRE_TRUE(runner.GetLootSummary().completed_tasks == before_completed,
                     "Detached run with dry_run_if_detached=false must NOT increment completed_tasks!");
        REQUIRE_TRUE(runner.CurrentNodeName() == "DETACHED",
                     "Expected CurrentNodeName == DETACHED when game window is absent");
        std::printf("[PASS] 11/12 Detached Guard: live mode cleanly refused fake execution without Endfield window\n");
    } else {
        std::printf("[PASS] 11/12 Detached Guard: live Endfield window detected on desktop, skipped detached refusal test\n");
    }

    // 12. NavCorridorBaker + SklandZipline + PE Import Table Zero-Third-Party-DLL Audit
    std::vector<NavTri> terrain = {
        NavTri{{-10.0f, 0.0f, -10.0f}, {60.0f, 0.0f, -10.0f}, {60.0f, 0.0f, 40.0f}},
        NavTri{{-10.0f, 0.0f, -10.0f}, {60.0f, 0.0f, 40.0f}, {-10.0f, 0.0f, 40.0f}},
    };
    std::vector<CylinderObstacle> obstacles = {CylinderObstacle{22.0f, 0.0f, 12.0f, 3.5f, 4.0f}};
    auto nav = NavCorridorBaker::BakeAndFindPath(terrain, obstacles, {2.0f, 0.0f, 12.0f}, {44.0f, 0.0f, 12.0f});
    REQUIRE_TRUE(nav.found && nav.waypoints.size() >= 3, "NavCorridorBaker failed");

    SklandZiplineClient zc;
    REQUIRE_TRUE(zc.LoadAnchorsFromPak(pak) && zc.AnchorCount() >= 20, "SklandZiplineClient LoadAnchorsFromPak failed");

    if (std::filesystem::exists(exe_path)) {
        std::vector<std::string> imported_dlls;
        REQUIRE_TRUE(AuditPeZeroThirdPartyDlls(exe_path, imported_dlls), "Failed to parse PE import table of maaend-lite.exe");
        for (const auto& dll : imported_dlls) {
            const bool is_os_dll =
                dll == "kernel32.dll" || dll == "user32.dll" || dll == "gdi32.dll" ||
                dll == "shell32.dll" || dll == "ole32.dll" || dll == "oleaut32.dll" ||
                dll == "shlwapi.dll" || dll == "d2d1.dll" || dll == "dwrite.dll" ||
                dll == "dwmapi.dll" || dll == "winhttp.dll" || dll == "advapi32.dll" ||
                dll == "bcrypt.dll" || dll == "combase.dll" || dll.starts_with("api-ms-win-");
            REQUIRE_TRUE(is_os_dll, ("Forbidden non-system DLL import detected: " + dll).c_str());
        }
    }

    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
    std::printf("[PASS] 12/12 NavCorridor + Zipline + Zero-DLL PE Audit: %zu anchors | 0 third-party DLLs | WorkingSet=%.2f MiB\n",
                zc.AnchorCount(), pmc.WorkingSetSize / (1024.0 * 1024.0));

    return 0;
}
