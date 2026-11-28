#pragma once

#include <string>
#include <memory>
#include <functional>

namespace adofai { struct LevelData; }   // 库侧类型：前置声明也要在 adofai 里
namespace adofai { class Timeline; }   // 库侧类型：前置声明也要在 adofai 里

// User selections from the launcher
struct LauncherConfig {
    std::string levelPath;
    std::string musicPath;
    // 逐砖颜色（ColorTrack / trackStyle）默认开启；只有显式 `--fill/--stroke` 才整体覆盖
    // （把整条轨道画成同一套颜色 —— 旧行为，保留给"只想看几何"的场合）。
    bool   trackColorOverride = false;
    std::string trackFillColor   = "DEBB7B";  // 6-char hex
    std::string trackStrokeColor = "6F5D3D";  // 6-char hex (DEBB7B * 0.5)
    std::string backgroundColor  = "000000";  // 6-char hex
    // `--bg` 显式给了背景色 → 它压过谱面的 settings.backgroundColor（否则谱面优先）。
    bool        bgExplicit = false;
    bool   autoStroke   = true;
    bool   enableHitsounds = true;
    std::string forceHitsoundType;  // force "None" hitsound to this type (empty = disabled)
    bool   autoPlay = false;       // auto-start playback after loading
    // 播放从这一时刻（关卡时间，秒）开始；>0 时等价于"选砖后按空格"（含音乐 seek）。
    // 诊断/自动化用（CLI `--start-at`）。
    float  startAt = 0.0f;
    // MSAA 采样数（0=off）。**默认 4**：砖的边缘是解析几何（shader 里按 v 坐标算），
    // MSAA 抗得住；细于 1 px 的描边（超远视距下的轨道）不开 MSAA 会碎成虚线
    // （2026-10-21 与录制版对比实测）。这也正是**不用 2×128 条带纹理**的原因：
    // 纹理软边只能靠超采样，MSAA 管不到。
    int    msaaSamples = 4;
    // 0 = 窗口（带边框）/ 1 = 无边框铺满（= osu! 的 Borderless：不切显示模式、不进 Space，
    // 抓屏工具也能抓）。**没有"独占全屏"了**（2026-10-19 删除：macOS 上照着 osu! 的 Fullscreen
    // 去切显示模式 / 上 kiosk presentation options 会把系统锁死、把用户困住）。
    int  windowMode = 1;
    int  resolutionW = 1920;
    int  resolutionH = 1080;
    bool fullscreen = false;
    bool showTrail = true;
    // **手动缩放开关**（默认关 = 谱面/相机时间线说了算）。开着时 `MoveCamera` / `settings.zoom`
    // 不再改缩放，滚轮/触控板的手动缩放在播放中也保留（键盘 `Z` 可随时切换）。
    bool manualZoom = false;
    // 诊断/对拍用：忽略 appear/disappear（= Re_ADOJAS `#/editor` 的全图视角），显示全部砖。
    bool showAllTiles = false;
    float trailDuration = 0.4f;    // seconds of trail history
    // 默认 800：按 sagitta 判据（每样本偏离 ≈0.5 px）在默认视距下大约覆盖到 BPM 2000 以上；
    // 0.4 s 拖尾是 320 个点（上限 8192），实测对帧时间影响可忽略（2026-10-21 用户拍板）。
    float trailSampleRate = 800.0f; // samples per second (fixed, or the starting rate when adaptive)
    bool trailAdaptive = true;     // budget-driven adaptive trail sample rate
    float trailTargetFps = 120.0f; // adaptive: keep at least this FPS before raising the rate
    float trailRateMin = 60.0f;    // adaptive lower bound (samples per second)
    float trailRateMax = 4000.0f;  // adaptive upper bound (samples per second)
    bool  trailPerTile = false;    // optional: scale the sample rate with the local tile speed
    float trailSamplesPerTile = 4.0f; // per-tile mode: samples per tile (clamped to rateMin/Max)
    bool  trailLengthInTiles = false; // optional: trail length in tiles instead of seconds
    float trailTiles = 8.0f;
    // >0 = sagitta 判据（每样本允许偏离 N 像素，按屏幕尺度反推采样率；0 = 关闭，用固定率/governor）
    float trailSagitta = 0.0f;       // trail length in tiles (when trailLengthInTiles)
    // ④ 剔除用的粗块粒度（层/块；0 = 关闭索引、退回全扫）。
    // 更小 → 折叠/绕圈谱的块 AABB 更紧、剔除更快，但索引内存按比例增大
    // （实测 0.0098 B/砖 @4096；2³¹−1 外推 21 MB @4096 → 320 MB @256）。
    // 依据见 docs/rendering.md「④ 剔除」与 tests/cull_cost_probe.cpp --blocks。
    int cullBlockFloors = 4096;
    bool exportHitsounds = false;
    std::string exportDir;         // hitsound export directory (defaults to level dir)
    bool cancelled = false;

    // 开发：确定性抓帧（给"像素 diff"当验收工具）—— 跑到 `--capture-time` 这一个时刻、
    // 固定相机与缩放，渲染一帧、写 PNG，然后退出。这条路**不走** wall clock / 音频 /
    // 帧时间反馈，所以同一组参数两次跑出来应当逐字节相同（AGENTS.md 里那条验收要求）。
    std::string capturePath;       // 空 = 正常进主循环
    float  captureTime = 0.0f;     // 关卡时间（秒）
    int    captureTile = -1;       // ≥0 = 用该砖的起始时刻（谱面再长也不会漂；与 captureTime 二选一）
    float  captureZoom = 100.0f;   // 相机缩放（100 = 视野高 12 单位）
    // 抓帧时把相机拉到"包住全部砖"（含 MoveTrack 位移外扩）—— 用来复现编辑器的全图视角
    bool   captureFitAll = false;
    // true = 抓帧也走**关卡相机**（settings.relativeTo/position + MoveCamera 时间线）。
    // 默认 false：保住既有 51 个像素基线的口径（它们的谱面没有运镜，且 The Moon 的
    // settings.relativeTo=Tile 会让整幅画面平移）。新加的运镜抓帧状态用这个开关 opt-in。
    bool   captureCamera = false;

    // ── 视频导出：离线帧序列（`--seq <dir>`）────────────────────────────────
    // 非空 = 按 seqFps 把 [seqStart, seqEnd] 逐帧渲染成 frame_000001.png 后退出。
    // 走与 `--capture` 同一条确定性路径（不碰 wall clock / 音频 / 帧时间反馈），
    // **时间由帧号推进** → 渲染速度与播放速度解耦：慢机器只是算得久，不会丢帧、不会变速。
    std::string seqDir;
    double seqFps   = 60.0;
    float  seqStart = 0.0f;     // 关卡时间（秒）
    float  seqEnd   = -1.0f;    // <= seqStart = 直到谱面末尾
    int    seqPngLevel = 3;     // PNG 压缩级别（1 快/大，9 小/慢）

    // `--capture` 与 `--seq` 都属于"无头确定性渲染"：隐藏窗口、不抢焦点、确定性剔除。
    bool headlessCapture() const { return !capturePath.empty() || !seqDir.empty(); }

    // Wizard (5.0.0): result of the "Next" preload step (parse + timeline).
    // Hitsound synthesis + audio are finished after Start in runLevelLoading.
    std::shared_ptr<adofai::LevelData> preloadedLevel;
    std::shared_ptr<adofai::Timeline> preloadedTimeline;
};

// Opens a centered ImGui launcher window. Returns config after user clicks Start or closes.
LauncherConfig showLauncher();
