#include "app/HitsoundTypes.hpp"
#include "core/util/Progress.hpp"
#include "core/level/LevelData.hpp"
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <set>

#include "archive/AdocaoReader.hpp"
#include <fstream>
#include "core/level/LevelPath.hpp"
#include "Application.hpp"
#include "app/MapExport.hpp"
#include "LauncherWindow.hpp"
#include "core/util/Logger.hpp"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
// 这两个必须在条件块之外：插进 `#ifndef _WIN32` 里的话，macOS/Linux 编得过、
// Windows 直接 "not declared"（CI 真踩过一次）。
#include "archive/Install.hpp"
#include "app/AssetSetup.hpp"
#ifdef _WIN32
#include <io.h>        // _isatty / _fileno
#else
#include <unistd.h>
#endif



namespace adofai {}          // 前置声明：本文件可能不直接 include 库头
using namespace adofai;      // 库侧公共 API 在 adofai:: 里（P1：为 ADOFAI.Lib 做准备）

namespace {

// 子命令：不带 = 播放/向导（这一条语法**不变**，外部 launcher 就靠它）。
// 无头那一族（今晚才加、没有外部用户）折进子命令，于是每个模式一屏帮助、
// 且模式内可以把 --map- 前缀去掉（--map-size → map --size）。
enum class Mode { Play, Image, Tiles, Stitch, Export };

const char* modeName(Mode m) {
    switch (m) {
        case Mode::Image:  return "image";
        case Mode::Tiles:  return "tiles";
        case Mode::Stitch: return "stitch";
        case Mode::Export: return "export";
        default:           return "";
    }
}

// ── 帮助 ─────────────────────────────────────────────────────────────────────
// 每组一屏；开发开关与环境变量钩子只在 --help --all 里出现。
void printHelp(Mode mode, bool all) {
    switch (mode) {
    case Mode::Image:
        std::fprintf(stderr,
            "adocao image <out.png> --level <谱> [选项]      导出一张图，一条命令\n"
            "\n"
            "  默认走**矢量全景**（真无头、不碰 GL、5 秒出 16K）；加 --1px 走 1px=1tile 瓦片路线。\n"
            "\n"
            "  尺寸 / 路线:\n"
            "    --size WxH           矢量画布（默认 4096x4096；16K 用 16384x6616）\n"
            "    --1px                1 层 = 1 像素（内部自己出瓦片→拼接；巨谱要跑几小时）\n"
            "    --scale N            仅 --1px：块内取**最亮**降采样（细线不消失，但会块状量化）\n"
            "    --1bit               仅**单色谱**：写成 1-bit 索引色（体积 1/32；颜色多于两种会塌）\n"
            "    --keep-tiles <dir>   保留中间瓦片（默认临时目录，成功后自动删除）\n"
            "  外观:\n"
            "    --time-color         按谱面时间六档彩虹（否则沿进度渐变）\n"
            "    --bg <hex>|transparent   --padding F（默认 0 = 贴边；给正数才留白）   --thickness N（<=1 = 1px 硬线）\n"
            "    --tiff-layout tile|strip  --tiff-compress deflate|zstd（仅 .tif 输出；默认 tile + zstd）\n"
            "    （--size/--bg/--padding/--thickness/--native 只对矢量路线生效；--1px 不读取它们）\n"
            "    --range A-B          只画第 A..B 层（看密集“结”）   --native  1 像素 = 1 世界单位\n"
            "  资源:\n"
            "    --threads N          线程数（默认 4 = 2P+2E；stitch/mono 用）\n"
            "\n"
            "  例：adocao image ~/16k.png --level \"<谱>\" --size 16384x6616 --time-color --thickness 1\n");
        return;
    case Mode::Tiles:
        std::fprintf(stderr,
            "adocao tiles <dir> --level <谱> [选项]          1px=1tile 瓦片（只写有墨的块）\n"
            "\n"
            "  --block N           分块边长（默认 4096）\n"
            "  --threads N         线程数（默认硬件并发；stitch 默认 4 = 2P+2E）\n"
            "  --time-color        瓦片按谱面时间彩虹着色\n"
            "\n"
            "  瓦片名自带绝对坐标 x%%07lld_y%%07lld_w%%lld_h%%lld.png，拼接时不需要清单。\n"
            "  衔接：adocao stitch <dir> <out.png>（1-bit 单色请用 adocao image --1px --1bit）\n");
        return;
    case Mode::Stitch:
        std::fprintf(stderr,
            "adocao stitch <dir> <out.png> [选项]            把 tiles 的瓦片拼成一张 PNG\n"
            "\n"
            "  --scale N           N>1 整数盒式降采样，取块内**最亮**（细线不会消失，但会块状\n"
            "                      量化 → 高倍看是阶梯）；N=1 走并行拼接\n"
            "  --threads N         线程数（默认 4 = 2P+2E，用 macOS QoS 分核）\n"
            "\n"
            "  测试钩子：ADOCAO_STITCH_Y0 / _ROWS 只输出源行区间（用于与串行路径逐行对拍）、\n"
            "            ADOCAO_STITCH_SEQ=1 强制旧的串行流式路径。\n");
        return;
    case Mode::Export:
        std::fprintf(stderr,
            "adocao export --level <谱>                      导出该谱的 hitsound 混音 WAV\n"
            "\n"
            "  以前是 `--export` 开关，现在只有这一个入口。\n"
            "  强制 hitsound 类型：--force-hitsound [TYPE]；raw-pcm = 把每层音量当 PCM 直通。\n"
        );
        return;
    default: break;
    }

    std::fprintf(stderr,
        "ADOCAO — A Dance of Fire and Ice 谱面查看器\n"
        "\n"
        "用法:\n"
        "  adocao                                   打开向导\n"
        "  adocao <谱.adofai> [选项]                 直接播放\n"
        "  adocao export --level <谱>                导出 hitsound WAV\n"
        "  adocao image  <out.png>    --level <谱>   导出一张图（默认矢量；--1px 瓦片路线）\n"
        "  adocao tiles  <dir>        --level <谱>   只出瓦片（进阶）\n"
        "  adocao stitch <dir> <out.png>             只拼瓦片（进阶）\n"
        "\n"
        "播放选项:\n"
        "  --level <file>  --music <file>  --width N  --height N  --fullscreen\n"
        "     （--width/--height 是**窗口点尺寸**；抓帧时按物理像素）\n"
        "  --fill <hex>  --stroke <hex>  --bg <hex>  --no-auto-stroke\n"
        "  --msaa N                                 抗锯齿采样数（0/2/4/8）\n"
        "  --windowed | --borderless                窗口 / 无边框全屏（默认 Borderless；= osu! 的 Borderless 语义）\n"
        "  --no-hitsound  --force-hitsound [TYPE]  --auto-play  --no-trail\n"
        "  --manual-zoom                            手动缩放：谱面 zoom 事件不再生效（播放中键盘 Z 切换）\n"
        "  --show-all-tiles                          忽略 appear/disappear，显示全部砖（= 编辑器全图视角，诊断/对拍用）\n"
        "  --capture-fit-all                         抓帧时相机包住全部砖（复现编辑器全图构图）\n"
        "  --start-at SEC            播放从该时刻开始（等价于选砖后按空格；含音乐 seek）\n"
        "  --cull-block N            剔除的粗块粒度（层/块，默认 4096；0 = 关闭索引走全扫）\n"
        "  --trail-duration SEC | --trail-tiles N   拖尾长度（二选一，默认关）\n"
        "  --trail-sample-rate N | --trail-target-fps N            固定 / 自适应采样率\n"
        "  --trail-samples-per-tile N  --trail-rate-min N  --trail-rate-max N\n"
        "  --trail-sagitta PX        按每一采样点的折线偏离不超过 PX 像素反推采样率（随 zoom 自适应；0=关）\n"
        "\n"
        "全局:\n"
        "  --progress | --no-progress               进度（默认：stderr 是终端才显示）\n"
        "  -h, --help [--all]                       这份帮助 / 含开发选项与环境变量钩子\n");
    if (all) {
        std::fprintf(stderr,
            "\n开发:\n"
            "  --debug                                  调试控制台 + 默认关 hitsounds\n"
            "  --capture <out.png> [--capture-time SEC | --capture-tile N] [--capture-zoom Z]\n"
            "            [--capture-camera]   # 抓帧也走关卡相机（settings + MoveCamera；此时 zoom 由相机决定）\n"
            "                                           确定性抓一帧写 PNG 后退出（像素 diff 用）\n"
            "  --seq <dir> [--seq-fps N] [--seq-start SEC] [--seq-end SEC] [--seq-png-level N]\n"
            "                                           逐帧渲染成 frame_000001.png 序列后退出（视频导出用）。\n"
            "                                           时间由帧号推进 → 与播放速度无关，慢机器只花更久、不丢帧；\n"
            "                                           默认走关卡相机（settings + MoveCamera）。\n"
            "                                           编码交给 tools/render_video.py（ffmpeg，默认 NVENC）。\n"
            "  --seq -                                   同上，但把 rawvideo（RGBA8，左上原点）**直接写 stdout**，\n"
            "                                           不落盘、不编 PNG：\n"
            "                                           adocao --seq - … | ffmpeg -f rawvideo -pix_fmt rgba \\\n"
            "                                             -s WxH -r FPS -i - -c:v hevc_nvenc out.mp4\n"
            "\n环境变量（测试/调参钩子，正常不用）:\n"
            "  ADOCAO_MIX_THREADS  ADOCAO_FORCE_DOM_PARSE  ADOCAO_PARSE_PIECES  ADOCAO_WINDOW_KB\n"
            "  ADOCAO_WINDOW_REQUIRE  ADOCAO_FAST_REQUIRE  ADOCAO_WHOLE_DECOMPRESS  ADOCAO_STITCH_*\n");
    } else {
        std::fprintf(stderr, "\n（--help --all 另列开发开关）\n");
    }
}

// 关了子命令之后旧开关会被判"未知" —— 直接告诉他新写法，别让他去猜。
bool migrationHint(const char* flag) {
    struct { const char* old; const char* now; } kMap[] = {
        { "--export",          "adocao export --level <谱>" },
        { "--map",             "adocao image <out.png> --level <谱>" },
        { "--map-size",        "adocao image ... --size WxH" },
        { "--map-bg",          "adocao image ... --bg <hex>|transparent" },
        { "--map-time-color",  "adocao image ... --time-color（tiles 也有）" },
        { "--map-padding",     "adocao image ... --padding F" },
        { "--map-thickness",   "adocao image ... --thickness N" },
        { "--map-tiles",       "adocao image ... --range A-B" },
        { "--map-native",      "adocao image ... --native" },
        { "--map-native-all",  "adocao image ... --1px（或 adocao tiles <dir>）" },
        { "--map-block",       "adocao image ... --block N" },
        { "--map-threads",     "--threads N（image/tiles/stitch 都接）" },
        { "--map-stitch",      "adocao stitch <dir> <out.png>" },
        { "--map-stitch-scale","adocao stitch ... --scale N" },
        { "--map-mono",        "adocao image ... --1px --1bit" },
    };
    for (const auto& e : kMap) {
        if (std::strcmp(flag, e.old) == 0) {
            std::fprintf(stderr, "  新写法: %s\n", e.now);
            return true;
        }
    }
    return false;
}

int usageErr(Mode m, const char* msg) {
    std::fprintf(stderr, "%s\n", msg);
    if (m == Mode::Play) std::fprintf(stderr, "用 `adocao --help` 看用法。\n");
    else                 std::fprintf(stderr, "用 `adocao %s --help` 看用法。\n", modeName(m));
    return 1;
}

}  // namespace

