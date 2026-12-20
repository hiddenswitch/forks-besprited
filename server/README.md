# Shared document server

The web build and the Linux worker both call the C++ DocumentEngine for paint, layer enumeration and inspection. A standalone editor owns its document and native undo stack. A shared editor runs a local replica, previews a stroke locally and submits the changed pixels on release. Only ordered commits change the replica. Pan, zoom, tools, active layer, frame and tabs stay local. Headless MCP can keep working when all editors close.

## Private trial

Use private copies of both files and a fresh persistent state directory. The service writes the configured files. The shared worker rejects lossy loader warnings and unsupported chunks before accepting edits. Give it exclusive ownership and keep backups. Do not attach it to a checkout that a legacy gateway, Git operation or artist can write concurrently. The file hash check cannot exclude a writer racing the final rename.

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
    "kitchen": "/private/Board.aseprite",
    "components": "/private/Components.aseprite"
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

Open http://127.0.0.1:18792/ in separate browser profiles. Enter each user's token. Each tab has its own document connection. Choose View only for a live first-frame composite. The same preview opens automatically if shared memory or cross-origin isolation is unavailable. Save to project exports the active document. The service listens on loopback. For a remote trial use an authenticated HTTPS ingress with WebSocket upgrade, preserve the isolation headers, add the exact HTTPS origin and use WSS. Tokens travel in the join message. The service accepts originless native clients with a token. Static assets are public to anyone reaching the port. To revoke a session, atomically replace the config with the affected principal removed or its rights changed. The service checks credentials before requests and sends and during idle periods. Use an optional numeric `expires` value in Unix seconds per principal. Connections renew after `sessionSeconds` (default 900). The default rate limit per connection is 120 requests per second. Restart for changes to document paths, origins or assets. Do not expose the pilot directly to the internet.

### Watching the Menu

For an isolated Menu trial use `"documents": {"menu": "/private/Menu.aseprite"}`. Give a viewer a separate principal with `"access": {"menu": ["read"]}` and give each artist or MCP agent a different principal with `"access": {"menu": ["read", "edit", "export"]}`. Keep those tokens out of URLs. Start the same service as above. The regular root page keeps the Board and Components tabs.

- Open `http://127.0.0.1:18792/#watch=menu` and enter the viewer token. The page displays the frame-zero composite and revision, including incoming edits. It skips the editor iframe, WASM and asset bundle. The server enforces the read-only principal. The URL alone cannot restrict a token that has edit rights.
- Open `http://127.0.0.1:18792/#edit=menu` with an artist token for the single Menu tab. Use the exact HTTPS origin and same fragment for an authenticated remote deployment.
- In a matching MCP checkout set `BESPRITED_DOCUMENT_URL=ws://127.0.0.1:18792/documents`, `BESPRITED_DOCUMENT_ID=menu` and `BESPRITED_DOCUMENT_TOKEN` in the agent environment. Start `node dist/cli.js mcp`. Check status, preview and apply a small patch and confirm the same revision and pixels in the viewer. Use WSS through HTTPS ingress.

Opening a different workshop link in the same browser tab changes the session. An active editor asks before leaving. Choose **Stay in editor** to keep the current session, finish a stroke or download rejected drafts. **Continue** closes the editor and opens a fresh sign-in for the requested mode. Switching from the viewer to the editor also requires a new sign-in. Use a separate browser tab to keep both open.

This watches committed document revisions. It does not mirror a separate watch socket, cursor, viewport, uncommitted stroke or timeline playback. Before switching a real file, reconcile the latest saved bytes and any unsaved edits and transfer sole writer ownership to the service. Do not point two writers at one file.

### Copy between workshop tabs

Open both Board and Components in editing mode, select the destination tab and choose **Copy from other tab**. Check both revisions in the dialog. Choose the source frame, top-left coordinates and dimensions in native pixels, then a visible unlocked destination image layer, frame and top-left position. Frame labels start at one. **Replace pixels** copies the visible composite as one undoable edit, including transparent pixels. **Save to project** exports it. The source remains unchanged.

