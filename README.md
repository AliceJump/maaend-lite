# MaaEnd-Lite (Windows x64 全量 C++20 零外部 DLL 完整迁移版)

针对上游 [`MaaEnd/MaaEnd`](https://github.com/MaaEnd/MaaEnd) Windows 发行包（解压后 `422.64 MiB` / ZIP `314.07 MiB`、四进程混合栈 `MXU Tauri/WebView2 + MaaFramework + go-service + cpp-algo`）完成的 **100% 纯原生 C++20 单进程完整迁移工程**（静态 CRT `/MT`、零第三方 DLL，仅 `maaend-lite.exe` + `maaend.pak` 双文件）。

## 核心迁移架构

1. **MEPK v2 无损零拷贝资产包 (`tools/pack_maaend.py` → `dist/maaend.pak`)**
   - 编译上游 `assets/interface.json` + 84 个任务配置 + 502 个 Pipeline JSON（共 `7,393` 个完整 MaaFramework v5 节点 JSON 规范、`52` 项 Windows 任务、`475` 项级联参数、`5,037` 个参数分支及 `{InputVar}` 类型化占位补丁、`87` 把终末地专武词条库）。
   - 全量内嵌 `assets/resource/default_pipeline.json` 与 `assets/data/*` 全部 `12` 份业务数据集（`AutoDelivery/catalog.json`、`AutoMission/missions.json`、`EssenceFilter/locations.json`、`IconRecognition/recognition_items.json`、`IntelArchive/items.json`、`ItemTransfer/item_order.json`、`MapNavigator/zipline_frames.json`、`OutpostTrading/selection_data.json` 等）。
   - 剔除跨端死资源（`resource_adb`、`PlayCover`、`Linux`、`maaend-cloud`），对 `604` 张重复图标建立零拷贝别名引用，将 `MapLocator/` 底图重编译为 8-bit 灰度特征金字塔；运行期由 `CreateFileMappingW` / `MapViewOfFile` 直接只读映射。
2. **完整 MaaFramework v5 原生 DAG 状态机 (`src/pipeline_runner.*`, `src/json_val.*`)**
   - 完整支持任务级、级联选项级及运行期 `PipelineOverride` 深度补丁合并与 `{Var}` 整型/字符串参数注入。
   - 真实屏幕识别驱动的多分支状态转移：`next` 顺序评估、`on_error` 超时降级、`[JumpBack]` 子链调用返回栈、`[Anchor]` 动态延续表（`552` 处锚点映射）、`And`（`all_of` 命名/内联匿名子节点 + `box_index`）、`Or`（`any_of`）、动态 `roi` / `target` 历史命中框引用 + 偏移、`inverse`、`enabled`、`max_hit` / `ClearHitCount`、`pre_wait_freezes` / `post_wait_freezes`。
3. **零外部 DLL 原生 OCR、AVX2 视觉与 1280×720 标准控制器 (`src/ocr_winrt.*`, `src/vision_avx2.*`, `src/win32_controller.*`)**
   - **原生 OCR (`WinRtOcrEngine`)**：独立 MTA 线程驱动系统内置 `Windows.Media.Ocr`（自动优选 `zh-Hans-CN` 并支持多语言回退、小字号 ROI 3× 双线性超分与边缘对比度补齐、正则/子串匹配及 `replace` 纠错表）。
   - **全量视觉算子 (`VisionEngine`)**：WIC 内存零拷贝 PNG 解码、AVX2 SIMD 2 级金字塔 ZNCC、`green_mask` 绿幕掩码、`method=10001` RGB 归一化平方差、多尺度 Sobel `FeatureMatch`、`RGB`/`OpenCV-HSV (H:0..180)`/`GRAY` 多区间 `ColorMatch` + 八邻域连通域 BFS、`order_by` 与负下标 `index` 选择。
   - **Win32 双模控制 (`Win32Controller`)**：自动双线性归一至 MaaFramework v5 标准 `1280×720` 视觉坐标系，支持后台消息 (`PrintWindow` + `PostMessageW`) 与前台键鼠 (`BitBlt` + `SendInput`)、左右中键、拖拽滑动、滚轮、`Alt`/`Ctrl` 组合点击、3D 视角相对偏航/俯仰以及 `F10` 全局急停；未连接游戏窗口时严格拒绝空跑。
4. **Go / C++ 双 Agent 自定义识别与动作全量内联 (`src/custom_agents.*`, `src/algos/*`)**
   - `boolexpr` 整数/布尔表达式 AST 求值器（驱动 `ExpressionRecognition`、`ItemQuantitySatisfied`、`SetItemQuantity` 及 `1.38万` 量级数字提取）。
   - `EssenceFilter` / `EssenceGridScan` / `AutoEssence`：真实屏幕 OCR 词条与等级读取 → `87` 把专武毕业/高潜规则判定 → 自动锁胚/弃置路由与刷取点规划。
   - `PuzzleRecognition` / `PuzzleAction`（`F8` 源石电路拼图）：`1280×720` 棋盘行列投影与元件缩略图视觉解析 → `18 µs` 回溯求解 → 自动拖拽与 `R` 键旋转摆放。
   - `AeroSalvage*`（`F9` 浮空回收）：5×5 网格识别与气球力矩平衡回溯配重。
   - `IconRecognition` + `IMS` 持久化库存缓存、`BetterSliding` 比例滑条微调、`OutpostTrading*` 据点排班与货品策略、`AutoDelivery*` 运送终点模糊匹配与路由注入、`MapFind` / `MapLocateAssertLocation` / `MapNavigateAction`（结合 `NavCorridorBaker` 局部走廊 A* 与 `SklandZiplineClient` 森空岛滑索锚点）、`CharacterController*`、`RealTimeTaskAction` 开荒伴随与 `AutoFightMainAction` 自动战斗。
5. **Direct2D 1.3 三栏原生工作台与穿透 HUD (`src/ui/*`)**
   - 三栏深色工业主控台 (`main_window`)、森空岛滑索 WinHTTP 同步弹窗 (`zipline_dialog`) 与 `UpdateLayeredWindow` 鼠标穿透顶置胶囊 HUD (`hud_overlay`)。

## 构建与完整测试套件

```powershell
pwsh -NoProfile -File build.ps1 -Test
```

## 开源许可

上游资产与流水线数据衍生自 [`MaaEnd/MaaEnd`](https://github.com/MaaEnd/MaaEnd)，遵循 **GNU AGPL-3.0** 协议（详见 `LICENSE` 与 `THIRD_PARTY_NOTICES.md`）。
