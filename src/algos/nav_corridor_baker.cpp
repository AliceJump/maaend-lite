#include "nav_corridor_baker.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <queue>
#include <thread>

namespace maaend_lite {

namespace {

struct CellState {
    float floor_y = -1e9f;
    uint8_t walkable = 0;
    uint8_t clearance = 0;
};

bool BarycentricXZ(float px, float pz, const NavTri& t, float& out_y) noexcept {
    const float v0x = t.b.x - t.a.x, v0z = t.b.z - t.a.z;
    const float v1x = t.c.x - t.a.x, v1z = t.c.z - t.a.z;
    const float v2x = px - t.a.x,    v2z = pz - t.a.z;

    const float denom = v0x * v1z - v1x * v0z;
    if (std::fabs(denom) < 1e-6f) return false;
    const float inv = 1.0f / denom;
    const float u = (v2x * v1z - v1x * v2z) * inv;
    const float v = (v0x * v2z - v2x * v0z) * inv;
    if (u >= -1e-4f && v >= -1e-4f && (u + v) <= 1.0001f) {
        out_y = t.a.y + u * (t.b.y - t.a.y) + v * (t.c.y - t.a.y);
        return true;
    }
    return false;
}

bool TriNormalWalkable(const NavTri& t) noexcept {
    const float ux = t.b.x - t.a.x, uy = t.b.y - t.a.y, uz = t.b.z - t.a.z;
    const float vx = t.c.x - t.a.x, vy = t.c.y - t.a.y, vz = t.c.z - t.a.z;
    const float nx = uy * vz - uz * vy;
    const float ny = uz * vx - ux * vz;
    const float nz = ux * vy - uy * vx;
    const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (len < 1e-6f) return false;
    return (std::fabs(ny) / len) >= 0.694f;
}

} // namespace

CorridorPathResult NavCorridorBaker::BakeAndFindPath(
    std::span<const NavTri> walkable_mesh,
    std::span<const CylinderObstacle> dynamic_obstacles,
    NavPoint3 start,
    NavPoint3 goal,
    const NavBakeParams& params) {
    const auto t0 = std::chrono::steady_clock::now();
    CorridorPathResult out{};
    if (walkable_mesh.empty() || params.cell_size <= 0.05f) return out;

    const float min_x = std::min(start.x, goal.x) - params.corridor_margin;
    const float max_x = std::max(start.x, goal.x) + params.corridor_margin;
    const float min_z = std::min(start.z, goal.z) - params.corridor_margin;
    const float max_z = std::max(start.z, goal.z) + params.corridor_margin;

    const int gw = std::clamp(static_cast<int>(std::ceil((max_x - min_x) / params.cell_size)), 4, 2048);
    const int gh = std::clamp(static_cast<int>(std::ceil((max_z - min_z) / params.cell_size)), 4, 2048);
    out.grid_w = gw;
    out.grid_h = gh;

    std::vector<CellState> grid(static_cast<size_t>(gw) * gh);
    out.corridor_ram_bytes = grid.size() * sizeof(CellState);

    std::vector<NavTri> active_tris;
    active_tris.reserve(walkable_mesh.size());
    for (const auto& t : walkable_mesh) {
        const float tx0 = std::min({t.a.x, t.b.x, t.c.x});
        const float tx1 = std::max({t.a.x, t.b.x, t.c.x});
        const float tz0 = std::min({t.a.z, t.b.z, t.c.z});
        const float tz1 = std::max({t.a.z, t.b.z, t.c.z});
        if (tx1 < min_x || tx0 > max_x || tz1 < min_z || tz0 > max_z) continue;
        if (TriNormalWalkable(t)) active_tris.push_back(t);
    }

    const unsigned hw_threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    const unsigned num_workers = (gh >= 64) ? hw_threads : 1u;
    {
        std::vector<std::jthread> pool;
        pool.reserve(num_workers);
        for (unsigned tid = 0; tid < num_workers; ++tid) {
            pool.emplace_back([&, tid]() {
                for (const auto& t : active_tris) {
                    const int x0 = std::clamp(static_cast<int>((std::min({t.a.x, t.b.x, t.c.x}) - min_x) / params.cell_size), 0, gw - 1);
                    const int x1 = std::clamp(static_cast<int>((std::max({t.a.x, t.b.x, t.c.x}) - min_x) / params.cell_size), 0, gw - 1);
                    const int z0 = std::clamp(static_cast<int>((std::min({t.a.z, t.b.z, t.c.z}) - min_z) / params.cell_size), 0, gh - 1);
                    const int z1 = std::clamp(static_cast<int>((std::max({t.a.z, t.b.z, t.c.z}) - min_z) / params.cell_size), 0, gh - 1);

                    for (int gz = z0; gz <= z1; ++gz) {
                        if (static_cast<unsigned>(gz) % num_workers != tid) continue;
                        const float wz = min_z + (gz + 0.5f) * params.cell_size;
                        for (int gx = x0; gx <= x1; ++gx) {
                            const float wx = min_x + (gx + 0.5f) * params.cell_size;
                            float hy = 0.0f;
                            if (BarycentricXZ(wx, wz, t, hy)) {
                                auto& cell = grid[static_cast<size_t>(gz) * gw + gx];
                                if (!cell.walkable || hy > cell.floor_y) {
                                    cell.floor_y = hy;
                                    cell.walkable = 1;
                                    cell.clearance = 8;
                                }
                            }
                        }
                    }
                }
            });
        }
    }

    for (const auto& obs : dynamic_obstacles) {
        const float eff_r = obs.radius + params.agent_radius;
        const float r2 = eff_r * eff_r;
        const float soft_r = eff_r + 1.5f;
        const float soft_r2 = soft_r * soft_r;
        const int x0 = std::clamp(static_cast<int>((obs.x - soft_r - min_x) / params.cell_size), 0, gw - 1);
        const int x1 = std::clamp(static_cast<int>((obs.x + soft_r - min_x) / params.cell_size), 0, gw - 1);
        const int z0 = std::clamp(static_cast<int>((obs.z - soft_r - min_z) / params.cell_size), 0, gh - 1);
        const int z1 = std::clamp(static_cast<int>((obs.z + soft_r - min_z) / params.cell_size), 0, gh - 1);
        for (int gz = z0; gz <= z1; ++gz) {
            const float dz = (min_z + (gz + 0.5f) * params.cell_size) - obs.z;
            for (int gx = x0; gx <= x1; ++gx) {
                auto& cell = grid[static_cast<size_t>(gz) * gw + gx];
                if (!cell.walkable) continue;
                if (cell.floor_y > obs.y + obs.height || cell.floor_y + params.agent_height < obs.y) continue;
                const float dx = (min_x + (gx + 0.5f) * params.cell_size) - obs.x;
                const float d2 = dx * dx + dz * dz;
                if (d2 <= r2) {
                    cell.walkable = 0;
                    cell.clearance = 0;
                } else if (d2 <= soft_r2) {
                    uint8_t cl = static_cast<uint8_t>(std::clamp<int>(static_cast<int>((std::sqrt(d2) - eff_r) / params.cell_size), 1, 7));
                    cell.clearance = std::min(cell.clearance, cl);
                }
            }
        }
    }

    const auto t_baked = std::chrono::steady_clock::now();
    out.bake_ms = std::chrono::duration<double, std::milli>(t_baked - t0).count();

    auto to_cell = [&](float wx, float wz) -> std::pair<int, int> {
        int cx = std::clamp(static_cast<int>((wx - min_x) / params.cell_size), 0, gw - 1);
        int cz = std::clamp(static_cast<int>((wz - min_z) / params.cell_size), 0, gh - 1);
        return {cx, cz};
    };

    auto [sx, sz] = to_cell(start.x, start.z);
    auto [gx, gz] = to_cell(goal.x, goal.z);
    if (!grid[static_cast<size_t>(sz) * gw + sx].walkable || !grid[static_cast<size_t>(gz) * gw + gx].walkable) {
        out.search_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_baked).count();
        return out;
    }

