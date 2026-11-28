#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ADOCAO 视频导出 —— 交互式客户端（把 adocao 的 PNG 帧序列 + PATH 里的 ffmpeg 串起来）

设计要点
--------
* **渲染与播放速度无关**：帧由 `adocao --seq` 按帧号推进生成（第 i 帧 = start + i/fps），
  跟实时播放、显示器刷新、机器快慢都无关。慢机器只是花更久，不会掉帧、不会变速。
* **直接走管道**：`adocao --seq -` 把 RGBA 原始帧写到 stdout，ffmpeg 从 stdin 吃。
  不落盘、不编 PNG，省掉 PNG 编码 + 解码两道（实测 1080p 从 ~11 帧/秒 提到 ~97 帧/秒）。
  只有 `--keep-frames` 时才退回 PNG 序列（留档 / 只换编码参数再编一次）。
* **编码用显卡**：探测 ffmpeg 里可用的 NVENC（hevc_nvenc / h264_nvenc / av1_nvenc），
  失败自动退回 libx265 / libx264（CPU）。探测是"真编 1 帧"，不是只看 `-encoders` 列表
  ——列表里有的编码器驱动不认时会直接拒跑。
* **音画同步**：`settings.offset`(ms) 的语义是"关卡时间 0 ↔ 歌曲 offset 处"，
  所以音频从 `start + offset/1000` 起切，和画面对齐。

用法
----
    python tools/render_video.py                      # 交互式（一路回车用默认值）
    python tools/render_video.py 谱面.adofai -o out.mp4 --fps 60 --size 1920x1080
    python tools/render_video.py 谱面.adofai --encoder hevc_nvenc --quality 18 --start 12.5 --end 40

