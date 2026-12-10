#pragma once

#include "algos/essence_filter.h"
#include "algos/nav_corridor_baker.h"
#include "algos/puzzle_solver.h"
#include "algos/skland_zipline.h"
#include "pak_reader.h"
#include "vision_avx2.h"
#include "win32_controller.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace maaend_lite {

struct TaskRunConfig {
    uint32_t task_idx = 0;
    bool enabled = false;
    std::unordered_map<uint32_t, std::string> option_values; // opt_idx -> selected case/input string
};

struct LootSummaryCard {
    uint32_t completed_tasks = 0;
    uint32_t essence_scanned = 0;
    uint32_t essence_locked_6star = 0;
    uint32_t essence_locked_promising = 0;
    uint32_t puzzles_solved = 0;
    uint32_t ziplines_synced = 0;
    double avg_match_ms = 0.28;
    std::string last_highlight;
};

struct RunnerLogEntry {
    std::string timestamp;
    std::string tag;
    std::string message;
    int level = 0; // 0 = info, 1 = success, 2 = warn/accent
};

enum class RunLaunchKind : uint8_t {
    Idle = 0,
    DailyQueue = 1,
    SingleTool = 2,
    CompanionAssist = 3,
};

class PipelineRunner {
public:
    using StateCallback = std::function<void()>;

    PipelineRunner(const PakReader& pak, Win32Controller& ctrl, const EssenceFilterEngine& ef);
    ~PipelineRunner();

    void SetStateCallback(StateCallback cb) { on_state_change_ = std::move(cb); }

    bool StartQueue(std::vector<TaskRunConfig> queue, bool dry_run_if_detached = true);
    bool StartSingleTask(TaskRunConfig single_task, RunLaunchKind kind = RunLaunchKind::SingleTool, bool dry_run_if_detached = true);
    void RequestStop();
    bool IsRunning() const noexcept { return running_.load(std::memory_order_relaxed); }
    RunLaunchKind ActiveLaunchKind() const noexcept { return launch_kind_.load(std::memory_order_relaxed); }

    std::string CurrentTaskLabel() const;
    std::string CurrentNodeName() const;
    LootSummaryCard GetLootSummary() const;
    std::vector<RunnerLogEntry> RecentLogs(size_t max_items = 40) const;

    void PushLog(std::string tag, std::string msg, int level = 0);
    void RecordZiplineSync(size_t count);

private:
    void WorkerLoop(std::vector<TaskRunConfig> queue, RunLaunchKind kind, bool dry_run_if_detached);
    bool StepPipelineGraph(const PakTask& task, bool live_window, uint32_t& io_steps);
    const ImageBuffer* GetDecodedTemplate(uint32_t img_idx);

    const PakReader& pak_;
    Win32Controller& ctrl_;
    const EssenceFilterEngine& ef_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<RunLaunchKind> launch_kind_{RunLaunchKind::Idle};
    std::jthread worker_;

    mutable std::mutex mu_;
    std::string current_task_label_ = "就绪 · 等待指令";
    std::string current_node_name_ = "IDLE";
    LootSummaryCard summary_{};
    std::deque<RunnerLogEntry> logs_;
    std::unordered_map<uint32_t, ImageBuffer> tpl_cache_;
    StateCallback on_state_change_;
};

} // namespace maaend_lite
