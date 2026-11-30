"""Standalone executable smoke test for Sega GT Online.

Copies ONLY binaries/sega_gt_online.exe into a disposable temporary folder
(with zero external DLLs, shaders, or cache) and verifies:
  1. Embedded runtime bundle self-extraction
  2. Built-in unit & subsystem verifications (launcher, inferred PBR materials,
     Xbox/DualSense input, and Official Events podium table)
  3. Live boot from the European Xbox ISO through title -> main menu -> modes
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def run_step(name: str, args: list[str], cwd: Path, env: dict[str, str], timeout: int = 180) -> None:
    print(f"[smoke] {name}...", flush=True)
    result = subprocess.run(
        args,
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if result.returncode != 0:
        if result.stdout:
            print(result.stdout, file=sys.stderr)
        if result.stderr:
            print(result.stderr, file=sys.stderr)
        raise SystemExit(f"[smoke] FAILED: {name} exited with {result.returncode}")
    print(f"[smoke] PASS: {name}", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify standalone sega_gt_online.exe from a clean folder.")
    parser.add_argument("iso", nargs="?", type=Path, help="Optional path to European Sega GT Online .iso")
    parser.add_argument(
        "--exe",
        type=Path,
        default=Path(__file__).resolve().parents[2] / "binaries" / "sega_gt_online.exe",
        help="Path to standalone sega_gt_online.exe",
    )
    parser.add_argument("--skip-play", action="store_true", help="Skip the live ISO boot check")
    args = parser.parse_args()

    exe_source = args.exe.resolve()
    if not exe_source.is_file():
        raise SystemExit(f"Executable not found: {exe_source}")

    env = os.environ.copy()
    env["SDL_AUDIO_DRIVER"] = "dummy"

    with tempfile.TemporaryDirectory(prefix="sgt_standalone_") as tmp:
        stage = Path(tmp)
        staged_exe = stage / "sega_gt_online.exe"
        shutil.copy2(exe_source, staged_exe)
        print(f"[smoke] Staged standalone EXE ({staged_exe.stat().st_size:,} bytes) in {stage}", flush=True)

        run_step("launcher", [str(staged_exe), "--verify-launcher"], stage, env)
        run_step("inferred-materials", [str(staged_exe), "--verify-inferred-materials"], stage, env)
        run_step("xbox-input", [str(staged_exe), "--verify-xbox-input"], stage, env)
        run_step("champion-final", [str(staged_exe), "--verify-champion-final"], stage, env)

        # Verify runtime bundle extracted cleanly into cache/
        extracted_sdl = stage / "cache" / "SDL3.dll"
        extracted_shaders = stage / "cache" / "shaders"
        if not extracted_sdl.is_file() or not extracted_shaders.is_dir():
            raise SystemExit("[smoke] FAILED: runtime bundle did not extract SDL3.dll and shaders/")
        shader_count = len(list(extracted_shaders.glob("*")))
        print(f"[smoke] Verified runtime bundle extraction: SDL3.dll + {shader_count} compiled shaders", flush=True)

        if args.iso and not args.skip_play:
            iso_path = args.iso.resolve()
            if not iso_path.is_file():
                raise SystemExit(f"ISO not found: {iso_path}")
            run_step("live-play-boot", [str(staged_exe), "--play", str(iso_path)], stage, env, timeout=240)

    print("[smoke] ALL CHECKS PASSED.", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
