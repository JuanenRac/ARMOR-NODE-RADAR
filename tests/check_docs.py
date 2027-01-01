#!/usr/bin/env python3
# ARMOR-NODE-RADAR - the figures and claims of the documents that had fallen behind the code: partition sizes in the eight READMEs, and statements that are no longer true.
# Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
import csv
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sizes = {row[0].strip(): int(row[4].strip(), 0) for row in csv.reader((ROOT / "partitions.csv").read_text(encoding="utf-8").splitlines())
         if len(row) >= 5 and not row[0].startswith("#")}
failures: list[str] = []

for name in ("README.md", "README_spa.md", "README_fra.md", "README_ita.md", "README_deu.md", "README_zho.md", "README_jpn.md", "README_por.md"):
    lines = [line for line in (ROOT / name).read_text(encoding="utf-8").splitlines() if "nvs_keys" in line and "ota_0" in line]
    if len(lines) != 1:
        failures.append(f"{name}: no single line about the partitions")
        continue
    figures = [int(number) for number in re.findall(r"(?<![\w.])(\d+)[ -]?[KM][Bo]\b", lines[0])]
    wanted = [16, sizes["nvs"] // 1024, sizes["ota_0"] // (1024 * 1024), sizes["coredump"] // 1024, sizes["nvs_keys"] // 1024]
    if figures != wanted:
        failures.append(f"{name}: partition sizes {figures}, partitions.csv gives {wanted}")

stale = {
    "docs/SENSORS.md": ("No sensor has been connected to a node yet", "none of this has run with a sensor on a board"),
    "docs/HARDWARE_BOUNDARY.md": ("No frame has been captured from a real module yet",),
    "docs/BENCH_TESTS.md": ("Nothing here has been run on hardware yet",),
    "docs/BENCH_BRINGUP.md": ("never against a real module", "No LD2461 (no document)", "The panel and the API are plain HTTP"),
    "docs/BLE_PROVISIONING.md": ("no phone has yet been recorded", "None of this has yet been recorded"),
    "docs/NODE_PANEL.md": ("`OFF`, `TOGGLE`", "Pins keep their state and their commands"),
    "README.md": ("None of it has run with a sensor on a board yet", "is not checked: an explicit limit", "with no valid key every order is refused"),
}
for name, phrases in stale.items():
    text = (ROOT / name).read_text(encoding="utf-8")
    failures += [f"{name}: still says \"{phrase}\"" for phrase in phrases if phrase in text]

for failure in failures:
    print("FAIL:", failure)
print(f"documents: {len(failures)} failures")
sys.exit(1 if failures else 0)
