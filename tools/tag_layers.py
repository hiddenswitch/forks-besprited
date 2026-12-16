#!/usr/bin/env python3
# Copyright (C) 2026 Veritaware
# SPDX-License-Identifier: GPL-2.0-or-later
"""Attach portable hierarchy and text metadata to a copy of an ASE file."""

import argparse
import hashlib
import json
import re
import struct
from pathlib import Path

NODE = "besprited:node:v1\n"
TEXT = "besprited:text:v1\n"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def array(data, key, count):
    value = data[key]
    require(
        isinstance(value, list)
        and len(value) == count
        and all(type(v) is int and -65535 <= v <= 65535 for v in value),
        f"Invalid {key}",
    )
    return value


def encode(data, fonts, raster):
    data = dict(data)
    require(re.fullmatch(r"[A-Za-z0-9._-]{1,128}", data["id"]), "Invalid node id")
    if "pivot" in data:
        array(data, "pivot", 2)
    keys = {"id", "pivot"}
    prefix = NODE
    if "text" in data:
        require(
            raster, "Text needs a dedicated image layer with a first-frame fallback cel"
        )
        prefix = TEXT
        keys.update(
            (
                "text",
                "font",
                "fontSha256",
                "license",
                "size",
                "lineHeight",
                "antialias",
                "color",
                "rect",
                "margins",
                "align",
                "verticalAlign",
            )
        )
        require(
            isinstance(data["text"], str)
            and data["text"].strip()
            and "\0" not in data["text"],
            "Empty or invalid source text",
        )
        font = data["font"]
        require(
            re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9 ._-]{0,127}", font) and font in fonts,
            "Provide the chosen portable --font ID=FILE",
        )
        require(
            isinstance(data["license"], str) and data["license"].strip(),
            "Missing license",
        )
        with fonts[font].open("rb") as stream:
            require(
                stream.read(4) in (b"\0\1\0\0", b"OTTO", b"true"),
                "Expected a TTF or OTF font",
            )
            stream.seek(0)
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        require(data.get("fontSha256", digest) == digest, "Font hash mismatch")
        data["fontSha256"] = digest
        for key in ("size", "lineHeight"):
            require(type(data[key]) is int and 0 < data[key] <= 4096, f"Invalid {key}")
        require(type(data["antialias"]) is bool, "Invalid antialias")
        require(re.fullmatch(r"#[0-9a-fA-F]{6}", data["color"]), "Expected #RRGGBB")
        require(
            data["align"] in ("left", "center", "right"), "Invalid horizontal alignment"
        )
        require(
            data["verticalAlign"] in ("top", "middle", "bottom"),
            "Invalid vertical alignment",
        )
        _, _, w, h = array(data, "rect", 4)
        l, t, r, b = array(data, "margins", 4)
        require(
            min(l, t, r, b) >= 0 and l + r < w and t + b < h,
            "Invalid content rectangle",
        )
    require(not set(data).difference(keys), "Unexpected metadata field")
    value = (
        prefix + json.dumps(data, ensure_ascii=False, separators=(",", ":"))
    ).encode()
    require(len(value) <= 65535, "Layer metadata exceeds ASE string limit")
    return value


def user_data(chunk):
    if not chunk:
        return 0, "", b""
    flags = struct.unpack_from("<I", chunk, 6)[0]
    if not flags & 1:
        return flags, "", chunk[10:]
    end = 12 + struct.unpack_from("<H", chunk, 10)[0]
    require(end <= len(chunk), "Truncated user data")
    return flags, chunk[12:end].decode(), chunk[end:]


def annotate(source, targets, fonts):
    """Only rewrite the selected layer user-data strings and frame sizes."""
    size, magic, frames = struct.unpack_from("<IHH", source)
    require(size == len(source) and magic == 0xA5E0 and frames, "Invalid ASE header")
    length, magic, legacy, _, count = struct.unpack_from("<IHHII", source, 128)
    end = 128 + length
    require(magic == 0xF1FA and 144 <= end <= size, "Invalid first frame")
    chunks = []
    cursor = 144
    for _ in range(count or legacy):
        n, kind = struct.unpack_from("<IH", source, cursor)
        require(n >= 6 and cursor + n <= end, "Truncated chunk")
        chunks.append((kind, source[cursor : cursor + n]))
        cursor += n
    require(cursor == end, "Unexpected first-frame data")
    cels = {
        struct.unpack_from("<H", chunk, 6)[0]
        for kind, chunk in chunks
        if kind == 0x2005
    }
    parents, seen, found = [], set(), set()
    result = []
    layer = -1
    skip = False
    for i, (kind, chunk) in enumerate(chunks):
        if skip:
            skip = False
            continue
        result.append(chunk)
        if kind != 0x2004:
            continue
        layer += 1
        typ, depth = struct.unpack_from("<HH", chunk, 8)
        length = struct.unpack_from("<H", chunk, 22)[0]
        require(depth <= len(parents) and len(chunk) >= 24 + length, "Malformed layer")
        name = chunk[24 : 24 + length].decode()
        parents = parents[:depth]
        key = "/".join([*parents, name])
        if typ == 1:
            parents.append(name)
        following = chunks[i + 1] if i + 1 < len(chunks) else None
        old = following[1] if following and following[0] == 0x2020 else None
        flags, text, tail = user_data(old)
        tagged = text.startswith((NODE, TEXT))
        prior = json.loads(text.split("\n", 1)[1])["id"] if tagged else None
        if key in targets:
            require(key not in found, f"Ambiguous layer path {key}")
            found.add(key)
            require(not text or tagged, f"Preserve the existing note on {key}")
            record = targets[key]
            require(
                prior is None or prior == record["id"],
                f"Cannot change stable id on {key}",
            )
            value = encode(record, fonts, typ == 0 and layer in cels)
            payload = struct.pack("<IH", flags | 1, len(value)) + value + tail
            result.append(struct.pack("<IH", len(payload) + 6, 0x2020) + payload)
            skip = old is not None
            prior = record["id"]
        if prior is not None:
            require(prior not in seen, f"Duplicate node id {prior}")
            seen.add(prior)
    require(
        found and found == set(targets),
        f"Unmatched paths {sorted(set(targets) - found)}",
    )
    body = b"".join(result)
    header = bytearray(source[:144])
    struct.pack_into("<I", header, 0, size + 144 + len(body) - end)
    struct.pack_into("<I", header, 128, len(body) + 16)
    struct.pack_into("<H", header, 134, min(len(result), 65535))
    struct.pack_into(
        "<I", header, 140, len(result) if count or len(result) >= 65535 else 0
    )
    return bytes(header) + body + source[end:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("source", "manifest", "output"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--font", action="append", default=[], metavar="ID=FILE")
    args = parser.parse_args()
    try:
        fonts = {}
        for spec in args.font:
            name, filename = spec.split("=", 1)
            require(name not in fonts, "Duplicate font id")
            fonts[name] = Path(filename)
        result = annotate(
            args.source.read_bytes(),
            json.loads(args.manifest.read_text(encoding="utf-8")),
            fonts,
        )
        with args.output.open("xb") as output:
            output.write(result)
    except (ValueError, OSError, KeyError, TypeError, struct.error) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
