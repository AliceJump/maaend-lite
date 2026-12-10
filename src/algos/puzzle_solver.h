#pragma once

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace maaend_lite {

struct PuzzlePlacement {
    int machine_x = 0;
    int machine_y = 0;
    int rotation = 0;
    int puzzle_index = 0;
};

struct PuzzlePiece {
    int color = 0;
    std::vector<std::pair<int, int>> blocks;
};

struct PuzzleBoard {
    int width = 0;
    int height = 0;
    std::vector<int> cells;
    std::vector<int> x_proj;
    std::vector<int> y_proj;
};

struct PuzzleSolution {
    bool solved = false;
    uint32_t states_explored = 0;
    double elapsed_us = 0.0;
    std::vector<PuzzlePlacement> placements;
    std::vector<int> final_grid;
};

class PuzzleSolver {
public:
    static PuzzleSolution Solve(const PuzzleBoard& board, const std::vector<PuzzlePiece>& pieces);
};

} // namespace maaend_lite
