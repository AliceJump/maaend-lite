#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace maaend_lite {

struct NavPoint3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct NavTri {
    NavPoint3 a;
    NavPoint3 b;
    NavPoint3 c;
};

struct CylinderObstacle {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float radius = 1.0f;
    float height = 2.5f;
};

struct NavBakeParams {
    float cell_size = 0.25f;
    float agent_height = 2.0f;
    float agent_radius = 0.4f;
    float agent_max_climb = 0.5f;
    float corridor_margin = 12.0f;
};

struct CorridorPathResult {
    bool found = false;
    int grid_w = 0;
    int grid_h = 0;
    size_t corridor_ram_bytes = 0;
    double bake_ms = 0.0;
    double search_ms = 0.0;
    std::vector<NavPoint3> waypoints;
};

class NavCorridorBaker {
public:
    static CorridorPathResult BakeAndFindPath(
        std::span<const NavTri> walkable_mesh,
        std::span<const CylinderObstacle> dynamic_obstacles,
        NavPoint3 start,
        NavPoint3 goal,
        const NavBakeParams& params = {});
};

} // namespace maaend_lite