    const size_t total = static_cast<size_t>(gw) * gh;
    std::vector<float> g_score(total, std::numeric_limits<float>::infinity());
    std::vector<int32_t> parent(total, -1);

    struct Node {
        float f;
        int32_t idx;
        bool operator>(const Node& o) const noexcept { return f > o.f; }
    };
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;

    const int32_t start_idx = sz * gw + sx;
    const int32_t goal_idx = gz * gw + gx;
    g_score[start_idx] = 0.0f;
    pq.push({0.0f, start_idx});

    static constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    static constexpr int kDz[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    static constexpr float kStep[8] = {1.0f, 1.0f, 1.0f, 1.0f, 1.41421356f, 1.41421356f, 1.41421356f, 1.41421356f};

    bool reached = false;
    while (!pq.empty()) {
        auto [f_unused, cur] = pq.top();
        (void)f_unused;
        pq.pop();
        if (cur == goal_idx) {
            reached = true;
            break;
        }
        const int cx = cur % gw;
        const int cz = cur / gw;
        const float cy = grid[cur].floor_y;
        const float cg = g_score[cur];

        for (int dir = 0; dir < 8; ++dir) {
            const int nx = cx + kDx[dir];
            const int nz = cz + kDz[dir];
            if (nx < 0 || nx >= gw || nz < 0 || nz >= gh) continue;
            const int32_t nidx = nz * gw + nx;
            const auto& nc = grid[nidx];
            if (!nc.walkable) continue;
            if (std::fabs(nc.floor_y - cy) > params.agent_max_climb) continue;

            if (dir >= 4) {
                if (!grid[cz * gw + nx].walkable || !grid[nz * gw + cx].walkable) continue;
            }

            const float clearance_penalty = (nc.clearance < 8) ? (8 - nc.clearance) * 0.18f : 0.0f;
            const float ng = cg + kStep[dir] + clearance_penalty;
            if (ng < g_score[nidx]) {
                g_score[nidx] = ng;
                parent[nidx] = cur;
                const float adx = static_cast<float>(std::abs(gx - nx));
                const float adz = static_cast<float>(std::abs(gz - nz));
                const float h = (adx + adz) + (1.41421356f - 2.0f) * std::min(adx, adz);
                pq.push({ng + h, nidx});
            }
        }
    }

    if (reached) {
        std::vector<int32_t> raw_cells;
        for (int32_t cur = goal_idx; cur != -1; cur = parent[cur]) {
            raw_cells.push_back(cur);
        }
        std::reverse(raw_cells.begin(), raw_cells.end());

        auto has_los = [&](int32_t a, int32_t b) -> bool {
            int x0 = a % gw, z0 = a / gw;
            int x1 = b % gw, z1 = b / gw;
            int dx = std::abs(x1 - x0), sx_step = (x0 < x1) ? 1 : -1;
            int dz = -std::abs(z1 - z0), sz_step = (z0 < z1) ? 1 : -1;
            int err = dx + dz;
            float prev_y = grid[a].floor_y;
            for (;;) {
                const auto& c = grid[z0 * gw + x0];
                if (!c.walkable || c.clearance < 2 || std::fabs(c.floor_y - prev_y) > params.agent_max_climb) {
                    return false;
                }
                prev_y = c.floor_y;
                if (x0 == x1 && z0 == z1) break;
                int e2 = 2 * err;
                if (e2 >= dz) { err += dz; x0 += sx_step; }
                if (e2 <= dx) { err += dx; z0 += sz_step; }
            }
            return true;
        };

        std::vector<int32_t> smooth;
        smooth.push_back(raw_cells.front());
        size_t anchor = 0;
        while (anchor + 1 < raw_cells.size()) {
            size_t farthest = anchor + 1;
            for (size_t probe = anchor + 2; probe < raw_cells.size(); ++probe) {
                if (has_los(raw_cells[anchor], raw_cells[probe])) {
                    farthest = probe;
                }
            }
            smooth.push_back(raw_cells[farthest]);
            anchor = farthest;
        }

        out.waypoints.reserve(smooth.size());
        for (int32_t idx : smooth) {
            int cx = idx % gw;
            int cz = idx / gw;
            out.waypoints.push_back(NavPoint3{
                min_x + (cx + 0.5f) * params.cell_size,
                grid[idx].floor_y,
                min_z + (cz + 0.5f) * params.cell_size
            });
        }
        out.found = true;
    }

    out.search_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_baked).count();
    return out;
}

} // namespace maaend_lite
