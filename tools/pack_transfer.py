"""Produce a deterministic HTTP gzip body from the standalone transfer page."""
import gzip
from pathlib import Path
import sys


def pack(source: Path, dest: Path) -> None:
    page = source.read_bytes()
    with dest.open("wb") as output:
        with gzip.GzipFile(filename="", fileobj=output, mode="wb", mtime=0, compresslevel=9) as gz:
            gz.write(page)


if __name__ == "__main__":
    pack(Path(sys.argv[1]), Path(sys.argv[2]))