依赖：Python 3.8+（仅标准库）+ 已构建好的 `build/ADOCAO.exe` + PATH 里的 ffmpeg。
"""

from __future__ import annotations

import argparse
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_EXE = REPO_ROOT / "build" / "ADOCAO.exe"

# 画质档：NVENC 用 -cq（数值越小越清晰），x26x 用 -crf（同理）
QUALITY_PRESETS = {
    "1": ("极高（体积大）", 16),
    "2": ("高（推荐）", 19),
    "3": ("中等", 23),
    "4": ("小体积", 28),
}

ENCODER_LABELS = {
    "hevc_nvenc": "HEVC / H.265 · NVIDIA NVENC（显卡编码，推荐）",
    "h264_nvenc": "H.264 · NVIDIA NVENC（兼容性最好）",
    "av1_nvenc": "AV1 · NVIDIA NVENC（仅 40 系及更新）",
    "libx265": "HEVC / H.265 · CPU（libx265，慢但通用）",
    "libx264": "H.264 · CPU（libx264）",
}


# ───────────────────────────── 小工具 ─────────────────────────────

def eprint(*a, **k):
    print(*a, file=sys.stderr, **k)


def ask(prompt: str, default: str = "") -> str:
    """带默认值的输入；空输入 = 默认值。Ctrl+C / EOF 直接退出。"""
    suffix = f" [{default}]" if default else ""
    try:
        v = input(f"{prompt}{suffix}: ").strip().strip('"').strip("'")
    except (EOFError, KeyboardInterrupt):
        print()
        raise SystemExit(130)
    return v or default


def ask_choice(prompt: str, options: list[tuple[str, str]], default_key: str) -> str:
    print()
    for key, label in options:
        mark = " (默认)" if key == default_key else ""
        print(f"  {key}) {label}{mark}")
    while True:
        v = ask(prompt, default_key)
        if any(k == v for k, _ in options):
            return v
        eprint(f"  请输入 {', '.join(k for k, _ in options)} 之一")


def human_bytes(n: float) -> str:
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024 or unit == "TB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1024
    return f"{n:.1f} TB"


def parse_size(s: str) -> tuple[int, int]:
    m = re.fullmatch(r"\s*(\d+)\s*[xX×]\s*(\d+)\s*", s or "")
    if not m:
        raise ValueError(f"分辨率要写成 WxH（例如 1920x1080），收到 {s!r}")
    w, h = int(m.group(1)), int(m.group(2))
    if w < 16 or h < 16 or w % 2 or h % 2:
        raise ValueError("宽高必须是 ≥16 的偶数（H.264/HEVC 的 4:2:0 要求偶数）")
    return w, h


def run(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace", **kw)


# ─────────────────────── 谱面信息 / 音频定位 ───────────────────────

def load_chart_settings(chart: Path) -> dict:
    """读 settings（明文或 .xz/.zst 容器都试）。失败返回 {}，不阻断渲染。"""
    data = None
    try:
        raw = chart.read_bytes()
    except OSError:
        return {}
    if raw[:6] == b"\xfd7zXZ\x00":
        try:
            import lzma
            data = lzma.decompress(raw)
        except Exception:
            data = None
    elif raw[:4] == b"\x28\xb5\x2f\xfd":
        try:
            import zstandard  # 可选
            data = zstandard.ZstdDecompressor().decompress(raw)
        except Exception:
            data = None
    else:
        data = raw
    if not data:
        return {}
    # 大谱面（几十上百 MB，例如 EX4096 那种 200 MB 的）整份 json.load 会吃几 GB 内存，
    # 而这里只要 settings 里那几个标量 —— 头尾各扫 512 KB 用正则捞即可。
    if len(data) > 20 * 1024 * 1024:
        text = data[:524288].decode("utf-8", "replace") + data[-524288:].decode("utf-8", "replace")
        out: dict = {}
        for k, cast in (("bpm", float), ("offset", float), ("pitch", float),
                        ("countdownTicks", int), ("startTile", int)):
            m = re.search(rf'"{k}"\s*:\s*(-?[\d.]+)', text)
            if m:
                try:
                    out[k] = cast(m.group(1))
                except ValueError:
                    pass
        m = re.search(r'"song"\s*:\s*"((?:[^"\\]|\\.)*)"', text)
        if m:
            out["song"] = m.group(1)
        if re.search(r'"separateCountdownTime"\s*:\s*true', text):
            out["separateCountdownTime"] = True
        return out
    try:
        obj = json.loads(data.decode("utf-8-sig", "replace"))
    except Exception:
        return {}
    return obj.get("settings", {}) or {}


def find_audio(chart: Path, settings: dict) -> Path | None:
    """按 settings.song 在谱面目录里找音频（找不到就返回 None，成片无音轨）。"""
    song = str(settings.get("song") or "").strip()
    bases = [chart.parent, chart.parent.parent]
    exts = [".mp3", ".ogg", ".wav", ".m4a", ".flac", ".opus"]
    if song:
        cand = Path(song)
        if cand.suffix.lower() in exts:
            for b in bases:
                p = b / cand.name
                if p.exists():
                    return p
        for b in bases:
            for e in exts:
                p = b / f"{song}{e}"
                if p.exists():
                    return p
    # 兜底：目录里唯一一个音频文件就认它
    found = []
    for e in exts:
        found += list(chart.parent.glob(f"*{e}"))
    return found[0] if len(found) == 1 else None


# ─────────────────────────── ffmpeg / 编码器 ───────────────────────────

def ffmpeg_exe() -> str:
    exe = shutil.which("ffmpeg")
    if not exe:
        eprint("✗ PATH 里没有 ffmpeg。装一个（winget install Gyan.FFmpeg）或把它加进 PATH。")
        raise SystemExit(2)
    return exe


def probe_encoders(ffmpeg: str) -> list[str]:
    """返回**真的能用**的编码器（列表里有 ≠ 驱动认）。按优先级排序。"""
    listed = run([ffmpeg, "-hide_banner", "-encoders"]).stdout or ""
    order = ["hevc_nvenc", "h264_nvenc", "av1_nvenc", "libx265", "libx264"]
    usable = []
    for enc in order:
        if not re.search(rf"\b{enc}\b", listed):
            continue
        # 真编 4 帧 —— 驱动/显卡不支持会当场失败。
        # 尺寸必须够大：NVENC 对 HEVC 有最小分辨率要求（64x64 会被拒：
        # "Frame dimensions are less than the minimum supported value"），据此误判成"没有显卡编码"。
        cmd = [ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi",
               "-i", "color=c=black:s=512x512:d=0.2", "-frames:v", "4", "-c:v", enc]
        if enc.endswith("_nvenc"):
            cmd += ["-preset", "p1"]
        if enc in ("libx264", "libx265"):
            cmd += ["-preset", "ultrafast"]
        cmd += ["-f", "null", "-"]
        r = run(cmd)
        if r.returncode == 0:
            usable.append(enc)
    return usable


def encoder_option_names(ffmpeg: str, enc: str) -> set[str]:
    """该编码器认识的选项名。

    ffmpeg 在 5.x/6.x 之间把 NVENC 的选项从下划线改成了连字符
    （`-spatial_aq` → `-spatial-aq`）。写死任何一套，换台机器就报
    `Unrecognized option`，所以这里按 `-h encoder=` 的真实表来筛。
    """
    txt = run([ffmpeg, "-hide_banner", "-h", f"encoder={enc}"]).stdout or ""
    return set(re.findall(r"^\s+-([A-Za-z0-9_.:-]+)\s", txt, re.M))


def encoder_args(ffmpeg: str, enc: str, quality: int, fps: float,
                 size: tuple[int, int]) -> list[str]:
    w, h = size
    avail = encoder_option_names(ffmpeg, enc)

    def pick(name: str, value: str) -> list[str]:
        return [f"-{name}", value] if name in avail else []

    if enc.endswith("_nvenc"):
        # p7 = 最慢/画质最好；离线渲染不在乎速度，AQ + lookahead 是白拿的画质
        args = ["-c:v", enc]
        args += pick("preset", "p7") + pick("tune", "hq")
        args += pick("rc", "vbr") + pick("cq", str(quality)) + pick("b:v", "0")
        args += pick("spatial-aq", "1") + pick("temporal-aq", "1")
        args += pick("rc-lookahead", "32")
        args += pick("g", str(max(2, int(round(fps * 2))))) + pick("bf", "3")
        if enc == "hevc_nvenc":
            args += pick("profile", "main") + ["-tag:v", "hvc1"]
        elif enc == "h264_nvenc":
            args += pick("profile", "high")
        elif enc == "av1_nvenc":
            args += pick("profile", "main")
    else:
        args = ["-c:v", enc, "-preset", "slow", "-crf", str(quality)]
        if enc == "libx265":
            args += ["-tag:v", "hvc1"] + pick("x265-params", "log-level=error")
    args += ["-pix_fmt", "yuv420p", "-movflags", "+faststart"]
    _ = (w, h)
    return args


# ───────────────────────────── 渲染阶段 ─────────────────────────────

def _bar(done: int, total: int, t0: float) -> str:
    """一行动态进度（\r 覆盖）。"""
    el = time.time() - t0
    if not total:
        return f"\r  已渲染 {done} 帧  已用 {el:5.1f}s"
    pct = 100.0 * done / total
    filled = int(28 * done / total)
    eta = (el / done * (total - done)) if done else 0.0
    return (f"\r  [{'█' * filled}{'·' * (28 - filled)}] {pct:5.1f}%  "
            f"{done}/{total} 帧  已用 {el:5.1f}s  剩 {eta:5.1f}s   ")


def render_and_encode_pipe(exe: Path, chart: Path, out: Path, size: tuple[int, int],
                           fps: float, start: float, end: float, encoder: str,
                           quality: int, audio: Path | None, audio_start: float,
                           ffmpeg: str, extra: list[str]) -> None:
    """一次成型：adocao 把 RGBA 帧写 stdout，ffmpeg 从 stdin 吃并直接编码。

    没有中间文件 —— 少一次 PNG 编码、少一次 PNG 解码、不占磁盘、不怕临时目录被清。
    代价：想换编码参数只能重渲（要留档就用 --keep-frames 走 PNG 那条路）。
    """
    w, h = size
    a_cmd = [str(exe), "--level", str(chart), "--seq", "-",
             "--seq-fps", f"{fps:g}", "--seq-start", f"{start:g}",
             "--width", str(w), "--height", str(h)]
    if end and end > start:
        a_cmd += ["--seq-end", f"{end:g}"]
    a_cmd += extra

    f_cmd = [ffmpeg, "-hide_banner", "-y", "-loglevel", "error", "-nostats",
             "-f", "rawvideo", "-pix_fmt", "rgba", "-s", f"{w}x{h}",
             "-r", f"{fps:g}", "-i", "-"]
    if audio:
        # 关卡时间 0 ↔ 歌曲 offset 处 → 音频从 start + offset 起切
        f_cmd += ["-ss", f"{max(0.0, audio_start):.3f}", "-i", str(audio)]
    f_cmd += ["-map", "0:v:0"]
    if audio:
        f_cmd += ["-map", "1:a:0"]
    f_cmd += encoder_args(ffmpeg, encoder, quality, fps, size)
    if audio:
        # `-af apad` + `-shortest`：谱面比歌长时（尾段本来就没音轨，本谱就长 7 s）
        # 音频补静音、长度由视频 EOF 决定；反过来歌更长时也会在视频结束时收住。
        f_cmd += ["-af", "apad", "-c:a", "aac", "-b:a", "192k", "-ar", "48000",
                  "-ac", "2", "-shortest"]
    f_cmd += [str(out)]

    print(f"\n▶ 渲染 → 管道 → {ENCODER_LABELS.get(encoder, encoder)}  cq={quality}  {w}x{h}@{fps:g}fps")
    print(f"  adocao --seq - …  |  ffmpeg -f rawvideo -pix_fmt rgba -s {w}x{h} -r {fps:g} -i -  →  {out}\n")

    a = subprocess.Popen(a_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        f = subprocess.Popen(f_cmd, stdin=a.stdout, stderr=subprocess.PIPE)
    except Exception:
        a.kill()
        raise
    a.stdout.close()          # 交给 ffmpeg 之后父进程别再持有：EOF/EPIPE 才能正常传播

    err_buf: list[str] = []

    def drain_ffmpeg():
        for ln in io.TextIOWrapper(f.stderr, encoding="utf-8", errors="replace"):
            err_buf.append(ln.rstrip())

    t_err = threading.Thread(target=drain_ffmpeg, daemon=True)
    t_err.start()

    t0 = time.time()
    total = 0
    last_done = 0
    aerr = io.TextIOWrapper(a.stderr, encoding="utf-8", errors="replace")
    for line in aerr:
        line = line.rstrip()
        m = re.match(r"seq-raw: width=(\d+) height=(\d+) fps=([\d.]+) frames=(\d+)", line)
        if m:
            got = (int(m.group(1)), int(m.group(2)))
            if got != size:
                a.kill()
                f.kill()
                eprint(f"\n✗ 渲染尺寸 {got[0]}x{got[1]} 与请求的 {w}x{h} 不一致"
                       "（Windows 上多为 DPI 缩放导致）")
                raise SystemExit(3)
            total = int(m.group(4))
            continue
        m = re.match(r"seq: (\d+)/(\d+) 帧", line)
        if m:
            last_done, total = int(m.group(1)), int(m.group(2))
            sys.stdout.write(_bar(last_done, total, t0))
            sys.stdout.flush()
            continue
        if line.startswith("seq-done:") or line.startswith("seq:"):
            continue          # 这两条已经在进度条里体现，别刷屏

    aerr.close()
    sys.stdout.write(_bar(last_done or total, total or last_done, t0) + "\n")
    sys.stdout.flush()

    f.wait()
    t_err.join(timeout=5)
    rc_a = a.wait()

    if f.returncode != 0:
        eprint("✗ ffmpeg 失败：")
        eprint("\n".join(err_buf[-25:]) or "（ffmpeg 没输出，可能是编码器参数不被接受）")
        raise SystemExit(4)
    if rc_a != 0:
        # 4 = 管道断了（stdout 写不满），通常是 ffmpeg 先退出
        eprint(f"✗ adocao 退出码 {rc_a}"
               + ("（stdout 写不出去 = 下游 ffmpeg 提前退出）" if rc_a == 4 else ""))
        eprint("\n".join(err_buf[-10:]))
        raise SystemExit(3)

    print(f"✓ 完成：{out}  ({human_bytes(out.stat().st_size)}, {last_done} 帧，"
          f"渲染 {time.time() - t0:.1f}s)")


def render_frames(exe: Path, chart: Path, frames_dir: Path, fps: float,
                  start: float, end: float, size: tuple[int, int],
                  png_level: int, extra: list[str]) -> dict:
    """调 adocao --seq 渲染，实时显示进度（数目录里的 PNG，不解析日志）。"""
    frames_dir.mkdir(parents=True, exist_ok=True)
    for old in frames_dir.glob("frame_*.png"):
        old.unlink()

    cmd = [str(exe), "--level", str(chart), "--seq", str(frames_dir),
           "--seq-fps", f"{fps:g}", "--seq-start", f"{start:g}",
           "--width", str(size[0]), "--height", str(size[1]),
           "--seq-png-level", str(png_level)]
    if end and end > start:
        cmd += ["--seq-end", f"{end:g}"]
    cmd += extra

    print(f"\n▶ 渲染帧：{' '.join(cmd)}\n")
    t0 = time.time()
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    meta = {}
    try:
        while True:
            time.sleep(0.3)
            mp = frames_dir / "meta.txt"
            if mp.exists():
                try:
                    meta = dict(l.split("=", 1) for l in
                                mp.read_text(encoding="utf-8").splitlines() if "=" in l)
                except OSError:
                    pass
            total = int(meta.get("frames", 0) or 0)
            done = sum(1 for _ in frames_dir.glob("frame_*.png"))
            if total:
                pct = 100.0 * done / total
                el = time.time() - t0
                eta = (el / done * (total - done)) if done else 0.0
                bar_w = 28
                filled = int(bar_w * done / total)
                sys.stdout.write(
                    f"\r  [{'█' * filled}{'·' * (bar_w - filled)}] {pct:5.1f}%  "
                    f"{done}/{total} 帧  已用 {el:5.1f}s  剩 {eta:5.1f}s   ")
            else:
                sys.stdout.write(f"\r  准备中… 已渲染 {done} 帧   ")
            sys.stdout.flush()
            if proc.poll() is not None:
                break
    except KeyboardInterrupt:
        proc.terminate()
        eprint("\n已取消渲染。")
        raise SystemExit(130)
    finally:
        sys.stdout.write("\n")
        sys.stdout.flush()

    if proc.returncode != 0:
        eprint(f"✗ adocao 退出码 {proc.returncode}。看 build/ADOCAO.log 或 exe 旁的 ADOCAO.log。")
        raise SystemExit(3)

    mp = frames_dir / "meta.txt"
    if mp.exists():
        meta = dict(l.split("=", 1) for l in mp.read_text(encoding="utf-8").splitlines() if "=" in l)
    if meta.get("status") != "done":
        eprint(f"✗ 渲染没跑完（meta.status={meta.get('status')!r}）")
        raise SystemExit(3)
    # 尺寸必须与请求一致：曾经 Windows 150% 缩放把 1280 渲染成 853（奇数宽）→ 编码器直接拒跑。
    # 这里当成硬错误，别让"成片分辨率不对"悄悄溜过去。
    got = (int(meta.get("width", 0)), int(meta.get("height", 0)))
    if got != size:
        eprint(f"✗ 渲染尺寸 {got[0]}x{got[1]} 与请求的 {size[0]}x{size[1]} 不一致。")
        eprint("  （Windows 上多为 DPI 缩放导致；该 bug 已在 exe 侧修，请确认用的是最新 build。）")
        raise SystemExit(3)
    print(f"✓ 渲染完成：{meta.get('frames')} 帧，{time.time() - t0:.1f}s"
          f"（{float(meta.get('frames', 0)) / max(1e-9, time.time() - t0):.1f} 帧/秒）")
    return meta


def encode_video(ffmpeg: str, frames_dir: Path, out: Path, meta: dict,
                 encoder: str, quality: int, audio: Path | None,
                 audio_start: float, extra_audio: list[str]) -> None:
    fps = float(meta["fps"])
    frames = int(meta["frames"])
    size = (int(meta["width"]), int(meta["height"]))
    duration = frames / fps

    cmd = [ffmpeg, "-hide_banner", "-y", "-loglevel", "error", "-stats",
           "-framerate", f"{fps:g}", "-start_number", "1",
           "-i", str(frames_dir / "frame_%06d.png")]
    if audio:
        # 关卡时间 0 ↔ 歌曲 offset 处；所以音频从 start + offset 起切
        cmd += ["-ss", f"{max(0.0, audio_start):.3f}", "-i", str(audio)]
    cmd += ["-map", "0:v:0"]
    if audio:
        cmd += ["-map", "1:a:0"]
    cmd += encoder_args(ffmpeg, encoder, quality, fps, size)
    if audio:
        cmd += ["-c:a", "aac", "-b:a", "192k", "-ar", "48000", "-ac", "2",
                "-af", "apad", "-shortest"] + extra_audio
    cmd += ["-t", f"{duration:.6f}", str(out)]

    print(f"\n▶ 编码：{ENCODER_LABELS.get(encoder, encoder)}  cq={quality}  {duration:.2f}s @ {fps:g}fps")
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        eprint("✗ ffmpeg 失败：")
        eprint("\n".join((r.stdout or "").splitlines()[-25:]))
        eprint("\n命令：\n  " + " ".join(f'"{c}"' if " " in c else c for c in cmd))
        raise SystemExit(4)


# ───────────────────────────── 交互流程 ─────────────────────────────

def interactive(argv_chart: str | None) -> dict:
    print("=" * 62)
    print("  ADOCAO 视频导出  （离线逐帧渲染 + 显卡编码）")
    print("=" * 62)

    exe = Path(os.environ.get("ADOCAO_EXE", DEFAULT_EXE))
    chart_s = argv_chart or ask("谱面路径（.adofai，可直接拖进来）")
    chart = Path(chart_s).expanduser()
    if not chart.exists():
        eprint(f"✗ 找不到谱面：{chart}")
        raise SystemExit(2)
    if not exe.exists():
        eprint(f"✗ 找不到 {exe}，先 build.bat 编译，或用环境变量 ADOCAO_EXE 指定。")
        raise SystemExit(2)

    settings = load_chart_settings(chart)
    audio = find_audio(chart, settings)
    offset_ms = float(settings.get("offset") or 0)

    key = ask_choice("分辨率", [
        ("1", "1920x1080（1080p，推荐）"),
        ("2", "2560x1440（2K）"),
        ("3", "3840x2160（4K，3070 Ti 的 NVENC 也能吃）"),
        ("4", "1280x720（720p，最小最快）"),
        ("5", "自定义"),
    ], "1")
    size = {"1": (1920, 1080), "2": (2560, 1440), "3": (3840, 2160), "4": (1280, 720)}.get(key)
    if size is None:
        while True:
            try:
                size = parse_size(ask("自定义分辨率（WxH）", "1920x1080"))
                break
            except ValueError as ex:
                eprint(f"  {ex}")

    key = ask_choice("帧率", [("1", "60 fps（推荐）"), ("2", "30 fps"),
                             ("3", "120 fps（高帧率/慢放用）")], "1")
    fps = {"1": 60.0, "2": 30.0, "3": 120.0}[key]

    key = ask_choice("时间范围", [("1", "全曲"), ("2", "自定义起止")], "1")
    start, end = 0.0, 0.0
    if key == "2":
        start = float(ask("起始（秒）", "0") or 0)
        end = float(ask("结束（秒，留空 = 到谱面末尾）", "0") or 0)

    ffmpeg = ffmpeg_exe()
    usable = probe_encoders(ffmpeg)
    if not usable:
        eprint("✗ ffmpeg 里没有任何可用编码器（连 libx264 都没有？换个 full 版 ffmpeg）。")
        raise SystemExit(2)
    # 显卡编码优先；3070 Ti 一般 hevc_nvenc > h264_nvenc
    opts = [(str(i + 1), ENCODER_LABELS.get(e, e)) for i, e in enumerate(usable)]
    enc_key = ask_choice("编码器（已按显卡能力探测）", opts, "1")
    encoder = usable[int(enc_key) - 1]

    q_key = ask_choice("画质", [(k, f"{label}  cq={v}") for k, (label, v) in QUALITY_PRESETS.items()], "2")
    quality = QUALITY_PRESETS[q_key][1]

    default_out = chart.with_suffix(".mp4")
    out = Path(ask("输出文件", str(default_out))).expanduser()
    keep = ask("额外保留 PNG 帧？（y/N；N = 直接管道编码，最快）", "N").lower().startswith("y")

    return dict(exe=exe, chart=chart, size=size, fps=fps, start=start, end=end,
                encoder=encoder, quality=quality, out=out, keep=keep,
                audio=audio, offset_ms=offset_ms, ffmpeg=ffmpeg)


def main() -> int:
    ap = argparse.ArgumentParser(description="ADOCAO 视频导出（离线渲染 + ffmpeg 编码）")
    ap.add_argument("chart", nargs="?", help="谱面路径；不给就进交互模式")
    ap.add_argument("-o", "--out", help="输出 mp4")
    ap.add_argument("--fps", type=float, default=60.0)
    ap.add_argument("--size", default="1920x1080")
    ap.add_argument("--start", type=float, default=0.0, help="起始秒")
    ap.add_argument("--end", type=float, default=0.0, help="结束秒（0/留空 = 到末尾）")
    ap.add_argument("--encoder", default="auto", help="hevc_nvenc/h264_nvenc/av1_nvenc/libx264/libx265/auto")
    ap.add_argument("--quality", type=int, default=19, help="cq/crf，越小越清晰（16~28）")
    ap.add_argument("--frames-dir", help="帧目录（默认临时目录）")
    ap.add_argument("--keep-frames", action="store_true")
    ap.add_argument("--png-level", type=int, default=3, help="PNG 压缩级别 1(快)/9(小)")
    ap.add_argument("--extra", default="", help="透传给 adocao 的额外参数（引号里写）")
    ap.add_argument("--audio", help="显式指定音频文件（默认按谱面目录里的 song 找）")
    ap.add_argument("--audio-offset", type=float, default=None,
                    help="覆盖 settings.offset（秒）；默认按谱面自动算")
    args = ap.parse_args()

    if not args.chart:
        cfg = interactive(None)
    else:
        cfg = {
            "exe": Path(os.environ.get("ADOCAO_EXE", DEFAULT_EXE)),
            "chart": Path(args.chart).expanduser(),
            "size": parse_size(args.size),
            "fps": args.fps,
            "start": args.start,
            "end": args.end,
            "out": Path(args.out).expanduser() if args.out else Path(args.chart).with_suffix(".mp4"),
            "keep": args.keep_frames,
            "encoder": args.encoder,
            "quality": args.quality,
            "ffmpeg": ffmpeg_exe(),
            "frames_dir": args.frames_dir,
            "png_level": args.png_level,
            "extra": args.extra.split() if args.extra else [],
        }
        st = load_chart_settings(cfg["chart"])
        cfg["audio"] = (Path(args.audio).expanduser() if args.audio
                        else find_audio(cfg["chart"], st))
        cfg["offset_ms"] = float(st.get("offset") or 0)
        if cfg["encoder"] == "auto":
            usable = probe_encoders(cfg["ffmpeg"])
            cfg["encoder"] = usable[0] if usable else "libx264"
            print(f"自动选择编码器：{cfg['encoder']}（可用：{', '.join(usable) or '无'}）")

    chart, size, fps = cfg["chart"], cfg["size"], cfg["fps"]
    if not chart.exists():
        eprint(f"✗ 找不到谱面 {chart}")
        return 2
    if not Path(cfg["exe"]).exists():
        eprint(f"✗ 找不到 {cfg['exe']}（先编译，或设 ADOCAO_EXE）")
        return 2

    audio = cfg.get("audio")
    print(f"音频：{audio if audio else '未找到（成片将无音轨）'}")
    # 音频起点：关卡时间 0 ↔ 歌曲 offset 处
    off = cfg.get("audio_offset")
    if off is None:
        off = float(cfg.get("offset_ms") or 0) / 1000.0
    audio_start = cfg["start"] + off

    out = Path(cfg["out"])
    out.parent.mkdir(parents=True, exist_ok=True)

    # 默认走管道（rawvideo 直通，最快）；只有"要留帧"时才落 PNG 序列
    use_png = bool(cfg["keep"]) or bool(cfg.get("frames_dir"))
    if not use_png:
        render_and_encode_pipe(Path(cfg["exe"]), chart, out, size, fps,
                               cfg["start"], cfg["end"], cfg["encoder"], cfg["quality"],
                               audio, audio_start, cfg["ffmpeg"], cfg.get("extra", []))
        return 0

    frames_dir = Path(cfg.get("frames_dir") or tempfile.mkdtemp(prefix="adocao_frames_"))
    frames_dir.mkdir(parents=True, exist_ok=True)
    # 磁盘预估：1080p PNG(level 3) 约 1.5 MB/帧，按 2 MB 保守估
    est = int((cfg["end"] - cfg["start"]) * fps) if cfg["end"] > cfg["start"] else 0
    free = shutil.disk_usage(frames_dir).free
    print(f"帧目录：{frames_dir}")
    print(f"磁盘可用：{human_bytes(free)}")
    if est:
        print(f"预计帧数：{est}（约 {human_bytes(est * 2 * 1024 * 1024)}）")
        if est * 2 * 1024 * 1024 > free * 0.9:
            eprint("⚠ 空间可能不够，建议减小范围/分辨率，或先清磁盘。")

    meta = render_frames(Path(cfg["exe"]), chart, frames_dir, fps,
                         cfg["start"], cfg["end"], size,
                         cfg.get("png_level", 3), cfg.get("extra", []))
    t0 = time.time()
    encode_video(cfg["ffmpeg"], frames_dir, out, meta, cfg["encoder"],
                 cfg["quality"], audio, audio_start, [])
    print(f"✓ 完成：{out}  ({human_bytes(out.stat().st_size)}, 编码 {time.time() - t0:.1f}s)")
    if cfg["keep"]:
        print(f"  帧保留在 {frames_dir}（只换编码参数时可复用）")
    else:
        shutil.rmtree(frames_dir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