int main(int argc, char* argv[]) {
    // 压缩容器（.adofai.xz/.zst）的解压实现：core 只认接口，这里把 archive 模块注册进去。
    // 必须在任何 loadFromFile 之前 —— GUI 与无头子命令（image/tiles/stitch/export）都走这里。
    adofai::archive::install();
    // 资产布局（zip 名 / data 目录 / 搜索根 / hitsounds 目录）：GUI、CLI、无头三条路都要，
    // 所以放在 main 顶部一次配好（以前只在 runApplication 里配，走 --level 的 CLI 路径漏了）。
    configureAssetPaths();
    bool debug = false;
    Mode mode = Mode::Play;
    int argStart = 1;

    if (argc > 1) {                                  // 子命令识别（只认第一参数）
        const char* a = argv[1];
        if      (std::strcmp(a, "image") == 0)  { mode = Mode::Image;  argStart = 2; }
        else if (std::strcmp(a, "tiles") == 0)  { mode = Mode::Tiles;  argStart = 2; }
        else if (std::strcmp(a, "stitch") == 0) { mode = Mode::Stitch; argStart = 2; }
        else if (std::strcmp(a, "export") == 0) { mode = Mode::Export; argStart = 2; }
        else if (std::strcmp(a, "json") == 0 || std::strcmp(a, "debug") == 0) {
            // 曾经有一版把"容器 → 明文"做成命令；ADOCAO 不做导出，工具只在 tests/ 里。
            std::fprintf(stderr,
                         "`%s` 不是命令。ADOCAO 不提供导出功能；\n"
                         "容器 → 明文只用于验证无损，工具在 tests/（ctest adocao_v7_roundtrip_json），\n"
                         "对外规范见 docs/adocao-export.md。\n", a);
            return 2;
        }
        else if (std::strcmp(a, "map") == 0 || std::strcmp(a, "mono") == 0) {
            std::fprintf(stderr, "`%s` 已并入 image：\n  adocao image <out.png> --level <谱>%s\n",
                         a, std::strcmp(a, "mono") == 0 ? " --1px --1bit" : "");
            return 2;
        }
    }

    LauncherConfig cli;
    std::vector<std::string> pos;                    // 子命令的位置参数（out.png / dir …）
    // 无头族选项
    std::string size, bg, range, keepTiles;
    bool native = false, timeColor = false, onePx = false, oneBit = false;
    float padding = -1.0f, thickness = -1.0f;        // <0 = 用默认
    std::string tiffLayout = "tile", tiffCompress = "zstd";      // 布局默认 tile（用户拍板）；压缩默认 zstd（比 deflate 小一半）
    int block = 4096, threads = 0, scale = 1, progressForce = 0;
    // CLI-FLAGS-BEGIN —— scripts/check-cli-help.sh 只在这个区间里找开关名
    for (int i = argStart; i < argc; i++) {
        const char* a = argv[i];
        if (std::strcmp(a, "-h") == 0 || std::strcmp(a, "--help") == 0) {
            bool all = false;                        // --help --all 才列开发开关
            for (int j = i + 1; j < argc; ++j) if (std::strcmp(argv[j], "--all") == 0) all = true;
            printHelp(mode, all);
            return 0;                                // 在任何 GL 初始化之前返回
        }
        else if (std::strcmp(a, "--progress") == 0)    progressForce = 1;
        else if (std::strcmp(a, "--no-progress") == 0) progressForce = -1;
        else if (a[0] != '-')                          { pos.push_back(a); continue; }

        // ── 播放 / 导出（语法与老版本完全一致；--export 也仍然可用）
        else if (mode == Mode::Play || mode == Mode::Export) {
                 if (std::strcmp(a, "--debug") == 0)          debug = true;
            else if (std::strcmp(a, "--level") == 0     && i+1<argc) cli.levelPath = resolveLevelPath(argv[++i]);
            else if (std::strcmp(a, "--music") == 0     && i+1<argc) cli.musicPath = argv[++i];
            else if (std::strcmp(a, "--width") == 0     && i+1<argc) cli.resolutionW = atoi(argv[++i]);
            else if (std::strcmp(a, "--height") == 0    && i+1<argc) cli.resolutionH = atoi(argv[++i]);
            else if (std::strcmp(a, "--fullscreen") == 0)           { cli.fullscreen = true; cli.windowMode = 1; }
            else if (std::strcmp(a, "--windowed") == 0)             { cli.fullscreen = false; cli.windowMode = 0; }
            else if (std::strcmp(a, "--borderless") == 0)           { cli.fullscreen = true;  cli.windowMode = 1; }
            else if (std::strcmp(a, "--fill") == 0      && i+1<argc) { cli.trackFillColor = argv[++i]; cli.trackColorOverride = true; }
            else if (std::strcmp(a, "--stroke") == 0    && i+1<argc) { cli.trackStrokeColor = argv[++i]; cli.trackColorOverride = true; }
            else if (std::strcmp(a, "--bg") == 0        && i+1<argc) { cli.backgroundColor = argv[++i]; cli.bgExplicit = true; }
            else if (std::strcmp(a, "--no-auto-stroke") == 0)        cli.autoStroke = false;
            else if (std::strcmp(a, "--no-hitsound") == 0)           cli.enableHitsounds = false;
            else if (std::strcmp(a, "--force-hitsound") == 0) {
                if (i+1 < argc && argv[i+1][0] != '-') {
                    cli.forceHitsoundType = argv[++i];
                    // 类型表与向导共用（app/HitsoundTypes.hpp），避免两份清单漂移
                    bool ok = false;
                    for (const char* t : kHitsoundTypes) if (cli.forceHitsoundType == t) { ok = true; break; }
                    if (!ok) { LOG_W("Unknown hitsound type '%s', defaulting to Kick", cli.forceHitsoundType.c_str()); cli.forceHitsoundType = "Kick"; }
                } else {
                    cli.forceHitsoundType = "Kick";
                }
            }
            else if (std::strcmp(a, "--auto-play") == 0)             cli.autoPlay = true;
            else if (std::strcmp(a, "--start-at") == 0 && i+1<argc)    cli.startAt = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--msaa") == 0 && i+1<argc)      cli.msaaSamples = atoi(argv[++i]);
            else if (std::strcmp(a, "--no-trail") == 0)              cli.showTrail = false;
            else if (std::strcmp(a, "--manual-zoom") == 0)           cli.manualZoom = true;
            else if (std::strcmp(a, "--show-all-tiles") == 0)        cli.showAllTiles = true;
            else if (std::strcmp(a, "--capture-fit-all") == 0)       cli.captureFitAll = true;
            else if (std::strcmp(a, "--cull-block") == 0 && i+1<argc) cli.cullBlockFloors = atoi(argv[++i]);
            else if (std::strcmp(a, "--capture") == 0 && i+1<argc)      cli.capturePath = argv[++i];
            else if (std::strcmp(a, "--capture-time") == 0 && i+1<argc) cli.captureTime = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--capture-tile") == 0 && i+1<argc) {
                // 2^31−1 层目标 #0：`atoi` 溢出是 UB（层号 > 2^31−1 会被静默算错），
                // 所以显式解析 + 范围检查 + 明确报错。
                char* endp = nullptr;
                const long long v = std::strtoll(argv[++i], &endp, 10);
                if (!endp || endp == argv[i] || *endp != '\0' || v < 0 || v > 2147483647LL) {
                    std::fprintf(stderr,
                                 "--capture-tile 需要一个 0..2147483647 的整数（给的是 '%s'）\n",
                                 argv[i]);
                    std::exit(2);
                }
                cli.captureTile = (int)v;
            }
            else if (std::strcmp(a, "--capture-zoom") == 0 && i+1<argc) cli.captureZoom = (float)atof(argv[++i]);
            // 抓帧也走关卡相机（settings + MoveCamera 时间线）；默认关，保住既有像素基线的口径
            else if (std::strcmp(a, "--capture-camera") == 0) cli.captureCamera = true;
            // 视频导出：逐帧渲染到目录（离线、与播放速度无关）。编码由 tools/render_video.py 调 ffmpeg 完成
            else if (std::strcmp(a, "--seq") == 0 && i+1<argc)           cli.seqDir = argv[++i];
            else if (std::strcmp(a, "--seq-fps") == 0 && i+1<argc)       cli.seqFps = atof(argv[++i]);
            else if (std::strcmp(a, "--seq-start") == 0 && i+1<argc)     cli.seqStart = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--seq-end") == 0 && i+1<argc)       cli.seqEnd = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--seq-png-level") == 0 && i+1<argc) cli.seqPngLevel = atoi(argv[++i]);
            else if (std::strcmp(a, "--trail-duration") == 0 && i+1<argc) cli.trailDuration = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--trail-sample-rate") == 0 && i+1<argc) { cli.trailSampleRate = (float)atof(argv[++i]); cli.trailAdaptive = false; }
            else if (std::strcmp(a, "--trail-target-fps") == 0 && i+1<argc) { cli.trailTargetFps = (float)atof(argv[++i]); cli.trailAdaptive = true; }
            else if (std::strcmp(a, "--trail-rate-min") == 0 && i+1<argc) cli.trailRateMin = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--trail-rate-max") == 0 && i+1<argc) cli.trailRateMax = (float)atof(argv[++i]);
            // 采样率随"每秒走过的轨道"放大（步进 + 该层相对角扫过的弧），取代固定 Hz
            else if (std::strcmp(a, "--trail-samples-per-tile") == 0 && i+1<argc) { cli.trailSamplesPerTile = (float)atof(argv[++i]); cli.trailPerTile = true; }
            // 拖尾按"层数"而不是秒数计量（0.4s 在 BPM 1.5M 的谱上是几万层）
            else if (std::strcmp(a, "--trail-tiles") == 0 && i+1<argc) { cli.trailTiles = (float)atof(argv[++i]); cli.trailLengthInTiles = true; }
            else if (std::strcmp(a, "--trail-sagitta") == 0 && i+1<argc) { cli.trailSagitta = (float)atof(argv[++i]); }
            else goto unknown;
        }
        // ── adocao image <out.png> --level <谱> [--1px [--scale N] [--1bit]]
        else if (mode == Mode::Image) {
                 if (std::strcmp(a, "--level") == 0      && i+1<argc) cli.levelPath = resolveLevelPath(argv[++i]);
            else if (std::strcmp(a, "--size") == 0       && i+1<argc) size = argv[++i];
            else if (std::strcmp(a, "--bg") == 0         && i+1<argc) bg = argv[++i];
            else if (std::strcmp(a, "--time-color") == 0)             timeColor = true;
            else if (std::strcmp(a, "--padding") == 0    && i+1<argc) padding = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--thickness") == 0  && i+1<argc) thickness = (float)atof(argv[++i]);
            else if (std::strcmp(a, "--tiff-layout") == 0   && i+1<argc) tiffLayout = argv[++i];
            else if (std::strcmp(a, "--tiff-compress") == 0 && i+1<argc) tiffCompress = argv[++i];
            else if (std::strcmp(a, "--range") == 0      && i+1<argc) range = argv[++i];
            else if (std::strcmp(a, "--native") == 0)                 native = true;
            else if (std::strcmp(a, "--1px") == 0)                    onePx = true;
            else if (std::strcmp(a, "--1bit") == 0)                   oneBit = true;   // 隐含 --1px
            else if (std::strcmp(a, "--scale") == 0      && i+1<argc) scale = atoi(argv[++i]);
            else if (std::strcmp(a, "--block") == 0      && i+1<argc) block = atoi(argv[++i]);
            else if (std::strcmp(a, "--threads") == 0    && i+1<argc) threads = atoi(argv[++i]);
            else if (std::strcmp(a, "--keep-tiles") == 0 && i+1<argc) keepTiles = argv[++i];
            else goto unknown;
        }
        // ── adocao tiles <dir> --level <谱>
        else if (mode == Mode::Tiles) {
                 if (std::strcmp(a, "--level") == 0 && i+1<argc) cli.levelPath = resolveLevelPath(argv[++i]);
            else if (std::strcmp(a, "--block") == 0 && i+1<argc) block = atoi(argv[++i]);
            else if (std::strcmp(a, "--threads") == 0 && i+1<argc) threads = atoi(argv[++i]);
            else if (std::strcmp(a, "--time-color") == 0) timeColor = true;
            else goto unknown;
        }
        // ── adocao stitch <dir> <out.png> / adocao mono <dir> <out.png>
        else if (mode == Mode::Stitch) {
                 if (std::strcmp(a, "--scale") == 0 && i+1<argc) scale = atoi(argv[++i]);
            else if (std::strcmp(a, "--threads") == 0 && i+1<argc) threads = atoi(argv[++i]);
            else goto unknown;
        }
        else goto unknown;

        continue;
    unknown:
        if (a[0] == '-' && a[1] == '-' && a[2] == '\0') continue;   // 单独的 "--" 按约定忽略
        if (a[0] == '-' && a[1] == '-' && a[2] != '\0') {
            std::fprintf(stderr, "未知选项: %s（%s 模式）\n", a, mode == Mode::Play ? "播放" : modeName(mode));
            if (!migrationHint(a)) {
                if (mode == Mode::Play) std::fprintf(stderr, "用 `adocao --help` 看全部开关。\n");
                else std::fprintf(stderr, "用 `adocao %s --help` 看该子命令的开关。\n", modeName(mode));
            }
            return 2;
        }
        std::fprintf(stderr, "无法解析的参数: %s\n", a);
        return 2;
    }
    if (cli.resolutionW <= 0 || cli.resolutionH <= 0) {
        std::fprintf(stderr, "--width/--height 必须是正整数（收到 %dx%d）\n", cli.resolutionW, cli.resolutionH);
        return 2;
    }
    // CLI-FLAGS-END

    {   // 默认：stderr 是终端就显示；--progress 强制显示（管道/后台也能看）
        bool tty = false;
#ifdef _WIN32
        tty = _isatty(_fileno(stderr)) != 0;
#else
        tty = isatty(fileno(stderr)) != 0;
#endif
        progress::enable(progressForce > 0 || (progressForce == 0 && tty));
    }

    // ── 子命令分发（都在任何 GL 初始化之前）
    if (mode == Mode::Image) {
        if (pos.size() < 1)        return usageErr(mode, "adocao image 需要 <输出.png>");
        if (cli.levelPath.empty()) return usageErr(mode, "adocao image 需要 --level <谱>");
        const std::string& outPng = pos[0];
        if (!onePx && !oneBit)     // 默认：矢量全景，一条命令直接出图
            return exportLevelMap(cli.levelPath, outPng, size, bg, range, native, timeColor,
                                  padding, thickness, tiffLayout, tiffCompress);
        if (oneBit && scale != 1)  std::fprintf(stderr, "提示：--scale 对 --1bit 无效（索引色不做降采样）\n");
        // 1px=1tile：内部出瓦片 → 拼接（或 1-bit 索引色）→ 清中间产物
        namespace fs = std::filesystem;
        const std::string tmp = keepTiles.empty()
            ? (fs::temp_directory_path() /
               ("adocao-tiles-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))).string()
            : keepTiles;
        std::error_code ec;
        fs::create_directories(tmp, ec);
        std::fprintf(stderr, "1px=1tile：出瓦片到 %s（完成后%s）\n", tmp.c_str(),
                     keepTiles.empty() ? "删除" : "保留");
        const int rc = exportLevelMapNativeAll(cli.levelPath, tmp, range, block, threads, timeColor);
        if (rc != 0) return rc;
        const int rc2 = oneBit ? exportLevelMapMono1(tmp, outPng, threads)
                               : stitchLevelMapTiles(tmp, outPng, scale, threads);
        if (keepTiles.empty()) fs::remove_all(tmp, ec);
        return rc2;
    }
    if (mode == Mode::Stitch) {
        if (pos.size() < 2) return usageErr(mode, "adocao stitch 需要 <瓦片目录> <输出.png>");
        return stitchLevelMapTiles(pos[0], pos[1], scale, threads);
    }
    if (mode == Mode::Tiles) {
        if (pos.size() < 1)        return usageErr(mode, "adocao tiles 需要 <输出目录>");
        if (cli.levelPath.empty()) return usageErr(mode, "adocao tiles 需要 --level <谱>");
        return exportLevelMapNativeAll(cli.levelPath, pos[0], range, block, threads, timeColor);
    }
    if (mode == Mode::Export) cli.exportHitsounds = true;

    // 播放模式的位置参数 = 谱面（等价于 --level，方便 `adocao x.adofai`）
    if (mode == Mode::Play && !pos.empty() && cli.levelPath.empty())
        cli.levelPath = resolveLevelPath(pos[0]);

    // 抓帧必须是**确定性**的（AGENTS：不走 wall clock / 音频 / **帧时间反馈**），但拖尾的自适应
    // 采样率正是由测得的帧时间驱动的 → 同一帧在不同性能的构建上会画出**不同长度**的拖尾。
    // 2026-10 真踩过：一个数值逐位相同、只省内存的改动，因为快了几毫秒，让 51 个抓帧状态里 31 个变色。
    if (!cli.capturePath.empty()) cli.trailAdaptive = false;

    // ── 视频导出（--seq）───────────────────────────────────────────────────
    // 与抓帧同一条确定性要求（拖尾采样率必须钉死），另外：
    //   * 默认走**关卡相机**（settings + MoveCamera）—— 视频才是"玩的时候看到的样子"；
    //   * 与 --capture 互斥（一个写单帧、一个写序列，混着来只会互相踩路径）；
    //   * fps 必须在 (0, 1000]；--seq-end 若给了就必须 > --seq-start。
    if (!cli.seqDir.empty()) {
        if (!cli.capturePath.empty())
            return usageErr(mode, "--seq（视频序列）与 --capture（单帧）不能同时用");
        if (cli.levelPath.empty())
            return usageErr(mode, "--seq 需要 --level <谱>");
        if (!(cli.seqFps > 0.0) || cli.seqFps > 1000.0) {
            std::fprintf(stderr, "--seq-fps 必须在 (0, 1000] 之间（给的是 %g）\n", cli.seqFps);
            return 2;
        }
        if (cli.seqEnd > 0.0f && cli.seqEnd <= cli.seqStart) {
            std::fprintf(stderr, "--seq-end (%.3f) 必须大于 --seq-start (%.3f)\n",
                         (double)cli.seqEnd, (double)cli.seqStart);
            return 2;
        }
        cli.trailAdaptive = false;   // 帧时间反馈不许进视频帧（否则慢机器会得到不同的拖尾）
        if (!cli.captureCamera) {
            cli.captureCamera = true;
            cli.captureFitAll = false;   // 全图构图与运镜冲突：视频优先运镜
        }
        // 这里还在 Logger::init() 之前（它在 runApplicationFromCLI 里），只能直接打 stderr
        std::fprintf(stderr, "seq: 目录=%s fps=%.3f 起=%.3fs 止=%s png_level=%d\n",
                     cli.seqDir.c_str(), cli.seqFps, (double)cli.seqStart,
                     cli.seqEnd > 0.0f ? "指定" : "谱面末尾", cli.seqPngLevel);
    }
    if (!cli.levelPath.empty()) return runApplicationFromCLI(cli, debug);
    return runApplication(debug);
}
