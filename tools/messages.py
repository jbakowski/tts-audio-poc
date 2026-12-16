"""Shared by pack.py and tts.py: categories, file names and the texts in messages.toml."""
import re, tomllib
from pathlib import Path

CATEGORIES = ("area", "zone", "alarm")
LIMIT_S = {"area": 4.0, "zone": 4.0, "alarm": 20.0}
NAME = re.compile(r"(area|zone|alarm)_(\d+)(?:_(.*))?\.\w+$")


class MessagesError(Exception):
    pass


def parse_name(name):
    """area_004_north-gate.mp3 -> ("area", 4, "north gate"), or None"""
    m = NAME.match(name)
    if not m or int(m[2]) > 65535:
        return None
    return m[1], int(m[2]), (m[3] or "").replace("-", " ").replace("_", " ")


def load(path):
    """Returns ({(category, number): text}, settings)."""
    try:
        data = tomllib.loads(Path(path).read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise MessagesError(f"{path} not found")
    except (tomllib.TOMLDecodeError, UnicodeDecodeError) as e:
        raise MessagesError(f"{path}: {e}")
    texts = {}
    for category in CATEGORIES:
        for key, text in data.get(category, {}).items():
            if not key.isdigit() or int(key) > 65535:
                raise MessagesError(f"{path}: [{category}] {key}: the number must be 0 to 65535")
            if not isinstance(text, str) or not text.strip():
                raise MessagesError(f"{path}: [{category}] {key}: the text is empty")
            if (category, int(key)) in texts:
                raise MessagesError(f"{path}: [{category}] {int(key)} is listed twice")
            texts[category, int(key)] = " ".join(text.split())
    order = sorted(texts, key=lambda k: (CATEGORIES.index(k[0]), k[1]))
    return {k: texts[k] for k in order}, data.get("elevenlabs", {})
