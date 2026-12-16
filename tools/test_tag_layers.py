# Copyright (C) 2026 Veritaware
# SPDX-License-Identifier: GPL-2.0-or-later

import hashlib
import json
import struct
import tempfile
import unittest
from pathlib import Path

from tag_layers import NODE, TEXT, annotate


def chunk(kind, data):
    return struct.pack("<IH", 6 + len(data), kind) + data


def layer(name, typ, depth):
    return chunk(0x2004, struct.pack("<HHH10xH", 1, typ, depth, len(name)) + name)


def ase(*chunks):
    data = b"".join(chunks)
    first = struct.pack("<IHHII", 16 + len(data), 0xF1FA, len(chunks), 0, 0) + data
    second = struct.pack("<IHHII", 16, 0xF1FA, 0, 0, 0)
    return struct.pack("<IHH120x", 144 + len(first), 0xA5E0, 2) + first + second


class MetadataTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.font = Path(folder.name) / "chosen.ttf"
        self.font.write_bytes(b"\0\1\0\0test")
        self.fonts = {"Pixel": self.font}
        self.fallback = chunk(0x2005, b"\1\0" + bytes(14) + b"original ink")
        self.user = chunk(0x2020, struct.pack("<I", 2) + b"RGBA")
        self.parent = layer(b"Card", 1, 0)
        self.label = layer(b"Label", 0, 1)
        self.original = ase(self.parent, self.label, self.user, self.fallback)
        self.text = {
            "id": "caption",
            "text": "Hello\nPizzéria",
            "font": "Pixel",
            "size": 8,
            "lineHeight": 11,
            "rect": [3, 6, 54, 18],
            "margins": [1, 0, 1, 0],
            "align": "left",
            "verticalAlign": "top",
            "color": "#352F44",
            "antialias": False,
            "license": "fixture",
        }
        self.tags = {"Card": {"id": "card", "pivot": [12, 10]}, "Card/Label": self.text}

    def test_preserves_existing_chunks_and_reapplication(self):
        data = annotate(self.original, self.tags, self.fonts)
        self.assertEqual(data, annotate(data, self.tags, self.fonts))
        self.assertTrue(data.endswith(b"RGBA" + self.fallback + self.original[-16:]))
        self.assertEqual(len(data), struct.unpack_from("<I", data)[0])
        self.assertEqual(len(data) - 144, struct.unpack_from("<I", data, 128)[0])
        self.assertEqual(5, struct.unpack_from("<H", data, 134)[0])
        self.assertIn(NODE.encode(), data)
        tag = json.loads(data.split(TEXT.encode())[1].split(b"RGBA")[0])
        self.assertEqual(self.text["text"], tag["text"])
        self.assertEqual(
            hashlib.sha256(self.font.read_bytes()).hexdigest(), tag["fontSha256"]
        )
        self.assertNotIn(str(self.font).encode(), data)
        self.assertNotIn(self.font.read_bytes(), data)

    def test_rejects_missing_fallback_notes_and_ambiguous_paths(self):
        note = chunk(0x2020, struct.pack("<IH", 1, 4) + b"note")
        for data in (
            ase(self.parent, self.label),
            ase(self.parent, self.label, note, self.fallback),
            ase(self.parent, self.label, self.label, self.fallback),
            self.original[:-1],
        ):
            with self.assertRaises(ValueError):
                annotate(data, self.tags, self.fonts)

    def test_rejects_duplicate_ids_and_bad_font_references(self):
        for override in (
            {"id": "card"},
            {"font": "/private/path.ttf"},
            {"fontSha256": "wrong"},
            {"font": "missing"},
            {"license": ""},
            {"margins": [0, 10, 0, 10]},
            {"text": "a" * 65536},
        ):
            with self.assertRaises(ValueError):
                annotate(
                    self.original,
                    {**self.tags, "Card/Label": {**self.text, **override}},
                    self.fonts,
                )

    def test_text_updates_retain_id(self):
        data = annotate(self.original, self.tags, self.fonts)
        self.text["text"] = "Replacement"
        self.assertIn(b"Replacement", annotate(data, self.tags, self.fonts))
        self.text["id"] = "new"
        with self.assertRaises(ValueError):
            annotate(data, self.tags, self.fonts)


if __name__ == "__main__":
    unittest.main()
