#include "main_window.h"
#include "ui_theme.h"
#include "../vision_avx2.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <span>
#include <sstream>

namespace maaend_lite::ui {

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kMainWndClass[] = L"MaaEndLiteMainWnd";
constexpr UINT WM_APP_RUNNER_SYNC = WM_APP + 11;
constexpr UINT WM_APP_TRAY_MSG    = WM_APP + 12;
constexpr UINT_PTR kAnimTimerId   = 101;

bool IsSwitchTruthy(std::string_view v) noexcept {
    return v == "Yes" || v == "yes" || v == "true" || v == "True" || v == "1";
}

std::vector<std::string> SplitCsvTokens(std::string_view sv) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < sv.size()) {
        size_t comma = sv.find(',', pos);
        std::string_view tok = (comma == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, comma - pos);
        while (!tok.empty() && tok.front() == ' ') tok.remove_prefix(1);
        while (!tok.empty() && tok.back() == ' ') tok.remove_suffix(1);
        if (!tok.empty()) out.emplace_back(tok);
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return out;
}

std::string JoinCsvTokens(const std::vector<std::string>& toks) {
    std::string out;
    for (size_t i = 0; i < toks.size(); ++i) {
        if (i > 0) out.push_back(',');
        out.append(toks[i]);
    }
    return out;
}

std::string GetMultiInputSubVal(std::string_view encoded, std::string_view key, std::string_view fallback) {
    size_t pos = 0;
    while (pos < encoded.size()) {
        size_t semi = encoded.find(';', pos);
        std::string_view pair = (semi == std::string_view::npos) ? encoded.substr(pos) : encoded.substr(pos, semi - pos);
        size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
            return std::string(pair.substr(eq + 1));
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return std::string(fallback);
}

std::string SetMultiInputSubVal(std::string_view encoded,
                                std::span<const PakOptionCase> sub_cases,
                                const PakReader& pak,
                                uint32_t target_sub,
                                std::string_view new_val) {
    std::string out;
    for (uint32_t i = 0; i < sub_cases.size(); ++i) {
        std::string_view k = pak.Str(sub_cases[i].name_s);
        std::string_view def_v = pak.Str(sub_cases[i].desc_s);
        std::string cur = (i == target_sub) ? std::string(new_val) : GetMultiInputSubVal(encoded, k, def_v);
        if (i > 0) out.push_back(';');
        out.append(k);
        out.push_back('=');
        out.append(cur);
    }
    return out;
}

std::string ReadClipboardText(HWND owner) {
    if (!OpenClipboard(owner)) return {};
    std::string out;
    HANDLE h_data = GetClipboardData(CF_UNICODETEXT);
    if (h_data) {
        const wchar_t* wptr = static_cast<const wchar_t*>(GlobalLock(h_data));
        if (wptr) {
            out = WideToUtf8(wptr);
            GlobalUnlock(h_data);
        }
    }
    CloseClipboard();
    std::erase(out, '\r');
    std::erase(out, '\n');
    return out;
}

} // namespace

MainWindow::MainWindow(const PakReader& pak,
                       Win32Controller& ctrl,
                       const EssenceFilterEngine& ef,
                       const SklandZiplineClient& zipline,
                       PipelineRunner& runner)
    : pak_(pak), ctrl_(ctrl), ef_(ef), zipline_(zipline), runner_(runner), zipline_dlg_(zipline) {
    const auto tasks = pak_.Tasks();
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();

    task_configs_.resize(tasks.size());
    toggle_anim_.resize(tasks.size(), 0.0f);

    for (uint32_t i = 0; i < tasks.size(); ++i) {
        task_configs_[i].task_idx = i;
        task_configs_[i].enabled = false;

        for (uint32_t oidx = 0; oidx < opts.size(); ++oidx) {
            const auto& o = opts[oidx];
            std::string def_val(pak_.Str(o.default_val_s));
            const auto kind = static_cast<OptionKind>(o.type_kind);

            if (kind == OptionKind::Input) {
                if (o.case_count <= 1) {
                    if (def_val.empty() && o.case_count == 1 && o.case_first < cases.size()) {
                        def_val = std::string(pak_.Str(cases[o.case_first].desc_s));
                    }
                } else if (o.case_first + o.case_count <= cases.size()) {
                    std::span<const PakOptionCase> sc(&cases[o.case_first], o.case_count);
                    def_val = SetMultiInputSubVal("", sc, pak_, UINT32_MAX, "");
                }
            } else if (kind == OptionKind::Switch) {
                if (def_val.empty()) {
                    if (o.case_count > 0 && o.case_first < cases.size()) {
                        def_val = std::string(pak_.Str(cases[o.case_first].name_s));
                    } else {
                        def_val = "No";
                    }
                }
            } else if (kind == OptionKind::Select) {
                if (def_val.empty() && o.case_count > 0 && o.case_first < cases.size()) {
                    def_val = std::string(pak_.Str(cases[o.case_first].name_s));
                }
            }
            task_configs_[i].option_values[oidx] = std::move(def_val);
        }
    }

    ClassifyPakTasks();
    ApplySmartPreset(1); // Default: 标准日常 + 协议空间清体
    for (size_t i = 0; i < task_configs_.size(); ++i) {
        toggle_anim_[i] = task_configs_[i].enabled ? 1.0f : 0.0f;
    }

    zipline_dlg_.SetSyncCallback([this](size_t cnt) {
        runner_.RecordZiplineSync(cnt);
        if (hwnd_) InvalidateRect(reinterpret_cast<HWND>(hwnd_), nullptr, FALSE);
    });

    runner_.SetStateCallback([this]() {
        if (hwnd_) PostMessageW(reinterpret_cast<HWND>(hwnd_), WM_APP_RUNNER_SYNC, 0, 0);
    });
}

MainWindow::~MainWindow() {
    SetupTrayIcon(false);
    hud_.Destroy();
    zipline_dlg_.Close();
    if (hwnd_rt_) {
        static_cast<ID2D1HwndRenderTarget*>(hwnd_rt_)->Release();
        hwnd_rt_ = nullptr;
    }
    if (dwrite_factory_) {
        static_cast<IDWriteFactory*>(dwrite_factory_)->Release();
        dwrite_factory_ = nullptr;
    }
    if (d2d_factory_) {
        static_cast<ID2D1Factory*>(d2d_factory_)->Release();
        d2d_factory_ = nullptr;
    }
}

void MainWindow::ClassifyPakTasks() {
    daily_catalog_.clear();
    tool_catalog_.clear();
    companion_helpers_.clear();

    const auto tasks = pak_.Tasks();
    std::vector<uint8_t> assigned(tasks.size(), 0);

    auto find_by_name = [&](std::string_view want) -> uint32_t {
        for (uint32_t i = 0; i < tasks.size(); ++i) {
            if (pak_.Str(tasks[i].name_s) == want) return i;
        }
        return UINT32_MAX;
    };

    auto add_daily = [&](std::string_view name, DailyCat cat, const wchar_t* tag = nullptr, bool green = false) {
        uint32_t idx = find_by_name(name);
        if (idx != UINT32_MAX && !assigned[idx]) {
            assigned[idx] = 1;
            daily_catalog_.push_back(DailyEntry{idx, cat, tag, green});
        }
    };

    auto add_tool = [&](std::string_view name, ToolCat cat, const wchar_t* badge, bool zipline_dlg = false) {
        uint32_t idx = find_by_name(name);
        if (idx != UINT32_MAX && !assigned[idx]) {
            assigned[idx] = 1;
            tool_catalog_.push_back(ToolEntry{idx, cat, badge, zipline_dlg});
        }
    };

    // 1. Session Lifecycle Hooks (Pre / Post Queue Wrappers)
    idx_account_switch_ = find_by_name("AccountSwitch");
    if (idx_account_switch_ != UINT32_MAX) assigned[idx_account_switch_] = 1;
    idx_close_game_ = find_by_name("CloseGamePC");
    if (idx_close_game_ != UINT32_MAX) assigned[idx_close_game_] = 1;

    // 2. Mutually-Exclusive Sanity Strategy 4-Pick-1 Slots
    sanity_task_idx_[0] = find_by_name("ProtocolSpace");
    sanity_task_idx_[1] = find_by_name("OperatorGrowth");
    sanity_task_idx_[2] = find_by_name("AutoEssence");
    sanity_task_idx_[3] = find_by_name("SanityExtractor");
    for (uint32_t idx : sanity_task_idx_) {
        if (idx != UINT32_MAX) assigned[idx] = 1;
    }

    // 3. Hand-Play Companion Assist & Instant Minigame Solvers
    idx_realtime_ = find_by_name("RealTimeTask");
    if (idx_realtime_ != UINT32_MAX) assigned[idx_realtime_] = 1;
    idx_puzzle_ = find_by_name("PuzzleSolver");
    if (idx_puzzle_ != UINT32_MAX) assigned[idx_puzzle_] = 1;
    idx_aero_ = find_by_name("AeroSalvage");
    if (idx_aero_ != UINT32_MAX) assigned[idx_aero_] = 1;

    // 4. Pure Daily & Weekly Pipeline Queue (17 items in optimal Endfield execution order)
    // 4A. Regional Economy & Dispatch Coupons (7)
    add_daily("SellProduct",             DailyCat::Economy);
    add_daily("AutoStockpile",           DailyCat::Economy);
    add_daily("AutoSell",                DailyCat::Economy);
    add_daily("DeliveryJobs",            DailyCat::Economy);
    add_daily("TrialOfSwordmancy",       DailyCat::Economy);
    add_daily("EnvironmentMonitoring",   DailyCat::Economy);
    add_daily("YuanyuanManor",           DailyCat::Economy);

    // 4B. Dijiang Ship & Social Credit (4)
    add_daily("DijiangRewards",          DailyCat::Dijiang);
    add_daily("VisitFriends",            DailyCat::Dijiang);
    add_daily("GiftOperator",            DailyCat::Dijiang);
    add_daily("CreditShoppingN2",        DailyCat::Dijiang);

    // 4C. Fixed World Harvest & Daily Commission (3)
    add_daily("AutoEcoFarm",             DailyCat::World);
    add_daily("ResourceRecycleStation",  DailyCat::World);
    add_daily("AutoDailyMission",        DailyCat::World);

    // 4D. Weekly Supply & End-of-Queue Activity Claim (3)
    add_daily("AutoStockStaple",         DailyCat::Weekly, L"周刷新", false);
    add_daily("ExclusionZoneRebuilding", DailyCat::Weekly, L"周期维护", false);
    add_daily("DailyRewards",            DailyCat::Weekly, L"队尾兜底·含补活跃", true);
    idx_daily_rewards_ = find_by_name("DailyRewards");

    // 5. One-Shot Action Toolbox (26 items — zero pollution of daily checkboxes)
    // 5A. Scanners, Zipline Map & Warehouse (8)
    add_tool("ZiplineImport",            ToolCat::InspectAndMap, L"滑索同步", true);
    add_tool("PullCountCalculator",      ToolCat::InspectAndMap, L"抽数盘点");
    add_tool("EssenceFilter",            ToolCat::InspectAndMap, L"6★锁胚");
    add_tool("DecomposeWeaponEssence",   ToolCat::InspectAndMap, L"基质清包");
    add_tool("ItemTransfer",             ToolCat::InspectAndMap, L"跨区搬家");
    add_tool("StashBackpack",            ToolCat::InspectAndMap, L"存取补给");
    add_tool("ImportBluePrints",         ToolCat::InspectAndMap, L"蓝图导入");
    add_tool("SharedZiplineDelete",      ToolCat::InspectAndMap, L"滑索清理");

    // 5B. Field Farming, Escort, Exploration & Batch Craft (9)
    add_tool("AutoCollect",              ToolCat::WorldAndCraft, L"大世界锄地");
    add_tool("SeizeDeliveryJobs",        ToolCat::WorldAndCraft, L"蹲板抢单");
    add_tool("BatchUseDetector",         ToolCat::WorldAndCraft, L"罗盘探宝");
    add_tool("AutoMission",              ToolCat::WorldAndCraft, L"自动推主线");
    add_tool("SwitchTeam",               ToolCat::WorldAndCraft, L"快捷切队");
    add_tool("Crafting",                 ToolCat::WorldAndCraft, L"批量食药");
    add_tool("GearAssembly",             ToolCat::WorldAndCraft, L"批量造装");
    add_tool("WeaponUpgrade",            ToolCat::WorldAndCraft, L"升1级武器");
    add_tool("LevelUpOperator",          ToolCat::WorldAndCraft, L"升干员等级");

    // 5C. Seasonal/First-Clear Bosses, Red-Dot Sweeps & Social Batch (9)
    add_tool("WarEcho",                  ToolCat::BossAndSocial, L"赛季轮换");
    add_tool("UmbralMonument",           ToolCat::BossAndSocial, L"首通攻坚");
    add_tool("ClaimSimulationRewards",   ToolCat::BossAndSocial, L"模拟领奖");
    add_tool("ReceiveProdManual",        ToolCat::BossAndSocial, L"简制手册");
    add_tool("IntelArchive",             ToolCat::BossAndSocial, L"档案查漏");
    add_tool("ReadAllWiki",              ToolCat::BossAndSocial, L"百科消红点");
    add_tool("BakerEntry",               ToolCat::BossAndSocial, L"消息清红点");
    add_tool("BatchDeleteFriends",       ToolCat::BossAndSocial, L"清死鱼好友");
    add_tool("BatchAddFriends",          ToolCat::BossAndSocial, L"批量加好友");

    // Fallback: any future pak task never gets lost
    for (uint32_t i = 0; i < tasks.size(); ++i) {
        if (!assigned[i]) {
            tool_catalog_.push_back(ToolEntry{i, ToolCat::InspectAndMap, L"扩展工具", false});
        }
    }

    // Companion quick-access exploration helpers
    for (std::string_view hname : {"AutoMission", "BatchUseDetector", "SwitchTeam"}) {
        uint32_t hidx = find_by_name(hname);
        if (hidx != UINT32_MAX) companion_helpers_.push_back(hidx);
    }

    RebuildVisibleLists();
}

void MainWindow::ApplySmartPreset(int preset_idx) {
    active_preset_ = preset_idx;
    for (auto& tc : task_configs_) tc.enabled = false;

    auto set_on = [&](std::string_view name) {
        uint32_t idx = 0;
        if (pak_.FindTask(name, &idx) && idx < task_configs_.size()) {
            task_configs_[idx].enabled = true;
        }
    };

    // Core 6 zero-combat pure UI menu tasks
    set_on("SellProduct");
    set_on("DeliveryJobs");
    set_on("DijiangRewards");
    set_on("VisitFriends");
    set_on("CreditShoppingN2");
    set_on("DailyRewards");

    if (preset_idx == 0) {
        // ⚡ 极速菜单收菜 (零跑图、零战斗、不动理智)
        sanity_slot_ = 0;
    } else if (preset_idx == 1) {
        // 🏭 标准全套日常 (经济倒卖 + 农场回收 + 选剑演武 + 协议清体)
        set_on("AutoStockpile");
        set_on("AutoSell");
        set_on("TrialOfSwordmancy");
        set_on("EnvironmentMonitoring");
        set_on("GiftOperator");
        set_on("AutoEcoFarm");
        set_on("ResourceRecycleStation");
        set_on("AutoDailyMission");
        sanity_slot_ = 1; // ⚔️ 协议空间
    } else {
        // 📅 周一补货全清 (标准全套 + 周常稳定物资 + 重建禁区 + 缘缘庄)
        for (const auto& de : daily_catalog_) {
            if (de.task_idx < task_configs_.size()) task_configs_[de.task_idx].enabled = true;
        }
        sanity_slot_ = 1;
    }

    if (!visible_daily_.empty()) {
        selected_task_idx_ = visible_daily_.front().task_idx;
    }
    opt_scroll_y_ = opt_scroll_target_ = 0.0f;
    open_dropdown_opt_ = -1;
    editing_opt_idx_ = -1;
}

void MainWindow::RebuildVisibleLists() {
    visible_daily_.clear();
    for (const auto& de : daily_catalog_) {
        if (daily_filter_ < 0 || static_cast<int>(de.cat) == daily_filter_) {
            visible_daily_.push_back(de);
        }
    }

    visible_tools_.clear();
    for (const auto& te : tool_catalog_) {
        if (tool_filter_ < 0 || static_cast<int>(te.cat) == tool_filter_) {
            visible_tools_.push_back(te);
        }
    }

    center_scroll_y_ = center_scroll_target_ = 0.0f;
    open_dropdown_opt_ = -1;
    editing_opt_idx_ = -1;
}

