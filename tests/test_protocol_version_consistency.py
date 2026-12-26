import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_platformio_has_no_independent_protocol_version() -> None:
    text = (ROOT / "platformio.ini").read_text(encoding="utf-8")
    assert not re.search(r"^protocol_version\s*=", text, re.MULTILINE)


def test_generated_header_matches_ssot() -> None:
    ssot = json.loads(
        (ROOT / "protocol/ssot/commands.json").read_text(encoding="utf-8")
    )["version"]
    header = (ROOT / "src/ferqon_commands.h").read_text(encoding="utf-8")
    assert f'FERQON_PROTOCOL_VERSION         "{ssot}"' in header


def test_production_board_metadata_matches_ssot() -> None:
    ssot = json.loads(
        (ROOT / "protocol/ssot/commands.json").read_text(encoding="utf-8")
    )["version"]
    for board in ["pico", "esp32", "esp32s3", "teensy40", "teensy41"]:
        text = (ROOT / "platforms" / board / "board.yml").read_text(encoding="utf-8")
        assert f'protocol_version: "{ssot}"' in text
