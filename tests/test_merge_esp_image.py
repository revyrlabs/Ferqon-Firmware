from pathlib import Path

import pytest

from tools.merge_esp_image import merge_segments


def test_merge_segments_fills_gaps_and_writes_flashable_image(tmp_path: Path) -> None:
    output = tmp_path / "merged.bin"
    merge_segments(
        [
            (0x1000, b"boot"),
            (0x8000, b"part"),
            (0x10000, b"app"),
        ],
        output,
    )

    data = output.read_bytes()
    assert len(data) == 0x10000 + 3
    assert data[:0x1000] == b"\xff" * 0x1000
    assert data[0x1000:0x1004] == b"boot"
    assert data[0x8000:0x8004] == b"part"
    assert data[0x10000:] == b"app"


def test_merge_segments_rejects_overlap(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="overlap"):
        merge_segments([(0x1000, b"1234"), (0x1002, b"xx")], tmp_path / "merged.bin")
