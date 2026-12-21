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

For multi-editor tests see test/shared-document.cjs in besprited-mcp. For a private network benchmark set BENCH_SHARED=1, DOCUMENT_WORKER and BESPRITED_MCP_DIR to the native executable and built MCP checkout respectively. Run test/compat/browser_120hz_5k_benchmark.cjs with the web bin directory, a private fixture and a report path. For panning run test/compat/browser_pan_benchmark.cjs with the web bin directory, output directory, label and --perf-only. Use PAN_5K=1 and BENCH_GL=native on a hardware display for HiDPI at the browser’s default accelerated backend. BENCH_GL=vulkan forces ANGLE Vulkan for a compatible virtual display. Set PAN_120HZ=1 for 120 paced inputs per phase. In standalone mode, PAN_WAKE=1 adds a separate 24-step test before timing. It injects a second drag during redraw and checks the worker consumes queued input without waiting for the next browser frame. After timing it checks that each two-finger pan event and a four-sample pen hover reach the input pump exactly once. Native touch and pen handlers stop propagation at the canvas and wake the worker directly after queuing all samples. Set PAN_SUSTAINED=1 for one long drag and reversal per phase. Add `PAN_EXTENDED=1` with `PAN_SUSTAINED=1 PAN_120HZ=1 PAN_5K=1` to test 192 inputs per drag. The largest drag travels 480 CSS pixels vertically before reversing. Extended runs sample three strips at 30%, 35% and 50% of window height because a long 1× drag can leave the usual two strips on blank canvas. PAN_VERIFY=1 compares WebGL and PNG regions against a full repaint before and after resizing. At 5K it covers both the center and the auto-follow preview. For either benchmark set BENCH_DISPLAY=1 on a hardware display to keep browser frame pacing enabled and record 120 requestAnimationFrame intervals before and after the workload, separately from changed draws. Exclude trials with a missing refresh measurement or supports120Hz set to false from 120 Hz claims. With this option unset the 5K tests disable the browser frame limit and vsync to simulate high-rate input. The pan probe samples two 64-pixel strips at 40% and 50% of window height and reads the texture once per phase. The centerShifts field retains the original center-only count. The uniformCenterMisses field counts changes seen only in the upper strip while the center strip is a solid color. This can still reduce GPU throughput, particularly on a virtual display. The benchmarks create a disposable authority on loopback port 28796 (override with TEST_DOCUMENT_PORT). For standalone drawing, set `BESPRITED_MCP_DIR` to a matching built checkout to use its managed checkpoint uploader. The report identifies `checkpointTransport` as `managed`, `direct` for older builds, or `authority` for shared documents.

Use `PAN_BOUNDARY=1 PAN_SUSTAINED=1 PAN_120HZ=1 PAN_5K=1 PAN_VERIFY=1` for 256 inputs per phase. At 1× the test shortens each step to keep the artwork under the probes. At 8× and during concurrent 4× edits the drag travels 640 CSS pixels vertically before reversal. At device scale 2 this crosses the 1,047-row margin on a 5004 × 2642 canvas. A full buffer copy can still occur at the boundary. Check the maximum as well as p95.

GPU-backed web windows at least 3840 × 2160 reserve up to half a screen per side for panning, limited to 40 MiB total for both margins. If SDL cannot allocate the larger surface, the editor retries with the standard margin. Smaller windows and software rendering keep the standard margin.

For a pixel-verified ink run, prepare a new private file from a 1280 × 720 RGB copy and enable the sampling mode. Run these commands from the Besprited checkout with the private paths configured. Repeat with `BENCH_SHARED=1` and a different report name to measure shared drawing.

```sh
aseprite -b "$PRIVATE_COPY" --script-param out="$PRIVATE_DIR/ink.aseprite" --script test/compat/ink_calibration.lua
BENCH_DISPLAY=1 BENCH_GL=native BENCH_SAMPLE_INK=1 BENCH_INK_PAIRS=3 BENCH_SHARED=0 node test/compat/browser_120hz_5k_benchmark.cjs "$BESPRITED_DIR" "$PRIVATE_DIR/ink.aseprite" "$PRIVATE_DIR/local.json"
```

With `inkProbe` set to `rgba-transition`, a white pencil crosses a solid peach layer in a straight line. The harness copies a 2,048-pixel strip into a GPU texture on each draw, then reads it once after release. Every delivered sample must start peach, become white and stay white. A skipped or coalesced draw still counts against the frame budget. Timing ends at the browser draw call and excludes physical scanout. The original zigzag workload reports `covering-upload` and uses the first nearby texture update as a timing estimate.

The drawing report records gaps between host dispatches (`dispatchGaps`), browser event timestamps (`eventGaps`) and first listener calls (`deliveryGaps`). The `belowHalfFrame` count flags adjacent samples less than 4.17 ms apart. Bursts and coalesced samples still count toward the full 120 Hz workload. The `checkpointWriter` field identifies the managed host's asynchronous writer (`staged`), older synchronous fallback (`sync`) or shared server (`authority`).

The drawing benchmark collects raw and ordinary pointer events and expands coalesced samples. It counts each timestamp, pointer ID and position once. `browserDelivery` measures the delay from the browser event timestamp to the first JavaScript listener. `visibleInk` and `visibleCursor` measure from that listener to a matching draw or cursor update. `eventToDraw` includes both intervals for each matched sample. Coalesced samples sharing one draw count as a single presentation. A WebGL upload covering the pointer is a proxy for a changed pixel. The brush test separately checks the order of captured Chrome mouse samples and reopens the saved curve in Aseprite. WebGL draw times measure application submission. Verify physical display latency separately before rollout.

