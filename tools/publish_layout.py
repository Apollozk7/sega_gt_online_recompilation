"""Publish the native executable without modifying original inputs or player data."""
from pathlib import Path
import re
import shutil
import sys
import time
source = Path(__file__).resolve().parents[1]
game = source.parent
build = Path(sys.argv[1])
release = build / (sys.argv[2] if len(sys.argv) > 2 else "Release")
package = game / "binaries"
package.mkdir(exist_ok=True)
for suffix in (".exe",):
    file = release / (game.name + suffix)
    if file.is_file():
        for attempt in range(4):
            try:
                shutil.copy2(file, package / file.name)
                break
            except PermissionError:
                if attempt == 3:
                    raise
                time.sleep(1)
solution = build / (game.name + ".slnx")
if solution.is_file():
    prefix = build.relative_to(game).as_posix() + "/"
    text = re.sub(r'(Path|Project)="([^"\n]+\.vcxproj)"', lambda m: m[1] + '="' + prefix + m[2] + '"', solution.read_text())
    (game / solution.name).write_text(text)
