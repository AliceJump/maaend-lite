# MaaEnd-Lite (Windows x64 全量 C++20 极简重构版)

针对上游 [`MaaEnd/MaaEnd`](https://github.com/MaaEnd/MaaEnd) Windows 发行包（`v3.4.0` 解压后 `422.64 MiB` / ZIP `314.07 MiB`、四进程混合栈 `MXU Tauri/WebView2 + MaaFramework + go-service + cpp-algo`）完成的 **100% 纯原生 C++20 单进程重构工程**。

## 核心架构裁剪与重构（5 轴瘦身）

1. **单文件零拷贝资产编译器 (`tools/pack_maaend.py` → `dist/maaend.pak`)**
   - 编译上游 `assets/interface.json` + 84 个任务配置 + 502 个 Pipeline JSON（共 `7,393` 个 DAG 节点、`52` 项 Windows 任务、`475` 项可调参数、`5,037` 个参数分支、`87` 把终末地武器词条库）。
   - 跨端死资源剥离（剔除 `resource_adb`、`PlayCover`、`Linux`、`maaend-cloud`），并对 `UI/Item/*` 与 `OperatorGrowth/Operators/*` 中 `604` 张重复图标建立零拷贝别名引用，将 `MapLocator/` 巨幅 RGBA 底图重编译为 8-bit 灰度特征金字塔。
   - 运行期由 `CreateFileMappingW` / `MapViewOfFile` 直接只读映射，启动解析耗时 `< 50 µs`，零 JSON 解析器开销。
2. **零外部 DLL 视觉与控制核 (`src/vision_avx2.*`, `src/win32_controller.*`)**
   - 通过系统内置 WIC (`IWICImagingFactory` + `SHCreateMemStream`) 零拷贝解码内存 PNG，配合手写 **AVX2 SIMD ZNCC** 2 级金字塔模板匹配器取代 `opencv_world4_maa.dll`。
   - 原生 Win32 `PrintWindow(PW_RENDERFULLCONTENT)` / `BitBlt` + `PostMessageW` / `SendInput` 后台与前台双模控制，支持 `F10` 全局急停。
3. **Go / C++ 双 Agent 算法全量内联 (`src/algos/*`)**
   - `essence_filter`: 完整移植 `go-service/essencefilter`（UTF-8 码点切分、剥离 `·`/`・`/`:`/`[` 后缀、中文词条别名归一、`>= 5` 字无歧义右截断前缀推导、6★/5★/4★ 毕业专武与高潜坯子判定）。
   - `puzzle_solver`: 零堆分配回溯移植 `go-service/puzzle-solver`（4 向逆时针旋转去重、居中行列投影约束 `XProj`/`YProj`、禁用格/预锁格求解）。
   - `nav_corridor_baker`: C++20 `std::jthread` 多线程 `0.25m` 局部走廊动态体素化 + 障碍净空加权八向 A* + 视线拉直平滑，替代上游 `128.64 MiB` 预烘焙全局 `.nav.gz`。
   - `skland_zipline`: 原生 `WinHTTP` HTTPS 客户端 + 内置无外部依赖 RFC1950/1951 解压器，零 WebView2 同步森空岛滑索坐标。
4. **全量 C++20 Direct2D 1.3 主界面与两套附加 UI (`src/ui/*`)**
   - **主控台 (`main_window`)**：三栏深色工业布局（预设方案与模块分组 + 弹性动画开关任务队列 + 动态参数配置器 + 替代 HTML 模板的原生实时战报卡片 + 托盘驻留）。
   - **附加 UI 1 (`zipline_dialog`)**：森空岛滑索坐标同步弹窗（支持剪贴板标点 JSON 导入与 WinHTTP 直连拉取，彻底移除 `WebView2Loader.dll`）。
   - **附加 UI 2 (`hud_overlay`)**：`UpdateLayeredWindow` 鼠标完全穿透、零抢焦点的游戏内顶置胶囊 HUD。

## 构建与自检

```powershell
pwsh -NoProfile -File build.ps1 -Test
```

## 开源许可

上游资产与流水线数据衍生自 [`MaaEnd/MaaEnd`](https://github.com/MaaEnd/MaaEnd)，遵循 **GNU AGPL-3.0** 协议（详见 `LICENSE` 与 `THIRD_PARTY_NOTICES.md`）。
