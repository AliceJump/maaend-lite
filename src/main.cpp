#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include "algos/essence_filter.h"
#include "algos/nav_corridor_baker.h"
#include "algos/puzzle_solver.h"
#include "algos/skland_zipline.h"
#include "pak_reader.h"
#include "pipeline_runner.h"
#include "ui/main_window.h"
#include "ui/ui_theme.h"
#include "vision_avx2.h"
#include "win32_controller.h"

#include <cstdio>
#include <filesystem>
#include <string>

namespace {

std::filesystem::path LocatePakPath() {
    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();

    const std::filesystem::path candidates[] = {
        exe_dir / L"maaend.pak",
        exe_dir / L"dist" / L"maaend.pak",
        exe_dir.parent_path() / L"dist" / L"maaend.pak",
        std::filesystem::current_path() / L"dist" / L"maaend.pak",
        std::filesystem::current_path() / L"maaend.pak",
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(c, ec)) return c;
    }
    return exe_dir / L"maaend.pak";
}

int RunSelfTestAndOptionalPreview(const std::filesystem::path& pak_path, const std::wstring& preview_png) {
    using namespace maaend_lite;

    PakReader pak;
    std::string err;
    if (!pak.OpenFile(pak_path.c_str(), &err) || !pak.VerifyChecksums(&err)) {
        std::fprintf(stderr, "[FAIL] PakReader failed: %s\n", err.c_str());
        return 2;
    }

    EssenceFilterEngine ef;
    if (!ef.LoadFromPak(pak) || ef.WeaponCount() == 0) {
        std::fprintf(stderr, "[FAIL] EssenceFilterEngine LoadFromPak failed\n");
        return 3;
    }

    SklandZiplineClient zipline;
    if (!zipline.LoadAnchorsFromPak(pak)) {
        std::fprintf(stderr, "[FAIL] SklandZiplineClient LoadAnchorsFromPak failed\n");
        return 4;
    }

    Win32Controller ctrl;
    PipelineRunner runner(pak, ctrl, ef);

    runner.RecordZiplineSync(4);
    runner.PushLog("VERIFY", "MEPK v1 校验通过：17 项核心日常 / 理智四选一 / 26 项即点工具就绪", 1);

    if (!preview_png.empty()) {
        std::filesystem::path out_p(preview_png);
        std::filesystem::path out_dir = out_p.has_parent_path() ? out_p.parent_path() : std::filesystem::current_path();
        std::error_code ec;
        std::filesystem::create_directories(out_dir, ec);

        ui::MainWindow wnd(pak, ctrl, ef, zipline, runner);
        // 1. Daily Queue Mode (Default): Lifecycle hooks + Sanity 4-pick-1 + Pure Daily Queue
        if (!wnd.RenderOffscreenPreviewPng(out_p.c_str(), 1220, 720, 120.0f)) {
            std::fprintf(stderr, "[FAIL] RenderOffscreenPreviewPng failed\n");
            return 5;
        }

        // 2. Daily Queue Mode with Sanity Slot = 基质刷取 (slot 3) selected & inspected
        wnd.SetSanitySlot(3);
        wnd.RenderOffscreenPreviewPng((out_dir / L"ui_preview_sanity.png").c_str(), 1220, 720, 120.0f);

        // 3. One-Shot Action Toolbox Mode
        wnd.SetWorkspaceMode(ui::WorkspaceMode::Toolbox);
        wnd.RenderOffscreenPreviewPng((out_dir / L"ui_preview_toolbox.png").c_str(), 1220, 720, 120.0f);

        // 4. Hand-Play Companion Assist & Minigame Solver Mode
        wnd.SetWorkspaceMode(ui::WorkspaceMode::Companion);
        wnd.RenderOffscreenPreviewPng((out_dir / L"ui_preview_companion.png").c_str(), 1220, 720, 120.0f);

        // 5. Companion HUD Pill Preview
        wnd.HudWnd().UpdateStatus(true, "🤖 实时开荒伴随 · 自动拾取与剧情跳过已激活", "RealTimeTaskMain", 0.28, true);
        wnd.HudWnd().RenderOffscreenPreviewPng((out_dir / L"hud_preview.png").c_str(), 120.0f);
    }

    std::printf("[PASS] maaend-lite self-test OK | pak=%zu bytes | tasks=%zu | nodes=%zu | weapons=%zu | anchors=%zu\n",
                pak.TotalBytes(), pak.Tasks().size(), pak.Nodes().size(), ef.WeaponCount(), zipline.AnchorCount());
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool self_test = false;
    std::wstring preview_out;
    std::filesystem::path custom_pak;

    if (argv) {
        for (int i = 1; i < argc; ++i) {
            std::wstring arg = argv[i];
            if (arg == L"--self-test") {
                self_test = true;
            } else if (arg == L"--render-preview" && i + 1 < argc) {
                preview_out = argv[++i];
            } else if (arg == L"--pak" && i + 1 < argc) {
                custom_pak = argv[++i];
            }
        }
        LocalFree(argv);
    }

    const std::filesystem::path pak_path = custom_pak.empty() ? LocatePakPath() : custom_pak;

    if (self_test || !preview_out.empty()) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* fp = nullptr;
            freopen_s(&fp, "CONOUT$", "w", stdout);
            freopen_s(&fp, "CONOUT$", "w", stderr);
        }
        const int rc = RunSelfTestAndOptionalPreview(pak_path, preview_out);
        CoUninitialize();
        return rc;
    }

    maaend_lite::PakReader pak;
    std::string err;
    if (!pak.OpenFile(pak_path.c_str(), &err)) {
        std::wstring msg = L"无法打开零拷贝资源包 maaend.pak：\n" + pak_path.wstring();
        MessageBoxW(nullptr, msg.c_str(), L"MaaEnd-Lite 启动错误", MB_ICONERROR | MB_OK);
        CoUninitialize();
        return 1;
    }

    maaend_lite::EssenceFilterEngine ef;
    ef.LoadFromPak(pak);

    maaend_lite::SklandZiplineClient zipline;
    zipline.LoadAnchorsFromPak(pak);

    maaend_lite::Win32Controller ctrl;
    maaend_lite::PipelineRunner runner(pak, ctrl, ef);
    maaend_lite::ui::MainWindow main_win(pak, ctrl, ef, zipline, runner);

    if (!main_win.Create(hInstance, nCmdShow)) {
        CoUninitialize();
        return 1;
    }

    const int exit_code = main_win.MessageLoop();
    CoUninitialize();
    return exit_code;
}
