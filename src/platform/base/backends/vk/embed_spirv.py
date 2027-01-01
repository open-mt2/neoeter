#!/usr/bin/env python3
"""Embed SPIR-V binaries as C arrays in a generated header.

usage: embed_spirv.py <out.h> <symbol>=<file.spv> [<symbol>=<file.spv> ...]
"""
import sys
from pathlib import Path


def main() -> int:
    out = Path(sys.argv[1])
    lines = ["#pragma once", "#include <cstddef>", "#include <cstdint>", ""]
    for spec in sys.argv[2:]:
        symbol, path = spec.split("=", 1)
        data = Path(path).read_bytes()
        if len(data) % 4 != 0:
            raise SystemExit(f"{path}: SPIR-V size is not a multiple of 4")
        words = [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]
        lines.append(f"static const uint32_t {symbol}[] = {{")
        for i in range(0, len(words), 8):
            lines.append("\t" + ", ".join(f"0x{w:08x}u" for w in words[i:i + 8]) + ",")
        lines.append("};")
        lines.append(f"static const size_t {symbol}Size = sizeof({symbol});")
        lines.append("")
    out.write_text("\n".join(lines), "utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
