#!/usr/bin/env python3
"""Build a 2x2 video (cam0 | cam1 / values | graph) from a capture session.

Steps (each writes intermediate files that are kept):
  timeline  work/timeline.csv        one row per output slot: camera files + data row
  panels    work/panel_values/*.png  measurement values for each row
            work/panel_graph/*.png   last WINDOW seconds of every channel
  compose   out/video.mp4            frames at FPS, every row shown twice (30 fps)

Session layout:
  capture_info.txt, cam0/, cam1/ (index.csv + *.yuy2), data/channels.csv, data/measurements.csv
"""
import argparse
import bisect
import csv
import datetime as dt
import multiprocessing as mp
import os
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

PANEL_W, PANEL_H = 640, 480
FONT = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
FONT_BOLD = "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc"
BG, FG, DIM, GRID = (16, 20, 28), (235, 235, 235), (140, 150, 165), (45, 52, 66)
COLORS = [(255, 99, 71), (255, 165, 0), (80, 200, 255), (120, 220, 120),
          (255, 215, 0), (200, 140, 255), (255, 120, 200), (0, 220, 200)]


def read_kv(path):
    out = {}
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k] = v
    return out


def load_data(session):
    with open(session / "data" / "channels.csv", encoding="utf-8") as f:
        channels = [dict(r, min=float(r["min"]), max=float(r["max"])) for r in csv.DictReader(f)]
    times, values = [], []
    with open(session / "data" / "measurements.csv", encoding="utf-8") as f:
        r = csv.reader(f)
        next(r)
        for row in r:
            times.append(int(row[0]))
            values.append([float(x) for x in row[1:]])
    return channels, times, values


def fmt_time(utc_ns):
    t = dt.datetime.fromtimestamp(utc_ns / 1e9, dt.timezone.utc).astimezone()
    return t.strftime("%Y-%m-%d %H:%M:%S.") + f"{t.microsecond // 1000:03d}", t.strftime("%Z")


