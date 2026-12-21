"""Exercise real loopback clients against a disposable authority."""

import asyncio
import base64
import json
import secrets
import shutil
import sys
import tempfile
from contextlib import AsyncExitStack, asynccontextmanager
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import documents
from websockets.exceptions import ConnectionClosed, InvalidStatusCode
from websockets.legacy.client import connect
from websockets.legacy.server import serve


async def exercise(worker, source, root):
    # A blocked subscriber must resynchronize without stalling other peers.
    slow = asyncio.Queue(1)
    responsive = asyncio.Queue(4)
    slow.put_nowait("previous")

    documents.Document.broadcast(SimpleNamespace(clients={slow, responsive}), "next")
    assert slow.get_nowait() is None and responsive.get_nowait() == "next"
    target = root / "board.aseprite"
    shutil.copyfile(source, target)
    tokens = [secrets.token_hex(32) for _ in range(4)]
    origin = "https://editor.invalid"
    config = {
        "documents": {"board": str(target)},
        "origins": [origin],
        "principals": {
            documents.digest(token.encode()): {
                "name": f"user-{i}",
                "access": {"board": ["read", "edit", "export"] if i < 3 else ["read"]},
            }
            for i, token in enumerate(tokens)
        },
    }
    port = asyncio.get_running_loop().create_future()

    @asynccontextmanager
    async def serving(*args, **kwargs):
        async with serve(*args, **kwargs) as server:
            port.set_result(server.sockets[0].getsockname()[1])
            yield server

    with patch.object(documents, "serve", serving):
        task = asyncio.create_task(documents.run(config, worker, root / "state", 0))
        try:
            url = f"ws://127.0.0.1:{await port}/documents"
            async with AsyncExitStack() as stack:
                try:
                    await stack.enter_async_context(
                        connect(url, origin="https://other.invalid")
                    )
                except InvalidStatusCode as error:
                    assert error.status_code == 403
                else:
                    raise AssertionError("Cross-origin connection accepted")

                async def join(i, **extra):
                    ws = await stack.enter_async_context(
                        connect(
                            url,
                            origin=origin,
                            subprotocols=["besprited.v1"],
                            max_size=64 << 20,
                        )
                    )
                    await ws.send(
                        json.dumps(
                            dict(
                                version=1,
                                token=tokens[i],
                                document="board",
                                verified=True,
                                **extra,
                            )
                        )
                    )
                    packet = await ws.recv()
                    length = int.from_bytes(packet[:4], "big")
                    header = json.loads(packet[4 : 4 + length])
                    data = packet[4 + length :]
                    if extra.get("headless") or "resume" in extra:
                        assert not data
                    else:
                        assert documents.digest(data) == header["snapshotHash"]
                    return ws, header

                peers = await asyncio.gather(
                    *(join(i, headless=i == 2) for i in range(4))
                )
                generation = peers[0][1]["generation"]
                assert all(j["generation"] == generation for _, j in peers)
                events = [[] for _ in peers]

                async def submit(i, op, base, points, traced=False):
                    ws = peers[i][0]
                    carrier = {
                        "traceparent": f"00-{secrets.token_hex(16)}-{secrets.token_hex(8)}-01",
                        "baggage": "enduser.id=private-user",
                    }
                    await ws.send(
                        json.dumps(
                            {
                                "id": op,
                                "generation": generation,
                                "base": base,
                                "action": "paint",
                                "frame": 0,
                                "native": True,
                                "pixels": points,
                                **({"_otel": carrier} if traced else {}),
                            }
                        )
                    )
                    while True:
                        event = json.loads(await ws.recv())
                        if event["type"] == "reply":
                            assert event["id"] == op
                            return event
                        events[i].append(event)

                # Each actor edits the same tile from the same initial revision.
                result = await asyncio.gather(
                    *(
                        submit(i, "first", 0, [[0, i + 1, 2, 1]], traced=i == 2)
                        for i in range(3)
                    )
                )
                assert sorted(reply["revision"] for reply in result) == [1, 2, 3]
                assert "_otel" not in result[0]
                assert [s["name"] for s in result[2]["_otel"]] == [
                    "besprited.document.paint",
                    "besprited.worker.paint",
                ]
                assert "private-user" not in json.dumps(result)
                for i, (ws, _) in enumerate(peers):
                    while len(events[i]) < 3:
                        events[i].append(json.loads(await ws.recv()))
                    assert events[i] == events[0]
                    assert "_otel" not in json.dumps(events[i])
                    assert [e["revision"] for e in events[i]] == [1, 2, 3]
                assert (
                    "denied" in (await submit(3, "reader", 3, [[0, 5, 2, 1]]))["error"]
                )
                rejected = await submit(
                    1, "batch", 0, [[0, x, 2, 1] for x in (5, 3, 1, 2)]
                )
                assert "Conflict" in rejected["error"]
                assert rejected["revision"] == 3 and rejected["frame"] == 0
                assert rejected["conflictRanges"] == [[0, 2, 1, 3]]
                assert "recoveryRevision" not in rejected
                assert (await submit(2, "next", 0, [[0, 5, 2, 1]]))["revision"] == 4
                rejected = await submit(
                    1, "gaps", 0, [[0, x, 2, 1] for x in (5, 4, 2, 1)]
                )
                assert rejected["conflictRanges"] == [[0, 2, 1, 2], [0, 2, 5, 1]]
                assert (await submit(2, "first", 0, [[0, 3, 2, 1]]))["duplicate"]
                for i, malformed in enumerate(
                    [[], [[0, 1, 2, True]], [[0, 1, 2, 1], [0, 1, 2, 1]]]
                ):
                    assert "error" in await submit(2, f"bad{i}", 4, malformed)
                _, replayed = await join(
                    0,
                    resume={
                        "generation": generation,
                        "revision": 3,
                        "chain": events[0][-1]["chain"],
                    },
                )
                assert [c["revision"] for c in replayed["changes"]] == [4]
                assert replayed["head"] == replayed["changes"][0]["chain"]
                for invalid in (
                    {},
                    {"generation": "replaced", "revision": 3, "chain": "bad"},
                    {"generation": generation, "revision": 5, "chain": "bad"},
                    {"generation": generation, "revision": 3, "chain": "bad"},
                ):
                    try:
                        await join(0, resume=invalid)
                    except ConnectionClosed as error:
                        assert error.code == 1008, error
                    else:
                        raise AssertionError("Invalid resume returned a checkpoint")
                _, current = await join(2, headless=True)
                assert (
                    current["revision"] == current["snapshotRevision"] == 4
                    and not current["changes"]
                )
                watcher, joined = await join(3, watchExports=True)
                assert joined["watchExports"] and joined["saved"] == 0
                writer, legacy = await join(2, headless=True)
                assert not legacy["watchExports"]
                for op in ("export", "repeat"):
                    request = {
                        "id": op,
                        "generation": generation,
                        "base": 4,
                        "action": "save",
                    }
                    await writer.send(json.dumps(request))
                    reply = json.loads(await writer.recv())
                    assert (
                        reply["id"] == op and reply["saved"] == reply["revision"] == 4
                    )
                assert json.loads(await watcher.recv()) == {
                    "type": "exported",
                    "saved": 4,
                }
                await watcher.send(
                    json.dumps(dict(request, id="state", action="status"))
                )
                status = json.loads(await watcher.recv())
                assert status["id"] == "state" and status["pending"] == 0
                assert status["revision"] == 4 and status["head"] == current["head"]

                async def history(cursor, end):
                    await watcher.send(
                        json.dumps(
                            dict(request, action="history", cursor=cursor, end=end)
                        )
                    )
                    return json.loads(await watcher.recv())

                prefix = await history(0, 2)
                assert base64.b64decode(prefix["checkpoint"]) == Path(source).read_bytes()
                assert [c["revision"] for c in prefix["changes"]] == [1, 2]
                suffix = await history(2, 4)
                assert (
                    "checkpoint" not in suffix
                    and suffix["changes"][-1]["chain"] == current["head"]
                )
                assert "error" in await history(4, 5)
                _, restored = await join(3, watchExports=True, headless=True)
                assert restored["saved"] == restored["revision"] == 4
                await peers[3][0].send("{")
                try:
                    while True:
                        await peers[3][0].recv()
                except ConnectionClosed:
                    pass
                print(
                    "Origin, binary join, three concurrent authors, atomic rejection, malformed traffic and digest resume passed"
                )
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)


async def main(worker, source):
    with tempfile.TemporaryDirectory() as directory:
        async with asyncio.timeout(30):
            await exercise(worker, source, Path(directory))


if __name__ == "__main__":
    asyncio.run(main(*sys.argv[1:]))
