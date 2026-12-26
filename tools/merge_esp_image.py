"""Merge ESP bootloader, partition table, and application into one flash image."""

from __future__ import annotations

import argparse
from pathlib import Path


def merge_segments(segments: list[tuple[int, bytes]], output: Path) -> None:
    """Write merged binary segments, filling gaps with erased-flash bytes."""
    if not segments:
        raise ValueError("at least one segment is required")
    ordered = sorted(segments, key=lambda item: item[0])
    end = max(offset + len(data) for offset, data in ordered)
    image = bytearray(b"\xff" * end)
    cursor = 0
    for offset, data in ordered:
        if not data:
            raise ValueError("empty firmware segment")
        if offset < cursor:
            raise ValueError("firmware segments overlap")
        image[offset : offset + len(data)] = data
        cursor = offset + len(data)
    output.write_bytes(bytes(image))


def _offset(value: str) -> int:
    try:
        return int(value, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"invalid offset: {value}") from exc


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bootloader", type=Path, required=True)
    parser.add_argument("--bootloader-offset", type=_offset, required=True)
    parser.add_argument("--partitions", type=Path, required=True)
    parser.add_argument("--partitions-offset", type=_offset, default=0x8000)
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--app-offset", type=_offset, default=0x10000)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    segments = [
        (args.bootloader_offset, args.bootloader.read_bytes()),
        (args.partitions_offset, args.partitions.read_bytes()),
        (args.app_offset, args.app.read_bytes()),
    ]
    args.output.parent.mkdir(parents=True, exist_ok=True)
    merge_segments(segments, args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
