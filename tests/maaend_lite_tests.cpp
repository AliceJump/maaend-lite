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
#include "../src/pak_reader.h"
#include "../src/vision_avx2.h"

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

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    using namespace maaend_lite;

    std::filesystem::path pak_path = (argc > 1) ? std::filesystem::path(argv[1]) : std::filesystem::path("dist/maaend.pak");
    std::printf("=== MaaEnd-Lite All-C++20 Verification & Benchmark Suite ===\n");

    // 1. Zero-Copy MEPK v1 PakReader + CRC32 + O(log N) Lookup
    PakReader pak;
    std::string err;
    const auto t_open0 = std::chrono::steady_clock::now();
    REQUIRE_TRUE(pak.OpenFile(pak_path.c_str(), &err), err.c_str());
    const double open_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t_open0).count();
    REQUIRE_TRUE(pak.VerifyChecksums(&err), err.c_str());

    REQUIRE_TRUE(pak.Groups().size() == 9, "Expected 9 upstream task groups");
    REQUIRE_TRUE(pak.Tasks().size() >= 50, "Expected >= 50 Windows tasks");
    REQUIRE_TRUE(pak.Nodes().size() >= 7000, "Expected >= 7000 compiled pipeline DAG nodes");
    REQUIRE_TRUE(pak.Images().size() >= 2500, "Expected >= 2500 image entries");
    REQUIRE_TRUE(pak.Weapons().size() >= 80, "Expected >= 80 Endfield weapons");

    size_t resolved_entries = 0;
    for (const auto& t : pak.Tasks()) {
        auto entry = pak.Str(t.entry_s);
        if (!entry.empty() && pak.FindNode(entry) != nullptr) {
            ++resolved_entries;
        }
    }
    REQUIRE_TRUE(resolved_entries >= 40, "Expected majority of task entry nodes in DAG table");
    std::printf("[PASS] 1/6 PakReader mmap: %.2f MiB mapped in %.1f us | %zu nodes | %zu tasks | %zu resolved entries\n",
                pak.TotalBytes() / (1024.0 * 1024.0), open_us, pak.Nodes().size(), pak.Tasks().size(), resolved_entries);

    // 2. WIC Zero-Copy PNG Decode + AVX2 ZNCC Template Matching Benchmark on 1920x1080 Scene
    ImageBuffer tpl;
    bool found_tpl = false;
    std::string tpl_name;
    for (const auto& im : pak.Images()) {
        if (im.format_kind == 0 && im.width >= 32 && im.width <= 128 && im.height >= 32 && im.height <= 128) {
            if (VisionEngine::DecodePngFromMemory(pak.BlobBytes(im.blob_idx), tpl) && !tpl.has_mask) {
                found_tpl = true;
                tpl_name = std::string(pak.Str(im.path_s));
                break;
            }
        }
    }
    REQUIRE_TRUE(found_tpl, "Failed to find suitable unmasked PNG template in pak");

    ImageBuffer scene;
    scene.width = 1920;
    scene.height = 1080;
    scene.bgra.resize(1920u * 1080u * 4u, 36);
    scene.gray.resize(1920u * 1080u);
    for (int y = 0; y < 1080; ++y) {
        for (int x = 0; x < 1920; ++x) {
            scene.gray[y * 1920 + x] = static_cast<uint8_t>((x * 7 + y * 13) & 0x7Fu);
        }
    }
    const int target_x = 742;
    const int target_y = 418;
    for (int y = 0; y < tpl.height; ++y) {
        for (int x = 0; x < tpl.width; ++x) {
            scene.gray[(target_y + y) * 1920 + (target_x + x)] = tpl.gray[y * tpl.width + x];
        }
    }

    auto mr = VisionEngine::MatchTemplateZNCC(scene, tpl, 600, 300, 420, 320, 0.92f);
    REQUIRE_TRUE(mr.hit, "AVX2 ZNCC failed to match planted template");
    REQUIRE_TRUE(mr.x == target_x && mr.y == target_y, "AVX2 ZNCC returned wrong coordinates");
    REQUIRE_TRUE(mr.score > 0.99f, "Expected near-1.0 ZNCC correlation");
    std::printf("[PASS] 2/6 Vision AVX2 ZNCC: matched '%s' (%dx%d) at (%d,%d) score=%.4f in %.3f ms\n",
                tpl_name.c_str(), tpl.width, tpl.height, mr.x, mr.y, mr.score, mr.elapsed_ms);

    // 3. EssenceFilter Port: 6-Star Exact Match + CN Alias + >=5 Rune Right-Truncated Prefix
    EssenceFilterEngine ef;
    REQUIRE_TRUE(ef.LoadFromPak(pak), "EssenceFilter LoadFromPak failed");

    REQUIRE_TRUE(ef.ResolveCanonicalSkill("源石技艺提升·大") == "源石技艺强度", "CN alias resolution failed");
    REQUIRE_TRUE(ef.ResolveCanonicalSkill("源石技艺强") == "源石技艺强度", ">=5 rune prefix resolution failed");

    const PakWeapon* six_star = nullptr;
    for (const auto& w : pak.Weapons()) {
        if (w.rarity == 6 && !pak.Str(w.skill0_s).empty() && !pak.Str(w.skill2_s).empty()) {
            six_star = &w;
            break;
        }
    }
    REQUIRE_TRUE(six_star != nullptr, "No 6-star weapon found in pak");
    EssenceInput ein{};
    ein.ocr_skills = {
        std::string(pak.Str(six_star->skill0_s)) + "·极",
        std::string(pak.Str(six_star->skill1_s)) + "+3",
        std::string(pak.Str(six_star->skill2_s)) + " [Lv.1]"
    };
    auto verdict = ef.Evaluate(ein);
    REQUIRE_TRUE(verdict.keep_lock && verdict.matched_rarity == 6, "Expected 6-star weapon lock verdict");
    std::printf("[PASS] 3/6 EssenceFilter: %zu weapons | matched 6-star '%s' (%s)\n",
                ef.WeaponCount(), verdict.matched_weapon_cn.c_str(), verdict.rule_hit.c_str());

    // 4. PuzzleSolver Port: CCW Rotations + Centered XProj/YProj + Banned Cells
    PuzzleBoard board{};
    board.width = 4;
    board.height = 4;
    board.cells.assign(16, -1);
    board.cells[0] = -2;
    board.cells[15] = -2;
    board.x_proj = {2, 2, 2, 2};
    board.y_proj = {2, 2, 2, 2};

    std::vector<PuzzlePiece> pieces = {
        PuzzlePiece{1, {{0, 0}, {1, 0}, {0, 1}}},
        PuzzlePiece{2, {{0, 0}, {1, 0}, {1, 1}}},
        PuzzlePiece{3, {{0, 0}, {0, 1}}},
    };
    auto psol = PuzzleSolver::Solve(board, pieces);
    REQUIRE_TRUE(psol.solved && psol.placements.size() == 3, "PuzzleSolver failed on solvable projected 4x4 board");
    std::printf("[PASS] 4/6 PuzzleSolver: solved 4x4 projected circuit in %.2f us (%u states)\n",
                psol.elapsed_us, psol.states_explored);

    // 5. NavCorridorBaker: Multithreaded 0.25m Corridor Voxelization + Obstacle Avoidance
    std::vector<NavTri> terrain = {
        NavTri{{-10.0f, 0.0f, -10.0f}, {60.0f, 0.0f, -10.0f}, {60.0f, 0.0f, 40.0f}},
        NavTri{{-10.0f, 0.0f, -10.0f}, {60.0f, 0.0f, 40.0f}, {-10.0f, 0.0f, 40.0f}},
    };
    std::vector<CylinderObstacle> obstacles = {
        CylinderObstacle{22.0f, 0.0f, 12.0f, 3.5f, 4.0f},
    };
    auto nav = NavCorridorBaker::BakeAndFindPath(terrain, obstacles, {2.0f, 0.0f, 12.0f}, {44.0f, 0.0f, 12.0f});
    REQUIRE_TRUE(nav.found && nav.waypoints.size() >= 3, "NavCorridorBaker failed to route around dynamic obstacle");
    std::printf("[PASS] 5/6 NavCorridorBaker: %dx%d corridor (%zu KiB RAM) | bake=%.2f ms, A*=%.2f ms | %zu waypoints\n",
                nav.grid_w, nav.grid_h, nav.corridor_ram_bytes / 1024, nav.bake_ms, nav.search_ms, nav.waypoints.size());

    // 6. SklandZipline + RFC1950/1951 Native Zlib Inflate
    SklandZiplineClient zc;
    REQUIRE_TRUE(zc.LoadAnchorsFromPak(pak), "SklandZiplineClient failed to inflate zipline_frames.json.zlib");
    auto zsync = zc.ParseMarkerPayload(R"([{"id":"z1","name":"四号谷地北塔","mapId":"v4","x":312.5,"y":420.0,"z":18.5}])");
    REQUIRE_TRUE(zsync.ok && zsync.imported_count == 1, "SklandZiplineClient marker JSON parse failed");

    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
    std::printf("[PASS] 6/6 SklandZipline + Memory Audit: %zu pak anchors | WorkingSet=%.2f MiB\n",
                zc.AnchorCount(), pmc.WorkingSetSize / (1024.0 * 1024.0));

    // COM cleaned up after thread_local destructors
    return 0;
}
