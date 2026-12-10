#pragma once

#include "../algos/essence_filter.h"
#include "../algos/skland_zipline.h"
#include "../pak_reader.h"
#include "../pipeline_runner.h"
#include "../win32_controller.h"
#include "hud_overlay.h"
#include "zipline_dialog.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace maaend_lite::ui {

enum class WorkspaceMode : uint8_t {
    DailyQueue = 0, // 📋 日常托管流水线（含头尾钩子 + 理智四选一槽 + 17项真日常/周常）
    Toolbox    = 1, // 🧰 即点即用工具箱（单次触发动作，不污染日常勾选）
    Companion  = 2, // 🎮 手操开荒伴随（实时拾取/剧情/战斗守护 + 拼图/气球秒解 + 穿透HUD）
};

class MainWindow {
public:
    MainWindow(const PakReader& pak,
               Win32Controller& ctrl,
               const EssenceFilterEngine& ef,
               const SklandZiplineClient& zipline,
               PipelineRunner& runner);
    ~MainWindow();

    bool Create(void* hinstance, int cmd_show);
    int MessageLoop();

    // Preview & programmatic state switching for automated visual verification
    void SetWorkspaceMode(WorkspaceMode mode);
    void SetSanitySlot(int slot_idx);
    void SelectTaskByIndex(uint32_t task_idx);
    void OpenDropdownForOption(int opt_idx);
    ZiplineDialog& ZiplineDlg() noexcept { return zipline_dlg_; }
    HudOverlayWindow& HudWnd() noexcept { return hud_; }

    bool RenderOffscreenPreviewPng(const wchar_t* out_png_path, int dip_w = 1220, int dip_h = 720, float dpi = 120.0f);

private:
    enum class DailyCat : uint8_t {
        Economy = 0, // 地区建设与倒卖
        Dijiang = 1, // 帝江号与社交
        World   = 2, // 农场回收与委派
        Weekly  = 3, // 周常与领奖兜底
    };

    enum class ToolCat : uint8_t {
        InspectAndMap = 0, // 盘点·滑索·仓库
        WorldAndCraft = 1, // 锄地·跑商·制造
        BossAndSocial = 2, // 首通·红点·社交
    };

    struct DailyEntry {
        uint32_t task_idx = 0;
        DailyCat cat = DailyCat::Economy;
        const wchar_t* special_tag = nullptr; // e.g. L"周刷新", L"周期维护", L"队尾兜底"
        bool tag_is_green = false;
    };

    struct ToolEntry {
        uint32_t task_idx = 0;
        ToolCat cat = ToolCat::InspectAndMap;
        const wchar_t* badge = L"工具";
        bool opens_zipline_dlg = false;
    };

    struct HitRegion {
        enum Kind : uint8_t {
            None = 0,
            ModeTab,
            SmartPresetBtn,
            DailyFilterBtn,
            ToolFilterBtn,
            PreHookSwitchBtn,
            PreHookInspectBtn,
            PostHookCloseBtn,
            PostHookInspectBtn,
            SanitySlotBtn,
            TaskToggle,
            TaskRow,
            RunToolOnceBtn,
            CompanionStartStopBtn,
            CompanionPuzzleBtn,
            CompanionAeroBtn,
            OptionSwitch,
            OptionPopupBtn,
            OptionInlineEdit,
            PopoverItem,
            PopoverClose,
            PopoverBackdrop,
            AttachBtn,
            BackendBtn,
            ZiplineBtn,
            HudBtn,
            StartStopBtn
        } kind = None;
        uint32_t index = 0;
        uint32_t sub_index = 0;
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    };

    struct ActiveOptRow {
        uint32_t opt_idx = 0;
        int depth = 0;
    };

