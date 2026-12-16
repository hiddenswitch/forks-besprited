# Shared raster editing pilot

The web build and the Linux worker both call the C++ DocumentEngine for paint, layer enumeration and inspection. A standalone editor owns its document and native undo stack. A shared editor runs a local replica, previews a stroke locally and submits the changed pixels on release. Only ordered commits change the replica. Pan, zoom, tools, active layer, frame and tabs stay local. Headless MCP can keep working when all editors close.

## Private trial

Use private copies of both files and a fresh persistent state directory. The service writes the configured files. Give it exclusive ownership and keep backups. Do not attach it to a checkout that a legacy gateway, Git operation or artist can write concurrently. The file hash check cannot exclude a writer racing the final rename.

Build with the native dependencies in INSTALL.md, Python 3.11 or later and a matching WASM bundle from emscripten/build.sh. Build the matching besprited-mcp checkout with npm run build in an isolated checkout. The bridge comes from its dist directory.

```sh
cmake -S . -B build-native -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-native --target besprited-document-server
python3 -m venv .venv
.venv/bin/python -m pip install -r server/requirements.txt
.venv/bin/python -c 'import secrets,hashlib; t=secrets.token_urlsafe(32); print(t,hashlib.sha256(t.encode()).hexdigest())'
```

Generate one token per identity. Keep the first value secret and use the second as the JSON key in a private config. Distinct names give independent undo stacks. Repeat the principal entry for the second artist and MCP. Omit edit or export to restrict access. Both bundle and bridge may be omitted for a socket-only deployment.

```json
{
  "documents": {
    "kitchen": "/private/Art/Workshop/Riviera Board.aseprite",
    "components": "/private/Art/Concepts/Pizzeria/Italian-components.aseprite"
  },
  "origins": ["http://127.0.0.1:18792"],
  "principals": {
    "<sha256 hex>": {
      "name": "artist-one",
      "access": {
        "kitchen": ["read", "edit", "export"],
        "components": ["read", "edit", "export"]
      }
    }
  },
  "bundle": "/private/build/web/bin",
  "bridge": "/private/besprited-mcp/dist/browser.js"
}
```

```sh
.venv/bin/python server/documents.py build-native/bin/besprited-document-server /private/config.json /private/state --port 18792
```

Open http://127.0.0.1:18792/ in separate browser profiles. Enter each user's token. Each tab has its own document connection. Save to project exports the active document. The service listens on loopback. For a remote trial use an authenticated HTTPS ingress with WebSocket upgrade, preserve the isolation headers, add the exact HTTPS origin and use WSS. Tokens travel in the join message. The service accepts originless native clients with a token. Static assets are public to anyone reaching the port. Configuration and access are loaded at startup. Stop the private service to revoke sessions. Do not expose the pilot directly to the internet.

## Persistence and boundaries

Protocol v1 joins a document by ID and returns the original bytes, generation and ordered changes. Clients reconnect with their generation and contiguous cursor. An operation ID is scoped to an author and generation. Identical retries return the original receipt. Stale disjoint pixels merge, overlap rejects the whole patch, and expectedRevision requires an exact match. Undo and redo submit conditional inverse patches. Download rejected strokes before closing the page. Drafts and retries are held in memory.

The supervisor serializes each file independently. A native worker stages changes before the supervisor commits the before and after values to SQLite WAL with full synchronization. Failed commits discard the worker. Restart replays the journal and checks preimages. Save reopens the ASE output, checks layers, palette and pixels, syncs a sibling file, journals an export intent and atomically renames it. If external changes are detected, preserve both the file and entire state directory and reconcile on copies. Never reuse a state directory for a different source or discard it while unexported changes remain.

Shared editing supports RGB and indexed raster strokes up to 32,768 changed pixels per transaction. Use exact palette colors for indexed MCP paint. Structure is fixed within a generation, so layer and frame indices remain stable. Linked cel writes and structural edits are unsupported. Use pencil and eraser in the pilot. The complete history is retained and replayed on a fresh join. Render and export currently serialize with writes. Large projects and long sessions need performance and recovery testing before production use.

## Verification

Set TMPDIR to a private writable scratch directory. Run the following for each project copy. The test creates a disposable copy, exercises two authors, forces replay and verifies an external modification blocks export and startup.

```sh
.venv/bin/python -B server/test_documents.py build-native/bin/besprited-document-server "/private/Art/Workshop/Riviera Board.aseprite"
```

For the two-editor test see test/shared-document.cjs in besprited-mcp.
