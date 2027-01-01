#!/usr/bin/env python3
# ARMOR-NODE-RADAR - cuts the merged image of a node into the parts a USB flash may write without touching what the node remembers.
# Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
"""The merged image starts at 0x0 and its gaps are filled with 0xFF, so writing it whole also blanks the settings store (`nvs`) and its
keys (`nvs_keys`): the node comes back with no settings and no users. This writes three files instead, from the offsets of partitions.csv:

  boot.bin     0x0 up to the settings store (bootloader and partition table)
  otadata.bin  the record of which application slot starts
  app.bin      the application, from the first slot to the end of the image

and prints one "OFFSET FILE" line for each, in the order esptool takes them."""
from __future__ import annotations

import csv
import sys
from pathlib import Path

TABLE = Path(__file__).resolve().parent.parent / "partitions.csv"


def partitions(table: Path = TABLE) -> dict[str, tuple[int, int]]:
    """Name -> (offset, size) of every partition of the table."""
    found = {}
    for row in csv.reader(table.read_text(encoding="utf-8").splitlines()):
        if len(row) >= 5 and not row[0].lstrip().startswith("#"):
            found[row[0].strip()] = (int(row[3].strip(), 0), int(row[4].strip(), 0))
    return found


def segments(image: bytes, table: Path = TABLE) -> list[tuple[str, int, bytes]]:
    """(file name, flash offset, bytes) of what to write; ValueError when the image does not reach the application."""
    parts = partitions(table)
    settings, otadata, app = parts["nvs"][0], parts["otadata"], parts["ota_0"][0]
    if len(image) <= app:
        raise ValueError(f"the image is {len(image)} bytes and the application starts at {app:#x}: this is not a merged image of a node")
    return [
        ("boot.bin", 0, image[:settings]),
        ("otadata.bin", otadata[0], image[otadata[0]:otadata[0] + otadata[1]]),
        ("app.bin", app, image[app:]),
    ]


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: split_image.py IMAGE OUTPUT_DIR", file=sys.stderr)
        return 2
    out = Path(argv[1])
    try:
        cut = segments(Path(argv[0]).read_bytes())
        out.mkdir(parents=True, exist_ok=True)
        for name, offset, data in cut:
            (out / name).write_bytes(data)
            print(f"{offset:#x} {out / name}")
    except (OSError, ValueError) as error:
        print(f"split_image: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