void MainWindow::SetWorkspaceMode(WorkspaceMode mode) {
    mode_ = mode;
    center_scroll_y_ = center_scroll_target_ = 0.0f;
    sidebar_scroll_y_ = sidebar_scroll_target_ = 0.0f;
    opt_scroll_y_ = opt_scroll_target_ = 0.0f;
    open_dropdown_opt_ = -1;
    editing_opt_idx_ = -1;

    if (mode_ == WorkspaceMode::DailyQueue && !visible_daily_.empty()) {
        selected_task_idx_ = visible_daily_.front().task_idx;
    } else if (mode_ == WorkspaceMode::Toolbox) {
        // Select PullCountCalculator or EssenceFilter first so right panel shows a classic tool
        for (const auto& te : visible_tools_) {
            if (!te.opens_zipline_dlg) {
                selected_task_idx_ = te.task_idx;
                break;
            }
        }
    } else if (mode_ == WorkspaceMode::Companion && idx_realtime_ != UINT32_MAX) {
        selected_task_idx_ = idx_realtime_;
    }
    SyncHudState();
}

void MainWindow::SetSanitySlot(int slot_idx) {
    sanity_slot_ = std::clamp(slot_idx, 0, 4);
    if (sanity_slot_ >= 1 && sanity_slot_ <= 4) {
        uint32_t tidx = sanity_task_idx_[sanity_slot_ - 1];
        if (tidx != UINT32_MAX) SelectTaskByIndex(tidx);
    }
}

size_t MainWindow::CountScheduledDailyStages() const {
    size_t n = 0;
    if (pre_switch_account_ && idx_account_switch_ != UINT32_MAX) ++n;
    for (const auto& de : daily_catalog_) {
        if (de.task_idx < task_configs_.size() && task_configs_[de.task_idx].enabled) ++n;
    }
    if (sanity_slot_ >= 1 && sanity_slot_ <= 4 && sanity_task_idx_[sanity_slot_ - 1] != UINT32_MAX) ++n;
    if (post_close_game_ && idx_close_game_ != UINT32_MAX) ++n;
    return n;
}

void MainWindow::StartAssembledDailyQueue() {
    std::vector<TaskRunConfig> assembled;
    assembled.reserve(24);

    auto push_forced_on = [&](uint32_t tidx) {
        if (tidx < task_configs_.size()) {
            TaskRunConfig cfg = task_configs_[tidx];
            cfg.enabled = true;
            assembled.push_back(std::move(cfg));
        }
    };

    // 1. Pre-hook: AccountSwitch
    if (pre_switch_account_ && idx_account_switch_ != UINT32_MAX) {
        push_forced_on(idx_account_switch_);
    }

    // 2. Daily & Weekly tasks EXCEPT DailyRewards (held until after Sanity so 100 activity is earned first!)
    bool claim_rewards_at_end = false;
    for (const auto& de : daily_catalog_) {
        if (de.task_idx >= task_configs_.size() || !task_configs_[de.task_idx].enabled) continue;
        if (de.task_idx == idx_daily_rewards_) {
            claim_rewards_at_end = true;
            continue;
        }
        push_forced_on(de.task_idx);
    }

    // 3. Mutually-exclusive Sanity Strategy Slot
    if (sanity_slot_ >= 1 && sanity_slot_ <= 4) {
        uint32_t sidx = sanity_task_idx_[sanity_slot_ - 1];
        if (sidx != UINT32_MAX) push_forced_on(sidx);
    }

    // 4. End-of-queue DailyRewards (claims all earned activity + battlepass + mail)
    if (claim_rewards_at_end && idx_daily_rewards_ != UINT32_MAX) {
        push_forced_on(idx_daily_rewards_);
    }

    // 5. Post-hook: CloseGamePC
    if (post_close_game_ && idx_close_game_ != UINT32_MAX) {
        push_forced_on(idx_close_game_);
    }

    runner_.StartQueue(std::move(assembled), false);
    SyncHudState();
}

void MainWindow::TriggerToolAction(uint32_t task_idx, bool opens_zipline_dlg) {
    SelectTaskByIndex(task_idx);
    if (opens_zipline_dlg) {
        zipline_dlg_.Show(hinstance_, hwnd_);
        return;
    }
    if (task_idx < task_configs_.size()) {
        runner_.StartSingleTask(task_configs_[task_idx], RunLaunchKind::SingleTool, false);
        SyncHudState();
    }
}

void MainWindow::ToggleCompanionDaemon() {
    if (runner_.IsRunning()) {
        runner_.RequestStop();
    } else if (idx_realtime_ < task_configs_.size()) {
        SelectTaskByIndex(idx_realtime_);
        runner_.StartSingleTask(task_configs_[idx_realtime_], RunLaunchKind::CompanionAssist, false);
    }
    SyncHudState();
}

void MainWindow::SyncHudState() {
    const auto sum = runner_.GetLootSummary();
    const bool is_comp = (mode_ == WorkspaceMode::Companion) ||
                         (runner_.ActiveLaunchKind() == RunLaunchKind::CompanionAssist);
    hud_.UpdateStatus(runner_.IsRunning(), runner_.CurrentTaskLabel(),
                      runner_.CurrentNodeName(), sum.avg_match_ms, is_comp);
}

const wchar_t* MainWindow::InspectorContextBadge(uint32_t task_idx) const {
    if (task_idx == idx_account_switch_ || task_idx == idx_close_game_) return L"启停钩子配置";
    for (uint32_t s : sanity_task_idx_) {
        if (task_idx == s) return L"理智策略配置";
    }
    if (task_idx == idx_realtime_ || task_idx == idx_puzzle_ || task_idx == idx_aero_) {
        return L"开荒伴随配置";
    }
    for (const auto& de : daily_catalog_) {
        if (de.task_idx == task_idx) return L"日常环节配置";
    }
    return L"即点工具配置";
}

bool MainWindow::EnsureGraphicsFactories() {
    if (!d2d_factory_) {
        ID2D1Factory* f = nullptr;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &f))) return false;
        d2d_factory_ = f;
    }
    if (!dwrite_factory_) {
        IDWriteFactory* dw = nullptr;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(&dw)))) return false;
        dwrite_factory_ = dw;
    }
    return true;
}

void MainWindow::SelectTaskByIndex(uint32_t task_idx) {
    if (task_idx < pak_.Tasks().size()) {
        selected_task_idx_ = task_idx;
        opt_scroll_y_ = opt_scroll_target_ = 0.0f;
        open_dropdown_opt_ = -1;
        editing_opt_idx_ = -1;
    }
}

void MainWindow::OpenDropdownForOption(int opt_idx) {
    open_dropdown_opt_ = opt_idx;
    dropdown_scroll_y_ = 0.0f;
}

void MainWindow::CollectCascadingOptions(uint32_t task_idx, std::vector<ActiveOptRow>& out) const {
    out.clear();
    const auto tasks = pak_.Tasks();
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();
    if (task_idx >= tasks.size()) return;

    std::vector<uint8_t> visited(opts.size(), 0);

    auto visit = [&](auto& self, uint32_t oidx, int depth) -> void {
        if (oidx >= opts.size() || visited[oidx] || depth > 4) return;
        visited[oidx] = 1;
        out.push_back(ActiveOptRow{oidx, depth});

        const auto& o = opts[oidx];
        const auto kind = static_cast<OptionKind>(o.type_kind);
        if (kind != OptionKind::Select && kind != OptionKind::Switch) return;

        std::string cur_val;
        auto it = task_configs_[task_idx].option_values.find(oidx);
        if (it != task_configs_[task_idx].option_values.end()) cur_val = it->second;

        for (uint32_t c = 0; c < o.case_count && (o.case_first + c) < cases.size(); ++c) {
            const auto& cs = cases[o.case_first + c];
            std::string_view cname = pak_.Str(cs.name_s);
            bool matched = (cname == cur_val);
            if (!matched && kind == OptionKind::Switch) {
                matched = (IsSwitchTruthy(cname) == IsSwitchTruthy(cur_val));
            }
            if (matched && cs.sub_opt_count > 0) {
                auto subs = pak_.U32Slice(cs.sub_opt_first, cs.sub_opt_count);
                for (uint32_t sub_idx : subs) {
                    self(self, sub_idx, depth + 1);
                }
                break;
            }
        }
    };

    auto root_opts = pak_.U32Slice(tasks[task_idx].opt_first, tasks[task_idx].opt_count);
    for (uint32_t oidx : root_opts) {
        visit(visit, oidx, 0);
    }
}

std::string MainWindow::ResolveOptionLabel(const PakOption& o) const {
    std::string lbl = CleanRichText(pak_.Str(o.label_s), true);
    if (!lbl.empty()) return lbl;

    std::string multi = CleanRichText(pak_.Str(o.desc_s), false);
    if (!multi.empty()) {
        size_t nl = multi.find('\n');
        std::string first_line = (nl == std::string::npos) ? multi : multi.substr(0, nl);
        if (!first_line.empty() && first_line.size() <= 48) return first_line;
    }
    return CleanRichText(pak_.Str(o.name_s), true);
}

std::string MainWindow::ResolveOptionHint(const PakOption& o) const {
    std::string desc = CleanRichText(pak_.Str(o.desc_s), false);
    if (CleanRichText(pak_.Str(o.label_s), true).empty() && !desc.empty()) {
        size_t nl = desc.find('\n');
        desc = (nl == std::string::npos) ? std::string{} : desc.substr(nl + 1);
    }
    if (static_cast<OptionKind>(o.type_kind) == OptionKind::Input && o.case_count == 1) {
        const auto cases = pak_.OptionCases();
        if (o.case_first < cases.size()) {
            std::string ph = CleanRichText(pak_.Str(cases[o.case_first].label_s), true);
            std::string olbl = CleanRichText(pak_.Str(o.label_s), true);
            if (!ph.empty() && ph != olbl) {
                if (desc.empty()) return "输入说明: " + ph;
                return "输入说明: " + ph + "\n" + desc;
            }
        }
    }
    return desc;
}

std::string MainWindow::FormatOptionValueText(uint32_t task_idx, uint32_t opt_idx) const {
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();
    if (task_idx >= task_configs_.size() || opt_idx >= opts.size()) return {};

    const auto& o = opts[opt_idx];
    const auto kind = static_cast<OptionKind>(o.type_kind);

    std::string raw_val;
    auto it = task_configs_[task_idx].option_values.find(opt_idx);
    if (it != task_configs_[task_idx].option_values.end()) raw_val = it->second;

    if (kind == OptionKind::Switch) {
        return IsSwitchTruthy(raw_val) ? "已开启" : "已关闭";
    }

    if (kind == OptionKind::Select) {
        for (uint32_t c = 0; c < o.case_count && (o.case_first + c) < cases.size(); ++c) {
            if (pak_.Str(cases[o.case_first + c].name_s) == raw_val) {
                return CleanRichText(pak_.Str(cases[o.case_first + c].label_s), true);
            }
        }
        if (o.case_count > 0 && o.case_first < cases.size()) {
            return CleanRichText(pak_.Str(cases[o.case_first].label_s), true);
        }
        return raw_val.empty() ? "默认" : raw_val;
    }

    if (kind == OptionKind::Checkbox) {
        auto toks = SplitCsvTokens(raw_val);
        std::vector<std::string> picked_labels;
        for (uint32_t c = 0; c < o.case_count && (o.case_first + c) < cases.size(); ++c) {
            std::string_view cname = pak_.Str(cases[o.case_first + c].name_s);
            if (std::find(toks.begin(), toks.end(), cname) != toks.end()) {
                picked_labels.push_back(CleanRichText(pak_.Str(cases[o.case_first + c].label_s), true));
            }
        }
        if (picked_labels.empty()) {
            return "未勾选 (0/" + std::to_string(o.case_count) + ")";
        }
        std::string joined;
        for (size_t i = 0; i < picked_labels.size(); ++i) {
            if (i > 0) joined.append("、");
            joined.append(picked_labels[i]);
        }
        if (picked_labels.size() == o.case_count && o.case_count > 1) {
            return "全选 (" + std::to_string(o.case_count) + "项): " + joined;
        }
        return "已选 " + std::to_string(picked_labels.size()) + "/" + std::to_string(o.case_count) + ": " + joined;
    }

    if (o.case_count <= 1) {
        return raw_val;
    }
    if (o.case_count <= 3 && o.case_first + o.case_count <= cases.size()) {
        std::string summary;
        for (uint32_t c = 0; c < o.case_count; ++c) {
            const auto& cs = cases[o.case_first + c];
            std::string v = GetMultiInputSubVal(raw_val, pak_.Str(cs.name_s), pak_.Str(cs.desc_s));
            if (c > 0) summary.append(" / ");
            summary.append(v.empty() ? "-" : v);
        }
        return summary + "  (共" + std::to_string(o.case_count) + "项)";
    }
    return "点击配置 " + std::to_string(o.case_count) + " 项数值";
}

void MainWindow::ToggleSwitchOption(uint32_t opt_idx) {
    if (selected_task_idx_ >= task_configs_.size()) return;
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();
    if (opt_idx >= opts.size()) return;

    auto& cur = task_configs_[selected_task_idx_].option_values[opt_idx];
    const bool next_on = !IsSwitchTruthy(cur);
    const auto& o = opts[opt_idx];

    for (uint32_t c = 0; c < o.case_count && (o.case_first + c) < cases.size(); ++c) {
        std::string_view cname = pak_.Str(cases[o.case_first + c].name_s);
        if (IsSwitchTruthy(cname) == next_on) {
            cur = std::string(cname);
            return;
        }
    }
    cur = next_on ? "Yes" : "No";
}

void MainWindow::HandlePopoverItemClick(uint32_t opt_idx, uint32_t case_offset) {
    if (selected_task_idx_ >= task_configs_.size()) return;
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();
    if (opt_idx >= opts.size()) return;

    const auto& o = opts[opt_idx];
    if (case_offset >= o.case_count || (o.case_first + case_offset) >= cases.size()) return;
    const auto kind = static_cast<OptionKind>(o.type_kind);
    const auto& cs = cases[o.case_first + case_offset];
    std::string cname(pak_.Str(cs.name_s));

    auto& cur = task_configs_[selected_task_idx_].option_values[opt_idx];
    if (kind == OptionKind::Select) {
        cur = cname;
        open_dropdown_opt_ = -1;
        editing_opt_idx_ = -1;
    } else if (kind == OptionKind::Checkbox) {
        auto toks = SplitCsvTokens(cur);
        auto it = std::find(toks.begin(), toks.end(), cname);
        if (it != toks.end()) toks.erase(it);
        else toks.push_back(cname);
        cur = JoinCsvTokens(toks);
    } else if (kind == OptionKind::Input) {
        editing_opt_idx_ = static_cast<int>(opt_idx);
        editing_sub_idx_ = case_offset;
    }
}

void MainWindow::AppendEditUtf8(std::string_view text) {
    if (editing_opt_idx_ < 0 || selected_task_idx_ >= task_configs_.size() || text.empty()) return;
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();
    const uint32_t oidx = static_cast<uint32_t>(editing_opt_idx_);
    if (oidx >= opts.size()) return;

    const auto& o = opts[oidx];
    auto& raw = task_configs_[selected_task_idx_].option_values[oidx];
    if (o.case_count <= 1) {
        raw.append(text);
    } else if (editing_sub_idx_ < o.case_count && o.case_first + o.case_count <= cases.size()) {
        std::span<const PakOptionCase> sc(&cases[o.case_first], o.case_count);
        const auto& cs = sc[editing_sub_idx_];
        std::string sub_v = GetMultiInputSubVal(raw, pak_.Str(cs.name_s), pak_.Str(cs.desc_s));
        sub_v.append(text);
        raw = SetMultiInputSubVal(raw, sc, pak_, editing_sub_idx_, sub_v);
    }
}

void MainWindow::BackspaceEditUtf8() {
    if (editing_opt_idx_ < 0 || selected_task_idx_ >= task_configs_.size()) return;
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();
    const uint32_t oidx = static_cast<uint32_t>(editing_opt_idx_);
    if (oidx >= opts.size()) return;

    auto pop_utf8 = [](std::string& s) {
        while (!s.empty()) {
            const uint8_t b = static_cast<uint8_t>(s.back());
            s.pop_back();
            if ((b & 0xC0u) != 0x80u) break;
        }
    };

    const auto& o = opts[oidx];
    auto& raw = task_configs_[selected_task_idx_].option_values[oidx];
    if (o.case_count <= 1) {
        pop_utf8(raw);
    } else if (editing_sub_idx_ < o.case_count && o.case_first + o.case_count <= cases.size()) {
        std::span<const PakOptionCase> sc(&cases[o.case_first], o.case_count);
        const auto& cs = sc[editing_sub_idx_];
        std::string sub_v = GetMultiInputSubVal(raw, pak_.Str(cs.name_s), pak_.Str(cs.desc_s));
        pop_utf8(sub_v);
        raw = SetMultiInputSubVal(raw, sc, pak_, editing_sub_idx_, sub_v);
    }
}