The bridge reads the requested source revision once. The destination must still be at the revision shown in the dialog when the edit commits. Reopen the dialog if either check fails. Rectangles must fit both documents and contain at most 32,768 pixels. This copies colors, so duplicate palette slots are indistinguishable. Indexed targets require exact matches and clear ordinary layers using the destination transparent index. The single-document Menu and read-only viewer hide this control.

Run `besprited-mcp/test/shared-document.cjs` with `TEST_COPY=1` and private `TEST_BOARD` and `TEST_COMPONENTS` paths to exercise workshop and MCP copies, stale revisions, source permissions and undo. The default synthetic pair also runs the checks. Add `TEST_COPY_LIMIT=1` for the 256 × 128 copy, save and undo test on the private indexed Board and Components pair.

## Persistence and boundaries

Upgrade the Python supervisor and native worker together. The private `render-rgba` command returns a JSON byte count followed immediately after the line break by tightly packed RGBA rows, up to 64 MiB. The supervisor checks the length against the canvas dimensions and discards a failed reader before retrying a later request. Each worker can reuse one encoded PNG up to 8 MiB for the same revision and frame. The service still checks authorization and revision constraints on every request. The WebSocket render response remains a base64 PNG.

Protocol v1 joins a document by ID. Clients negotiate `besprited.v1`. The first binary WebSocket message contains a four-byte big-endian JSON length, the UTF-8 join header and the authorized ASE snapshot. A resumed client or a headless agent receives just the length and header. The service still accepts legacy JSON clients without a subprotocol. There is no unauthenticated snapshot URL. The browser verifies the initial ASE bytes and the SHA-256 chain of ordered operations. A verified raster export can replace the prefix on a fresh join. Once structure changes, new peers replay the original file and history to rebuild native undo commands. Reconnect uses the generation, contiguous cursor and digest. A gap, mismatched digest or excessive application backlog requires reopening. The full journal stays on disk.

At startup the shared editor holds its first layer query until the native file open finishes. If the initial read-only probe times out after 30 seconds, the bridge reloads that inert iframe once. It keeps the same verified checkpoint and subscription, then applies queued edits in order. A second timeout leaves Save disabled and offers a manual tab retry. This recovery applies only before the first replay or local edit. It never retries a mutation or reloads an established editor.

During a temporary outage the editor stays read-only while it retries the verified join. For an established session the delay doubles from 250 ms to a maximum of eight seconds. Visibility and network events can wake a pending retry. An invalid resume point (including a replaced document, a revision beyond the journal or a bad digest) closes with code 1008 and ends retries. A missing live commit triggers a verified replay from the last contiguous revision. If the gap repeats without progress, the bridge stops and asks the artist to reopen. A digest mismatch is terminal. After access is restored, select the disconnected tab to reopen it. A request timeout leaves the outcome uncertain. Check the saved revision or receipt before resubmitting a mutation.

The authenticated status request reports the durable and exported revisions, reader revision, file age and worker response times. The supervisor probes an idle writer every five seconds while clients are connected. It bounds pipe writes and reads, terminates a stuck worker and replays the journal on the next request. A failed export leaves committed changes in the journal. Retry the export without repeating the edit.

Use the matching MCP browser bridge and editor bundle for shared drawing. The editor leaves the brush preview on screen at release while the server checks the stroke. A repaint during that interval can show the committed image. On rejection the bridge sends `stroke-rejected` to the painting iframe so it redraws every view, including earlier stroke segments. The rejected pixels remain available through draft recovery when enabled. This notification changes no document data or revision.

For `render`, `layers`, `inspect` and `save`, supply `expectedRevision` to require an exact revision or `minimumRevision` to require at least that revision. Both are optional nonnegative safe integers. The server rejects a mismatch before rendering or exporting. It does not wait for a future revision. To compare multiple crops, pin subsequent reads to the first response revision and retry the entire comparison if a new edit intervenes.

