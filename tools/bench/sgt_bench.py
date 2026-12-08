"""Single-GPU benchmark harness for the Sega GT Online recompilation.

Boots the release executable into its built-in automated Quick Battle fixture
(`SGT_VERIFY_SCENES` + `SGT_PROFILE_RACE`, a seeded six-car grid), waits for the
green flag, and records

  * frame pacing from PresentMon (frame time, CPU busy, GPU active per frame), and
  * optionally the renderer's own per-pass GPU profile (`SGT_GPU_PASS_PROFILE`).

Two modes, because they cannot share a run:

  frames   clean frame times. The renderer runs unthrottled with no per-pass sync.
  profile  per-pass GPU breakdown. Every pass is followed by a GPU idle wait, so
           frame times are inflated; only the breakdown is meaningful here.

Each run appends one JSON line to `<runs>/results.jsonl` and keeps the raw
PresentMon CSV, the game log and the harness output under `<runs>/<name>/`.

Usage:
  python tools/bench/sgt_bench.py --game-dir <dir> --iso <iso> --name baseline --profile user23
  python tools/bench/sgt_bench.py ... --mode profile --name baseline-pass
  python tools/bench/sgt_bench.py ... --set graphics.ssr=false --set graphics.bloom=false
"""

from __future__ import annotations

import argparse
import csv
import ctypes
import json
import os
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
GO_LINE = "Original vehicle update returned after GO."
PROFILE_BEGIN = "=== GPU PASS PROFILE"
PROFILE_END = "=== END GPU PASS PROFILE ==="


def qpc_ms() -> float:
    """Windows performance counter in milliseconds, the clock PresentMon uses."""
    counter = ctypes.c_longlong()
    frequency = ctypes.c_longlong()
    kernel = ctypes.windll.kernel32
    kernel.QueryPerformanceCounter(ctypes.byref(counter))
    kernel.QueryPerformanceFrequency(ctypes.byref(frequency))
    return counter.value * 1000.0 / frequency.value


def load_profiles() -> dict:
    path = Path(__file__).resolve().parent / "profiles.json"
    if not path.is_file():
        return {}
    return json.loads(path.read_text(encoding="utf-8"))


def write_ini(game_dir: Path, overrides: dict[str, str]) -> Path:
    """Write the launcher's preferences file from the shipped defaults plus overrides."""
    defaults = (REPO / "settings.defaults.ini").read_text(encoding="utf-8")
    lines: list[str] = []
    section = ""
    seen: set[str] = set()
    for raw in defaults.splitlines():
        line = raw.strip()
        if not line or line.startswith(";") or line.startswith("#"):
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip().lower()
            lines.append(f"[{section}]")
            continue
        if "=" not in line:
            continue
        key, _, value = line.partition("=")
        key = key.strip().lower()
        full = f"{section}.{key}"
        seen.add(full)
        if full in overrides:
            value = overrides[full]
        lines.append(f"{key} = {value.strip()}")
    unknown = sorted(set(overrides) - seen)
    if unknown:
        raise SystemExit(f"unknown settings keys: {', '.join(unknown)}")
    game_dir = Path(game_dir)
    ini = game_dir / "cache" / "userdata" / "launcher.ini"
    ini.parent.mkdir(parents=True, exist_ok=True)
    ini.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return ini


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
        time.sleep(0.25)
    return False


def summarize(values: list[float]) -> dict:
    if not values:
        return {}
    ordered = sorted(values)
    def pct(p: float) -> float:
        return ordered[min(len(ordered) - 1, int(round(p * (len(ordered) - 1))))]
    return {
        "count": len(ordered),
        "median": round(statistics.median(ordered), 3),
        "mean": round(statistics.fmean(ordered), 3),
        "p95": round(pct(0.95), 3),
        "p99": round(pct(0.99), 3),
        "min": round(ordered[0], 3),
        "max": round(ordered[-1], 3),
    }


