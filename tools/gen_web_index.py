"""Embed the shared paginator in transfer.html. --check only needs Python."""
import base64
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
PAGE = ROOT / "assets/web/transfer.html"
CHARSET = "assets/fonts/charset.txt"
FALLBACK = "assets/fonts/reader_fallback_data.h"
SOURCES = [
    "main/reader_text.c", "main/reader_layout.c", "tools/web_index/index.c",
]
INPUTS = SOURCES + [
    "tools/web_index/string.h", "main/reader_text.h", "main/reader_layout.h",
    "main/reader_pagemap.h", "main/reader_index.h", "assets/fonts/reader_ascii_advance.h",
    CHARSET, FALLBACK, "tools/gen_web_index.py",
]


def build():
    points = [int(s[2:], 16) for s in (ROOT / CHARSET).read_text().splitlines()
              if s.startswith("U+")]
    fallback = (ROOT / FALLBACK).read_text().split("fallback_codepoints[] = {")[1].split("}")[0]
    points += [int(s, 16) for s in re.findall(r"0x[0-9A-Fa-f]+", fallback)]
    bits = bytearray(max(points) // 8 + 1)
    for cp in points:
        bits[cp // 8] |= 1 << (cp % 8)
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, "coverage.h").write_text("static const unsigned char coverage[] = {" +
                                           ",".join(map(str, bits)) + "};\n")
        target = Path(tmp, "index.wasm")
        subprocess.run(["clang", "--target=wasm32", "-O3", "-mbulk-memory", "-nostdlib",
                        "-ffreestanding", "-Itools/web_index", "-Imain", "-Iassets/fonts",
                        "-I" + tmp, "-Wl,--no-entry,--export-memory,--export=__heap_base,--strip-all",
                        *SOURCES, "-o", str(target)], cwd=ROOT, check=True)
        return base64.b64encode(target.read_bytes()).decode()


if __name__ == "__main__":
    html = PAGE.read_text()
    pattern = r"const INDEX_WASM='([^']*)'; // inputs and module: ([a-f0-9]*)"
    old = re.search(pattern, html)
    check = "--check" in sys.argv
    module = old[1] if check else build()
    digest = hashlib.sha256(b"".join((ROOT / f).read_bytes() for f in INPUTS) +
                            module.encode()).hexdigest()
    if check:
        if not module or old[2] != digest:
            sys.exit("Rebuild transfer.html with python3 tools/gen_web_index.py")
    else:
        PAGE.write_text(html[:old.start()] + "const INDEX_WASM='" + module +
                        "'; // inputs and module: " + digest + html[old.end():])
