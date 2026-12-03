#!/usr/bin/env python3
"""Turn a file into a C byte array: embed.py INPUT OUTPUT SYMBOL."""
import sys
from pathlib import Path

source, target, symbol = sys.argv[1:]
data = Path(source).read_bytes()
rows = (",".join(str(b) for b in data[i:i + 20]) for i in range(0, len(data), 20))
Path(target).write_text(f"static const unsigned char {symbol}[] = {{\n" + ",\n".join(rows) + "\n};\n")