def parse_presentmon(csv_path: Path, exe_name: str, t0: float, t1: float) -> dict:
    if not csv_path.is_file():
        return {"error": "no PresentMon CSV"}
    frames: list[dict] = []
    with csv_path.open(newline="", encoding="utf-8", errors="replace") as handle:
        reader = csv.DictReader(handle)
        for row in reader:
            if row.get("Application", "").lower() != exe_name.lower():
                continue
            try:
                start = float(row["CPUStartQPC"])
            except (KeyError, TypeError, ValueError):
                continue
            if start < t0 or start > t1:
                continue
            frames.append(row)
    def column(name: str) -> list[float]:
        out = []
        for row in frames:
            try:
                out.append(float(row[name]))
            except (KeyError, TypeError, ValueError):
                pass
        return out
    result = {"frames": len(frames)}
    between = column("msBetweenPresents")
    if between:
        stats = summarize(between)
        result["frame_ms"] = stats
        result["fps_median"] = round(1000.0 / stats["median"], 2)
        result["fps_mean"] = round(1000.0 / stats["mean"], 2)
    for name, key in (("msGPUActive", "gpu_active_ms"), ("CPUBusy", "cpu_busy_ms"),
                      ("msInPresentAPI", "present_api_ms"), ("msUntilRenderComplete", "render_complete_ms")):
        values = column(name)
        if values:
            result[key] = summarize(values)
    return result


