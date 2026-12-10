#pragma once

#include "algos/essence_filter.h"
#include "algos/nav_corridor_baker.h"
#include "algos/puzzle_solver.h"
#include "algos/skland_zipline.h"
#include "json_val.h"
#include "ocr_winrt.h"
#include "pak_reader.h"
#include "vision_avx2.h"
#include "win32_controller.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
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
    double avg_match_ms = 0.0;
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

struct RecoResultDetail {
    bool hit = false;
    std::string algorithm;
    RectI box{};
    float score = 0.0f;
    std::string text;
    std::string detail_json;
    std::vector<MatchCandidate> filtered;
    std::vector<OcrTextItem> ocr_items;
    std::vector<RecoResultDetail> sub_results;
};

// MaaFramework v5 Context abstraction exposed to all native C++20 Custom Recognitions & Custom Actions.
class PipelineContext {
public:
    virtual ~PipelineContext() = default;

    virtual const PakReader& Pak() const noexcept = 0;
    virtual Win32Controller& Controller() noexcept = 0;
    virtual const EssenceFilterEngine& EssenceEngine() const noexcept = 0;
    virtual const SklandZiplineClient& ZiplineClient() const noexcept = 0;
    virtual uint64_t ActiveTaskId() const noexcept = 0;
    virtual bool IsStopping() const noexcept = 0;
    virtual bool IsFastTestMode() const noexcept = 0;

    virtual bool CaptureFrame(ImageBuffer& out_frame) = 0;
    virtual const ImageBuffer* GetTemplateByPath(std::string_view rel_path) = 0;

    virtual JsonVal GetNodeSpec(std::string_view node_name) const = 0;
    virtual bool OverridePipeline(const JsonVal& patch, bool resource_global = false) = 0;
    virtual bool OverrideNext(std::string_view node_name, const std::vector<std::string>& next_list) = 0;

    virtual RecoResultDetail RunRecognition(std::string_view node_name,
                                            const ImageBuffer& frame,
                                            const JsonVal* temp_override = nullptr) = 0;
    virtual RecoResultDetail RunInlineRecognition(const JsonVal& inline_spec,
                                                  const ImageBuffer& frame) = 0;
    virtual bool RunAction(std::string_view node_name,
                           RectI box,
                           const RecoResultDetail& reco_detail,
                           const JsonVal* temp_override = nullptr) = 0;
    virtual bool RunTask(std::string_view entry_node,
                         const JsonVal* temp_override = nullptr) = 0;

    virtual void ClearHitCount(std::string_view node_name) = 0;
    virtual uint32_t GetHitCount(std::string_view node_name) const = 0;
    virtual const RecoResultDetail* GetLastRecoResult(std::string_view node_name) const = 0;
    virtual void RequestStopCurrentTask() = 0;

    virtual void PushLog(std::string tag, std::string msg, int level = 0) = 0;
    virtual void RecordEssenceVerdict(bool locked_6star, bool locked_other, std::string highlight) = 0;
    virtual void RecordPuzzleSolved() = 0;
};

class CustomAgentState;

class PipelineRunner {
public:
    using StateCallback = std::function<void()>;
    using SyntheticFrameProvider = std::function<bool(ImageBuffer& out_frame)>;

    PipelineRunner(const PakReader& pak, Win32Controller& ctrl, const EssenceFilterEngine& ef);
    ~PipelineRunner();

    void SetStateCallback(StateCallback cb) { on_state_change_ = std::move(cb); }

    // Allows deterministic headless DAG/OCR/CustomAgent integration tests without a live game window.
    void SetSyntheticFrameProvider(SyntheticFrameProvider provider, bool fast_test_mode = true);

    // Live UI calls pass dry_run_if_detached = false so detached runs never fake success.
    bool StartQueue(std::vector<TaskRunConfig> queue, bool dry_run_if_detached = false);
    bool StartSingleTask(TaskRunConfig single_task,
                         RunLaunchKind kind = RunLaunchKind::SingleTool,
                         bool dry_run_if_detached = false);
    void RequestStop();
    bool IsRunning() const noexcept { return running_.load(std::memory_order_relaxed); }
    RunLaunchKind ActiveLaunchKind() const noexcept { return launch_kind_.load(std::memory_order_relaxed); }

    // Synchronous single-entry or single-task execution for deterministic tests & sub-tasks.
    bool RunTaskSync(const TaskRunConfig& cfg,
                     const JsonVal* extra_override = nullptr,
                     uint32_t* out_executed_nodes = nullptr);
    bool RunEntrySync(std::string_view entry_node,
                      const JsonVal* extra_override = nullptr,
                      uint32_t* out_executed_nodes = nullptr);

    std::string CurrentTaskLabel() const;
    std::string CurrentNodeName() const;
    LootSummaryCard GetLootSummary() const;
    std::vector<RunnerLogEntry> RecentLogs(size_t max_items = 40) const;

    void PushLog(std::string tag, std::string msg, int level = 0);
    void RecordZiplineSync(size_t count);

private:
    struct TaskSession;
    friend struct TaskSession;

    void WorkerLoop(std::vector<TaskRunConfig> queue, RunLaunchKind kind, bool dry_run_if_detached);
    void BuildOptionOverrides(const TaskRunConfig& cfg,
                              std::unordered_map<std::string, JsonVal>& out_overrides) const;
    const ImageBuffer* GetDecodedTemplate(uint32_t img_idx);
    const ImageBuffer* GetDecodedTemplateByPath(std::string_view rel_path);

    const PakReader& pak_;
    Win32Controller& ctrl_;
    const EssenceFilterEngine& ef_;
    SklandZiplineClient zipline_;
    std::unique_ptr<CustomAgentState> agent_state_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<RunLaunchKind> launch_kind_{RunLaunchKind::Idle};
    std::atomic<uint64_t> next_task_id_{1};
    std::jthread worker_;

    SyntheticFrameProvider synthetic_provider_;
    bool fast_test_mode_ = false;

    mutable std::mutex mu_;
    mutable std::mutex tpl_mu_;
    std::string current_task_label_ = "就绪 · 等待指令";
    std::string current_node_name_ = "IDLE";
    LootSummaryCard summary_{};
    std::deque<RunnerLogEntry> logs_;
    std::unordered_map<uint32_t, ImageBuffer> tpl_cache_;
    std::unordered_map<std::string, JsonVal> resource_overrides_;
    StateCallback on_state_change_;
};

} // namespace maaend_lite
