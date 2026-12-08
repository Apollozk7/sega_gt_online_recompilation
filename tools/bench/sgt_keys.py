"""Keyboard driver and screen capture for the Sega GT Online benchmark session.

The release build ships no way to start a race from the command line, so the
benchmark reaches one by walking the menus with synthetic key presses. This
helper sends keys to the focused game window and grabs the window's pixels, so a
navigation step can be checked before the next one is sent.

  python tools/bench/sgt_keys.py shot out.png
  python tools/bench/sgt_keys.py key down enter --gap 0.4
  python tools/bench/sgt_keys.py focus --title "Sega GT Online"
  python tools/bench/sgt_keys.py tail 20 --log <game-dir>/cache/sega_gt_online.log
"""

from __future__ import annotations

import argparse
import ctypes
import sys
import time
from ctypes import wintypes
from pathlib import Path

VK = {
    "up": 0x26, "down": 0x28, "left": 0x25, "right": 0x27,
    "enter": 0x0D, "esc": 0x1B, "backspace": 0x08, "space": 0x20, "tab": 0x09,
    "f1": 0x70, "f2": 0x71, "f3": 0x72, "f4": 0x73, "f5": 0x74, "f6": 0x75,
    "f7": 0x76, "f8": 0x77, "f9": 0x78, "f10": 0x79, "f11": 0x7A, "f12": 0x7B,
}
for _index, _letter in enumerate("abcdefghijklmnopqrstuvwxyz"):
    VK[_letter] = 0x41 + _index
for _digit in "0123456789":
    VK[_digit] = 0x30 + int(_digit)

KEYEVENTF_KEYUP = 0x0002
INPUT_KEYBOARD = 1
SW_RESTORE = 9
HWND_TOPMOST = -1
SWP_NOMOVE = 0x0002
SWP_NOSIZE = 0x0001


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", wintypes.WORD), ("wScan", wintypes.WORD), ("dwFlags", wintypes.DWORD),
                ("time", wintypes.DWORD), ("dwExtraInfo", ctypes.POINTER(ctypes.c_ulong))]


class INPUT(ctypes.Structure):
    class _Union(ctypes.Union):
        _fields_ = [("ki", KEYBDINPUT), ("pad", ctypes.c_byte * 24)]
    _anonymous_ = ("u",)
    _fields_ = [("type", wintypes.DWORD), ("u", _Union)]


def send_key(vk: int, up: bool) -> None:
    event = INPUT(type=INPUT_KEYBOARD, ki=KEYBDINPUT(wVk=vk, wScan=0, dwFlags=KEYEVENTF_KEYUP if up else 0,
                                                     time=0, dwExtraInfo=None))
    ctypes.windll.user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT))


def press(name: str, hold: float = 0.08) -> None:
    vk = VK.get(name.lower())
    if vk is None:
        raise SystemExit(f"unknown key {name!r}; known: {', '.join(sorted(VK))}")
    send_key(vk, False)
    time.sleep(hold)
    send_key(vk, True)


def find_window(title: str) -> int:
    user = ctypes.windll.user32
    handle = user.FindWindowW(None, title)
    if not handle:
        # Fall back to a prefix match over the top-level windows, hidden ones included:
        # the benchmark often runs with SGT_HIDDEN_WINDOW so it never covers the desktop.
        found = []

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
        handle = found[0] if found else 0
    return handle


def focus(title: str, topmost: bool = False) -> int:
    """Bring the game window forward and confirm it really owns the keyboard.

    Synthetic keys go to whatever window is in the foreground, so every press
    checks ownership first and refuses to type into another application.
    """
    user = ctypes.windll.user32
    handle = find_window(title)
    if not handle:
        raise SystemExit(f"window not found: {title!r}")
    user.ShowWindow(handle, SW_RESTORE)
    if topmost:
        user.SetWindowPos(handle, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE)
    user.SetForegroundWindow(handle)
    time.sleep(0.2)
    if user.GetForegroundWindow() != handle:
        # The foreground lock can refuse the switch; attaching the input queues
        # of both threads lets the target take focus.
        current = user.GetWindowThreadProcessId(user.GetForegroundWindow(), None)
        target = user.GetWindowThreadProcessId(handle, None)
        user.AttachThreadInput(current, target, True)
        user.BringWindowToTop(handle)
        user.SetForegroundWindow(handle)
        user.AttachThreadInput(current, target, False)
        time.sleep(0.2)
    if user.GetForegroundWindow() != handle:
        raise SystemExit(f"could not focus {title!r}; not sending keys")
    return handle


def ensure_foreground(handle: int) -> None:
    if ctypes.windll.user32.GetForegroundWindow() != handle:
        raise SystemExit("game window lost keyboard focus; refusing to send keys")


