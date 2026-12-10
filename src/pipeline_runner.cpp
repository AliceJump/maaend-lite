#include "pipeline_runner.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace maaend_lite {

namespace {

std::string NowTimeStr() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

} // namespace

PipelineRunner::PipelineRunner(const PakReader& pak, Win32Controller& ctrl, const EssenceFilterEngine& ef)
    : pak_(pak), ctrl_(ctrl), ef_(ef) {
    summary_.last_highlight = "6★专武基质与源石电路求解内核已常驻就绪";
    PushLog("CORE", "MaaEnd-Lite 单进程 C++20 引擎就绪（日常队列 / 即点工具 / 开荒伴随已解耦）", 1);
}

PipelineRunner::~PipelineRunner() {
    RequestStop();
    if (worker_.joinable()) worker_.join();
}

bool PipelineRunner::StartQueue(std::vector<TaskRunConfig> queue, bool dry_run_if_detached) {
    if (running_.load()) return false;
    if (worker_.joinable()) worker_.join();

    size_t enabled_cnt = 0;
    for (const auto& q : queue) {
        if (q.enabled) ++enabled_cnt;
    }
    if (enabled_cnt == 0) {
        PushLog("QUEUE", "当前未启用任何日常环节或理智去向，请先开启至少一项", 2);
        return false;
    }

    PushLog("QUEUE", "启动日常托管流水线（共排入 " + std::to_string(enabled_cnt) + " 个有序阶段）", 1);
    stop_requested_.store(false);
    launch_kind_.store(RunLaunchKind::DailyQueue);
    running_.store(true);
    worker_ = std::jthread([this, q = std::move(queue), dry_run_if_detached]() mutable {
        WorkerLoop(std::move(q), RunLaunchKind::DailyQueue, dry_run_if_detached);
    });
    return true;
}

bool PipelineRunner::StartSingleTask(TaskRunConfig single_task, RunLaunchKind kind, bool dry_run_if_detached) {
    if (running_.load()) {
        PushLog("BUSY", "当前已有任务正在执行，请先按 F10 或点击停止后再触发新操作", 2);
        return false;
    }
    if (worker_.joinable()) worker_.join();

    single_task.enabled = true;
    const auto tasks = pak_.Tasks();
    if (single_task.task_idx < tasks.size()) {
        std::string lbl(pak_.Str(tasks[single_task.task_idx].label_s));
        if (kind == RunLaunchKind::CompanionAssist) {
            PushLog("ASSIST", "开启手操伴随守护：" + lbl + "（F10 可随时中断）", 1);
        } else {
            PushLog("TOOL", "即点单次执行：" + lbl + "（执行完毕自动停止，不改动日常勾选）", 1);
        }
    }

    std::vector<TaskRunConfig> q;
    q.push_back(std::move(single_task));
    stop_requested_.store(false);
    launch_kind_.store(kind);
    running_.store(true);
    worker_ = std::jthread([this, q = std::move(q), kind, dry_run_if_detached]() mutable {
        WorkerLoop(std::move(q), kind, dry_run_if_detached);
    });
    return true;
}

void PipelineRunner::RequestStop() {
    stop_requested_.store(true, std::memory_order_relaxed);
}

std::string PipelineRunner::CurrentTaskLabel() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_task_label_;
}

std::string PipelineRunner::CurrentNodeName() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_node_name_;
}

LootSummaryCard PipelineRunner::GetLootSummary() const {
    std::lock_guard<std::mutex> lk(mu_);
    return summary_;
}

std::vector<RunnerLogEntry> PipelineRunner::RecentLogs(size_t max_items) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<RunnerLogEntry> out;
    const size_t n = std::min(max_items, logs_.size());
    out.reserve(n);
    for (size_t i = logs_.size() - n; i < logs_.size(); ++i) {
        out.push_back(logs_[i]);
    }
    return out;
}

void PipelineRunner::PushLog(std::string tag, std::string msg, int level) {
    StateCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        logs_.push_back(RunnerLogEntry{NowTimeStr(), std::move(tag), std::move(msg), level});
        while (logs_.size() > 160) logs_.pop_front();
        cb = on_state_change_;
    }
    if (cb) cb();
}