# ---------------------------------------------------------------- timeline
def step_timeline(session, fps):
    cams = sorted(p for p in session.glob("cam[0-9]*") if p.is_dir())
    if not cams:
        sys.exit("no camN directories")
    slot_maps = []
    for cam in cams:
        m = {}
        with open(cam / "index.csv", encoding="utf-8") as f:
            for r in csv.DictReader(f):
                utc = int(r["utc_ns"])
                # Recomputed from utc_ns so that --fps may differ from the capture's -s value.
                m.setdefault(utc * fps // 1_000_000_000, (r["file"], utc))
        if not m:
            sys.exit(f"{cam.name}/index.csv has no frames")
        slot_maps.append(m)
    first = max(min(m) for m in slot_maps)
    last = min(max(m) for m in slot_maps)
    if first > last:
        sys.exit("cameras have no overlapping time range: "
                 + ", ".join(f"{c.name} {fmt_time(min(m) * 1_000_000_000 // fps)[0]}"
                             f" - {fmt_time(max(m) * 1_000_000_000 // fps)[0]}"
                             for c, m in zip(cams, slot_maps)))
    _, times, _ = load_data(session)

    work = session / "work"
    work.mkdir(exist_ok=True)
    # A camera that started earlier may have no frame in slot `first`; start from its latest one.
    cur = [m[max(s for s in m if s <= first)] for m in slot_maps]
    filled = [0] * len(cams)
    nodata = 0
    with open(work / "timeline.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["row", "slot", "t_utc_ns", "t_local"]
                   + [x for c in cams for x in (f"{c.name}_file", f"{c.name}_filled")]
                   + ["data_row", "data_utc_ns", "data_age_ms"])
        for row, slot in enumerate(range(first, last + 1)):
            flags = []
            for i, m in enumerate(slot_maps):
                hit = m.get(slot)
                if hit:
                    cur[i] = hit
                flags.append(0 if hit else 1)
                filled[i] += 0 if hit else 1
            # Display time: capture time of cam0's frame, or the slot start if it was gap-filled.
            t = cur[0][1] if not flags[0] else slot * 1_000_000_000 // fps
            k = bisect.bisect_right(times, t) - 1
            if k < 0:
                nodata += 1
            w.writerow([row, slot, t, fmt_time(t)[0]]
                       + [x for i in range(len(cams)) for x in (cur[i][0], flags[i])]
                       + [k, times[k] if k >= 0 else "",
                          f"{(t - times[k]) / 1e6:.1f}" if k >= 0 else ""])
    rows = last - first + 1
    print(f"timeline: {rows} rows ({rows / fps:.1f} s), cameras={[c.name for c in cams]}, "
          f"gap_filled={filled}, rows_without_data={nodata}")


def read_timeline(session):
    with open(session / "work" / "timeline.csv", encoding="utf-8") as f:
        return list(csv.DictReader(f))


# ---------------------------------------------------------------- panels
_G = {}


def _init_worker(session, window_s):
    channels, times, values = load_data(session)
    _G.update(channels=channels, times=times, values=values, window=int(window_s * 1e9),
              session=session,
              f_title=ImageFont.truetype(FONT_BOLD, 26), f_time=ImageFont.truetype(FONT, 18),
              f_name=ImageFont.truetype(FONT, 24), f_val=ImageFont.truetype(FONT_BOLD, 30),
              f_unit=ImageFont.truetype(FONT, 20), f_small=ImageFont.truetype(FONT, 14),
              f_tiny=ImageFont.truetype(FONT, 12))


def _render_values(t, k):
    g = _G
    img = Image.new("RGB", (PANEL_W, PANEL_H), BG)
    d = ImageDraw.Draw(img)
    d.text((16, 8), "計測データ", font=g["f_title"], fill=FG)
    s, tz = fmt_time(t)
    d.text((PANEL_W - 16, 14), f"{s} {tz}", font=g["f_time"], fill=DIM, anchor="ra")
    d.line((16, 50, PANEL_W - 16, 50), fill=GRID, width=2)
    vals = g["values"][k] if k >= 0 else [None] * len(g["channels"])
    row_h = 50
    for i, ch in enumerate(g["channels"]):
        y = 60 + i * row_h
        d.rectangle((16, y + 12, 22, y + 34), fill=COLORS[i % len(COLORS)])
        d.text((34, y + 23), ch["name"], font=g["f_name"], fill=FG, anchor="lm")
        txt = "---" if vals[i] is None else f"{vals[i]:.2f}"
        d.text((470, y + 23), txt, font=g["f_val"], fill=FG, anchor="rm")
        d.text((484, y + 23), ch["unit"], font=g["f_unit"], fill=DIM, anchor="lm")
    age = "" if k < 0 else f"データ時刻差 {(t - g['times'][k]) / 1e6:.1f} ms"
    d.text((16, PANEL_H - 8), age, font=g["f_small"], fill=DIM, anchor="ld")
    return img


def _render_graph(t, k):
    g = _G
    img = Image.new("RGB", (PANEL_W, PANEL_H), BG)
    d = ImageDraw.Draw(img)
    times, values, win = g["times"], g["values"], g["window"]
    n = len(g["channels"])
    strip_h = (PANEL_H - 16) // n
    x0, x1 = 120, PANEL_W - 10
    t0 = t - win
    lo = bisect.bisect_left(times, t0)
    hi = k + 1 if k >= 0 else 0
    step = max(1, (hi - lo) // (x1 - x0))
    idx = range(lo, hi, step)
    xs = [x0 + (times[j] - t0) * (x1 - x0) / win for j in idx]
    secs = int(win / 1e9)
    for s in range(0, secs + 1, 2):
        x = x0 + s * (x1 - x0) / secs
        d.line((x, 0, x, n * strip_h), fill=GRID)
    for i, ch in enumerate(g["channels"]):
        top = i * strip_h
        y0, y1 = top + 4, top + strip_h - 4
        d.line((0, top + strip_h, PANEL_W, top + strip_h), fill=GRID)
        color = COLORS[i % len(COLORS)]
        d.text((8, top + 4), ch["name"], font=g["f_small"], fill=color)
        if k >= 0:
            d.text((8, top + 24), f"{values[k][i]:.2f} {ch['unit']}", font=g["f_tiny"], fill=FG)
        lo_v, hi_v = ch["min"], ch["max"]
        span = (hi_v - lo_v) or 1.0
        pts = [(x, y1 - (min(max(values[j][i], lo_v), hi_v) - lo_v) * (y1 - y0) / span)
               for x, j in zip(xs, idx)]
        if len(pts) > 1:
            d.line(pts, fill=color, width=2)
    yb = n * strip_h + 1
    d.text((x0, yb), f"-{secs}s", font=g["f_tiny"], fill=DIM)
    d.text((x1, yb), "0s", font=g["f_tiny"], fill=DIM, anchor="ra")
    return img


def _render_row(args):
    row, t, k = args
    work = _G["session"] / "work"
    _render_values(t, k).save(work / "panel_values" / f"{row:08d}.png", compress_level=1)
    _render_graph(t, k).save(work / "panel_graph" / f"{row:08d}.png", compress_level=1)


def step_panels(session, jobs, window_s):
    rows = read_timeline(session)
    work = session / "work"
    for sub in ("panel_values", "panel_graph"):
        shutil.rmtree(work / sub, ignore_errors=True)
        (work / sub).mkdir(parents=True)
    tasks = [(int(r["row"]), int(r["t_utc_ns"]), int(r["data_row"])) for r in rows]
    with mp.Pool(jobs, initializer=_init_worker, initargs=(session, window_s)) as pool:
        for _ in pool.imap_unordered(_render_row, tasks, chunksize=16):
            pass
    print(f"panels: {len(tasks)} x 2 PNG")


# ---------------------------------------------------------------- compose
def _check_inputs(session, rows, cams, frame_bytes):
    """ffmpeg silently stops at a missing/short input, so every file is checked up front."""
    problems = []
    for c in cams:
        for name in dict.fromkeys(row[f"{c}_file"] for row in rows):
            p = session / c / name
            try:
                size = p.stat().st_size
            except FileNotFoundError:
                problems.append(f"missing {p}")
                continue
            if size != frame_bytes:
                problems.append(f"size {size} != {frame_bytes}: {p}")
    for sub in ("panel_values", "panel_graph"):
        for row in rows:
            p = session / "work" / sub / f"{int(row['row']):08d}.png"
            if not p.is_file():
                problems.append(f"missing {p}")
    if problems:
        sys.exit(f"compose: {len(problems)} input problem(s):\n  "
                 + "\n  ".join(problems[:20]) + ("\n  ..." if len(problems) > 20 else ""))


def _feed(fd, files, errors):
    try:
        with open(fd, "wb", closefd=True) as out:
            for p in files:
                out.write(p.read_bytes())
    except BrokenPipeError:
        errors.append("ffmpeg closed its input early")
    except OSError as e:
        errors.append(str(e))


def step_compose(session, fps, out_fps, crf):
    info = read_kv(session / "capture_info.txt")
    size = f"{info['width']}x{info['height']}"
    rows = read_timeline(session)
    if not rows:
        sys.exit("compose: timeline.csv is empty")
    cams = [k[:-5] for k in rows[0] if k.endswith("_file")][:2]
    _check_inputs(session, rows, cams, int(info["width"]) * int(info["height"]) * 2)
    out = session / "out"
    out.mkdir(exist_ok=True)
    pipes = [os.pipe() for _ in cams]
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "warning", "-stats", "-y"]
    for r, _ in pipes:
        cmd += ["-f", "rawvideo", "-pixel_format", "yuyv422", "-video_size", size,
                "-framerate", str(fps), "-i", f"pipe:{r}"]
    for sub in ("panel_values", "panel_graph"):
        cmd += ["-framerate", str(fps), "-i", str(session / "work" / sub / "%08d.png")]
    n = len(cams) + 2
    fil = "".join(f"[{i}:v]format=yuv420p[v{i}];" for i in range(n))
    layout = "0_0|w0_0|0_h0|w0_h0" if n == 4 else "0_0|0_h0|w0_h0"
    fil += "".join(f"[v{i}]" for i in range(n))
    fil += f"xstack=inputs={n}:layout={layout},fps={out_fps}[v]"
    cmd += ["-filter_complex", fil, "-map", "[v]", "-frames:v", str(len(rows) * out_fps // fps),
            "-c:v", "libx264", "-preset", "superfast", "-crf", str(crf), "-pix_fmt", "yuv420p",
            str(out / "video.mp4")]
    proc = subprocess.Popen(cmd, pass_fds=[r for r, _ in pipes])
    for r, _ in pipes:
        os.close(r)
    errors = []
    feeders = [threading.Thread(target=_feed,
                                args=(w, [session / c / row[f"{c}_file"] for row in rows], errors))
               for c, (_, w) in zip(cams, pipes)]
    for th in feeders:
        th.start()
    for th in feeders:
        th.join()
    if proc.wait():
        sys.exit(f"ffmpeg failed ({proc.returncode})")
    if errors:
        sys.exit("compose: camera input failed, video is incomplete: " + "; ".join(errors))
    print(f"compose: {out / 'video.mp4'}")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session", type=Path)
    ap.add_argument("--steps", default="timeline,panels,compose")
    ap.add_argument("--fps", type=int, default=0,
                    help="slot rate (default: output_fps in capture_info, else 15)")
    ap.add_argument("--out-fps", type=int, default=30)
    ap.add_argument("--window", type=float, default=10.0, help="graph window in seconds")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--crf", type=int, default=23)
    a = ap.parse_args()
    session = a.session.resolve()
    fps = a.fps or int(read_kv(session / "capture_info.txt").get("output_fps") or 0) or 15
    steps = {
        "timeline": lambda: step_timeline(session, fps),
        "panels": lambda: step_panels(session, a.jobs, a.window),
        "compose": lambda: step_compose(session, fps, a.out_fps, a.crf),
    }
    for name in a.steps.split(","):
        t0 = time.monotonic()
        steps[name]()
        print(f"  [{name}] {time.monotonic() - t0:.1f} s", flush=True)


if __name__ == "__main__":
    main()