RGB and indexed pencil and eraser strokes support up to 32,768 changed pixels per transaction. Use exact palette colors for indexed MCP paint. Linked cels share conflict detection across frames. A stale disjoint patch merges, an overlapping patch fails atomically and `expectedRevision` requires an exact match. Identical retries with the same author, generation and operation ID return the original receipt. Undo and redo use conditional inverses per author. The workshop stores pending strokes in IndexedDB with AES-GCM under a token-derived key. On reload with the same token it checks receipts and offers unresolved drafts for download or discard. If an encrypted draft cannot be read, the workshop reports how many records it retained and continues restoring the other strokes. Reopening a tab after access is restored refreshes the existing draft controls. Discard removes only the selected draft from this browser profile. Export drafts before rotating tokens or clearing browser data. Drafts marked **Only in this tab** could not be stored. You can still compare, recover, discard or download those strokes before closing or refreshing. Downloaded JSON contains unencrypted artwork, its operation ID, generation and base revision. Keep downloads private. After reload, the workshop lists newly recorded drafts from each editor in drawing order. Older drafts without timing information appear first.

Native paint may include up to 64 ordered `dependencies` pairs of `[revision, operationId]`. Each must identify a committed native paint from the authenticated author after the submitted base, with an original base at or before that base. Only a verified predecessor that last wrote a pixel permits an overlap. Other tabs sharing the account get no automatic exemption. Older journal entries without a recorded base cannot serve as dependencies. A strict `expectedRevision` request cannot include dependencies.

A rejected overlapping paint, undo or redo includes the current `revision`, requested zero-based `frame` and `conflictRanges`. Each range is `[layer, y, x, length]` in native pixels. Runs are sorted by layer, row and starting X. The workshop shows the first conflict and an expandable list. For example, `[2, 276, 734, 3]` means layer 2, row 276, columns 734–736. A strict revision mismatch rejects before checking pixels.

For an unsent native brush or eraser stroke, choose **Compare stroke** to inspect the affected layers in isolation. The current and proposed crops use the same revision, frame and two-pixel padding. The comparison is limited to four megapixels. **Recover on hidden layers** checks that revision again and creates an independent hidden copy of each affected layer on that frame. Close the comparison to leave the draft unchanged. The draft row also offers direct recovery at the current local revision. Inspect recovered layers in the timeline and save explicitly. This operation leaves the original layers intact.

The `recover-stroke` request carries the original operation ID, native pixels, frame, draft base and exact current revision. A changed document generation or intervening structural edit blocks recovery. The user can download the draft for manual review. The original receipt prevents an accepted stroke from being applied twice. Native stroke recovery is separate from the journal-based undo/redo action below.

If another author touched a pixel you are trying to undo or redo, the workshop offers **Recover undo on hidden layers** or **Recover redo on hidden layers**. This is optional. A rejected operation alone leaves every layer unchanged. Clicking the button creates one hidden top-level image layer per affected source, named with the recovery revision and source index. Each contains a copy of the current cel on the affected frame with your requested inverse applied. Unrelated pixels stay current. Show the copies in the timeline to compare, hiding the source when comparing an erase. Visibility changes are shared. Save normally to export.

Recovery is one new structural edit and clears the author's redo stack. The copies are independent of the source's group, links and background flags. Indexed copies retain native slots and use the sprite's transparent slot. The combined recovery is limited to 16,777,216 pixels of cel bounds. Deleted targets and structural conflicts cannot be recovered this way. If anyone edits after the offer, retry the original undo or redo to obtain a fresh decision. Update the server, worker, bridge and all replica bundles together before enabling recovery. Older replicas cannot replay this structural command.

The structure dialog supports adding, moving, renaming and deleting layers and groups and inserting, moving and deleting frames. Layer visibility and locks are shared. The server assigns persistent layer and frame identities within the journal and requires fresh indices for structural operations. Structural undo is conservative and refuses to cross a later edit by a different author. Other editing tools remain outside this trial.