def parse_log(log: Path) -> dict:
    if not log.is_file():
        return {"error": "no game log"}
    text = log.read_text(encoding="utf-8", errors="replace")
    out: dict = {}
    passes: dict[str, float] = {}
    for match in re.finditer(r"^\s*GPU_PASS (\S+): ([0-9.]+) ms\s*$", text, re.MULTILINE):
        passes[match.group(1)] = float(match.group(2))
    if passes:
        out["gpu_passes_ms"] = passes
        out["gpu_passes_total_ms"] = round(sum(passes.values()), 3)
    header = re.search(r"=== GPU PASS PROFILE \((\d+)x(\d+), avg over 30 race frames, total ([0-9.]+) ms\) ===", text)
    if header:
        out["profile_size"] = f"{header.group(1)}x{header.group(2)}"
        out["profile_total_ms"] = float(header.group(3))
    for label, pattern in (
        ("scanout", r"SDL scanout render target (\S+).*"),
        ("gpu_caps", r"Xbox GPU caps: (.*)"),
        ("reconstructed", r"Xbox scene reconstructed with (.*)"),
        ("course", r"Race profile course (\d+), model/paint/grid(.*)"),
        ("shadow_cache", r"COURSE_SHADOW_CACHE (.*)"),
    ):
        found = re.search(pattern, text)
        if found:
            out[label] = " ".join(found.groups()).strip()
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--game-dir", required=True, help="folder holding the executable and its cache/")
    parser.add_argument("--iso", required=True, help="European Sega GT Online ISO")
    parser.add_argument("--runs-dir", default=None, help="where results go (default: <game-dir>/../runs)")
    parser.add_argument("--presentmon", default=None, help="path to PresentMon.exe")
    parser.add_argument("--exe-name", default="sega_gt_online_windows.exe")
    parser.add_argument("--name", required=True, help="run label")
    parser.add_argument("--mode", choices=("frames", "profile"), default="frames")
    parser.add_argument("--profile", default=None, help="named profile from profiles.json")
    parser.add_argument("--set", action="append", default=[], metavar="section.key=value",
                        help="override on top of the profile (repeatable)")
    parser.add_argument("--settle", type=float, default=5.0, help="seconds after the profile/green flag before measuring")
    parser.add_argument("--measure", type=float, default=12.0, help="seconds of frame capture")
    parser.add_argument("--boot-timeout", type=float, default=900.0, help="seconds to wait for the green flag")
    parser.add_argument("--profile-timeout", type=float, default=240.0, help="seconds to wait for the pass profile")
    args = parser.parse_args()

    game_dir = Path(args.game_dir).resolve()
    exe = game_dir / args.exe_name
    iso = Path(args.iso)
    if not exe.is_file():
        raise SystemExit(f"executable not found: {exe}")
    if not iso.is_file():
        raise SystemExit(f"ISO not found: {iso}")
    runs_dir = Path(args.runs_dir).resolve() if args.runs_dir else game_dir.parent / "runs"
    run_dir = runs_dir / args.name
    run_dir.mkdir(parents=True, exist_ok=True)
    presentmon = Path(args.presentmon) if args.presentmon else game_dir.parent / "tools" / "PresentMon-2.6.1-x64.exe"
    if not presentmon.is_file():
        raise SystemExit(f"PresentMon not found: {presentmon}")

    overrides = {"files.iso": str(iso)}
    profiles = load_profiles()
    if args.profile:
        if args.profile not in profiles:
            raise SystemExit(f"unknown profile {args.profile!r}; known: {', '.join(sorted(profiles)) or '(none)'}")
        overrides.update(profiles[args.profile])
    for item in args.set:
        key, _, value = item.partition("=")
        overrides[key.strip().lower()] = value.strip()
    overrides["files.iso"] = str(iso)
    ini = write_ini(game_dir, overrides)

    log = game_dir / "cache" / "sega_gt_online.log"
    if log.is_file():
        log.unlink()
    csv_path = run_dir / "presentmon.csv"
    if csv_path.is_file():
        csv_path.unlink()

    env = os.environ.copy()
    env.update({
        "SGT_VERIFY_SCENES": "1",
        "SGT_PROFILE_RACE": "1",
        "SGT_NO_UPDATE_CHECK": "1",
        "SGT_NO_CRASH_DIALOG": "1",
        "SDL_AUDIO_DRIVER": "dummy",
    })
    if args.mode == "profile":
        env["SGT_GPU_PASS_PROFILE"] = "1"
        env["SGT_SAMPLE_CPU"] = str(run_dir / "cpu_samples.txt")

    record = {
        "name": args.name,
        "mode": args.mode,
        "profile": args.profile,
        "overrides": {k: v for k, v in sorted(overrides.items()) if k != "files.iso"},
        "started": time.strftime("%Y-%m-%d %H:%M:%S"),
        "ini": str(ini),
    }
    print(f"[bench] {args.name}: mode={args.mode} profile={args.profile} overrides={len(overrides) - 1}", flush=True)

    pm = subprocess.Popen(
        [str(presentmon), "--process_name", args.exe_name, "--output_file", str(csv_path),
         "--no_console_stats", "--stop_existing_session", "--terminate_on_proc_exit", "--qpc_time_ms"],
        stdout=(run_dir / "presentmon.log").open("w", encoding="utf-8"),
        stderr=subprocess.STDOUT,
    )
    game = None
    try:
        game = subprocess.Popen(
            [str(exe), "--play"], cwd=game_dir, env=env,
            stdout=(run_dir / "game_stdout.log").open("w", encoding="utf-8"),
            stderr=subprocess.STDOUT,
        )
        record["pid"] = game.pid
        if not wait_for_log(log, GO_LINE, time.monotonic() + args.boot_timeout, game):
            record["error"] = "green flag never appeared"
            print(f"[bench] {args.name}: FAILED ({record['error']}); see {log}", flush=True)
            return 2
        record["green_flag_s"] = round(time.monotonic(), 1)
        if args.mode == "profile":
            if not wait_for_log(log, PROFILE_END, time.monotonic() + args.profile_timeout, game):
                record["error"] = "GPU pass profile never appeared"
                print(f"[bench] {args.name}: FAILED ({record['error']})", flush=True)
                return 2
        time.sleep(args.settle)
        t0 = qpc_ms()
        time.sleep(args.measure)
        t1 = qpc_ms()
        record["window_ms"] = [round(t0, 1), round(t1, 1)]
    finally:
        if game is not None and game.poll() is None:
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(game.pid)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            pm.wait(timeout=30)
        except subprocess.TimeoutExpired:
            pm.kill()

    record["presentmon"] = parse_presentmon(csv_path, args.exe_name, t0, t1)
    record["log"] = parse_log(log)
    (run_dir / "result.json").write_text(json.dumps(record, indent=2), encoding="utf-8")
    with (runs_dir / "results.jsonl").open("a", encoding="utf-8") as handle:
        handle.write(json.dumps(record) + "\n")

    pm_data = record["presentmon"]
    if "fps_median" in pm_data:
        print(f"[bench] {args.name}: fps_median={pm_data['fps_median']} "
              f"frame_ms={pm_data['frame_ms']['median']} p95={pm_data['frame_ms']['p95']} "
              f"gpu_active_ms={pm_data.get('gpu_active_ms', {}).get('median')} "
              f"cpu_busy_ms={pm_data.get('cpu_busy_ms', {}).get('median')}", flush=True)
    else:
        print(f"[bench] {args.name}: no frame data ({pm_data})", flush=True)
    if "gpu_passes_ms" in record["log"]:
        print(f"[bench] {args.name}: GPU passes, total {record['log'].get('profile_total_ms')} ms "
              f"at {record['log'].get('profile_size')}", flush=True)
        for name, ms in sorted(record["log"]["gpu_passes_ms"].items(), key=lambda kv: -kv[1]):
            print(f"    {name:<28} {ms:8.3f} ms", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