def window_rect(handle: int) -> tuple[int, int, int, int]:
    """Window rectangle in physical pixels, so it matches what ImageGrab returns."""
    rect = wintypes.RECT()
    user = ctypes.windll.user32
    user.GetWindowRect(handle, ctypes.byref(rect))
    scale = user.GetDpiForWindow(handle) / 96.0 if hasattr(user, "GetDpiForWindow") else 1.0
    return (int(rect.left * scale), int(rect.top * scale), int(rect.right * scale), int(rect.bottom * scale))


def shot(path: Path, title: str | None) -> None:
    from PIL import ImageGrab
    image = ImageGrab.grab()
    if title:
        handle = find_window(title)
        if handle:
            left, top, right, bottom = window_rect(handle)
            if right > left and bottom > top:
                image = image.crop((max(left, 0), max(top, 0), min(right, image.width), min(bottom, image.height)))
    path.parent.mkdir(parents=True, exist_ok=True)
    image.save(path)
    print(f"{path} {image.width}x{image.height}")


def window_title(handle: int) -> str:
    user = ctypes.windll.user32
    length = user.GetWindowTextLengthW(handle)
    buffer = ctypes.create_unicode_buffer(length + 1)
    user.GetWindowTextW(handle, buffer, length + 1)
    return buffer.value


def sample_title(title: str, seconds: float, interval: float, series: bool = False) -> int:
    """The game reports its own frame pacing in the window title: FPS, frame ms, CPU ms, GPU ms."""
    import re
    import statistics
    handle = find_window(title)
    if not handle:
        raise SystemExit(f"window not found: {title!r}")
    pattern = re.compile(r"([\d.]+) FPS - ([\d.]+) ms \(CPU ([\d.]+) ms, GPU ([\d.]+) ms\)")
    frames: list[tuple[float, float, float, float]] = []
    start = time.monotonic()
    deadline = start + seconds
    while time.monotonic() < deadline:
        match = pattern.search(window_title(handle))
        if match:
            values = tuple(float(g) for g in match.groups())
            frames.append(values)
            if series:
                print(f"t={time.monotonic() - start:6.1f}s fps={values[0]:6.1f} frame={values[1]:8.2f} "
                      f"cpu={values[2]:8.2f} gpu={values[3]:8.2f}", flush=True)
        time.sleep(interval)
    if not frames:
        print("no frame samples; title was: " + window_title(handle))
        return 1
    for label, index in (("fps", 0), ("frame_ms", 1), ("cpu_ms", 2), ("gpu_ms", 3)):
        values = sorted(f[index] for f in frames)
        print(f"{label:<9} median={statistics.median(values):8.2f} min={values[0]:8.2f} "
              f"max={values[-1]:8.2f} n={len(values)}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    keys = sub.add_parser("key", help="press keys in order")
    keys.add_argument("keys", nargs="+")
    keys.add_argument("--gap", type=float, default=0.35, help="seconds between keys")
    keys.add_argument("--hold", type=float, default=0.08)
    keys.add_argument("--title", default="Sega GT Online")
    grab = sub.add_parser("shot", help="save the game window (or the screen) as PNG")
    grab.add_argument("path")
    grab.add_argument("--title", default="Sega GT Online")
    grab.add_argument("--screen", action="store_true", help="capture the whole screen")
    foc = sub.add_parser("focus")
    foc.add_argument("--title", default="Sega GT Online")
    tail = sub.add_parser("tail", help="last lines of the game log")
    tail.add_argument("count", type=int)
    tail.add_argument("--log", required=True)
    tail.add_argument("--grep", default=None)
    samp = sub.add_parser("sample", help="sample the game's own frame pacing from the window title")
    samp.add_argument("seconds", type=float)
    samp.add_argument("--interval", type=float, default=0.5)
    samp.add_argument("--title", default="Sega GT Online")
    samp.add_argument("--series", action="store_true", help="print every sample with its timestamp")
    args = parser.parse_args()

    if args.command == "key":
        handle = focus(args.title)
        for index, name in enumerate(args.keys):
            if index:
                time.sleep(args.gap)
            ensure_foreground(handle)
            press(name, args.hold)
        print(f"pressed {' '.join(args.keys)}")
    elif args.command == "shot":
        shot(Path(args.path), None if args.screen else args.title)
    elif args.command == "focus":
        print(f"focused hwnd {focus(args.title)}")
    elif args.command == "tail":
        text = Path(args.log).read_text(encoding="utf-8", errors="replace").splitlines()
        if args.grep:
            text = [line for line in text if args.grep.lower() in line.lower()]
        for line in text[-args.count:]:
            print(line[:200])
    elif args.command == "sample":
        return sample_title(args.title, args.seconds, args.interval, args.series)
    return 0


if __name__ == "__main__":
    sys.exit(main())