One native writer per document stages operations before a SQLite WAL commit with full synchronization. A failed commit discards the writer. Restart replays the journal and checks preimages. A separate native reader follows a pinned revision for renders, inspection and exports. New writes can proceed during compression. Save reopens the ASE output, checks layers, palette and pixels, syncs a sibling file, journals an export intent and atomically renames it. Check the returned saved revision because a newer edit can be pending. If external changes are detected, preserve both the file and entire state directory and reconcile on copies. Never reuse a state directory for a different source or discard it while unexported changes remain.

For each document the supervisor retains at most one additional verified ASE file in memory, from the latest save before the first structural edit. New verified editors and replacement render workers can start there and replay only the later edits. They still replay every structural command so a layer or frame change can be undone after joining. The checkpoint advances only after publication finishes. The supervisor does not have to read the working file during a join. External changes still block export.

Writer recovery always verifies the full journal. No history or operation receipts are deleted. After a supervisor restart, only the current export is available for this shortcut. If it already includes structural edits, new editors and render workers replay from the original. The same fallback applies before the first save.

During publication the service offloads checkpoint reads, hashing, writes and file and directory syncs. A slow file sync leaves other documents and the native writer responsive. SQLite commits, metadata checks and rename still run on the supervisor thread. A competing file change or permission revocation during staging stops publication. The reader stays reserved through the directory sync and journal update even if the caller cancels. If a save reply is lost, check the saved revision before retrying.

### Reading the editor status

Each editing tab shows its committed revision, the revision saved to the project file and the number of committed changes pending export. For example, if revision 5 arrives while revision 4 is being saved, the line reads `Revision 5 · Saved 4 · 1 pending`. This count excludes unsubmitted strokes and rejected drafts. The line disappears while offline and refreshes on reconnect. A peer can save your committed work even while your tab is hidden.

The optional `watchExports: true` join flag subscribes to `{"type":"exported","saved":4}` messages on that document. The join reply confirms the flag and includes the current saved revision. Only a newly published checkpoint emits this event. It consumes no revision and leaves the edit digest unchanged. Clients without this option continue to use `status`.

### Back up and recover one document

Run these commands from the Besprited checkout on the machine with the state directory. The destination parent must exist. Each command creates a fresh private directory and refuses to overwrite an existing one. The second argument after the worker in the backup command is the document ID from the configuration.

```sh
worker=build-native/bin/besprited-document-server
.venv/bin/python server/recover.py backup "$worker" /private/state kitchen /private/backups/board-001
.venv/bin/python server/recover.py backup "$worker" /private/state components /private/backups/components-001
.venv/bin/python server/recover.py restore "$worker" /private/backups/board-001 /private/board-check
```

Backup uses a read transaction and SQLite's backup API to include committed WAL entries while the writer is running. It replays the captured journal in a separate native process. It does not need the working ASE file. Keep the entire output together. It contains the journal, a verified `latest.aseprite` including committed changes pending export, and a final `manifest.json` with the captured revision, generation, history digest and file checksums. Protect backups like the source art. The journal includes local paths, author IDs and prior edits. Checksums detect damage but do not authenticate an untrusted backup.

Only committed edits at the snapshot boundary are included. Later writes and browser drafts are outside the snapshot. Backups of different documents have independent boundaries. For a coordinated handoff, stop submissions, drain outstanding operations and compare each backup's revision and head against its final status. Retain the originals and any externally edited copies until recovery is verified.

Restore checks the manifest, replays the journal and publishes a new `recovered` directory with a project file and a matching `state` tree. Use the exact absolute paths printed on success. The restored file is saved through the captured revision. Generation, author history and operation receipts are retained. Keep the restored document isolated while checking it. Retire the old writer before reconnecting peers, since two writers with the same generation can diverge. The commands do not switch sessions or replace the source. Discard incomplete destinations after an error and retry with a fresh directory.

## Verification

Run the recovery test on two private input files. It simulates external replacement of one project file and loss of the other, takes online backups, reopens both exports and checks retry, undo, redo and rejection of corrupt backups.

```sh
.venv/bin/python server/test_backup.py build-native/bin/besprited-document-server "/private/Board.aseprite" "/private/Components.aseprite"
```