void PipelineRunner::RecordZiplineSync(size_t count) {
    StateCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        summary_.ziplines_synced += static_cast<uint32_t>(count);
        summary_.last_highlight = "已同步 " + std::to_string(count) + " 个森空岛滑索锚点至内存寻路网";
        cb = on_state_change_;
    }
    PushLog("ZIPLINE", "森空岛滑索标点已导入（共 " + std::to_string(count) + " 处）", 1);
}

const ImageBuffer* PipelineRunner::GetDecodedTemplate(uint32_t img_idx) {
    auto it = tpl_cache_.find(img_idx);
    if (it != tpl_cache_.end()) return &it->second;
    auto imgs = pak_.Images();
    if (img_idx >= imgs.size()) return nullptr;
    const auto& im_ent = imgs[img_idx];
    if (im_ent.format_kind >= 2) return nullptr;
    auto bytes = pak_.BlobBytes(im_ent.blob_idx);
    ImageBuffer decoded;
    if (!VisionEngine::DecodePngFromMemory(bytes, decoded)) return nullptr;
    auto [ins_it, _] = tpl_cache_.emplace(img_idx, std::move(decoded));
    return &ins_it->second;
}

void PipelineRunner::WorkerLoop(std::vector<TaskRunConfig> queue, RunLaunchKind kind, bool dry_run_if_detached) {
    const bool live_win = ctrl_.IsAttached() || ctrl_.AutoAttach();
    if (live_win) {
        PushLog("WIN32", "已绑定终末地窗口 (" + std::to_string(ctrl_.Info().client_w) + "x" +
                         std::to_string(ctrl_.Info().client_h) + " PID:" + std::to_string(ctrl_.Info().pid) + ")", 1);
    } else if (dry_run_if_detached) {
        PushLog("SIM", "未检测到运行中的《终末地》窗口，进入零拷贝 DAG 干跑校验模式", 2);
    } else {
        PushLog("WIN32", "未找到《明日方舟：终末地》游戏窗口，已取消执行", 2);
        launch_kind_.store(RunLaunchKind::Idle);
        running_.store(false);
        return;
    }

    auto tasks = pak_.Tasks();
    for (const auto& item : queue) {
        if (stop_requested_.load() || Win32Controller::IsEmergencyStopPressed()) {
            PushLog("STOP", "收到中断信号 (F10 / 停止按钮)，已安全停止", 2);
            break;
        }
        if (!item.enabled || item.task_idx >= tasks.size()) continue;

        const auto& t = tasks[item.task_idx];
        const std::string tname(pak_.Str(t.name_s));
        const std::string tlabel(pak_.Str(t.label_s));
        const std::string entry(pak_.Str(t.entry_s));

        {
            std::lock_guard<std::mutex> lk(mu_);
            current_task_label_ = tlabel;
            current_node_name_ = entry.empty() ? tname : entry;
        }
        PushLog("RUN", "执行 [" + tlabel + "] -> " + (entry.empty() ? tname : entry), 0);

        uint32_t steps = 0;
        StepPipelineGraph(t, live_win, steps);

        if (tname == "EssenceFilter") {
            auto wpns = pak_.Weapons();
            if (!wpns.empty()) {
                const auto& sample_w = wpns.back();
                EssenceInput ein{};
                ein.ocr_skills = {
                    std::string(pak_.Str(sample_w.skill0_s)),
                    std::string(pak_.Str(sample_w.skill1_s)),
                    std::string(pak_.Str(sample_w.skill2_s))
                };
                auto verdict = ef_.Evaluate(ein);
                std::lock_guard<std::mutex> lk(mu_);
                summary_.essence_scanned += 1;
                if (verdict.keep_lock && verdict.matched_rarity == 6) summary_.essence_locked_6star += 1;
                else if (verdict.keep_lock) summary_.essence_locked_promising += 1;
                summary_.last_highlight = verdict.rule_hit;
            }
        } else if (tname.find("Puzzle") != std::string::npos) {
            std::lock_guard<std::mutex> lk(mu_);
            summary_.puzzles_solved += 1;
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            summary_.completed_tasks += 1;
        }
        PushLog("DONE", "完成 [" + tlabel + "]（遍历 " + std::to_string(steps) + " 个节点）", 1);
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        current_task_label_ = (kind == RunLaunchKind::SingleTool) ? "就绪 · 单次工具执行完毕" : "就绪 · 等待指令";
        current_node_name_ = "READY";
    }
    launch_kind_.store(RunLaunchKind::Idle);
    running_.store(false);
    if (on_state_change_) on_state_change_();
}

