"""Return bounded timing records only to the caller. MCP owns export and baggage."""

import re
import secrets
import time
from contextlib import contextmanager
from contextvars import ContextVar

_current = ContextVar("document_trace", default=None)
_ACTIONS = frozenset(
    [
        "join",
        "status",
        "layers",
        "receipt",
        "lua",
        "import-layer",
        "paint",
        "structure",
        "discard",
        "undo",
        "redo",
        "recover",
        "recover-stroke",
        "inspect",
        "render",
        "save",
        "history",
        "acquire",
    ]
)
_RPCS = frozenset(
    ["S1", "lua-state", "layers", "inspect", "render-rgba", "save", "paint", "ping"]
)


@contextmanager
def request_trace(request, document, action, doc=None):
    # Strip before computing the idempotency hash or storing an edit.
    carrier = request.pop("_otel", None)
    parent = carrier.get("traceparent") if isinstance(carrier, dict) else None
    if not isinstance(parent, str) or not re.fullmatch(
        r"00-(?!0{32}-)[0-9a-f]{32}-(?!0{16}-)[0-9a-f]{16}-[0-9a-f]{2}", parent
    ):
        yield lambda response: response
        return

    # Never echo client strings, error messages, commands or pixel data.
    operation = action if isinstance(action, str) and action in _ACTIONS else "unknown"
    root = {
        "name": "besprited.document." + operation,
        "spanId": secrets.token_hex(8),
        "startTimeUnixNano": str(time.time_ns()),
        "document": document,
    }
    if isinstance(request.get("pixels"), list):
        root["pixels"] = len(request["pixels"])
    records = [root]
    token = _current.set(records)

    def finish(response):
        if doc is not None:
            root["revision"] = response.get("revision", len(doc.history))
            root["saved"] = response.get("saved", doc.saved)
        root["error"] = "error" in response
        root["endTimeUnixNano"] = str(time.time_ns())
        response["_otel"] = records
        return response

    try:
        yield finish
    finally:
        _current.reset(token)


@contextmanager
def worker_trace(line):
    records = _current.get()
    if records is None or len(records) >= 128:
        yield
        return
    rpc = line[:32].partition(" ")[0]
    span = {
        "name": "besprited.worker." + (rpc if rpc in _RPCS else "unknown"),
        "spanId": secrets.token_hex(8),
        "startTimeUnixNano": str(time.time_ns()),
    }
    records.append(span)
    try:
        yield
    except BaseException:
        span["error"] = True
        raise
    finally:
        span["endTimeUnixNano"] = str(time.time_ns())