Set TMPDIR to a private writable scratch directory. Run the following for each project copy. The test creates a disposable copy, exercises two authors, forces replay and verifies an external modification blocks export and startup.

```sh
.venv/bin/python -B server/test_documents.py build-native/bin/besprited-document-server "/private/Board.aseprite"
```

Run `server/test_protocol.py` with the same arguments to exercise simultaneous authors, invalid origins, malformed messages, binary joins and replay. Repeat with `server/test_recovery.py` to inject worker death, a lost acknowledgment, publication failures and crashes around rename. Run `server/test_structure.py` with the worker path alone and ASEPRITE pointing to an Aseprite CLI with Lua. This generates a private linked-cel fixture.

### Animation tags

The shared loader and the browser preserve each tag’s following ASE user-data chunk in file order, including its color, text and opaque property bytes. Tags retain repeat counts across export. Before publishing an export, the worker reopens it and compares frame counts, tag order, ranges, names, directions, repeats, colors and metadata bytes. A missing metadata slot may become a zero flags word when other tags carry metadata. Metadata is limited to 16 MiB per tag. Orphan user data and unsupported layer or cel property maps still fail strict import. The shared editor does not expose tag editing. Verify new animation sources on copies and reopen the exported files in Aseprite.

### Indexed paint

Use matching browser assets, native worker, Python service and MCP bridge. An older editor may reject indexed paint or ignore the new field. A running browser keeps its loaded code. Use a separate private session to validate the build.

For a shared paint request with `native: false`, each pixel is `[layer, x, y, color]`. A number packs RGBA with red in the low byte. An object such as `{"paletteIndex":9}` selects the exact slot. The two forms can be mixed. A frame's palette must contain the requested index (0–255). On ordinary layers alpha zero clears to the sprite's transparent index. Positive alpha requires an exact four-channel match and skips the transparent slot. The first matching slot wins. Explicit indices preserve duplicate colors. Background layers use the palette entry at the mask index like any other entry. RGB sprites reject palette indices. One invalid pixel rejects the transaction.

Layer metadata reports `indexed` and `transparentIndex` (−1 for RGB). Preview queries use `patchBatches` with `layer` and `pixels` containing x and y. Supply either `rgba` or `paletteIndex` per pixel, batch or query, with the most specific value winning. Probe contributions report stored indices for visible ink, while composite indices are color lookups.

The native reader accepts V2 packed RGBA, V3 native pixels for gestures and inverses, and V4 mixed pixels. V4 adds a fourth integer to each pixel line, 0 for packed RGBA or 1 for an index. Previous journal entries retain their original encoding. Run `python -B server/test_indexed.py build-native/bin/besprited-document-server` with ASEPRITE and TMPDIR set as above to test duplicate indices, nonzero mask, exact alpha, atomic refusal, revision guards, preview, restart, undo, redo and reopen.

## Managed local documents

The matching besprited-mcp CLI automatically runs `managed.py` on open or create. Use `node dist/cli.js` from that package and call `besprited_open` with a filePath or `besprited_create` with filePath, width and height. Call `besprited_open_browser` for a private local edit link. In that editor use **Join another file** with another link to connect a separate writer. Tabs are keyed by WebSocket endpoint and document ID. The active browser tab never selects an MCP target.

This Linux launcher serializes startup with a per-path file lock and passes a bound loopback socket to the service. One writer holds the ownership lock until shutdown. The configured service, native worker, authenticated join protocol, journal, conflict handling and exports are reused. The local launcher creates a private manifest with hashed credentials, checks local Host and Origin, and permits connections to other loopback ports for joined tabs. The manually configured service retains its explicit origin list. Never expose a managed local port through a public proxy.

All participants must use one OS account and state root. Only one service may own a path. Keep source files and state together when backing up. After external changes the existing journal may refuse to reopen. Preserve the journal and reconcile before exporting. For an independent new document, use a new filename. The managed service exits after 15 idle minutes without clients by default. The MCP README covers runtime discovery, local tests and the explicit remote mode.
