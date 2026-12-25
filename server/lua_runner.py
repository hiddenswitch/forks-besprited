"""Disposable, resource-limited Lua 5.4 process. No Python callbacks enter Lua."""

import ctypes as c
import json
import os
import re
import resource
import sys
from pathlib import Path


def load_lua_lib():
    candidates = [
        os.environ.get("BESPRITED_LUA_LIB"),
        "liblua5.4.so.0",
        "liblua-5.4.so",
        "liblua5.4.so",
        "liblua.5.4.dylib",
    ]
    last_error = None
    for candidate in candidates:
        if not candidate:
            continue
        try:
            return c.CDLL(candidate)
        except OSError as exc:
            last_error = exc
    raise OSError(f"Unable to load Lua 5.4 shared library: {last_error}")


def literal(obj):
    if isinstance(obj, str):
        # Lua and JSON escape control characters differently. Quote every
        # delimiter and control byte, including embedded NULs, exactly once.
        return '"' + re.sub(r'[\x00-\x1f"\\]', lambda m: f"\\{ord(m[0]):03}", obj) + '"'
    if isinstance(obj, list):
        return "{" + ",".join(map(literal, obj)) + "}"
    if isinstance(obj, dict):
        return (
            "{"
            + ",".join("[" + literal(k) + "]=" + literal(v) for k, v in obj.items())
            + "}"
        )
    if obj is None:
        return "nil"
    return json.dumps(obj, allow_nan=False)


def run(data):
    lua = load_lua_lib()
    ptr = c.c_void_p

    def function(name, result, *args):
        f = getattr(lua, name)
        f.argtypes = args
        f.restype = result
        return f

    state = function("luaL_newstate", ptr)()
    if not state:
        raise MemoryError
    function("luaL_openlibs", None, ptr)(state)
    source = data.pop("source").encode()
    wrapper = Path(__file__).with_name("drawing.lua").read_bytes()
    program = b"local input=" + literal(data).encode() + b"\n" + wrapper
    status = function(
        "luaL_loadbufferx", c.c_int, ptr, c.c_char_p, c.c_size_t, c.c_char_p, c.c_char_p
    )(state, program, len(program), b"@drawing.lua", b"t")
    if not status:
        function("lua_pushlstring", ptr, ptr, c.c_char_p, c.c_size_t)(
            state, source, len(source)
        )
        status = function(
            "lua_pcallk", c.c_int, ptr, c.c_int, c.c_int, c.c_int, c.c_ssize_t, ptr
        )(state, 1, 1, 0, 0, None)
    size = c.c_size_t()
    result = function("lua_tolstring", ptr, ptr, c.c_int, ptr)(state, -1, c.byref(size))
    if not result or size.value > 6 * 1024 * 1024:
        raise ValueError("Lua result missing or too large")
    text = c.string_at(result, size.value).decode()
    if status:
        raise ValueError(text[:2048])
    return text


if __name__ == "__main__":
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    resource.setrlimit(resource.RLIMIT_AS, (512 << 20, 512 << 20))
    resource.setrlimit(resource.RLIMIT_CPU, (4, 4))
    try:
        sys.stdout.write(run(json.load(sys.stdin)))
    except (OSError, ValueError, MemoryError) as error:
        sys.exit(str(error)[:2048] or "Lua memory limit exceeded")
