"""Live settings sweep for the Sega GT Online recompilation.

The renderer hot-reloads its effect switches from the launcher's preferences
file (10 Hz poll, 200 ms stability window), so one boot can measure many
configurations. The game reports its own frame pacing in the window title
(FPS, frame ms, CPU ms, GPU ms), which is what this script samples.

The boot uses the built-in automated fixture (`SGT_VERIFY_SCENES` +
`SGT_PROFILE_RACE`): the game walks the menus by itself into a seeded six-car
Quick Battle grid and then runs unthrottled. The base configuration is measured
in every round so drift over the race is visible.

Usage:
  python tools/bench/sgt_sweep.py --game-dir <dir> --iso <iso> --name ablation --profile user23
  python tools/bench/sgt_sweep.py ... --variants my_variants.json --rounds 2 --measure 8
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import re
import statistics
import subprocess
import sys
import time
from ctypes import wintypes
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sgt_bench import load_profiles, write_ini  # noqa: E402

RACE_LINE = "Race profile course"
TITLE_PATTERN = re.compile(r"([\d.]+) FPS - ([\d.]+) ms \(CPU ([\d.]+) ms, GPU ([\d.]+) ms\)")

# One feature switched off against the all-on base. Restart-only keys
# (resolution, upscaler, HDR) cannot be swept live.
ABLATION = [
    ("base", {}),
    ("no_screen_space_lighting", {"graphics.screen_space_lighting": "false"}),
    ("no_ssr", {"graphics.ssr": "false"}),
    ("no_shadows", {"graphics.shadows": "false"}),
    ("no_volumetric", {"graphics.volumetric_lighting": "false"}),
    ("no_depth_of_field", {"graphics.depth_of_field": "false"}),
    ("no_motion_blur", {"graphics.motion_blur": "false"}),
    ("no_bloom", {"graphics.bloom": "false"}),
    ("no_gt7_tonemap", {"graphics.gran_turismo_7_tonemapping": "false"}),
    ("no_cas", {"graphics.fidelityfx_cas": "false"}),
    ("no_pbr", {"graphics.pbr": "false"}),
    ("no_ibl", {"graphics.ibl": "false"}),
    ("no_per_pixel_lighting", {"graphics.per_pixel_lighting": "false"}),
    ("no_anisotropic", {"graphics.anisotropic_filtering": "false"}),
    ("no_upgrades", {"graphics.graphics_upgrades": "false"}),
]


def find_window(title: str) -> int:
    user = ctypes.windll.user32
    handle = user.FindWindowW(None, title)
    if handle:
        return handle
    found: list[int] = []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def enum(hwnd, _):
        length = user.GetWindowTextLengthW(hwnd)
        if length:
            buffer = ctypes.create_unicode_buffer(length + 1)
            user.GetWindowTextW(hwnd, buffer, length + 1)
            if buffer.value.startswith(title):
                found.append(hwnd)
        return True

    user.EnumWindows(enum, 0)
    return found[0] if found else 0


def window_title(handle: int) -> str:
    user = ctypes.windll.user32
    length = user.GetWindowTextLengthW(handle)
    buffer = ctypes.create_unicode_buffer(length + 1)
    user.GetWindowTextW(handle, buffer, length + 1)
    return buffer.value


def sample(handle: int, seconds: float, interval: float) -> dict:
    frames: list[tuple[float, float, float, float]] = []
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        match = TITLE_PATTERN.search(window_title(handle))
        if match:
            frames.append(tuple(float(g) for g in match.groups()))
        time.sleep(interval)
    if not frames:
        return {}
    return {
        "n": len(frames),
        "fps": round(statistics.median(f[0] for f in frames), 2),
        "frame_ms": round(statistics.median(f[1] for f in frames), 2),
        "frame_p90": round(sorted(f[1] for f in frames)[int(len(frames) * 0.9)], 2),
        "cpu_ms": round(statistics.median(f[2] for f in frames), 2),
        "gpu_ms": round(statistics.median(f[3] for f in frames), 2),
    }


def wait_for_log(log: Path, needle: str, deadline: float, game: subprocess.Popen) -> bool:
    while time.monotonic() < deadline:
        if game.poll() is not None:
            return False
        if log.is_file():
            try:
                if needle in log.read_text(encoding="utf-8", errors="replace"):
                    return True
            except OSError:
                pass
        time.sleep(0.5)
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--game-dir", required=True)
    parser.add_argument("--iso", required=True)
    parser.add_argument("--runs-dir", default=None)
    parser.add_argument("--exe-name", default="sega_gt_online_windows.exe")
    parser.add_argument("--name", required=True)
    parser.add_argument("--profile", default=None)
    parser.add_argument("--set", action="append", default=[], metavar="section.key=value")
    parser.add_argument("--variants", default=None, help="JSON file: [{\"name\": ..., \"overrides\": {...}}]")
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--warmup", type=float, default=10.0, help="seconds after the race starts before measuring")
    parser.add_argument("--settle", type=float, default=2.0, help="seconds between writing settings and measuring")
    parser.add_argument("--measure", type=float, default=8.0)
    parser.add_argument("--interval", type=float, default=0.25)
    parser.add_argument("--boot-timeout", type=float, default=900.0)
    args = parser.parse_args()

    game_dir = Path(args.game_dir).resolve()
    exe = game_dir / args.exe_name
    iso = Path(args.iso)
    runs_dir = Path(args.runs_dir).resolve() if args.runs_dir else game_dir.parent / "runs"
    run_dir = runs_dir / args.name
    run_dir.mkdir(parents=True, exist_ok=True)

    base = {"files.iso": str(iso)}
    profiles = load_profiles()
    if args.profile:
        base.update(profiles[args.profile])
    for item in args.set:
        key, _, value = item.partition("=")
        base[key.strip().lower()] = value.strip()
    base["files.iso"] = str(iso)

    if args.variants:
        variants = [(v["name"], v.get("overrides", {})) for v in json.loads(Path(args.variants).read_text(encoding="utf-8"))]
    else:
        variants = ABLATION

    log = game_dir / "cache" / "sega_gt_online.log"
    if log.is_file():
        log.unlink()

    env = os.environ.copy()
    env.update({
        "SGT_VERIFY_SCENES": "1",
        "SGT_PROFILE_RACE": "1",
        "SGT_NO_UPDATE_CHECK": "1",
        "SGT_NO_CRASH_DIALOG": "1",
        "SDL_AUDIO_DRIVER": "dummy",
    })
    write_ini(game_dir, base)
    print(f"[sweep] {args.name}: {len(variants)} variants x {args.rounds} rounds, "
          f"{args.measure}s each, base={args.profile}", flush=True)

    game = None
    rows: list[dict] = []
    try:
        game = subprocess.Popen(
            [str(exe), "--play"], cwd=game_dir, env=env,
            stdout=(run_dir / "game_stdout.log").open("w", encoding="utf-8"),
            stderr=subprocess.STDOUT,
        )
        if not wait_for_log(log, RACE_LINE, time.monotonic() + args.boot_timeout, game):
            print(f"[sweep] FAILED: the automated race never started; see {log}", flush=True)
            return 2
        print(f"[sweep] race started, warming up {args.warmup}s", flush=True)
        time.sleep(args.warmup)
        handle = find_window("Sega GT Online")
        if not handle:
            print("[sweep] FAILED: game window not found", flush=True)
            return 2
        for round_index in range(args.rounds):
            for variant_name, overrides in variants:
                merged = dict(base)
                merged.update(overrides)
                write_ini(game_dir, merged)
                time.sleep(args.settle)
                data = sample(handle, args.measure, args.interval)
                row = {"round": round_index, "variant": variant_name, "overrides": overrides, **data}
                rows.append(row)
                print(f"[sweep] r{round_index} {variant_name:<28} fps={data.get('fps')} "
                      f"frame={data.get('frame_ms')} cpu={data.get('cpu_ms')} gpu={data.get('gpu_ms')}", flush=True)
    finally:
        if game is not None and game.poll() is None:
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(game.pid)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    summary = []
    for variant_name, _ in variants:
        samples = [r for r in rows if r["variant"] == variant_name and r.get("frame_ms")]
        if not samples:
            continue
        summary.append({
            "variant": variant_name,
            "frame_ms": round(statistics.median(r["frame_ms"] for r in samples), 2),
            "fps": round(statistics.median(r["fps"] for r in samples), 2),
            "cpu_ms": round(statistics.median(r["cpu_ms"] for r in samples), 2),
            "gpu_ms": round(statistics.median(r["gpu_ms"] for r in samples), 2),
            "samples": len(samples),
        })
    base_frame = next((s["frame_ms"] for s in summary if s["variant"] == "base"), None)
    for row in summary:
        row["delta_ms"] = round(row["frame_ms"] - base_frame, 2) if base_frame is not None else None

    result = {"name": args.name, "profile": args.profile, "base": base, "rounds": args.rounds,
              "measure_s": args.measure, "rows": rows, "summary": summary}
    (run_dir / "result.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    with (runs_dir / "sweeps.jsonl").open("a", encoding="utf-8") as handle:
        handle.write(json.dumps({"name": args.name, "profile": args.profile, "summary": summary}) + "\n")

    print(f"\n[sweep] {args.name} summary (median of {args.rounds} rounds; lower is better)", flush=True)
    print(f"{'variant':<28}{'frame_ms':>10}{'fps':>8}{'cpu_ms':>9}{'gpu_ms':>9}{'delta_ms':>10}", flush=True)
    for row in sorted(summary, key=lambda r: -r["frame_ms"]):
        print(f"{row['variant']:<28}{row['frame_ms']:>10.2f}{row['fps']:>8.1f}"
              f"{row['cpu_ms']:>9.2f}{row['gpu_ms']:>9.2f}"
              f"{(row['delta_ms'] if row['delta_ms'] is not None else 0):>10.2f}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