bool MainWindow::Create(void* hinstance, int cmd_show) {
    if (!EnsureGraphicsFactories()) return false;
    hinstance_ = hinstance;
    HINSTANCE hi = static_cast<HINSTANCE>(hinstance);

    HICON hIconLg = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    HICON hIconSm = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = reinterpret_cast<WNDPROC>(StaticWndProc);
    wc.hInstance = hi;
    wc.hIcon = hIconLg ? hIconLg : LoadIconW(hi, MAKEINTRESOURCEW(1));
    wc.hIconSm = hIconSm ? hIconSm : wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kMainWndClass;
    RegisterClassExW(&wc);

    const UINT dpi = GetDpiForSystem();
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int work_w = (work.right > work.left) ? (work.right - work.left) : GetSystemMetrics(SM_CXSCREEN);
    const int work_h = (work.bottom > work.top) ? (work.bottom - work.top) : GetSystemMetrics(SM_CYSCREEN);

    const int win_w = std::min(work_w - 32, MulDiv(1220, static_cast<int>(dpi), 96));
    const int win_h = std::min(work_h - 32, MulDiv(720, static_cast<int>(dpi), 96));
    const int pos_x = work.left + std::max(0, (work_w - win_w) / 2);
    const int pos_y = work.top + std::max(0, (work_h - win_h) / 2);

    HWND w = CreateWindowExW(
        0, kMainWndClass, L"MaaEnd-Lite · 终末地原生极简工作台 (日常流水线 / 即点工具箱 / 开荒伴随)",
        WS_OVERLAPPEDWINDOW,
        pos_x, pos_y, win_w, win_h,
        nullptr, nullptr, hi, this);
    if (!w) return false;
    if (wc.hIcon) SendMessageW(w, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    if (wc.hIconSm) SendMessageW(w, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));

    BOOL dark = TRUE;
    DwmSetWindowAttribute(w, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));

    hwnd_ = reinterpret_cast<uintptr_t>(w);
    hud_.Create(hinstance_);
    SetupTrayIcon(true);

    ctrl_.AutoAttach();
    last_tick_ms_ = GetTickCount64();
    ShowWindow(w, cmd_show);
    UpdateWindow(w);
    return true;
}

