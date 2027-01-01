#!/usr/bin/env python3
# ARMOR-NODE-RADAR - a fault of the settings storage or of the network never aborts the node: it would restart for ever, with no way in.
# Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
bad = [f"main/{name}: line {number}" for name in ("node_store.cpp", "network.cpp")
       for number, line in enumerate((ROOT / "main" / name).read_text(encoding="utf-8").splitlines(), 1) if "ESP_ERROR_CHECK" in line]
for where in bad:
    print(f"FAIL: {where} aborts the node on an error")
print(f"boot survives: {len(bad)} failures")
sys.exit(1 if bad else 0)