    static intptr_t __stdcall StaticWndProc(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp);
    intptr_t HandleMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp);

    bool EnsureGraphicsFactories();
    void ClassifyPakTasks();
    void ApplySmartPreset(int preset_idx);
    void RebuildVisibleLists();
    size_t CountScheduledDailyStages() const;
    void StartAssembledDailyQueue();
    void TriggerToolAction(uint32_t task_idx, bool opens_zipline_dlg = false);
    void ToggleCompanionDaemon();

    void DrawToTarget(void* d2d_rt, float width, float height);
    void PaintWindow();
    bool TickAnimations(float dt_sec);

    void CollectCascadingOptions(uint32_t task_idx, std::vector<ActiveOptRow>& out) const;
    std::string ResolveOptionLabel(const PakOption& o) const;
    std::string ResolveOptionHint(const PakOption& o) const;
    std::string FormatOptionValueText(uint32_t task_idx, uint32_t opt_idx) const;
    const wchar_t* InspectorContextBadge(uint32_t task_idx) const;
    void ToggleSwitchOption(uint32_t opt_idx);
    void HandlePopoverItemClick(uint32_t opt_idx, uint32_t case_offset);
    void AppendEditUtf8(std::string_view text);
    void BackspaceEditUtf8();
    void SyncHudState();
    void SetupTrayIcon(bool add);

    const PakReader& pak_;
    Win32Controller& ctrl_;
    const EssenceFilterEngine& ef_;
    const SklandZiplineClient& zipline_;
    PipelineRunner& runner_;

    HudOverlayWindow hud_;
    ZiplineDialog zipline_dlg_;

    void* hinstance_ = nullptr;
    uintptr_t hwnd_ = 0;
    void* d2d_factory_ = nullptr;
    void* dwrite_factory_ = nullptr;
    void* hwnd_rt_ = nullptr;

    // Gameplay-partitioned task catalogs
    std::vector<DailyEntry> daily_catalog_;
    std::vector<ToolEntry> tool_catalog_;
    uint32_t sanity_task_idx_[4]{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX}; // ProtocolSpace, OperatorGrowth, AutoEssence, SanityExtractor
    uint32_t idx_account_switch_ = UINT32_MAX;
    uint32_t idx_close_game_     = UINT32_MAX;
    uint32_t idx_daily_rewards_  = UINT32_MAX;
    uint32_t idx_realtime_       = UINT32_MAX;
    uint32_t idx_puzzle_         = UINT32_MAX;
    uint32_t idx_aero_           = UINT32_MAX;
    std::vector<uint32_t> companion_helpers_;

    WorkspaceMode mode_ = WorkspaceMode::DailyQueue;
    int active_preset_ = 1;      // 0 = 极速菜单, 1 = 标准日常+清体, 2 = 周一全清
    int daily_filter_ = -1;      // -1 = All, 0..3 = DailyCat
    int tool_filter_ = -1;       // -1 = All, 0..2 = ToolCat
    int sanity_slot_ = 1;        // 0 = 不刷理智, 1 = 协议空间, 2 = 培养干员, 3 = 基质刷取, 4 = 萃取理智
    bool pre_switch_account_ = false;
    bool post_close_game_ = false;
    uint32_t selected_task_idx_ = 0;

    std::vector<DailyEntry> visible_daily_;
    std::vector<ToolEntry> visible_tools_;

    // Independent smooth wheel scrolling per pane
    float sidebar_scroll_y_ = 0.0f;
    float sidebar_scroll_target_ = 0.0f;
    float max_sidebar_scroll_ = 0.0f;

    float center_scroll_y_ = 0.0f;
    float center_scroll_target_ = 0.0f;
    float max_center_scroll_ = 0.0f;

    float opt_scroll_y_ = 0.0f;
    float opt_scroll_target_ = 0.0f;
    float max_opt_scroll_ = 0.0f;

    float log_scroll_y_ = 0.0f;
    float log_scroll_target_ = 0.0f;
    float max_log_scroll_ = 0.0f;

    // Floating dropdown / checklist / multi-input popover state
    int open_dropdown_opt_ = -1;
    float dropdown_anchor_y_ = 180.0f;
    float dropdown_scroll_y_ = 0.0f;
    float max_dropdown_scroll_ = 0.0f;

    // Native inline text editing state for OptionKind::Input
    int editing_opt_idx_ = -1;
    uint32_t editing_sub_idx_ = 0;

    // Cached pane rectangles (in DIPs) for mouse-wheel routing
    float pane_left_w_ = 222.0f;
    float pane_mid_x1_ = 760.0f;
    float opt_box_rc_[4]{};
    float log_box_rc_[4]{};
    float pop_box_rc_[4]{};

    std::vector<TaskRunConfig> task_configs_;
    std::vector<float> toggle_anim_;
    std::vector<HitRegion> hits_;
    int hovered_hit_ = -1;
    uint64_t last_tick_ms_ = 0;
};

} // namespace maaend_lite::ui
