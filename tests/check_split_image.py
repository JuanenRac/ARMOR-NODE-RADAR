#!/usr/bin/env python3
# ARMOR-NODE-RADAR - a USB flash without "erase" never writes over the settings store of a node.
# Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import split_image  # noqa: E402

failures: list[str] = []


def check(condition: bool, what: str) -> None:
    if not condition:
        failures.append(what)


parts = split_image.partitions()
app = parts["ota_0"][0]
image = bytes((i * 7 + 3) % 251 for i in range(app + 4096))
cut = split_image.segments(image)

for name, offset, data in cut:
    check(image[offset:offset + len(data)] == data, f"{name} does not hold the bytes of the image at {offset:#x}")
    for kept in ("nvs", "nvs_keys"):
        start, size = parts[kept]
        check(offset + len(data) <= start or offset >= start + size, f"{name} writes over {kept}")
check([offset for _, offset, _ in cut] == [0, parts["otadata"][0], app], "the offsets are not boot, otadata and the application")
check(cut[-1][2] == image[app:], "the application is cut short")
try:
    split_image.segments(image[:app])
    check(False, "an image with no application is accepted")
except ValueError:
    pass

flash = (ROOT / "tools" / "flash.bat").read_text(encoding="utf-8")
check("split_image.py" in flash, "flash.bat does not cut the image")
whole = [line for line in flash.splitlines() if "write_flash" in line and "%IMAGE%.bin" in line]
check(all('"%ERASE%"=="1"' in line for line in whole), "flash.bat writes the whole image over the settings without erase")

for name, offset, _ in cut:
    check(f'{offset:#x} "%PARTS%\\{name}"' in flash, f"flash.bat does not write {name} at {offset:#x}")

for failure in failures:
    print("FAIL:", failure)
print(f"split image: {len(failures)} failures")
sys.exit(1 if failures else 0)