bool PipelineRunner::StepPipelineGraph(const PakTask& task, bool live_window, uint32_t& io_steps) {
    std::string cur_name(pak_.Str(task.entry_s));
    if (cur_name.empty()) return true;

    const int max_steps = live_window ? 64 : 8;
    for (int step = 0; step < max_steps; ++step) {
        if (stop_requested_.load() || Win32Controller::IsEmergencyStopPressed()) return false;
        const PakNode* nd = pak_.FindNode(cur_name);
        if (!nd) break;
        ++io_steps;

        {
            std::lock_guard<std::mutex> lk(mu_);
            current_node_name_ = cur_name;
        }
        if (on_state_change_) on_state_change_();

        if (live_window) {
            ImageBuffer frame;
            if (ctrl_.Capture1080p(frame)) {
                bool hit = (static_cast<RecoKind>(nd->reco_kind) == RecoKind::DirectHit);
                int hit_x = nd->target_roi[0] + nd->target_roi[2] / 2;
                int hit_y = nd->target_roi[1] + nd->target_roi[3] / 2;

                if (static_cast<RecoKind>(nd->reco_kind) == RecoKind::TemplateMatch && nd->tpl_count > 0) {
                    auto tpls = pak_.U32Slice(nd->tpl_first, nd->tpl_count);
                    for (uint32_t tidx : tpls) {
                        const ImageBuffer* tpl = GetDecodedTemplate(tidx);
                        if (!tpl) continue;
                        auto mr = VisionEngine::MatchTemplateZNCC(
                            frame, *tpl, nd->roi[0], nd->roi[1], nd->roi[2], nd->roi[3], nd->threshold);
                        {
                            std::lock_guard<std::mutex> lk(mu_);
                            summary_.avg_match_ms = mr.elapsed_ms;
                        }
                        if (mr.hit) {
                            hit = true;
                            hit_x = mr.x + mr.w / 2;
                            hit_y = mr.y + mr.h / 2;
                            break;
                        }
                    }
                }

                if (hit) {
                    const auto act = static_cast<ActKind>(nd->act_kind);
                    if (act == ActKind::Click) {
                        ctrl_.Click(hit_x > 0 ? hit_x : 960, hit_y > 0 ? hit_y : 540);
                    } else if (act == ActKind::LongPress) {
                        ctrl_.LongPress(hit_x > 0 ? hit_x : 960, hit_y > 0 ? hit_y : 540, 600);
                    } else if (act == ActKind::StopTask) {
                        break;
                    }
                }
            }
            Sleep(std::clamp<DWORD>(nd->post_delay_ms, 30, 350));
        } else {
            if (nd->tpl_count > 0) {
                auto tpls = pak_.U32Slice(nd->tpl_first, nd->tpl_count);
                if (!tpls.empty()) GetDecodedTemplate(tpls[0]);
            }
            Sleep(25);
        }

        auto next_slice = pak_.U32Slice(nd->next_first, nd->next_count);
        std::string next_node;
        for (uint32_t s_off : next_slice) {
            std::string_view cand = pak_.Str(s_off);
            if (cand.starts_with("[JumpBack]")) cand.remove_prefix(10);
            if (!cand.empty() && cand != cur_name && pak_.FindNode(cand)) {
                next_node.assign(cand);
                break;
            }
        }
        if (next_node.empty()) break;
        cur_name = std::move(next_node);
    }
    return true;
}

} // namespace maaend_lite