Set `BENCH_INK_PAIRS=8` for sixteen successive strokes with an undo between them. The first pair is reported in `inkIdle` and `inkUnderMcpLoad`. The rest are in `additionalInkPairs`. Each pair alternates idle and concurrent MCP operations during motion. Both presses precede that phase’s MCP workload. Check `pressBeforeMotion` to see whether a covering draw preceded the first movement sample. The separate `snapshotCompareMs` measures verification after release, including the request round trip. It can expose expensive inspection even when motion stays smooth.

Use `pressToCoveringDrawMs` to check the initial press separately from motion. This measures the interval from pointer down to the first WebGL draw after an upload covering the press location. A hover update may cover the same location. A null result means no matching draw was observed. The `textureUploads` counters cover motion up to release and exclude the final commit. They count uploaded pixels, including overlapping rectangles, and measure CPU time spent inside WebGL upload calls. Compare matching browser, driver, zoom, checkpoint transport and display settings across builds.

See [portable hierarchy and text tags](../tools/layer-metadata.md) for the offline metadata writer and the layer user-data contract.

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

### Per-request tracing

A besprited.v1 join or operation may include an optional `_otel` object with
W3C `traceparent`, `tracestate` and allowlisted `baggage` strings. The launcher
accepts the same envelope. Only the requesting peer receives `_otel` timing
records on the corresponding joined/reply message. The first record is the
document action and the remaining records are its worker calls (127 maximum).
MCP reconstructs the parent links, attaches baggage and exports the spans.
The document service needs no collector connection or extra dependencies.

The envelope is removed before operation hashing. Retransmission with a
different trace context retains the original receipt. Telemetry is excluded
from edit history, broadcasts, persistent grants and authorization decisions.

### Workshop workspace

The web bundle accepts `?chrome=minimal` for shared projects. The v0.5
`connectSharedWorkspaceIframe` helper owns a single same-origin iframe and
its native document slots. Each slot has an independent verified subscription.
Only the active slot consumes the editor command queue. Slot numbers are local
to this iframe and never authorize a document operation.

An editor may request `{"action":"discard","expectedRevision":8,"expectedSaved":5}`
with the usual generation, operation ID and base. The server checks both
revision guards and restores the first recorded preimage of each pixel changed
by this author since the last export or discard. Another author's overlapping
writes, changes in structure since the first stroke, and an in-flight export
or read cause rejection. Review and retry after synchronization. A discard
is a journal transaction, with one or more new native paint commits. Revisions
stay monotonic and the saved watermark stays at the last actual file export.
Other authors' disjoint work remains live. Discard does not export the file,
undo structural edits, or delete rejected strokes from browser draft storage.

### Lua drawing on a shared document

Install the Linux Lua 5.4 shared library (Debian/Ubuntu package
`liblua5.4-0`) beside Python. Give trusted script clients the `read`,
`edit` and `script` rights. Managed MCP clients receive these rights.
Widget links do not receive `script`. Add `export` to save.

Send `action: "lua"` with the normal operation ID, generation, base,
matching `expectedRevision`, a text `source`, optional string map `params`
and zero-based `layer` and `frame`. Lua sees one-based frames and
cel-local pixels. A successful change makes one undoable revision.
The supervisor sends the same declarative transaction to native and
WASM peers. Replay never runs the user's code. A read-only script adds
no revision. Results contain stdout, base64 RGBA composites before and
after, optional inline PNG exports and a saveRequested flag. The client
must issue a revision-checked save when that flag is set.

The drawing subset is implemented in `drawing.lua`. Scripts have no
host file or module API. A disposable child limits CPU to four seconds,
wall time to seven seconds and address space to 512 MiB. Keep using OS
isolation for untrusted tenants. Limits include 64 KiB of source, 4 Mi
pixels in the cel snapshot and 1.9 MB of encoded edits. Test with
`python3 server/test_lua.py /absolute/path/to/besprited-document-server`
and Aseprite on PATH.

### Native history playback

A client with read access can request `{"action":"history","cursor":0,"end":42}`
on its joined document socket with the normal generation and request ID.
The end is inclusive and pinned by the caller. Cursor zero returns the
original ASE as base64 in `checkpoint` even after a compact join. Each page
returns `changes` after the cursor, up to 256 records or approximately 2 MiB
of command bodies. Continue with the last returned revision as the cursor.
The response revision is the requested end. The workspace verifies the
checkpoint and chained commits against the head it saw on the live socket.

Reads leave the journal, author undo stacks, saved revision and live
subscription alone. Treat history as sensitive document content. It can
include edits that were later undone. The browser mounts a disposable
native document for playback and applies recorded commands locally.

### Atomic RGBA layer import

An editor can send `action: "import-layer"` with its generation, operation
ID, current base and matching expectedRevision. Include width, height and
`zrgba` (base64 of a zlib stream of tightly packed straight RGBA8 rows).
The service never receives a file path. Use `createLayer: true` with a
layerName to append a root layer, or specify a zero-based layer or exact
layerPath. Optional fields include zero-based frame, signed x and y,
visible, opacity (0–255) and mode (replace or overlay). Replace sets the
whole cel. Overlay blends onto existing pixels with native normal blending.

The transaction runs in the worker and replays in WASM. Deploy the matching
editor before issuing imports. No Lua permission is needed. Locked, linked,
group and background targets are rejected. Indexed documents require exact
palette matches after blending. The canvas, source and resulting cel are
each limited to 4,194,304 pixels. Allow up to 24 MiB per inbound WebSocket
message and enough room for history and render replies at the proxy.