int MainWindow::MessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void MainWindow::SetupTrayIcon(bool add) {
    if (!hwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = reinterpret_cast<HWND>(hwnd_);
    nid.uID = 1;
    if (add) {
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY_MSG;
        nid.hIcon = LoadIconW(static_cast<HINSTANCE>(hinstance_), MAKEINTRESOURCEW(1));
        if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcsncpy_s(nid.szTip, sizeof(nid.szTip) / sizeof(wchar_t), L"MaaEnd-Lite (终末地 C++20 原生工作台)", _TRUNCATE);
        Shell_NotifyIconW(NIM_ADD, &nid);
    } else {
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
}

intptr_t __stdcall MainWindow::StaticWndProc(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
    HWND w = static_cast<HWND>(hwnd);
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(w, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(w, msg, wp, lp);
}

bool MainWindow::TickAnimations(float dt_sec) {
    bool moving = false;

    auto step_scroll = [&](float& cur, float target) {
        float next_v = ApproachSmooth(cur, target, dt_sec, 22.0f);
        if (std::fabs(next_v - cur) > 0.05f) {
            cur = next_v;
            moving = true;
        } else {
            cur = target;
        }
    };

    step_scroll(sidebar_scroll_y_, sidebar_scroll_target_);
    step_scroll(center_scroll_y_, center_scroll_target_);
    step_scroll(opt_scroll_y_, opt_scroll_target_);
    step_scroll(log_scroll_y_, log_scroll_target_);

    for (size_t i = 0; i < task_configs_.size(); ++i) {
        const float target = task_configs_[i].enabled ? 1.0f : 0.0f;
        const float next_v = ApproachSmooth(toggle_anim_[i], target, dt_sec, 22.0f);
        if (std::fabs(next_v - toggle_anim_[i]) > 0.005f) {
            toggle_anim_[i] = next_v;
            moving = true;
        } else {
            toggle_anim_[i] = target;
        }
    }
    return moving;
}

intptr_t MainWindow::HandleMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
    HWND w = static_cast<HWND>(hwnd);
    switch (msg) {
        case WM_GETMINMAXINFO: {
            const UINT dpi = GetDpiForWindow(w);
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = MulDiv(980, static_cast<int>(dpi), 96);
            mmi->ptMinTrackSize.y = MulDiv(580, static_cast<int>(dpi), 96);
            return 0;
        }
        case WM_SIZE: {
            if (hwnd_rt_) {
                auto* rt = static_cast<ID2D1HwndRenderTarget*>(hwnd_rt_);
                rt->Resize(D2D1::SizeU(std::max<UINT>(1, LOWORD(lp)), std::max<UINT>(1, HIWORD(lp))));
            }
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_DPICHANGED: {
            if (hwnd_rt_) {
                auto* rt = static_cast<ID2D1HwndRenderTarget*>(hwnd_rt_);
                const UINT dpi = HIWORD(wp);
                rt->SetDpi(static_cast<FLOAT>(dpi), static_cast<FLOAT>(dpi));
            }
            auto* prc = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(w, nullptr, prc->left, prc->top,
                         prc->right - prc->left, prc->bottom - prc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(w, &ps);
            PaintWindow();
            EndPaint(w, &ps);
            return 0;
        }
        case WM_TIMER: {
            if (wp == kAnimTimerId) {
                const uint64_t now = GetTickCount64();
                const float dt = std::clamp<float>((now - last_tick_ms_) / 1000.0f, 0.004f, 0.05f);
                last_tick_ms_ = now;
                if (!TickAnimations(dt)) {
                    KillTimer(w, kAnimTimerId);
                }
                InvalidateRect(w, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(w, &pt);
            const float dpi = static_cast<float>(GetDpiForWindow(w));
            const float mx = pt.x * 96.0f / dpi;
            const float my = pt.y * 96.0f / dpi;
            const float step = -(GET_WHEEL_DELTA_WPARAM(wp) / 120.0f) * 60.0f;

            if (open_dropdown_opt_ >= 0 &&
                PointInRect(mx, my, D2D1::RectF(pop_box_rc_[0], pop_box_rc_[1], pop_box_rc_[2], pop_box_rc_[3]))) {
                dropdown_scroll_y_ = std::clamp(dropdown_scroll_y_ + step, 0.0f, max_dropdown_scroll_);
                InvalidateRect(w, nullptr, FALSE);
                return 0;
            }

            if (mx < pane_left_w_) {
                sidebar_scroll_target_ = std::clamp(sidebar_scroll_target_ + step, 0.0f, max_sidebar_scroll_);
            } else if (mx < pane_mid_x1_) {
                center_scroll_target_ = std::clamp(center_scroll_target_ + step, 0.0f, max_center_scroll_);
            } else if (PointInRect(mx, my, D2D1::RectF(log_box_rc_[0], log_box_rc_[1], log_box_rc_[2], log_box_rc_[3]))) {
                log_scroll_target_ = std::clamp(log_scroll_target_ + step, 0.0f, max_log_scroll_);
            } else {
                opt_scroll_target_ = std::clamp(opt_scroll_target_ + step, 0.0f, max_opt_scroll_);
            }
            last_tick_ms_ = GetTickCount64();
            SetTimer(w, kAnimTimerId, 15, nullptr);
            return 0;
        }
        case WM_KEYDOWN: {
            if (wp == VK_F10) {
                if (runner_.IsRunning()) {
                    runner_.RequestStop();
                    InvalidateRect(w, nullptr, FALSE);
                }
                return 0;
            }
            if (wp == VK_F8 && editing_opt_idx_ < 0) {
                if (idx_puzzle_ != UINT32_MAX) TriggerToolAction(idx_puzzle_, false);
                InvalidateRect(w, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_F9 && editing_opt_idx_ < 0) {
                if (idx_aero_ != UINT32_MAX) TriggerToolAction(idx_aero_, false);
                InvalidateRect(w, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_ESCAPE) {
                if (editing_opt_idx_ >= 0 || open_dropdown_opt_ >= 0) {
                    editing_opt_idx_ = -1;
                    open_dropdown_opt_ = -1;
                    InvalidateRect(w, nullptr, FALSE);
                    return 0;
                }
            }
            if (editing_opt_idx_ >= 0) {
                if (wp == VK_RETURN) {
                    editing_opt_idx_ = -1;
                    InvalidateRect(w, nullptr, FALSE);
                    return 0;
                }
                if (wp == VK_BACK) {
                    BackspaceEditUtf8();
                    InvalidateRect(w, nullptr, FALSE);
                    return 0;
                }
                if (wp == 'V' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    AppendEditUtf8(ReadClipboardText(w));
                    InvalidateRect(w, nullptr, FALSE);
                    return 0;
                }
            }
            break;
        }
        case WM_CHAR: {
            if (editing_opt_idx_ >= 0) {
                const wchar_t ch = static_cast<wchar_t>(wp);
                if (ch >= 0x20 && ch != 0x7F) {
                    wchar_t wbuf[2]{ch, L'\0'};
                    AppendEditUtf8(WideToUtf8(wbuf));
                    InvalidateRect(w, nullptr, FALSE);
                }
                return 0;
            }
            break;
        }
        case WM_MOUSEMOVE: {
            const float dpi = static_cast<float>(GetDpiForWindow(w));
            const float mx = GET_X_LPARAM(lp) * 96.0f / dpi;
            const float my = GET_Y_LPARAM(lp) * 96.0f / dpi;
            int nh = -1;
            for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
                if (mx >= hits_[i].x0 && mx <= hits_[i].x1 && my >= hits_[i].y0 && my <= hits_[i].y1) {
                    nh = i;
                    break;
                }
            }
            if (nh != hovered_hit_) {
                hovered_hit_ = nh;
                InvalidateRect(w, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dpi = static_cast<float>(GetDpiForWindow(w));
            const float mx = GET_X_LPARAM(lp) * 96.0f / dpi;
            const float my = GET_Y_LPARAM(lp) * 96.0f / dpi;
            for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
                const auto& hr = hits_[i];
                if (mx < hr.x0 || mx > hr.x1 || my < hr.y0 || my > hr.y1) continue;
                switch (hr.kind) {
                    case HitRegion::PopoverBackdrop:
                    case HitRegion::PopoverClose:
                        open_dropdown_opt_ = -1;
                        editing_opt_idx_ = -1;
                        break;
                    case HitRegion::PopoverItem:
                        HandlePopoverItemClick(hr.index, hr.sub_index);
                        break;
                    case HitRegion::ModeTab:
                        SetWorkspaceMode(static_cast<WorkspaceMode>(hr.index));
                        break;
                    case HitRegion::SmartPresetBtn:
                        ApplySmartPreset(static_cast<int>(hr.index));
                        last_tick_ms_ = GetTickCount64();
                        SetTimer(w, kAnimTimerId, 15, nullptr);
                        break;
                    case HitRegion::DailyFilterBtn:
                        daily_filter_ = static_cast<int>(hr.index) - 1;
                        RebuildVisibleLists();
                        if (!visible_daily_.empty()) SelectTaskByIndex(visible_daily_.front().task_idx);
                        break;
                    case HitRegion::ToolFilterBtn:
                        tool_filter_ = static_cast<int>(hr.index) - 1;
                        RebuildVisibleLists();
                        if (!visible_tools_.empty()) SelectTaskByIndex(visible_tools_.front().task_idx);
                        break;
                    case HitRegion::PreHookSwitchBtn:
                        pre_switch_account_ = !pre_switch_account_;
                        if (idx_account_switch_ != UINT32_MAX) SelectTaskByIndex(idx_account_switch_);
                        break;
                    case HitRegion::PreHookInspectBtn:
                        if (idx_account_switch_ != UINT32_MAX) SelectTaskByIndex(idx_account_switch_);
                        break;
                    case HitRegion::PostHookCloseBtn:
                        post_close_game_ = !post_close_game_;
                        if (idx_close_game_ != UINT32_MAX) SelectTaskByIndex(idx_close_game_);
                        break;
                    case HitRegion::PostHookInspectBtn:
                        if (idx_close_game_ != UINT32_MAX) SelectTaskByIndex(idx_close_game_);
                        break;
                    case HitRegion::SanitySlotBtn:
                        SetSanitySlot(static_cast<int>(hr.index));
                        break;
                    case HitRegion::TaskToggle:
                        if (hr.index < task_configs_.size()) {
                            task_configs_[hr.index].enabled = !task_configs_[hr.index].enabled;
                            SelectTaskByIndex(hr.index);
                            last_tick_ms_ = GetTickCount64();
                            SetTimer(w, kAnimTimerId, 15, nullptr);
                        }
                        break;
                    case HitRegion::TaskRow:
                        if (selected_task_idx_ != hr.index) SelectTaskByIndex(hr.index);
                        else { open_dropdown_opt_ = -1; editing_opt_idx_ = -1; }
                        break;
                    case HitRegion::RunToolOnceBtn:
                        TriggerToolAction(hr.index, hr.sub_index != 0);
                        break;
                    case HitRegion::CompanionStartStopBtn:
                        ToggleCompanionDaemon();
                        break;
                    case HitRegion::CompanionPuzzleBtn:
                        if (idx_puzzle_ != UINT32_MAX) TriggerToolAction(idx_puzzle_, false);
                        break;
                    case HitRegion::CompanionAeroBtn:
                        if (idx_aero_ != UINT32_MAX) TriggerToolAction(idx_aero_, false);
                        break;
                    case HitRegion::OptionSwitch:
                        editing_opt_idx_ = -1;
                        open_dropdown_opt_ = -1;
                        ToggleSwitchOption(hr.index);
                        break;
                    case HitRegion::OptionPopupBtn:
                        editing_opt_idx_ = -1;
                        if (open_dropdown_opt_ == static_cast<int>(hr.index)) {
                            open_dropdown_opt_ = -1;
                        } else {
                            open_dropdown_opt_ = static_cast<int>(hr.index);
                            dropdown_anchor_y_ = hr.y1 + 4.0f;
                            dropdown_scroll_y_ = 0.0f;
                        }
                        break;
                    case HitRegion::OptionInlineEdit:
                        open_dropdown_opt_ = -1;
                        editing_opt_idx_ = static_cast<int>(hr.index);
                        editing_sub_idx_ = 0;
                        break;
                    case HitRegion::AttachBtn:
                        editing_opt_idx_ = -1;
                        if (ctrl_.AutoAttach(ctrl_.Backend())) {
                            runner_.PushLog("WIN32", "手动探测成功：已绑定《明日方舟：终末地》窗口", 1);
                        } else {
                            runner_.PushLog("WIN32", "当前桌面未发现《明日方舟：终末地》活动窗口", 2);
                        }
                        break;
                    case HitRegion::BackendBtn:
                        editing_opt_idx_ = -1;
                        ctrl_.SetBackend(ctrl_.Backend() == InputBackend::BackgroundMessage
                                             ? InputBackend::ForegroundSendInput
                                             : InputBackend::BackgroundMessage);
                        break;
                    case HitRegion::ZiplineBtn:
                        editing_opt_idx_ = -1;
                        zipline_dlg_.Show(hinstance_, hwnd_);
                        break;
                    case HitRegion::HudBtn:
                        editing_opt_idx_ = -1;
                        hud_.ToggleVisible();
                        SyncHudState();
                        break;
                    case HitRegion::StartStopBtn:
                        editing_opt_idx_ = -1;
                        open_dropdown_opt_ = -1;
                        if (runner_.IsRunning()) {
                            runner_.RequestStop();
                        } else if (mode_ == WorkspaceMode::Companion) {
                            ToggleCompanionDaemon();
                        } else {
                            StartAssembledDailyQueue();
                        }
                        break;
                    default:
                        break;
                }
                InvalidateRect(w, nullptr, FALSE);
                break;
            }
            return 0;
        }
        case WM_APP_RUNNER_SYNC: {
            SyncHudState();
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_APP_TRAY_MSG: {
            if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) {
                ShowWindow(w, SW_RESTORE);
                SetForegroundWindow(w);
            }
            return 0;
        }
        case WM_DESTROY: {
            SetupTrayIcon(false);
            runner_.RequestStop();
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void MainWindow::PaintWindow() {
    HWND w = reinterpret_cast<HWND>(hwnd_);
    if (!w || !EnsureGraphicsFactories()) return;

    RECT rc{};
    GetClientRect(w, &rc);
    const UINT dpi = GetDpiForWindow(w);
    auto* factory = static_cast<ID2D1Factory*>(d2d_factory_);
    auto* rt = static_cast<ID2D1HwndRenderTarget*>(hwnd_rt_);

    if (!rt) {
        D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties();
        rtp.dpiX = static_cast<FLOAT>(dpi);
        rtp.dpiY = static_cast<FLOAT>(dpi);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hrtp = D2D1::HwndRenderTargetProperties(
            w, D2D1::SizeU(std::max<LONG>(1, rc.right - rc.left), std::max<LONG>(1, rc.bottom - rc.top)));
        if (FAILED(factory->CreateHwndRenderTarget(rtp, hrtp, &rt))) return;
        hwnd_rt_ = rt;
    }

    const float dip_w = (rc.right - rc.left) * 96.0f / static_cast<float>(dpi);
    const float dip_h = (rc.bottom - rc.top) * 96.0f / static_cast<float>(dpi);

    rt->BeginDraw();
    DrawToTarget(rt, dip_w, dip_h);
    if (rt->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        rt->Release();
        hwnd_rt_ = nullptr;
    }
}

bool MainWindow::RenderOffscreenPreviewPng(const wchar_t* out_png_path, int dip_w, int dip_h, float dpi) {
    if (!EnsureGraphicsFactories() || dip_w <= 0 || dip_h <= 0) return false;

    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (hr == CO_E_NOTINITIALIZED) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    }
    if (FAILED(hr) || !wic) return false;

    const int pw = static_cast<int>(std::lround(dip_w * dpi / 96.0f));
    const int ph = static_cast<int>(std::lround(dip_h * dpi / 96.0f));

    ComPtr<IWICBitmap> wic_bmp;
    if (FAILED(wic->CreateBitmap(static_cast<UINT>(pw), static_cast<UINT>(ph),
                                 GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &wic_bmp))) {
        return false;
    }

    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);

    ComPtr<ID2D1RenderTarget> rt;
    auto* factory = static_cast<ID2D1Factory*>(d2d_factory_);
    if (FAILED(factory->CreateWicBitmapRenderTarget(wic_bmp.Get(), rtp, &rt))) {
        return false;
    }

    rt->BeginDraw();
    DrawToTarget(rt.Get(), static_cast<float>(dip_w), static_cast<float>(dip_h));
    if (FAILED(rt->EndDraw())) return false;

    std::vector<uint8_t> pixels(static_cast<size_t>(pw) * ph * 4);
    WICRect lock_rc{0, 0, pw, ph};
    if (FAILED(wic_bmp->CopyPixels(&lock_rc, static_cast<UINT>(pw * 4),
                                   static_cast<UINT>(pixels.size()), pixels.data()))) {
        return false;
    }
    return VisionEngine::SaveBgraToPng(out_png_path, pixels.data(), pw, ph, pw * 4);
}

void MainWindow::DrawToTarget(void* d2d_rt, float width, float height) {
    auto* rt = static_cast<ID2D1RenderTarget*>(d2d_rt);
    auto* dw = static_cast<IDWriteFactory*>(dwrite_factory_);
    hits_.clear();

    ComPtr<ID2D1SolidColorBrush> br_canvas, br_header, br_sidebar, br_card, br_subtle_card, br_hover, br_active, br_popover;
    ComPtr<ID2D1SolidColorBrush> br_border, br_border_hi, br_amber, br_amber_dim, br_cyan, br_cyan_dim, br_green, br_green_dim;
    ComPtr<ID2D1SolidColorBrush> br_txt, br_sub, br_muted, br_red, br_dark, br_shadow;

    rt->CreateSolidColorBrush(Rgba(palette::kBgCanvas), &br_canvas);
    rt->CreateSolidColorBrush(Rgba(palette::kBgHeader), &br_header);
    rt->CreateSolidColorBrush(Rgba(palette::kBgSidebar), &br_sidebar);
    rt->CreateSolidColorBrush(Rgba(palette::kBgCard), &br_card);
    rt->CreateSolidColorBrush(Rgba(palette::kBgCardSubtle), &br_subtle_card);
    rt->CreateSolidColorBrush(Rgba(palette::kBgCardHover), &br_hover);
    rt->CreateSolidColorBrush(Rgba(palette::kBgCardActive), &br_active);
    rt->CreateSolidColorBrush(Rgba(palette::kBgPopover), &br_popover);
    rt->CreateSolidColorBrush(Rgba(palette::kBorderSubtle), &br_border);
    rt->CreateSolidColorBrush(Rgba(palette::kBorderStrong), &br_border_hi);
    rt->CreateSolidColorBrush(Rgba(palette::kAccentAmber), &br_amber);
    rt->CreateSolidColorBrush(Rgba(palette::kAccentAmber, 0.16f), &br_amber_dim);
    rt->CreateSolidColorBrush(Rgba(palette::kStatusCyan), &br_cyan);
    rt->CreateSolidColorBrush(Rgba(palette::kStatusCyan, 0.14f), &br_cyan_dim);
    rt->CreateSolidColorBrush(Rgba(palette::kStatusGreen), &br_green);
    rt->CreateSolidColorBrush(Rgba(palette::kStatusGreen, 0.15f), &br_green_dim);
    rt->CreateSolidColorBrush(Rgba(palette::kTextPrimary), &br_txt);
    rt->CreateSolidColorBrush(Rgba(palette::kTextSecondary), &br_sub);
    rt->CreateSolidColorBrush(Rgba(palette::kTextMuted), &br_muted);
    rt->CreateSolidColorBrush(Rgba(palette::kStatusRed), &br_red);
    rt->CreateSolidColorBrush(Rgba(0x0A0C10), &br_dark);
    rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.48f), &br_shadow);

    auto tf_brand     = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_BOLD, 17.0f, true);
    auto tf_sec       = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, true);
    auto tf_item      = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.0f, true);
    auto tf_desc      = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL, 11.5f, true);
    auto tf_small     = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL, 10.8f, true);
    auto tf_tag_bold  = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 10.5f, true);
    auto tf_desc_wrap = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL, 11.5f, false);
    auto tf_hint_wrap = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL, 10.8f, false);
    auto tf_lbl_wrap  = MakeTextFormat(dw, L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, false);
    auto tf_mono      = MakeTextFormat(dw, L"Consolas", DWRITE_FONT_WEIGHT_NORMAL, 11.0f, true, L"en-US");
    auto tf_metric    = MakeTextFormat(dw, L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD, 15.5f, true, L"en-US");

    rt->Clear(Rgba(palette::kBgCanvas));

    const auto tasks = pak_.Tasks();
    const size_t scheduled_stages = CountScheduledDailyStages();

    // ================= 1. TOP HEADER BAR (52 DIPs) =================
    const float hdr_h = 52.0f;
    rt->FillRectangle(D2D1::RectF(0, 0, width, hdr_h), br_header.Get());
    rt->DrawLine(D2D1::Point2F(0, hdr_h), D2D1::Point2F(width, hdr_h), br_border.Get(), 1.0f);

    float btn_cursor_r = width - 14.0f;
    auto push_hdr_btn = [&](const std::wstring& label, HitRegion::Kind kind, int style_mode) {
        // style_mode: 0 = default card, 1 = amber primary, 2 = danger red, 3 = cyan companion
        const float text_w = std::ceil(MeasureTextExtent(dw, tf_sec.Get(), label, 360.0f).width);
        const float bw = text_w + 22.0f;
        D2D1_RECT_F r = D2D1::RectF(btn_cursor_r - bw, 10.0f, btn_cursor_r, 42.0f);
        btn_cursor_r = r.left - 8.0f;

        const int idx = static_cast<int>(hits_.size());
        hits_.push_back(HitRegion{kind, 0, 0, r.left, r.top, r.right, r.bottom});
        D2D1_ROUNDED_RECT rr{r, 6.0f, 6.0f};

        if (style_mode == 2) {
            rt->FillRoundedRectangle(rr, br_red.Get());
        } else if (style_mode == 1) {
            rt->FillRoundedRectangle(rr, br_amber.Get());
        } else if (style_mode == 3) {
            rt->FillRoundedRectangle(rr, br_cyan.Get());
        } else {
            rt->FillRoundedRectangle(rr, (hovered_hit_ == idx) ? br_hover.Get() : br_card.Get());
            rt->DrawRoundedRectangle(rr, br_border.Get(), 1.0f);
        }

        if (tf_sec) {
            tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, label, tf_sec.Get(), r, (style_mode > 0) ? br_dark.Get() : br_txt.Get());
            tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    };

    const bool is_running = runner_.IsRunning();
    std::wstring primary_cta;
    int primary_style = 1;
    if (is_running) {
        primary_cta = L"■ 停止运行 (F10)";
        primary_style = 2;
    } else if (mode_ == WorkspaceMode::Companion) {
        primary_cta = L"▶ 开启开荒伴随";
        primary_style = 3;
    } else {
        primary_cta = Utf8ToWide("▶ 启动日常队列 (" + std::to_string(scheduled_stages) + "步)");
        primary_style = 1;
    }

    push_hdr_btn(primary_cta, HitRegion::StartStopBtn, primary_style);
    push_hdr_btn(hud_.IsVisible() ? L"◉ 穿透 HUD 开" : L"◎ 游戏内 HUD", HitRegion::HudBtn, hud_.IsVisible() ? 1 : 0);
    push_hdr_btn(L"⇄ 滑索坐标同步", HitRegion::ZiplineBtn, 0);
    push_hdr_btn(ctrl_.Backend() == InputBackend::BackgroundMessage ? L"后台消息" : L"前台键鼠", HitRegion::BackendBtn, 0);
    push_hdr_btn(ctrl_.IsAttached()
                     ? Utf8ToWide("● 已连 " + std::to_string(ctrl_.Info().client_w) + "x" + std::to_string(ctrl_.Info().client_h))
                     : L"○ 未连终末地 · 探测",
                 HitRegion::AttachBtn, 0);

    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(16, 14, 20.5f, 38), 2.2f, 2.2f), br_amber.Get());
    const std::wstring app_title = L"MaaEnd-Lite";
    const float brand_w = std::ceil(MeasureTextExtent(dw, tf_brand.Get(), app_title, 260.0f).width);
    if (tf_brand) tf_brand->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DrawTextClipped(rt, app_title, tf_brand.Get(), D2D1::RectF(29.0f, 10.0f, 29.0f + brand_w + 6.0f, 42.0f), br_txt.Get());

    const std::wstring tag_txt = L"C++20 原生完整版 · 24.4MB";
    const float tag_w = std::ceil(MeasureTextExtent(dw, tf_small.Get(), tag_txt, 240.0f).width) + 16.0f;
    const float tag_x0 = 29.0f + brand_w + 10.0f;
    if (tag_x0 + tag_w < btn_cursor_r - 8.0f) {
        D2D1_RECT_F tag_rc = D2D1::RectF(tag_x0, 15.0f, tag_x0 + tag_w, 37.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(tag_rc, 5.0f, 5.0f), br_amber_dim.Get());
        if (tf_small) {
            tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, tag_txt, tf_small.Get(), tag_rc, br_amber.Get());
            tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    }

    // ================= 2. THREE-COLUMN GEOMETRY =================
    const float left_w = 222.0f;
    const float right_w = std::clamp(std::floor(width * 0.38f), 426.0f, 490.0f);
    const float mid_x0 = left_w;
    const float mid_x1 = std::max(mid_x0 + 300.0f, width - right_w);
    pane_left_w_ = left_w;
    pane_mid_x1_ = mid_x1;

    // ================= 2A. LEFT NAVIGATION SIDEBAR =================
    rt->FillRectangle(D2D1::RectF(0, hdr_h + 1.0f, left_w, height), br_sidebar.Get());
    rt->DrawLine(D2D1::Point2F(left_w, hdr_h), D2D1::Point2F(left_w, height), br_border.Get(), 1.0f);

    const D2D1_RECT_F sb_clip = D2D1::RectF(0, hdr_h + 4.0f, left_w - 1.0f, height - 4.0f);
    rt->PushAxisAlignedClip(sb_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    float ly = sb_clip.top + 8.0f - sidebar_scroll_y_;

    DrawTextClipped(rt, L"工作台分区", tf_small.Get(), D2D1::RectF(16, ly, left_w - 14, ly + 18), br_muted.Get());
    ly += 21.0f;

    struct ModeNav { WorkspaceMode m; const wchar_t* label; std::wstring badge; bool cyan_theme; };
    const ModeNav navs[3] = {
        {WorkspaceMode::DailyQueue, L"📋 日常托管流水线", Utf8ToWide(std::to_string(scheduled_stages) + "步"), false},
        {WorkspaceMode::Toolbox,    L"🧰 即点即用工具箱", Utf8ToWide(std::to_string(tool_catalog_.size()) + "项"), false},
        {WorkspaceMode::Companion,  L"🎮 手操开荒伴随",   L"HUD", true},
    };
    for (uint32_t mi = 0; mi < 3; ++mi) {
        D2D1_RECT_F r = D2D1::RectF(10, ly, left_w - 10, ly + 35.0f);
        ly += 39.0f;
        const int hidx = static_cast<int>(hits_.size());
        hits_.push_back(HitRegion{HitRegion::ModeTab, mi, 0, r.left,
                                  std::max(r.top, sb_clip.top), r.right, std::min(r.bottom, sb_clip.bottom)});
        const bool sel = (mode_ == navs[mi].m);
        D2D1_ROUNDED_RECT rr{r, 6.5f, 6.5f};
        if (sel) {
            rt->FillRoundedRectangle(rr, navs[mi].cyan_theme ? br_cyan_dim.Get() : br_amber_dim.Get());
            rt->DrawRoundedRectangle(rr, navs[mi].cyan_theme ? br_cyan.Get() : br_amber.Get(), 1.2f);
        } else if (hovered_hit_ == hidx) {
            rt->FillRoundedRectangle(rr, br_hover.Get());
        } else {
            rt->FillRoundedRectangle(rr, br_subtle_card.Get());
        }

        const float bdg_w = std::ceil(MeasureTextExtent(dw, tf_small.Get(), navs[mi].badge, 70.0f).width);
        if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DrawTextClipped(rt, navs[mi].label, tf_sec.Get(),
                        D2D1::RectF(r.left + 11.0f, r.top, r.right - 16.0f - bdg_w, r.bottom),
                        sel ? (navs[mi].cyan_theme ? br_cyan.Get() : br_amber.Get()) : br_txt.Get());
        if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

        if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DrawTextClipped(rt, navs[mi].badge, tf_small.Get(),
                        D2D1::RectF(r.right - 10.0f - bdg_w, r.top, r.right - 8.0f, r.bottom),
                        sel ? (navs[mi].cyan_theme ? br_cyan.Get() : br_amber.Get()) : br_muted.Get());
        if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }

    ly += 10.0f;

    if (mode_ == WorkspaceMode::DailyQueue) {
        DrawTextClipped(rt, L"终末地实战预设", tf_small.Get(), D2D1::RectF(16, ly, left_w - 14, ly + 18), br_muted.Get());
        ly += 21.0f;

        struct PresetInfo { const wchar_t* title; const wchar_t* tag; };
        const PresetInfo pinfo[3] = {
            {L"⚡ 极速菜单收菜", L"6项·零跑图"},
            {L"🏭 标准全套日常", L"14项+清体"},
            {L"📅 周一补货全清", L"17项+周常"},
        };
        for (uint32_t pi = 0; pi < 3; ++pi) {
            D2D1_RECT_F r = D2D1::RectF(10, ly, left_w - 10, ly + 31.0f);
            ly += 35.0f;
            const int hidx = static_cast<int>(hits_.size());
            hits_.push_back(HitRegion{HitRegion::SmartPresetBtn, pi, 0, r.left,
                                      std::max(r.top, sb_clip.top), r.right, std::min(r.bottom, sb_clip.bottom)});
            const bool sel = (active_preset_ == static_cast<int>(pi));
            if (sel || hovered_hit_ == hidx) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), sel ? br_active.Get() : br_hover.Get());
            }
            if (sel) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 3, r.top + 7, r.left + 6, r.bottom - 7), 1.5f, 1.5f),
                                         br_amber.Get());
            }

            const float tw = std::ceil(MeasureTextExtent(dw, tf_small.Get(), pinfo[pi].tag, 90.0f).width);
            if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, pinfo[pi].title, tf_sec.Get(),
                            D2D1::RectF(r.left + 11.0f, r.top, r.right - 14.0f - tw, r.bottom),
                            sel ? br_txt.Get() : br_sub.Get());
            if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

            if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, pinfo[pi].tag, tf_small.Get(),
                            D2D1::RectF(r.right - 8.0f - tw, r.top, r.right - 6.0f, r.bottom),
                            sel ? br_amber.Get() : br_muted.Get());
            if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }

        ly += 10.0f;
        DrawTextClipped(rt, L"日常环节筛选", tf_small.Get(), D2D1::RectF(16, ly, left_w - 14, ly + 18), br_muted.Get());
        ly += 21.0f;

        auto draw_dfilter = [&](int fidx, const wchar_t* flabel) {
            D2D1_RECT_F r = D2D1::RectF(10, ly, left_w - 10, ly + 29.0f);
            ly += 31.0f;
            const int hidx = static_cast<int>(hits_.size());
            hits_.push_back(HitRegion{HitRegion::DailyFilterBtn, static_cast<uint32_t>(fidx + 1), 0, r.left,
                                      std::max(r.top, sb_clip.top), r.right, std::min(r.bottom, sb_clip.bottom)});
            const bool sel = (daily_filter_ == fidx);
            if (sel || hovered_hit_ == hidx) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(r, 5.5f, 5.5f), sel ? br_active.Get() : br_hover.Get());
            }

            uint32_t on_c = 0, tot_c = 0;
            for (const auto& de : daily_catalog_) {
                if (fidx < 0 || static_cast<int>(de.cat) == fidx) {
                    ++tot_c;
                    if (de.task_idx < task_configs_.size() && task_configs_[de.task_idx].enabled) ++on_c;
                }
            }
            char bbuf[24]{};
            std::snprintf(bbuf, sizeof(bbuf), "%u/%u", on_c, tot_c);
            std::wstring wb = Utf8ToWide(bbuf);
            const float bw = std::ceil(MeasureTextExtent(dw, tf_mono.Get(), wb, 70.0f).width);

            if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, flabel, tf_sec.Get(),
                            D2D1::RectF(r.left + 11.0f, r.top, r.right - 14.0f - bw, r.bottom),
                            sel ? br_txt.Get() : br_sub.Get());
            if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

            if (tf_mono) tf_mono->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, wb, tf_mono.Get(),
                            D2D1::RectF(r.right - 8.0f - bw, r.top, r.right - 6.0f, r.bottom),
                            on_c > 0 ? br_amber.Get() : br_muted.Get());
            if (tf_mono) tf_mono->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        };

        draw_dfilter(-1, L"全部日常与周常");
        draw_dfilter(0,  L"地区建设与倒卖");
        draw_dfilter(1,  L"帝江号与社交");
        draw_dfilter(2,  L"农场与日常委派");
        draw_dfilter(3,  L"周常与领奖兜底");
    } else if (mode_ == WorkspaceMode::Toolbox) {
        DrawTextClipped(rt, L"即点工具分类", tf_small.Get(), D2D1::RectF(16, ly, left_w - 14, ly + 18), br_muted.Get());
        ly += 21.0f;

        auto draw_tfilter = [&](int fidx, const wchar_t* flabel) {
            D2D1_RECT_F r = D2D1::RectF(10, ly, left_w - 10, ly + 31.0f);
            ly += 34.0f;
            const int hidx = static_cast<int>(hits_.size());
            hits_.push_back(HitRegion{HitRegion::ToolFilterBtn, static_cast<uint32_t>(fidx + 1), 0, r.left,
                                      std::max(r.top, sb_clip.top), r.right, std::min(r.bottom, sb_clip.bottom)});
            const bool sel = (tool_filter_ == fidx);
            if (sel || hovered_hit_ == hidx) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), sel ? br_active.Get() : br_hover.Get());
            }
            if (sel) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 3, r.top + 7, r.left + 6, r.bottom - 7), 1.5f, 1.5f),
                                         br_amber.Get());
            }

            uint32_t cnt = 0;
            for (const auto& te : tool_catalog_) {
                if (fidx < 0 || static_cast<int>(te.cat) == fidx) ++cnt;
            }
            std::wstring wc = Utf8ToWide(std::to_string(cnt) + "项");
            const float bw = std::ceil(MeasureTextExtent(dw, tf_small.Get(), wc, 60.0f).width);

            if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, flabel, tf_sec.Get(),
                            D2D1::RectF(r.left + 11.0f, r.top, r.right - 14.0f - bw, r.bottom),
                            sel ? br_txt.Get() : br_sub.Get());
            if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

            if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, wc, tf_small.Get(),
                            D2D1::RectF(r.right - 8.0f - bw, r.top, r.right - 6.0f, r.bottom),
                            sel ? br_amber.Get() : br_muted.Get());
            if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        };

        draw_tfilter(-1, L"全部即点工具");
        draw_tfilter(0,  L"盘点·滑索·仓库");
        draw_tfilter(1,  L"锄地·跑商·制造");
        draw_tfilter(2,  L"首通·红点·社交");

        ly += 12.0f;
        D2D1_RECT_F note_rc = D2D1::RectF(10, ly, left_w - 10, ly + 82.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(note_rc, 6.5f, 6.5f), br_subtle_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(note_rc, 6.5f, 6.5f), br_border.Get(), 0.8f);
        DrawTextClipped(rt, L"设计说明：\n工具箱内均为低频或按需单次动作。点「单次执行」跑完自动停止，绝不混入或污染日常勾选队列。",
                        tf_hint_wrap.Get(),
                        D2D1::RectF(note_rc.left + 10, note_rc.top + 8, note_rc.right - 10, note_rc.bottom - 6),
                        br_muted.Get());
        ly += 90.0f;
    } else {
        // Companion Mode sidebar guide
        D2D1_RECT_F hk_rc = D2D1::RectF(10, ly, left_w - 10, ly + 150.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(hk_rc, 7.0f, 7.0f), br_subtle_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(hk_rc, 7.0f, 7.0f), br_border.Get(), 1.0f);
        DrawTextClipped(rt, L"开荒热键速查", tf_sec.Get(),
                        D2D1::RectF(hk_rc.left + 12, hk_rc.top + 10, hk_rc.right - 10, hk_rc.top + 28), br_cyan.Get());
        DrawTextClipped(rt,
                        L"F8  秒解当前电路拼图\nF9  浮空回收自动配重\nF10 紧急停止当前动作\n\n手搓推主线/探新图时独立开启，与离席日常挂机完全解耦。",
                        tf_hint_wrap.Get(),
                        D2D1::RectF(hk_rc.left + 12, hk_rc.top + 34, hk_rc.right - 10, hk_rc.bottom - 8),
                        br_sub.Get());
        ly += 160.0f;
    }

    const float sb_content_h = (ly + sidebar_scroll_y_) - sb_clip.top + 8.0f;
    max_sidebar_scroll_ = std::max(0.0f, sb_content_h - (sb_clip.bottom - sb_clip.top));
    sidebar_scroll_y_ = std::clamp(sidebar_scroll_y_, 0.0f, max_sidebar_scroll_);
    rt->PopAxisAlignedClip();

    // ================= 3. CENTER WORKSPACE COLUMN =================
    const float cx0 = mid_x0 + 12.0f;
    const float cx1 = mid_x1 - 12.0f;
    const float cw = cx1 - cx0;

    if (mode_ == WorkspaceMode::DailyQueue) {
        // ---- 3A. Band 1: Queue Lifecycle Hooks Bar (Pre / Post Hooks) ----
        const D2D1_RECT_F hook_bar = D2D1::RectF(cx0, hdr_h + 10.0f, cx1, hdr_h + 46.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(hook_bar, 7.0f, 7.0f), br_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(hook_bar, 7.0f, 7.0f), br_border.Get(), 1.0f);

        if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DrawTextClipped(rt, L"启停钩子", tf_small.Get(),
                        D2D1::RectF(hook_bar.left + 12.0f, hook_bar.top, hook_bar.left + 68.0f, hook_bar.bottom),
                        br_muted.Get());

        float hx = hook_bar.left + 72.0f;
        auto draw_hook_pill = [&](const std::wstring& txt, bool enabled, HitRegion::Kind toggle_k) {
            const float pw = std::ceil(MeasureTextExtent(dw, tf_small.Get(), txt, 200.0f).width) + 20.0f;
            D2D1_RECT_F pr = D2D1::RectF(hx, hook_bar.top + 5.5f, hx + pw, hook_bar.bottom - 5.5f);
            hx = pr.right + 8.0f;
            const int hidx = static_cast<int>(hits_.size());
            hits_.push_back(HitRegion{toggle_k, 0, 0, pr.left, pr.top, pr.right, pr.bottom});

            rt->FillRoundedRectangle(D2D1::RoundedRect(pr, 5.0f, 5.0f),
                                     enabled ? br_amber_dim.Get() : ((hovered_hit_ == hidx) ? br_hover.Get() : br_subtle_card.Get()));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(pr, 5.0f, 5.0f),
                                     enabled ? br_amber.Get() : br_border.Get(), 1.0f);
            if (tf_small) tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            DrawTextClipped(rt, txt, tf_small.Get(), pr, enabled ? br_amber.Get() : br_sub.Get());
            if (tf_small) tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        };

        draw_hook_pill(pre_switch_account_ ? L"🔑 跑前切号: 已启用 ⚙" : L"🔑 跑前切号: 关", pre_switch_account_, HitRegion::PreHookSwitchBtn);
        draw_hook_pill(post_close_game_ ? L"❌ 跑完关游: 已启用 ⚙" : L"❌ 跑完关游: 关", post_close_game_, HitRegion::PostHookCloseBtn);

        std::wstring stage_sum = Utf8ToWide("有序排入 " + std::to_string(scheduled_stages) + " 步");
        const float ssw = std::ceil(MeasureTextExtent(dw, tf_small.Get(), stage_sum, 140.0f).width);
        if (hook_bar.right - 12.0f - ssw > hx + 4.0f) {
            DrawTextClipped(rt, stage_sum, tf_small.Get(),
                            D2D1::RectF(hook_bar.right - 12.0f - ssw, hook_bar.top, hook_bar.right - 10.0f, hook_bar.bottom),
                            br_amber.Get());
        }
        if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

        // ---- 3B. Band 2: Mutually-Exclusive Sanity Strategy 4-Pick-1 Card ----
        const D2D1_RECT_F san_card = D2D1::RectF(cx0, hdr_h + 52.0f, cx1, hdr_h + 122.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(san_card, 7.5f, 7.5f), br_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(san_card, 7.5f, 7.5f), br_border.Get(), 1.0f);

        const std::wstring san_hint = L"点击槽位右侧配参";
        const float sh_w = std::ceil(MeasureTextExtent(dw, tf_small.Get(), san_hint, 140.0f).width);
        DrawTextClipped(rt, san_hint, tf_small.Get(),
                        D2D1::RectF(san_card.right - 12.0f - sh_w, san_card.top + 7.0f, san_card.right - 10.0f, san_card.top + 25.0f),
                        br_muted.Get());
        DrawTextClipped(rt, L"今日理智去向 · 四选一互斥槽（防多任务抢体力）", tf_sec.Get(),
                        D2D1::RectF(san_card.left + 12.0f, san_card.top + 6.0f, san_card.right - 18.0f - sh_w, san_card.top + 25.0f),
                        br_txt.Get());

        const wchar_t* san_labels[5] = {
            L"🚫 不刷理智",
            L"⚔️ 协议空间",
            L"🌱 培养干员",
            L"🎱 基质刷取",
            L"💾 萃取理智",
        };
        const float sgap = 5.0f;
        const float sp_w = ((san_card.right - san_card.left) - 20.0f - sgap * 4.0f) / 5.0f;
        if (tf_tag_bold) {
            tf_tag_bold->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_tag_bold->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        for (uint32_t si = 0; si < 5; ++si) {
            const float sx0 = san_card.left + 10.0f + si * (sp_w + sgap);
            D2D1_RECT_F sr = D2D1::RectF(sx0, san_card.top + 31.0f, sx0 + sp_w, san_card.bottom - 8.0f);
            const int hidx = static_cast<int>(hits_.size());
            hits_.push_back(HitRegion{HitRegion::SanitySlotBtn, si, 0, sr.left, sr.top, sr.right, sr.bottom});

            const bool sel = (sanity_slot_ == static_cast<int>(si));
            D2D1_ROUNDED_RECT srr{sr, 5.5f, 5.5f};
            if (sel) {
                rt->FillRoundedRectangle(srr, si == 0 ? br_active.Get() : br_amber.Get());
                if (si == 0) rt->DrawRoundedRectangle(srr, br_border_hi.Get(), 1.0f);
            } else {
                rt->FillRoundedRectangle(srr, (hovered_hit_ == hidx) ? br_hover.Get() : br_subtle_card.Get());
                rt->DrawRoundedRectangle(srr, br_border.Get(), 0.9f);
            }
            DrawTextClipped(rt, san_labels[si], tf_tag_bold.Get(), sr,
                            sel ? (si == 0 ? br_txt.Get() : br_dark.Get()) : br_sub.Get());
        }
        if (tf_tag_bold) {
            tf_tag_bold->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            tf_tag_bold->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }

        // ---- 3C. Band 3: Pure Daily & Weekly Queue Cards ----
        const D2D1_RECT_F list_clip = D2D1::RectF(cx0, hdr_h + 129.0f, cx1 + 2.0f, height - 12.0f);
        const float row_h = 56.0f;
        const float row_gap = 6.0f;
        const float content_h = static_cast<float>(visible_daily_.size()) * (row_h + row_gap);
        max_center_scroll_ = std::max(0.0f, content_h - (list_clip.bottom - list_clip.top));
        center_scroll_y_ = std::clamp(center_scroll_y_, 0.0f, max_center_scroll_);
        center_scroll_target_ = std::clamp(center_scroll_target_, 0.0f, max_center_scroll_);

        rt->PushAxisAlignedClip(list_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float ty = list_clip.top - center_scroll_y_;

        for (const auto& de : visible_daily_) {
            const uint32_t tidx = de.task_idx;
            if (tidx >= tasks.size()) continue;
            const D2D1_RECT_F row_rc = D2D1::RectF(list_clip.left, ty, cx1 - 6.0f, ty + row_h);
            ty += row_h + row_gap;
            if (row_rc.bottom < list_clip.top || row_rc.top > list_clip.bottom) continue;

            const auto& t = tasks[tidx];
            const bool is_sel = (selected_task_idx_ == tidx);
            const bool is_on = task_configs_[tidx].enabled;

            const D2D1_RECT_F sw_rc = D2D1::RectF(row_rc.left + 12.0f, row_rc.top + 18.0f, row_rc.left + 48.0f, row_rc.top + 38.0f);
            const float vis_y0 = std::max(row_rc.top, list_clip.top);
            const float vis_y1 = std::min(row_rc.bottom, list_clip.bottom);
            if (vis_y1 > vis_y0 + 4.0f) {
                hits_.push_back(HitRegion{HitRegion::TaskRow, tidx, 0, row_rc.left, vis_y0, row_rc.right, vis_y1});
                if (sw_rc.bottom > list_clip.top && sw_rc.top < list_clip.bottom) {
                    hits_.push_back(HitRegion{HitRegion::TaskToggle, tidx, 0,
                                              sw_rc.left - 4.0f, std::max(sw_rc.top - 4.0f, list_clip.top),
                                              sw_rc.right + 4.0f, std::min(sw_rc.bottom + 4.0f, list_clip.bottom)});
                }
            }

            D2D1_ROUNDED_RECT rcard{row_rc, 8.0f, 8.0f};
            rt->FillRoundedRectangle(rcard, is_sel ? br_active.Get() : br_card.Get());
            rt->DrawRoundedRectangle(rcard, is_sel ? br_amber.Get() : br_border.Get(), is_sel ? 1.3f : 1.0f);

            const float anim = toggle_anim_[tidx];
            ComPtr<ID2D1SolidColorBrush> br_sw;
            rt->CreateSolidColorBrush(D2D1::ColorF(
                0.16f + anim * (0.96f - 0.16f),
                0.20f + anim * (0.71f - 0.20f),
                0.27f + anim * (0.22f - 0.27f), 1.0f), &br_sw);
            rt->FillRoundedRectangle(D2D1::RoundedRect(sw_rc, 10.0f, 10.0f), br_sw.Get());
            const float knob_x = sw_rc.left + 10.0f + anim * 16.0f;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knob_x, sw_rc.top + 10.0f), 7.0f, 7.0f),
                            is_on ? br_dark.Get() : br_txt.Get());

            // Right parameter count badge
            std::wstring opt_badge = t.opt_count > 0
                ? Utf8ToWide("参数 " + std::to_string(t.opt_count) + " 项")
                : L"免配置";
            const float bdg_w = std::ceil(MeasureTextExtent(dw, tf_small.Get(), opt_badge, 110.0f).width) + 14.0f;
            const D2D1_RECT_F bdg_rc = D2D1::RectF(row_rc.right - 12.0f - bdg_w, row_rc.top + 8.0f,
                                                   row_rc.right - 12.0f, row_rc.top + 26.0f);
            if (t.opt_count > 0) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(bdg_rc, 4.5f, 4.5f), is_sel ? br_amber_dim.Get() : br_subtle_card.Get());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(bdg_rc, 4.5f, 4.5f), is_sel ? br_amber.Get() : br_border.Get(), 0.8f);
            }
            if (tf_small) {
                tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, opt_badge, tf_small.Get(), bdg_rc,
                                t.opt_count > 0 ? (is_sel ? br_amber.Get() : br_sub.Get()) : br_muted.Get());
                tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }

            std::wstring wlabel = Utf8ToWide(CleanRichText(pak_.Str(t.label_s), true));
            const float title_w = std::ceil(MeasureTextExtent(dw, tf_item.Get(), wlabel, 300.0f).width);
            const float title_x1 = std::min(row_rc.left + 60.0f + title_w + 4.0f, bdg_rc.left - 10.0f);
            DrawTextClipped(rt, wlabel, tf_item.Get(),
                            D2D1::RectF(row_rc.left + 60.0f, row_rc.top + 7.5f, title_x1, row_rc.top + 28.0f),
                            is_on ? br_txt.Get() : br_sub.Get());

            // Optional special frequency/role pill (e.g. 周刷新 / 队尾兜底·含补活跃)
            if (de.special_tag) {
                std::wstring stag(de.special_tag);
                const float st_w = std::ceil(MeasureTextExtent(dw, tf_small.Get(), stag, 150.0f).width) + 12.0f;
                if (title_x1 + 6.0f + st_w < bdg_rc.left - 6.0f) {
                    D2D1_RECT_F strc = D2D1::RectF(title_x1 + 6.0f, row_rc.top + 8.5f, title_x1 + 6.0f + st_w, row_rc.top + 25.5f);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(strc, 4.0f, 4.0f),
                                             de.tag_is_green ? br_green_dim.Get() : br_cyan_dim.Get());
                    if (tf_small) {
                        tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        DrawTextClipped(rt, stag, tf_small.Get(), strc,
                                        de.tag_is_green ? br_green.Get() : br_cyan.Get());
                        tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                    }
                }
            }

            std::string clean_desc = CleanRichText(pak_.Str(t.desc_s), true);
            if (clean_desc.empty()) {
                if (pak_.Str(t.name_s) == "AutoSell") {
                    clean_desc = "对比本服与好友报价，自动择高价抛售囤积的弹性需求物资换取调度券。";
                } else {
                    clean_desc = "按终末地日常动线自动完成该环节 · 点击右侧配置细项";
                }
            }
            DrawTextClipped(rt, Utf8ToWide(clean_desc), tf_desc.Get(),
                            D2D1::RectF(row_rc.left + 60.0f, row_rc.top + 31.0f, row_rc.right - 12.0f, row_rc.top + 49.0f),
                            br_muted.Get());
        }
        rt->PopAxisAlignedClip();

        if (max_center_scroll_ > 1.0f) {
            const float track_h = list_clip.bottom - list_clip.top;
            const float thumb_h = std::max(28.0f, track_h * (track_h / content_h));
            const float thumb_y = list_clip.top + (center_scroll_y_ / max_center_scroll_) * (track_h - thumb_h);
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx1 - 2.0f, thumb_y, cx1 + 1.5f, thumb_y + thumb_h), 2.0f, 2.0f),
                br_border.Get());
        }
    } else if (mode_ == WorkspaceMode::Toolbox) {
        // ---- MODE 2: ONE-SHOT ACTION TOOLBOX ----
        std::wstring tb_hdr = Utf8ToWide("即点即用工具箱  ·  当前分类 " + std::to_string(visible_tools_.size()) +
                                         " 项（点卡片右侧配参，点按钮单独执行一次即停）");
        DrawTextClipped(rt, tb_hdr, tf_sec.Get(),
                        D2D1::RectF(cx0 + 2.0f, hdr_h + 13.0f, cx1, hdr_h + 34.0f), br_sub.Get());

        const D2D1_RECT_F list_clip = D2D1::RectF(cx0, hdr_h + 38.0f, cx1 + 2.0f, height - 12.0f);
        const float row_h = 58.0f;
        const float row_gap = 6.0f;
        const float content_h = static_cast<float>(visible_tools_.size()) * (row_h + row_gap);
        max_center_scroll_ = std::max(0.0f, content_h - (list_clip.bottom - list_clip.top));
        center_scroll_y_ = std::clamp(center_scroll_y_, 0.0f, max_center_scroll_);
        center_scroll_target_ = std::clamp(center_scroll_target_, 0.0f, max_center_scroll_);

        rt->PushAxisAlignedClip(list_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float ty = list_clip.top - center_scroll_y_;

        for (const auto& te : visible_tools_) {
            const uint32_t tidx = te.task_idx;
            if (tidx >= tasks.size()) continue;
            const D2D1_RECT_F row_rc = D2D1::RectF(list_clip.left, ty, cx1 - 6.0f, ty + row_h);
            ty += row_h + row_gap;
            if (row_rc.bottom < list_clip.top || row_rc.top > list_clip.bottom) continue;

            const auto& t = tasks[tidx];
            const bool is_sel = (selected_task_idx_ == tidx);

            const D2D1_RECT_F run_btn = D2D1::RectF(row_rc.right - 104.0f, row_rc.top + 13.0f,
                                                    row_rc.right - 12.0f, row_rc.bottom - 13.0f);
            const float vis_y0 = std::max(row_rc.top, list_clip.top);
            const float vis_y1 = std::min(row_rc.bottom, list_clip.bottom);
            int run_hidx = -1;
            if (vis_y1 > vis_y0 + 4.0f) {
                hits_.push_back(HitRegion{HitRegion::TaskRow, tidx, 0, row_rc.left, vis_y0, row_rc.right, vis_y1});
                if (run_btn.bottom > list_clip.top && run_btn.top < list_clip.bottom) {
                    run_hidx = static_cast<int>(hits_.size());
                    hits_.push_back(HitRegion{HitRegion::RunToolOnceBtn, tidx, te.opens_zipline_dlg ? 1u : 0u,
                                              run_btn.left, std::max(run_btn.top, list_clip.top),
                                              run_btn.right, std::min(run_btn.bottom, list_clip.bottom)});
                }
            }

            D2D1_ROUNDED_RECT rcard{row_rc, 8.0f, 8.0f};
            rt->FillRoundedRectangle(rcard, is_sel ? br_active.Get() : br_card.Get());
            rt->DrawRoundedRectangle(rcard, is_sel ? br_amber.Get() : br_border.Get(), is_sel ? 1.3f : 1.0f);

            // Left category tag chip
            std::wstring wcat(te.badge);
            D2D1_RECT_F cat_rc = D2D1::RectF(row_rc.left + 12.0f, row_rc.top + 17.0f, row_rc.left + 72.0f, row_rc.top + 39.0f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(cat_rc, 5.0f, 5.0f),
                                     te.cat == ToolCat::InspectAndMap ? br_cyan_dim.Get() : br_amber_dim.Get());
            if (tf_tag_bold) {
                tf_tag_bold->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                tf_tag_bold->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, wcat, tf_tag_bold.Get(), cat_rc,
                                te.cat == ToolCat::InspectAndMap ? br_cyan.Get() : br_amber.Get());
                tf_tag_bold->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                tf_tag_bold->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }

            // Right one-click trigger button
            const bool btn_hot = (hovered_hit_ == run_hidx);
            rt->FillRoundedRectangle(D2D1::RoundedRect(run_btn, 6.0f, 6.0f),
                                     (btn_hot || te.opens_zipline_dlg) ? br_amber.Get() : br_subtle_card.Get());
            if (!btn_hot && !te.opens_zipline_dlg) {
                rt->DrawRoundedRectangle(D2D1::RoundedRect(run_btn, 6.0f, 6.0f), br_amber.Get(), 1.0f);
            }
            const wchar_t* btn_lbl = te.opens_zipline_dlg ? L"⇄ 同步面板" : L"▶ 单次执行";
            if (tf_sec) {
                tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, btn_lbl, tf_sec.Get(), run_btn,
                                (btn_hot || te.opens_zipline_dlg) ? br_dark.Get() : br_amber.Get());
                tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }

            std::wstring wlabel = Utf8ToWide(CleanRichText(pak_.Str(t.label_s), true));
            DrawTextClipped(rt, wlabel, tf_item.Get(),
                            D2D1::RectF(cat_rc.right + 12.0f, row_rc.top + 8.0f, run_btn.left - 12.0f, row_rc.top + 29.0f),
                            br_txt.Get());

            std::string clean_desc = CleanRichText(pak_.Str(t.desc_s), true);
            if (clean_desc.empty()) {
                clean_desc = t.opt_count > 0
                    ? ("含 " + std::to_string(t.opt_count) + " 项参数可调 · 点击右侧配置后单次执行")
                    : "即点即发单次工具 · 执行完毕自动停止";
            }
            DrawTextClipped(rt, Utf8ToWide(clean_desc), tf_desc.Get(),
                            D2D1::RectF(cat_rc.right + 12.0f, row_rc.top + 32.0f, run_btn.left - 12.0f, row_rc.top + 50.0f),
                            br_muted.Get());
        }
        rt->PopAxisAlignedClip();

        if (max_center_scroll_ > 1.0f) {
            const float track_h = list_clip.bottom - list_clip.top;
            const float thumb_h = std::max(28.0f, track_h * (track_h / content_h));
            const float thumb_y = list_clip.top + (center_scroll_y_ / max_center_scroll_) * (track_h - thumb_h);
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx1 - 2.0f, thumb_y, cx1 + 1.5f, thumb_y + thumb_h), 2.0f, 2.0f),
                br_border.Get());
        }
    } else {
        // ---- MODE 3: HAND-PLAY COMPANION ASSIST & INSTANT MINIGAME SOLVERS ----
        const D2D1_RECT_F comp_clip = D2D1::RectF(cx0, hdr_h + 10.0f, cx1 + 2.0f, height - 10.0f);
        const float comp_natural_h = 142.0f + 14.0f + 24.0f + 132.0f + 16.0f + 24.0f +
                                     static_cast<float>(companion_helpers_.size()) * 56.0f + 8.0f;
        max_center_scroll_ = std::max(0.0f, comp_natural_h - (comp_clip.bottom - comp_clip.top));
        center_scroll_y_ = std::clamp(center_scroll_y_, 0.0f, max_center_scroll_);
        center_scroll_target_ = std::clamp(center_scroll_target_, 0.0f, max_center_scroll_);

        rt->PushAxisAlignedClip(comp_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float cy = comp_clip.top + 4.0f - center_scroll_y_;

        // Hero Card: RealTime Companion Daemon
        D2D1_RECT_F hero_rc = D2D1::RectF(cx0, cy, cx1, cy + 142.0f);
        const bool rt_sel = (selected_task_idx_ == idx_realtime_);
        const bool comp_active = runner_.IsRunning() && (runner_.ActiveLaunchKind() == RunLaunchKind::CompanionAssist);

        if (idx_realtime_ != UINT32_MAX && hero_rc.bottom > comp_clip.top && hero_rc.top < comp_clip.bottom) {
            hits_.push_back(HitRegion{HitRegion::TaskRow, idx_realtime_, 0,
                                      hero_rc.left, std::max(hero_rc.top, comp_clip.top),
                                      hero_rc.right, std::min(hero_rc.bottom, comp_clip.bottom)});
        }
        rt->FillRoundedRectangle(D2D1::RoundedRect(hero_rc, 9.0f, 9.0f), rt_sel ? br_active.Get() : br_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(hero_rc, 9.0f, 9.0f),
                                 comp_active ? br_cyan.Get() : (rt_sel ? br_amber.Get() : br_border.Get()), 1.3f);

        DrawTextClipped(rt, L"🤖 实时开荒伴随守护（手搓探图专用 · 与日常挂机独立互斥）", tf_item.Get(),
                        D2D1::RectF(hero_rc.left + 16.0f, hero_rc.top + 12.0f, hero_rc.right - 16.0f, hero_rc.top + 34.0f),
                        br_txt.Get());

        DrawTextClipped(rt,
                        L"开启后常驻后台识别游戏画面：遇到掉落物与采集点自动按 F 拾取、自动跳过/加速剧情对话、自动点击“老普之手”白色引导光标、拍驮兽并辅助释放连携与闪避。",
                        tf_desc_wrap.Get(),
                        D2D1::RectF(hero_rc.left + 16.0f, hero_rc.top + 38.0f, hero_rc.right - 16.0f, hero_rc.top + 88.0f),
                        br_sub.Get());

        D2D1_RECT_F cbtn1 = D2D1::RectF(hero_rc.left + 16.0f, hero_rc.bottom - 44.0f, hero_rc.left + 188.0f, hero_rc.bottom - 12.0f);
        D2D1_RECT_F cbtn2 = D2D1::RectF(cbtn1.right + 8.0f, cbtn1.top, cbtn1.right + 152.0f, cbtn1.bottom);
        hits_.push_back(HitRegion{HitRegion::CompanionStartStopBtn, 0, 0, cbtn1.left, cbtn1.top, cbtn1.right, cbtn1.bottom});
        const int ch2 = static_cast<int>(hits_.size());
        hits_.push_back(HitRegion{HitRegion::HudBtn, 0, 0, cbtn2.left, cbtn2.top, cbtn2.right, cbtn2.bottom});

        rt->FillRoundedRectangle(D2D1::RoundedRect(cbtn1, 6.0f, 6.0f), comp_active ? br_red.Get() : br_cyan.Get());
        rt->FillRoundedRectangle(D2D1::RoundedRect(cbtn2, 6.0f, 6.0f),
                                 hud_.IsVisible() ? br_amber_dim.Get() : ((hovered_hit_ == ch2) ? br_hover.Get() : br_subtle_card.Get()));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(cbtn2, 6.0f, 6.0f),
                                 hud_.IsVisible() ? br_amber.Get() : br_border.Get(), 1.0f);

        if (tf_sec) {
            tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, comp_active ? L"■ 停止伴随守护 (F10)" : L"▶ 开启实时开荒伴随", tf_sec.Get(), cbtn1, br_dark.Get());
            DrawTextClipped(rt, hud_.IsVisible() ? L"◉ 穿透 HUD 已开" : L"◎ 显示穿透 HUD",
                            tf_sec.Get(), cbtn2, hud_.IsVisible() ? br_amber.Get() : br_txt.Get());
            tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }

        const std::wstring comp_hint = L"右侧细调 12 项开关 →";
        const float ch_w = std::ceil(MeasureTextExtent(dw, tf_small.Get(), comp_hint, 180.0f).width);
        if (hero_rc.right - 14.0f - ch_w > cbtn2.right + 10.0f) {
            if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, comp_hint, tf_small.Get(),
                            D2D1::RectF(hero_rc.right - 14.0f - ch_w, cbtn1.top, hero_rc.right - 12.0f, cbtn1.bottom),
                            br_amber.Get());
            if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }

        cy = hero_rc.bottom + 14.0f;

        // Side-by-side Instant Minigame Solvers (Puzzle F8 + AeroSalvage F9)
        DrawTextClipped(rt, L"开荒机关与小游戏当场秒解", tf_sec.Get(),
                        D2D1::RectF(cx0 + 2.0f, cy, cx1, cy + 20.0f), br_sub.Get());
        cy += 24.0f;

        const float mg_gap = 10.0f;
        const float mg_w = (cw - mg_gap) * 0.5f;
        const float mg_h = 132.0f;

        auto draw_minigame_card = [&](float x0, uint32_t tidx, const wchar_t* title, const wchar_t* hotkey,
                                      const wchar_t* desc, const wchar_t* btn_txt, HitRegion::Kind btn_kind) {
            D2D1_RECT_F mrc = D2D1::RectF(x0, cy, x0 + mg_w, cy + mg_h);
            const bool sel = (selected_task_idx_ == tidx);
            if (tidx != UINT32_MAX && mrc.bottom > comp_clip.top && mrc.top < comp_clip.bottom) {
                hits_.push_back(HitRegion{HitRegion::TaskRow, tidx, 0,
                                          mrc.left, std::max(mrc.top, comp_clip.top),
                                          mrc.right, std::min(mrc.bottom, comp_clip.bottom)});
            }
            rt->FillRoundedRectangle(D2D1::RoundedRect(mrc, 8.0f, 8.0f), sel ? br_active.Get() : br_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(mrc, 8.0f, 8.0f), sel ? br_amber.Get() : br_border.Get(), 1.0f);

            D2D1_RECT_F hk_pill = D2D1::RectF(mrc.right - 46.0f, mrc.top + 11.0f, mrc.right - 12.0f, mrc.top + 29.0f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(hk_pill, 4.0f, 4.0f), br_cyan_dim.Get());
            if (tf_mono) {
                tf_mono->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                tf_mono->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, hotkey, tf_mono.Get(), hk_pill, br_cyan.Get());
                tf_mono->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                tf_mono->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }

            DrawTextClipped(rt, title, tf_item.Get(),
                            D2D1::RectF(mrc.left + 14.0f, mrc.top + 10.0f, hk_pill.left - 8.0f, mrc.top + 31.0f),
                            br_txt.Get());
            DrawTextClipped(rt, desc, tf_hint_wrap.Get(),
                            D2D1::RectF(mrc.left + 14.0f, mrc.top + 36.0f, mrc.right - 14.0f, mrc.bottom - 44.0f),
                            br_sub.Get());

            D2D1_RECT_F brc = D2D1::RectF(mrc.left + 14.0f, mrc.bottom - 38.0f, mrc.right - 14.0f, mrc.bottom - 10.0f);
            int bh = -1;
            if (brc.bottom > comp_clip.top && brc.top < comp_clip.bottom) {
                bh = static_cast<int>(hits_.size());
                hits_.push_back(HitRegion{btn_kind, tidx, 0,
                                          brc.left, std::max(brc.top, comp_clip.top),
                                          brc.right, std::min(brc.bottom, comp_clip.bottom)});
            }
            rt->FillRoundedRectangle(D2D1::RoundedRect(brc, 5.5f, 5.5f),
                                     (hovered_hit_ == bh) ? br_amber.Get() : br_amber_dim.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(brc, 5.5f, 5.5f), br_amber.Get(), 1.0f);
            if (tf_sec) {
                tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, btn_txt, tf_sec.Get(), brc, (hovered_hit_ == bh) ? br_dark.Get() : br_amber.Get());
                tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }
        };

        draw_minigame_card(cx0, idx_puzzle_, L"🧩 源石电路拼图", L"F8",
                           L"内置 18µs C++20 对称投影回溯求解核，在拼图界面点击当场自动摆放通关。",
                           L"▶ 立即秒解拼图 (F8)", HitRegion::CompanionPuzzleBtn);
        draw_minigame_card(cx0 + mg_w + mg_gap, idx_aero_, L"🎈 浮空回收气球", L"F9",
                           L"在浮空回收界面内触发，自动计算配重放置全部气球并维持平衡过关。",
                           L"▶ 立即浮空回收 (F9)", HitRegion::CompanionAeroBtn);

        cy += mg_h + 16.0f;

        // Quick Exploration Helpers (AutoMission / Detector / SwitchTeam)
        DrawTextClipped(rt, L"跑图探索随手工具", tf_sec.Get(),
                        D2D1::RectF(cx0 + 2.0f, cy, cx1, cy + 20.0f), br_sub.Get());
        cy += 24.0f;

        for (uint32_t hidx_task : companion_helpers_) {
            if (hidx_task >= tasks.size()) continue;
            const auto& ht = tasks[hidx_task];
            D2D1_RECT_F hrc = D2D1::RectF(cx0, cy, cx1, cy + 50.0f);
            cy += 56.0f;
            if (hrc.bottom < comp_clip.top || hrc.top > comp_clip.bottom) continue;

            const bool sel = (selected_task_idx_ == hidx_task);
            D2D1_RECT_F rbtn = D2D1::RectF(hrc.right - 98.0f, hrc.top + 10.0f, hrc.right - 12.0f, hrc.bottom - 10.0f);
            hits_.push_back(HitRegion{HitRegion::TaskRow, hidx_task, 0,
                                      hrc.left, std::max(hrc.top, comp_clip.top),
                                      hrc.right, std::min(hrc.bottom, comp_clip.bottom)});
            int rbh = -1;
            if (rbtn.bottom > comp_clip.top && rbtn.top < comp_clip.bottom) {
                rbh = static_cast<int>(hits_.size());
                hits_.push_back(HitRegion{HitRegion::RunToolOnceBtn, hidx_task, 0,
                                          rbtn.left, std::max(rbtn.top, comp_clip.top),
                                          rbtn.right, std::min(rbtn.bottom, comp_clip.bottom)});
            }

            rt->FillRoundedRectangle(D2D1::RoundedRect(hrc, 7.5f, 7.5f), sel ? br_active.Get() : br_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(hrc, 7.5f, 7.5f), sel ? br_amber.Get() : br_border.Get(), 1.0f);

            rt->FillRoundedRectangle(D2D1::RoundedRect(rbtn, 5.5f, 5.5f),
                                     (hovered_hit_ == rbh) ? br_amber.Get() : br_subtle_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rbtn, 5.5f, 5.5f), br_amber.Get(), 0.9f);
            if (tf_sec) {
                tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, L"▶ 单次执行", tf_sec.Get(), rbtn,
                                (hovered_hit_ == rbh) ? br_dark.Get() : br_amber.Get());
                tf_sec->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }

            std::wstring wlbl = Utf8ToWide(CleanRichText(pak_.Str(ht.label_s), true));
            DrawTextClipped(rt, wlbl, tf_item.Get(),
                            D2D1::RectF(hrc.left + 14.0f, hrc.top + 6.0f, rbtn.left - 12.0f, hrc.top + 26.0f), br_txt.Get());
            std::string hdesc = CleanRichText(pak_.Str(ht.desc_s), true);
            if (hdesc.empty()) hdesc = "快速切换当前探索编队配置";
            DrawTextClipped(rt, Utf8ToWide(hdesc), tf_desc.Get(),
                            D2D1::RectF(hrc.left + 14.0f, hrc.top + 27.0f, rbtn.left - 12.0f, hrc.bottom - 5.0f), br_muted.Get());
        }
        rt->PopAxisAlignedClip();
    }

    // ================= 4. RIGHT COLUMN: INSPECTOR + TELEMETRY + WRAPPED LOGS =================
    const float rx0 = mid_x1;
    rt->FillRectangle(D2D1::RectF(rx0, hdr_h + 1.0f, width, height), br_sidebar.Get());
    rt->DrawLine(D2D1::Point2F(rx0, hdr_h), D2D1::Point2F(rx0, height), br_border.Get(), 1.0f);

    const float r_pad_l = rx0 + 14.0f;
    const float r_pad_r = width - 14.0f;
    const float r_inner_w = r_pad_r - r_pad_l;

    const float log_h = std::clamp(height * 0.19f, 116.0f, 148.0f);
    const D2D1_RECT_F log_rc = D2D1::RectF(r_pad_l, height - 12.0f - log_h, r_pad_r, height - 12.0f);
    log_box_rc_[0] = log_rc.left; log_box_rc_[1] = log_rc.top;
    log_box_rc_[2] = log_rc.right; log_box_rc_[3] = log_rc.bottom;

    const float tele_h = 52.0f;
    const float tele_y0 = log_rc.top - 8.0f - tele_h;

    float ry = hdr_h + 12.0f;
    if (selected_task_idx_ < tasks.size()) {
        const auto& st = tasks[selected_task_idx_];

        // Context role badge on right (日常环节配置 / 理智策略配置 / 即点工具配置 / 开荒伴随配置 / 启停钩子配置)
        std::wstring ctx_bdg(InspectorContextBadge(selected_task_idx_));
        const float cb_w = std::ceil(MeasureTextExtent(dw, tf_small.Get(), ctx_bdg, 140.0f).width) + 14.0f;
        D2D1_RECT_F cb_rc = D2D1::RectF(r_pad_r - cb_w, ry, r_pad_r, ry + 20.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(cb_rc, 4.5f, 4.5f), br_amber_dim.Get());
        if (tf_small) {
            tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, ctx_bdg, tf_small.Get(), cb_rc, br_amber.Get());
            tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }

        std::wstring insp_title = Utf8ToWide(CleanRichText(pak_.Str(st.label_s), true));
        DrawTextClipped(rt, insp_title, tf_item.Get(),
                        D2D1::RectF(r_pad_l, ry - 1.0f, cb_rc.left - 8.0f, ry + 21.0f), br_txt.Get());
        ry += 25.0f;

        std::string full_task_desc = CleanRichText(pak_.Str(st.desc_s), false);
        if (!full_task_desc.empty()) {
            std::wstring wfull = Utf8ToWide(full_task_desc);
            const auto d_ext = MeasureTextExtent(dw, tf_desc_wrap.Get(), wfull, r_inner_w - 22.0f, 240.0f);
            const float dbox_h = std::clamp(std::ceil(d_ext.height) + 14.0f, 30.0f, 90.0f);
            D2D1_RECT_F desc_box = D2D1::RectF(r_pad_l, ry, r_pad_r, ry + dbox_h);
            rt->FillRoundedRectangle(D2D1::RoundedRect(desc_box, 7.0f, 7.0f), br_subtle_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(desc_box, 7.0f, 7.0f), br_border.Get(), 1.0f);
            DrawTextClipped(rt, wfull, tf_desc_wrap.Get(),
                            D2D1::RectF(desc_box.left + 11.0f, desc_box.top + 6.0f, desc_box.right - 11.0f, desc_box.bottom - 6.0f),
                            br_sub.Get());
            ry = desc_box.bottom + 8.0f;
        }

        const D2D1_RECT_F opt_card = D2D1::RectF(r_pad_l, ry, r_pad_r, std::max(ry + 80.0f, tele_y0 - 10.0f));
        opt_box_rc_[0] = opt_card.left; opt_box_rc_[1] = opt_card.top;
        opt_box_rc_[2] = opt_card.right; opt_box_rc_[3] = opt_card.bottom;

        rt->FillRoundedRectangle(D2D1::RoundedRect(opt_card, 8.0f, 8.0f), br_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(opt_card, 8.0f, 8.0f), br_border.Get(), 1.0f);

        std::vector<ActiveOptRow> active_opts;
        CollectCascadingOptions(selected_task_idx_, active_opts);
        const auto all_opts = pak_.Options();

        const D2D1_RECT_F opt_clip = D2D1::RectF(opt_card.left + 2.0f, opt_card.top + 4.0f,
                                                 opt_card.right - 2.0f, opt_card.bottom - 4.0f);

        if (active_opts.empty()) {
            max_opt_scroll_ = 0.0f;
            opt_scroll_y_ = opt_scroll_target_ = 0.0f;
            const std::wstring no_opt = L"该条目无需额外参数，直接开启或点击单次执行即可按内置策略自动完成。";
            DrawTextClipped(rt, no_opt, tf_desc_wrap.Get(),
                            D2D1::RectF(opt_card.left + 14.0f, opt_card.top + 14.0f, opt_card.right - 14.0f, opt_card.bottom - 14.0f),
                            br_muted.Get());
        } else {
            struct OptLayoutItem {
                uint32_t opt_idx;
                int depth;
                OptionKind kind;
                bool stacked;
                std::wstring wlabel;
                std::wstring wval;
                std::wstring whint;
                float lbl_h;
                float hint_h;
                float block_h;
            };
            std::vector<OptLayoutItem> items;
            items.reserve(active_opts.size());

            float total_opt_h = 8.0f;
            for (const auto& arow : active_opts) {
                if (arow.opt_idx >= all_opts.size()) continue;
                const auto& o = all_opts[arow.opt_idx];
                OptLayoutItem it{};
                it.opt_idx = arow.opt_idx;
                it.depth = arow.depth;
                it.kind = static_cast<OptionKind>(o.type_kind);
                it.wlabel = Utf8ToWide(ResolveOptionLabel(o));
                it.wval = Utf8ToWide(FormatOptionValueText(selected_task_idx_, arow.opt_idx));
                it.whint = Utf8ToWide(ResolveOptionHint(o));

                const float indent = arow.depth * 14.0f;
                const float row_avail_w = (opt_card.right - opt_card.left) - 28.0f - indent;

                if (it.kind == OptionKind::Switch) {
                    const float lbl_max_w = std::max(80.0f, row_avail_w - 86.0f);
                    const auto lext = MeasureTextExtent(dw, tf_lbl_wrap.Get(), it.wlabel, lbl_max_w, 120.0f);
                    it.lbl_h = std::max(22.0f, std::ceil(lext.height));
                    it.stacked = false;
                    it.block_h = it.lbl_h + 8.0f;
                } else {
                    const float side_ctrl_w = 166.0f;
                    const auto lext_1 = MeasureTextExtent(dw, tf_sec.Get(), it.wlabel, 600.0f, 40.0f);
                    const auto vext_1 = MeasureTextExtent(dw, tf_desc.Get(), it.wval, 600.0f, 40.0f);
                    it.stacked = (lext_1.width > row_avail_w - side_ctrl_w - 10.0f) || (vext_1.width > side_ctrl_w - 28.0f);
                    if (it.stacked) {
                        const auto lext_w = MeasureTextExtent(dw, tf_lbl_wrap.Get(), it.wlabel, row_avail_w, 100.0f);
                        it.lbl_h = std::max(19.0f, std::ceil(lext_w.height));
                        it.block_h = it.lbl_h + 4.0f + 28.0f + 6.0f;
                    } else {
                        it.lbl_h = 26.0f;
                        it.block_h = 32.0f;
                    }
                }

                if (!it.whint.empty()) {
                    const auto hext = MeasureTextExtent(dw, tf_hint_wrap.Get(), it.whint, row_avail_w - 4.0f, 180.0f);
                    it.hint_h = std::ceil(hext.height) + 4.0f;
                    it.block_h += it.hint_h;
                }
                total_opt_h += it.block_h + 6.0f;
                items.push_back(std::move(it));
            }

            max_opt_scroll_ = std::max(0.0f, total_opt_h - (opt_clip.bottom - opt_clip.top));
            opt_scroll_y_ = std::clamp(opt_scroll_y_, 0.0f, max_opt_scroll_);
            opt_scroll_target_ = std::clamp(opt_scroll_target_, 0.0f, max_opt_scroll_);

            rt->PushAxisAlignedClip(opt_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            float oy = opt_clip.top + 4.0f - opt_scroll_y_;

            for (size_t idx = 0; idx < items.size(); ++idx) {
                const auto& it = items[idx];
                const float blk_top = oy;
                const float blk_bot = oy + it.block_h;
                oy = blk_bot + 6.0f;

                if (blk_bot < opt_clip.top || blk_top > opt_clip.bottom) continue;

                const float indent = it.depth * 14.0f;
                const float x_left = opt_card.left + 12.0f + indent;
                const float x_right = opt_card.right - 14.0f;

                if (it.depth > 0) {
                    rt->DrawLine(D2D1::Point2F(x_left - 8.0f, blk_top + 3.0f),
                                 D2D1::Point2F(x_left - 8.0f, blk_bot - 3.0f),
                                 br_amber_dim.Get(), 2.0f);
                }

                float cur_y = blk_top + 2.0f;
                if (it.kind == OptionKind::Switch) {
                    const bool sw_on = IsSwitchTruthy(task_configs_[selected_task_idx_].option_values[it.opt_idx]);
                    D2D1_RECT_F pill_rc = D2D1::RectF(x_right - 74.0f, cur_y + 1.0f, x_right, cur_y + 23.0f);

                    if (pill_rc.bottom > opt_clip.top && pill_rc.top < opt_clip.bottom && open_dropdown_opt_ < 0) {
                        const int hidx = static_cast<int>(hits_.size());
                        hits_.push_back(HitRegion{HitRegion::OptionSwitch, it.opt_idx, 0,
                                                  pill_rc.left, std::max(pill_rc.top, opt_clip.top),
                                                  pill_rc.right, std::min(pill_rc.bottom, opt_clip.bottom)});
                        D2D1_ROUNDED_RECT rr{pill_rc, 11.0f, 11.0f};
                        rt->FillRoundedRectangle(rr, sw_on ? br_amber_dim.Get() : ((hovered_hit_ == hidx) ? br_hover.Get() : br_subtle_card.Get()));
                        rt->DrawRoundedRectangle(rr, sw_on ? br_amber.Get() : br_border.Get(), 1.0f);
                    } else {
                        D2D1_ROUNDED_RECT rr{pill_rc, 11.0f, 11.0f};
                        rt->FillRoundedRectangle(rr, sw_on ? br_amber_dim.Get() : br_subtle_card.Get());
                        rt->DrawRoundedRectangle(rr, sw_on ? br_amber.Get() : br_border.Get(), 1.0f);
                    }

                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sw_on ? (pill_rc.right - 13.0f) : (pill_rc.left + 13.0f),
                                                                pill_rc.top + 11.0f), 6.0f, 6.0f),
                                    sw_on ? br_amber.Get() : br_muted.Get());
                    const wchar_t* st_txt = sw_on ? L"开启" : L"关闭";
                    DrawTextClipped(rt, st_txt, tf_small.Get(),
                                    sw_on ? D2D1::RectF(pill_rc.left + 10.0f, pill_rc.top + 3.0f, pill_rc.right - 22.0f, pill_rc.bottom)
                                          : D2D1::RectF(pill_rc.left + 24.0f, pill_rc.top + 3.0f, pill_rc.right - 6.0f, pill_rc.bottom),
                                    sw_on ? br_amber.Get() : br_sub.Get());

                    DrawTextClipped(rt, it.wlabel, tf_lbl_wrap.Get(),
                                    D2D1::RectF(x_left, cur_y + 2.0f, pill_rc.left - 10.0f, cur_y + it.lbl_h + 4.0f),
                                    br_txt.Get());
                    cur_y += it.lbl_h + 5.0f;
                } else {
                    D2D1_RECT_F ctrl_rc{};
                    if (it.stacked) {
                        DrawTextClipped(rt, it.wlabel, tf_lbl_wrap.Get(),
                                        D2D1::RectF(x_left, cur_y, x_right, cur_y + it.lbl_h + 2.0f),
                                        br_txt.Get());
                        cur_y += it.lbl_h + 4.0f;
                        ctrl_rc = D2D1::RectF(x_left, cur_y, x_right, cur_y + 28.0f);
                        cur_y += 31.0f;
                    } else {
                        ctrl_rc = D2D1::RectF(x_right - 166.0f, cur_y, x_right, cur_y + 27.0f);
                        if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        DrawTextClipped(rt, it.wlabel, tf_sec.Get(),
                                        D2D1::RectF(x_left, cur_y, ctrl_rc.left - 10.0f, cur_y + 27.0f),
                                        br_txt.Get());
                        if (tf_sec) tf_sec->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                        cur_y += 30.0f;
                    }

                    const auto& o = all_opts[it.opt_idx];
                    const bool is_single_input = (it.kind == OptionKind::Input && o.case_count <= 1);
                    const bool is_editing = (is_single_input && editing_opt_idx_ == static_cast<int>(it.opt_idx));
                    const bool is_pop_open = (open_dropdown_opt_ == static_cast<int>(it.opt_idx));

                    int hidx = -1;
                    if (ctrl_rc.bottom > opt_clip.top && ctrl_rc.top < opt_clip.bottom && open_dropdown_opt_ < 0) {
                        hidx = static_cast<int>(hits_.size());
                        hits_.push_back(HitRegion{
                            is_single_input ? HitRegion::OptionInlineEdit : HitRegion::OptionPopupBtn,
                            it.opt_idx, 0,
                            ctrl_rc.left, std::max(ctrl_rc.top, opt_clip.top),
                            ctrl_rc.right, std::min(ctrl_rc.bottom, opt_clip.bottom)
                        });
                    }

                    D2D1_ROUNDED_RECT crr{ctrl_rc, 5.5f, 5.5f};
                    rt->FillRoundedRectangle(crr, (hovered_hit_ == hidx || is_editing || is_pop_open) ? br_hover.Get() : br_sidebar.Get());
                    rt->DrawRoundedRectangle(crr, (is_editing || is_pop_open) ? br_amber.Get() : br_border.Get(),
                                             (is_editing || is_pop_open) ? 1.3f : 1.0f);

                    std::wstring disp = it.wval;
                    bool placeholder_muted = false;
                    if (is_single_input) {
                        if (is_editing) {
                            disp += L" ▏";
                        } else if (disp.empty()) {
                            disp = L"点击输入…";
                            placeholder_muted = true;
                        }
                    }

                    const wchar_t* glyph = is_single_input ? L"✎" : (is_pop_open ? L"▴" : L"▾");
                    if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    DrawTextClipped(rt, glyph, tf_small.Get(),
                                    D2D1::RectF(ctrl_rc.right - 18.0f, ctrl_rc.top, ctrl_rc.right - 5.0f, ctrl_rc.bottom),
                                    br_amber.Get());
                    if (tf_small) tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

                    if (tf_desc) tf_desc->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    DrawTextClipped(rt, disp, tf_desc.Get(),
                                    D2D1::RectF(ctrl_rc.left + 10.0f, ctrl_rc.top, ctrl_rc.right - 22.0f, ctrl_rc.bottom),
                                    placeholder_muted ? br_muted.Get() : br_amber.Get());
                    if (tf_desc) tf_desc->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                }

                if (!it.whint.empty()) {
                    DrawTextClipped(rt, it.whint, tf_hint_wrap.Get(),
                                    D2D1::RectF(x_left, cur_y, x_right - 4.0f, cur_y + it.hint_h),
                                    br_muted.Get());
                }

                if (idx + 1 < items.size()) {
                    rt->DrawLine(D2D1::Point2F(x_left, blk_bot + 3.0f),
                                 D2D1::Point2F(x_right, blk_bot + 3.0f),
                                 br_border.Get(), 0.6f);
                }
            }
            rt->PopAxisAlignedClip();

            if (max_opt_scroll_ > 1.0f) {
                const float track_h = opt_clip.bottom - opt_clip.top;
                const float thumb_h = std::max(24.0f, track_h * (track_h / total_opt_h));
                const float thumb_y = opt_clip.top + (opt_scroll_y_ / max_opt_scroll_) * (track_h - thumb_h);
                rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(opt_card.right - 5.5f, thumb_y, opt_card.right - 2.0f, thumb_y + thumb_h), 1.8f, 1.8f),
                    br_border_hi.Get());
            }
        }
    }

    // ---- 4C: Compact 4-Up Native Telemetry Bar ----
    const auto sum = runner_.GetLootSummary();
    const float tgap = 6.0f;
    const float tw = (r_inner_w - tgap * 3.0f) * 0.25f;

    auto draw_mini_stat = [&](int slot, const wchar_t* label, const std::string& val, ID2D1Brush* val_brush) {
        const float tx0 = r_pad_l + slot * (tw + tgap);
        D2D1_RECT_F trc = D2D1::RectF(tx0, tele_y0, tx0 + tw, tele_y0 + tele_h);
        rt->FillRoundedRectangle(D2D1::RoundedRect(trc, 6.5f, 6.5f), br_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(trc, 6.5f, 6.5f), br_border.Get(), 1.0f);

        DrawTextClipped(rt, Utf8ToWide(val), tf_metric.Get(),
                        D2D1::RectF(trc.left + 9.0f, trc.top + 5.0f, trc.right - 6.0f, trc.top + 28.0f), val_brush);
        DrawTextClipped(rt, label, tf_small.Get(),
                        D2D1::RectF(trc.left + 9.0f, trc.top + 29.0f, trc.right - 6.0f, trc.bottom - 4.0f), br_muted.Get());
    };

    char ms_buf[32]{};
    std::snprintf(ms_buf, sizeof(ms_buf), "%.2fms", sum.avg_match_ms);
    draw_mini_stat(0, L"完成阶段", std::to_string(sum.completed_tasks), br_txt.Get());
    draw_mini_stat(1, L"6★基质 (87武)", std::to_string(sum.essence_locked_6star), br_amber.Get());
    draw_mini_stat(2, L"滑索锚点库", std::to_string(zipline_.AnchorCount()) + " (+" + std::to_string(sum.ziplines_synced) + ")", br_cyan.Get());
    draw_mini_stat(3, L"AVX2 匹配", ms_buf, br_green.Get());

    // ---- 4D: Scrollable Multi-Line Wrapped Live Execution Log Console ----
    rt->FillRoundedRectangle(D2D1::RoundedRect(log_rc, 8.0f, 8.0f), br_card.Get());
    rt->DrawRoundedRectangle(D2D1::RoundedRect(log_rc, 8.0f, 8.0f), br_border.Get(), 1.0f);

    std::wstring st_banner = Utf8ToWide("状态: " + CleanRichText(runner_.CurrentTaskLabel(), true) +
                                        "  [" + runner_.CurrentNodeName() + "]");
    DrawTextClipped(rt, st_banner, tf_sec.Get(),
                    D2D1::RectF(log_rc.left + 11.0f, log_rc.top + 7.0f, log_rc.right - 11.0f, log_rc.top + 26.0f),
                    br_amber.Get());
    rt->DrawLine(D2D1::Point2F(log_rc.left + 1.0f, log_rc.top + 29.0f),
                 D2D1::Point2F(log_rc.right - 1.0f, log_rc.top + 29.0f), br_border.Get(), 0.8f);

    const D2D1_RECT_F log_clip = D2D1::RectF(log_rc.left + 4.0f, log_rc.top + 32.0f,
                                             log_rc.right - 6.0f, log_rc.bottom - 4.0f);
    const auto logs = runner_.RecentLogs(24);
    const float log_text_w = (log_clip.right - log_clip.left) - 14.0f;

    struct WrappedLog {
        std::wstring text;
        float h;
        int level;
    };
    std::vector<WrappedLog> wlogs;
    wlogs.reserve(logs.size());
    float total_log_h = 4.0f;
    for (const auto& lg : logs) {
        std::wstring wl = Utf8ToWide(lg.timestamp + " [" + lg.tag + "] " + lg.message);
        const auto ext = MeasureTextExtent(dw, tf_hint_wrap.Get(), wl, log_text_w, 120.0f);
        const float lh = std::max(16.0f, std::ceil(ext.height) + 3.0f);
        total_log_h += lh;
        wlogs.push_back(WrappedLog{std::move(wl), lh, lg.level});
    }

    max_log_scroll_ = std::max(0.0f, total_log_h - (log_clip.bottom - log_clip.top));
    log_scroll_y_ = std::clamp(log_scroll_y_, 0.0f, max_log_scroll_);
    log_scroll_target_ = std::clamp(log_scroll_target_, 0.0f, max_log_scroll_);

    rt->PushAxisAlignedClip(log_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    float lgy = log_clip.top + 2.0f - log_scroll_y_;
    for (const auto& wl : wlogs) {
        if (lgy + wl.h >= log_clip.top && lgy <= log_clip.bottom) {
            ID2D1Brush* b = (wl.level == 1) ? br_green.Get() : ((wl.level == 2) ? br_amber.Get() : br_sub.Get());
            DrawTextClipped(rt, wl.text, tf_hint_wrap.Get(),
                            D2D1::RectF(log_clip.left + 7.0f, lgy, log_clip.right - 5.0f, lgy + wl.h), b);
        }
        lgy += wl.h;
    }
    rt->PopAxisAlignedClip();

    // ================= 5. FLOATING DROPDOWN / MULTI-SELECT / MULTI-INPUT POPOVER =================
    if (open_dropdown_opt_ >= 0 &&
        static_cast<size_t>(open_dropdown_opt_) < pak_.Options().size() &&
        selected_task_idx_ < task_configs_.size()) {
        const uint32_t oidx = static_cast<uint32_t>(open_dropdown_opt_);
        const auto& o = pak_.Options()[oidx];
        const auto cases = pak_.OptionCases();
        const auto kind = static_cast<OptionKind>(o.type_kind);

        hits_.push_back(HitRegion{HitRegion::PopoverBackdrop, 0, 0, 0.0f, 0.0f, width, height});

        const float pop_w = std::min(width - 40.0f, std::max(340.0f, r_inner_w));
        const float pop_x0 = width - 16.0f - pop_w;
        const float item_h = 30.0f;
        const float max_pop_h = std::min(360.0f, height - hdr_h - 32.0f);
        const float natural_h = 40.0f + static_cast<float>(o.case_count) * item_h + 8.0f;
        const float pop_h = std::clamp(natural_h, 90.0f, max_pop_h);
        const float pop_y0 = std::clamp(dropdown_anchor_y_, hdr_h + 12.0f, height - pop_h - 14.0f);

        D2D1_RECT_F pop_rc = D2D1::RectF(pop_x0, pop_y0, pop_x0 + pop_w, pop_y0 + pop_h);
        pop_box_rc_[0] = pop_rc.left; pop_box_rc_[1] = pop_rc.top;
        pop_box_rc_[2] = pop_rc.right; pop_box_rc_[3] = pop_rc.bottom;

        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pop_rc.left - 3, pop_rc.top + 4, pop_rc.right + 3, pop_rc.bottom + 6), 9.0f, 9.0f),
                                 br_shadow.Get());
        rt->FillRoundedRectangle(D2D1::RoundedRect(pop_rc, 8.0f, 8.0f), br_popover.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(pop_rc, 8.0f, 8.0f), br_amber.Get(), 1.2f);

        hits_.push_back(HitRegion{HitRegion::None, 0, 0, pop_rc.left, pop_rc.top, pop_rc.right, pop_rc.bottom});

        std::string hdr_prefix = (kind == OptionKind::Checkbox) ? "多选配置 · " : ((kind == OptionKind::Input) ? "数值输入 · " : "选择参数 · ");
        std::wstring pop_title = Utf8ToWide(hdr_prefix + ResolveOptionLabel(o));
        DrawTextClipped(rt, pop_title, tf_sec.Get(),
                        D2D1::RectF(pop_rc.left + 12.0f, pop_rc.top + 8.0f, pop_rc.right - 64.0f, pop_rc.top + 28.0f),
                        br_amber.Get());

        D2D1_RECT_F close_rc = D2D1::RectF(pop_rc.right - 56.0f, pop_rc.top + 6.0f, pop_rc.right - 10.0f, pop_rc.top + 28.0f);
        const int close_hidx = static_cast<int>(hits_.size());
        hits_.push_back(HitRegion{HitRegion::PopoverClose, 0, 0, close_rc.left, close_rc.top, close_rc.right, close_rc.bottom});
        rt->FillRoundedRectangle(D2D1::RoundedRect(close_rc, 4.5f, 4.5f),
                                 (hovered_hit_ == close_hidx) ? br_hover.Get() : br_card.Get());
        if (tf_small) {
            tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DrawTextClipped(rt, L"完成 ✕", tf_small.Get(), close_rc, br_txt.Get());
            tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }

        rt->DrawLine(D2D1::Point2F(pop_rc.left + 1.0f, pop_rc.top + 34.0f),
                     D2D1::Point2F(pop_rc.right - 1.0f, pop_rc.top + 34.0f), br_border.Get(), 1.0f);

        const D2D1_RECT_F pclip = D2D1::RectF(pop_rc.left + 4.0f, pop_rc.top + 36.0f,
                                              pop_rc.right - 4.0f, pop_rc.bottom - 4.0f);
        const float pcontent_h = static_cast<float>(o.case_count) * item_h;
        max_dropdown_scroll_ = std::max(0.0f, pcontent_h - (pclip.bottom - pclip.top));
        dropdown_scroll_y_ = std::clamp(dropdown_scroll_y_, 0.0f, max_dropdown_scroll_);

        const std::string& raw_val = task_configs_[selected_task_idx_].option_values[oidx];
        const auto csv_toks = (kind == OptionKind::Checkbox) ? SplitCsvTokens(raw_val) : std::vector<std::string>{};

        rt->PushAxisAlignedClip(pclip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float py = pclip.top - dropdown_scroll_y_;
        for (uint32_t c = 0; c < o.case_count && (o.case_first + c) < cases.size(); ++c) {
            D2D1_RECT_F irc = D2D1::RectF(pclip.left + 4.0f, py, pclip.right - 8.0f, py + item_h - 2.0f);
            py += item_h;
            if (irc.bottom < pclip.top || irc.top > pclip.bottom) continue;

            const auto& cs = cases[o.case_first + c];
            std::string_view cname = pak_.Str(cs.name_s);
            std::wstring clabel = Utf8ToWide(CleanRichText(pak_.Str(cs.label_s), true));

            const int ihidx = static_cast<int>(hits_.size());
            hits_.push_back(HitRegion{HitRegion::PopoverItem, oidx, c,
                                      irc.left, std::max(irc.top, pclip.top),
                                      irc.right, std::min(irc.bottom, pclip.bottom)});

            bool selected = false;
            if (kind == OptionKind::Select) {
                selected = (cname == raw_val);
            } else if (kind == OptionKind::Checkbox) {
                selected = (std::find(csv_toks.begin(), csv_toks.end(), cname) != csv_toks.end());
            } else if (kind == OptionKind::Input) {
                selected = (editing_opt_idx_ == static_cast<int>(oidx) && editing_sub_idx_ == c);
            }

            if (selected || hovered_hit_ == ihidx) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(irc, 5.0f, 5.0f),
                                         selected ? br_amber_dim.Get() : br_hover.Get());
            }

            if (kind == OptionKind::Input) {
                std::string sub_v = GetMultiInputSubVal(raw_val, cname, pak_.Str(cs.desc_s));
                if (selected) sub_v += " ▏";
                if (tf_desc) tf_desc->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, clabel, tf_desc.Get(),
                                D2D1::RectF(irc.left + 10.0f, irc.top, irc.right - 120.0f, irc.bottom), br_txt.Get());
                D2D1_RECT_F ibox = D2D1::RectF(irc.right - 114.0f, irc.top + 3.0f, irc.right - 8.0f, irc.bottom - 3.0f);
                rt->FillRoundedRectangle(D2D1::RoundedRect(ibox, 4.0f, 4.0f), br_sidebar.Get());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(ibox, 4.0f, 4.0f), selected ? br_amber.Get() : br_border.Get(), 1.0f);
                DrawTextClipped(rt, Utf8ToWide(sub_v.empty() ? "点击输入" : sub_v), tf_desc.Get(),
                                D2D1::RectF(ibox.left + 6.0f, ibox.top, ibox.right - 6.0f, ibox.bottom),
                                sub_v.empty() ? br_muted.Get() : br_amber.Get());
                if (tf_desc) tf_desc->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            } else {
                const wchar_t* mark = (kind == OptionKind::Checkbox)
                    ? (selected ? L"☑" : L"☐")
                    : (selected ? L"●" : L"○");
                if (tf_desc) tf_desc->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DrawTextClipped(rt, mark, tf_desc.Get(),
                                D2D1::RectF(irc.left + 10.0f, irc.top, irc.left + 30.0f, irc.bottom),
                                selected ? br_amber.Get() : br_muted.Get());
                DrawTextClipped(rt, clabel, tf_desc.Get(),
                                D2D1::RectF(irc.left + 30.0f, irc.top, irc.right - 10.0f, irc.bottom),
                                selected ? br_amber.Get() : br_txt.Get());
                if (tf_desc) tf_desc->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }
        }
        rt->PopAxisAlignedClip();

        if (max_dropdown_scroll_ > 1.0f) {
            const float track_h = pclip.bottom - pclip.top;
            const float thumb_h = std::max(22.0f, track_h * (track_h / pcontent_h));
            const float thumb_y = pclip.top + (dropdown_scroll_y_ / max_dropdown_scroll_) * (track_h - thumb_h);
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(pop_rc.right - 5.5f, thumb_y, pop_rc.right - 2.0f, thumb_y + thumb_h), 1.8f, 1.8f),
                br_border_hi.Get());
        }
    }
}

} // namespace maaend_lite::ui
