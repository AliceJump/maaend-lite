#include "puzzle_solver.h"

#include <algorithm>
#include <chrono>

namespace maaend_lite {

namespace {

struct RotatedShape {
    int rotation = 0;
    int max_dx = 0;
    int max_dy = 0;
    std::array<std::pair<int8_t, int8_t>, 16> cells{};
    int count = 0;
};

struct PreparedPiece {
    int orig_index = 0;
    int color = 0;
    int block_count = 0;
    std::array<RotatedShape, 4> variants{};
    int variant_count = 0;
};

RotatedShape MakeCCWVariant(const std::vector<std::pair<int, int>>& blocks, int rot) {
    std::vector<std::pair<int, int>> pts;
    pts.reserve(blocks.size());
    int min_x = 9999, min_y = 9999;
    for (auto [x, y] : blocks) {
        int rx = x, ry = y;
        for (int r = 0; r < rot; ++r) {
            int nx = ry;
            int ny = -rx;
            rx = nx;
            ry = ny;
        }
        min_x = std::min(min_x, rx);
        min_y = std::min(min_y, ry);
        pts.emplace_back(rx, ry);
    }
    for (auto& [rx, ry] : pts) {
        rx -= min_x;
        ry -= min_y;
    }
    std::sort(pts.begin(), pts.end());

    RotatedShape rs{};
    rs.rotation = rot;
    rs.count = static_cast<int>(std::min<size_t>(pts.size(), 16));
    for (int i = 0; i < rs.count; ++i) {
        rs.cells[i] = {static_cast<int8_t>(pts[i].first), static_cast<int8_t>(pts[i].second)};
        rs.max_dx = std::max(rs.max_dx, pts[i].first);
        rs.max_dy = std::max(rs.max_dy, pts[i].second);
    }
    return rs;
}

bool SameShape(const RotatedShape& a, const RotatedShape& b) {
    if (a.count != b.count) return false;
    for (int i = 0; i < a.count; ++i) {
        if (a.cells[i] != b.cells[i]) return false;
    }
    return true;
}

} // namespace

PuzzleSolution PuzzleSolver::Solve(const PuzzleBoard& board, const std::vector<PuzzlePiece>& pieces) {
    const auto t0 = std::chrono::steady_clock::now();
    PuzzleSolution sol{};
    const int W = board.width;
    const int H = board.height;
    if (W <= 0 || H <= 0 || W > 12 || H > 12 || static_cast<int>(board.cells.size()) != W * H) {
        return sol;
    }

    std::array<int, 144> grid{};
    std::array<int, 12> col_rem{};
    std::array<int, 12> row_rem{};
    std::array<bool, 12> has_col{};
    std::array<bool, 12> has_row{};

    if (!board.x_proj.empty() && static_cast<int>(board.x_proj.size()) <= W) {
        const int shift_x = (W - static_cast<int>(board.x_proj.size())) / 2;
        for (size_t i = 0; i < board.x_proj.size(); ++i) {
            if (board.x_proj[i] >= 0) {
                has_col[shift_x + i] = true;
                col_rem[shift_x + i] = board.x_proj[i];
            }
        }
    }
    if (!board.y_proj.empty() && static_cast<int>(board.y_proj.size()) <= H) {
        const int shift_y = (H - static_cast<int>(board.y_proj.size())) / 2;
        for (size_t i = 0; i < board.y_proj.size(); ++i) {
            if (board.y_proj[i] >= 0) {
                has_row[shift_y + i] = true;
                row_rem[shift_y + i] = board.y_proj[i];
            }
        }
    }

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            int v = board.cells[y * W + x];
            grid[y * W + x] = v;
            if (v >= 0) {
                if (has_col[x]) --col_rem[x];
                if (has_row[y]) --row_rem[y];
            }
        }
    }

    std::vector<PreparedPiece> prep;
    prep.reserve(pieces.size());
    for (size_t i = 0; i < pieces.size(); ++i) {
        if (pieces[i].blocks.empty() || pieces[i].blocks.size() > 16) return sol;
        PreparedPiece pp{};
        pp.orig_index = static_cast<int>(i);
        pp.color = pieces[i].color;
        pp.block_count = static_cast<int>(pieces[i].blocks.size());
        for (int r = 0; r < 4; ++r) {
            RotatedShape cand = MakeCCWVariant(pieces[i].blocks, r);
            bool dup = false;
            for (int k = 0; k < pp.variant_count; ++k) {
                if (SameShape(pp.variants[k], cand)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                pp.variants[pp.variant_count++] = cand;
            }
        }
        prep.push_back(pp);
    }

    std::sort(prep.begin(), prep.end(), [](const PreparedPiece& a, const PreparedPiece& b) {
        return a.block_count > b.block_count;
    });

    std::vector<PuzzlePlacement> placed(prep.size());

    auto dfs = [&](auto& self, size_t idx) -> bool {
        ++sol.states_explored;
        if (idx == prep.size()) {
            for (int x = 0; x < W; ++x) {
                if (has_col[x] && col_rem[x] != 0) return false;
            }
            for (int y = 0; y < H; ++y) {
                if (has_row[y] && row_rem[y] != 0) return false;
            }
            return true;
        }

        const auto& pc = prep[idx];
        for (int v = 0; v < pc.variant_count; ++v) {
            const auto& sh = pc.variants[v];
            const int max_x = W - 1 - sh.max_dx;
            const int max_y = H - 1 - sh.max_dy;
            for (int py = 0; py <= max_y; ++py) {
                for (int px = 0; px <= max_x; ++px) {
                    bool ok = true;
                    for (int c = 0; c < sh.count; ++c) {
                        const int gx = px + sh.cells[c].first;
                        const int gy = py + sh.cells[c].second;
                        if (grid[gy * W + gx] != -1) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) continue;

                    for (int c = 0; c < sh.count; ++c) {
                        const int gx = px + sh.cells[c].first;
                        const int gy = py + sh.cells[c].second;
                        grid[gy * W + gx] = pc.color;
                        if (has_col[gx] && --col_rem[gx] < 0) ok = false;
                        if (has_row[gy] && --row_rem[gy] < 0) ok = false;
                    }

                    if (ok) {
                        placed[idx] = PuzzlePlacement{px, py, sh.rotation, pc.orig_index};
                        if (self(self, idx + 1)) {
                            return true;
                        }
                    }

                    for (int c = 0; c < sh.count; ++c) {
                        const int gx = px + sh.cells[c].first;
                        const int gy = py + sh.cells[c].second;
                        grid[gy * W + gx] = -1;
                        if (has_col[gx]) ++col_rem[gx];
                        if (has_row[gy]) ++row_rem[gy];
                    }
                }
            }
        }
        return false;
    };

    sol.solved = dfs(dfs, 0);
    if (sol.solved) {
        std::sort(placed.begin(), placed.end(), [](const PuzzlePlacement& a, const PuzzlePlacement& b) {
            return a.puzzle_index < b.puzzle_index;
        });
        sol.placements = std::move(placed);
        sol.final_grid.assign(grid.begin(), grid.begin() + W * H);
    }
    sol.elapsed_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
    return sol;
}

} // namespace maaend_lite
