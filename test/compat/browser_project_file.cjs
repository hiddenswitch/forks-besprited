const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");
const { test } = require("node:test");
const { resolve } = require("node:path");

function frameWith(chunkType) {
  const data = new ArrayBuffer(150);
  const view = new DataView(data);
  view.setUint32(0, data.byteLength, true);
  view.setUint16(4, 0xa5e0, true);
  view.setUint16(6, 1, true);
  view.setUint32(128, 22, true);
  view.setUint16(132, 0xf1fa, true);
  view.setUint16(134, 1, true);
  view.setUint32(144, 6, true);
  view.setUint16(148, chunkType, true);
  return data;
}

function editor(overrides = {}) {
  const events = [];
  const files = new Map();
  const parent = {};
  const origin = "https://example.test";
  const listeners = {};
  const window = { parent, addEventListener: (name, fn) => { listeners[name] = fn; } };
  const port = { postMessage: m => events.push(m) };
  const Module = { canvas: { dispatchEvent: e => events.push(e) } };
  const context = { parent, window, performance, queueMicrotask, location: { origin }, Module, ArrayBuffer, Uint8Array, Uint8ClampedArray, DataView, setTimeout, clearTimeout,
    requestAnimationFrame: fn => fn(),
    ImageData: class { constructor(data, w, h) { this.data = data; this.width = w; this.height = h; } },
    document: {
      createElement: () => ({
        width: 0,
        height: 0,
        getContext: () => ({ putImageData() {} }),
        toBlob: cb => cb({ arrayBuffer: async () => new Uint8Array([137, 80, 78, 71]).buffer }),
      }),
    },
    HEAPU8: new Uint8Array(64),
    ...overrides,
    CustomEvent: class {constructor(type, options) {this.type=type;this.detail=options.detail;}},
    FS: { writeFile: (path,data) => files.set(path, data), readFile: path => files.get(path) } };
  vm.runInNewContext(fs.readFileSync(resolve(__dirname, "../../emscripten/project-file.js"), "utf8"), context);
  const attach = (source, senderOrigin) => listeners.message({origin: senderOrigin,source,data:{type:"besprited:connect"},ports:[port]});
  return { Module, window, attach, origin, parent, port, events, files, listeners };
}

function frameWithLayerType(layerType) {
  const data = new ArrayBuffer(172);
  const view = new DataView(data);
  view.setUint32(0, data.byteLength, true);
  view.setUint16(4, 0xa5e0, true);
  view.setUint16(6, 1, true);
  view.setUint32(128, 44, true);
  view.setUint16(132, 0xf1fa, true);
  view.setUint16(134, 1, true);
  view.setUint32(144, 28, true);
  view.setUint16(148, 0x2004, true);
  view.setUint16(150, 3, true); // visible | editable
  view.setUint16(152, layerType, true);
  view.setUint16(166, 0, true); // empty layer name
  return data;
}

for (const [label, makeBytes, command] of [
  ["color-profile", () => frameWith(0x2007), "save"],
  ["layer-group", () => frameWithLayerType(1), "save"],
  ["tilemap-layer", () => frameWithLayerType(2), "save-copy"],
  ["unknown-chunk", () => frameWith(0x2023), "save-copy"],
]) {
  test("Host handshake and " + command + " (" + label + ")", async () => {
    const e = editor();
    e.attach(e.parent, "https://other.test");
    assert.equal(e.port.onmessage, undefined);
    e.attach({}, e.origin);
    assert.equal(e.port.onmessage, undefined);
    e.Module.projectFileReady();
    e.attach(e.parent, e.origin);
    assert.equal(e.events.pop().type, "ready");
    const data = makeBytes();
    e.port.onmessage({data: {type:"open",bytes:data}});
    assert.equal(e.events.pop().type, "readFile");
    if (command === "save-copy") assert.equal(e.events.pop().type, "conversion-required");
    const path = "/tmp/project.aseprite";
    const reject = e.Module.persistProjectFile(path);
    const first = e.events.pop();
    assert.equal(first.type, command);
    e.port.onmessage({data:{type:"save-failed",id:first.id}});
    assert.equal(await reject, false);
    assert.deepEqual(e.files.get(path), new Uint8Array(data));
    const saved = e.Module.persistProjectFile(path);
    const retry = e.events.pop();
    e.port.onmessage({data:{type:"saved",id:retry.id}});
    assert.equal(await saved, true);
    assert.deepEqual(new Uint8Array(retry.bytes), new Uint8Array(data));
  });
}

test("Only a shared editor redraws a rejected brush without mutating the document", () => {
  for (const shared of [false, true]) {
    const e = editor();
    e.Module._enableSharedDocument = () => {};
    e.Module.projectFileReady();
    e.attach(e.parent, e.origin);
    e.port.onmessage({ data: { type: "open", bytes: frameWith(0x2007), shared } });
    e.events.length = 0;
    e.port.onmessage({ data: { type: "stroke-rejected" } });
    assert.deepEqual(e.events.map(event => event.detail.path), shared ? ["besprited:stroke-rejected"] : []);
  }
});

test("Shared layer queries wait for native document activation", () => {
  for (const order of ["ready-first", "query-first", "failed"]) {
    const e = editor();
    e.Module._enableSharedDocument = () => {};
    e.Module.projectFileReady();
    e.attach(e.parent, e.origin);
    e.port.onmessage({ data: { type: "open", bytes: frameWith(0x2007), shared: true } });
    e.events.length = 0;
    if (order === "ready-first") e.Module.sharedProjectOpened(true);
    const query = id => e.port.onmessage({ data: { type: "editor-operation", id, action: "list-layers" } });
    query("first");
    if (order !== "ready-first") {
      assert.equal(e.events.length, 0);
      query("second");
      assert.equal(e.events.pop().type, "operation-failed");
      e.Module.sharedProjectOpened(order !== "failed");
    }
    e.Module.sharedProjectOpened(true);
    if (order === "failed") {
      assert.equal(e.events.pop().type, "open-failed");
      const failure = e.events.pop();
      assert.equal(failure.type, "operation-failed");
      assert.equal(failure.id, "first");
    } else {
      assert.equal(e.events.pop().detail.path, "/tmp/workshop-layers");
      e.Module.workshopResult("{}");
      assert.equal(e.events.pop().id, "first");
    }
    assert.equal(e.events.length, 0);
  }
});

test("Shared edits cross the heap once and yield to a pan with a bounded fallback", () => {
  const bytes = new Uint8Array(128 * 1024);
  let timeout, posted;
  const e = editor({
    TextEncoder, HEAPU8: bytes, performance: { now: () => 100 },
    setTimeout(callback, ms) {
      assert.ok(ms > 0 && ms <= 16);
      timeout = callback;
      return 1;
    },
    clearTimeout() {},
    MessageChannel: class {
      port1 = { close() {} };
      port2 = { close() {}, postMessage: () => { posted = this.port1.onmessage; } };
    },
  });
  e.Module._enableSharedDocument = () => {};
  e.Module._reserveWorkshopEdit = size => size && size < bytes.length - 8 ? 8 : 0;
  e.Module.projectFileReady();
  e.attach(e.parent, e.origin);
  e.port.onmessage({ data: { type: "open", bytes: frameWith(0x2007), shared: true } });
  assert.equal(e.events.find(event => event.type === "ready").binaryCommits, true);
  e.events.length = 0;
  const send = body => e.port.onmessage({ data: { type: "editor-operation", id: "remote", action: "apply-commit", body } });
  const pan = () => e.listeners.pointermove({ buttons: 4 });
  const check = body => {
    assert.equal(e.events.length, 1);
    assert.equal(e.events.pop().detail.path, "/tmp/workshop-paint");
    assert.equal(e.files.has("/tmp/workshop-paint"), false);
    const packed = new TextEncoder().encode(body);
    assert.deepEqual(bytes.slice(8, 8 + packed.length), packed);
    e.Module.workshopResult("{}");
    assert.equal(e.events.pop().type, "operation-result");
  };
  const small = "S1 1 rename-layer 0 -1 -1 -1 -1 -1 Piñata";
  pan();
  send(small);
  check(small);
  const large = "V2 0 1\n0 4096\n\n" + "1 2 3\n".repeat(4096);
  send(large);
  assert.equal(e.events.length, 0);
  pan();
  assert.equal(e.events.length, 0);
  assert.equal(posted, undefined);
  e.Module._postPendingEdit();
  assert.equal(e.events.length, 0);
  posted();
  timeout();
  check(large);
  send(large);
  timeout();
  posted();
  check(large);
  // A verified message is a subarray after a digest prefix. Only its
  // UTF-8 body belongs in the editor, even with a non-ASCII layer name.
  const binary = body => new TextEncoder().encode("f".repeat(64) + "\n" + body).subarray(65);
  send(binary(small));
  check(small);
  send(binary(large));
  timeout();
  check(large);
  send(binary(""));
  assert.equal(e.events.pop().type, "operation-failed");
  send("");
  assert.equal(e.events.pop().type, "operation-failed");
  e.port.onmessage({ data: { type: "editor-operation", id: "packed", action: "paint", paintV4: "V4 0 1" } });
  assert.equal(e.events.pop().type, "operation-failed");
});

test("Standalone edits keep their heap bytes across a busy brush retry", () => {
  const bytes = new Uint8Array(2048);
  let retry, size, writes = 0;
  const e = editor({
    TextEncoder, HEAPU8: bytes,
    setTimeout(callback, ms) {
      assert.equal(ms, 16);
      retry = callback;
    },
  });
  e.Module._reserveWorkshopEdit = length => {
    ++writes;
    size = length;
    return 8;
  };
  e.Module.projectFileReady();
  e.attach(e.parent, e.origin);
  e.port.onmessage({ data: { type: "open", bytes: frameWith(0x2007) } });
  e.events.length = 0;
  const paintV4 = "V4 0 1\n-1 1\nGrüppe/灯\n0 0 42 1";
  e.port.onmessage({ data: { type: "editor-operation", id: "paint", action: "paint", paintV4 } });
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-paint");
  e.Module.workshopFailed("Document busy");
  assert.equal(e.events.length, 0);
  retry();
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-paint");
  assert.equal(writes, 1);
  assert.equal(new TextDecoder().decode(bytes.subarray(8, 8 + size)), paintV4);
  e.Module.workshopResult("{}");
  assert.equal(e.events.pop().type, "operation-result");
  e.port.onmessage({ data: { type: "editor-operation", id: "add", action: "structure", kind: "add-layer", name: "灯" } });
  assert.equal(writes, 2);
  assert.equal(new TextDecoder().decode(bytes.subarray(8, 8 + size)), "S1 1 add-layer -1 -1 -1 -1 -1 -1 灯");
  assert.equal(e.files.has("/tmp/workshop-paint"), false);
});

test("Editor operations dispatch capture, paint, undo, redo, and save", async () => {
  const heap = new Uint8Array(2048);
  const e = editor({ TextEncoder, HEAPU8: heap });
  let length = 0;
  e.Module._reserveWorkshopEdit = size => {
    length = size;
    return 8;
  };
  const edit = () => new TextDecoder().decode(heap.subarray(8, 8 + length));
  e.Module.projectFileReady();
  e.attach(e.parent, e.origin);
  assert.equal(e.events.pop().type, "ready");
  e.port.onmessage({ data: { type: "open", bytes: frameWith(0x2007) } });
  assert.equal(e.events.pop().type, "readFile");

  e.port.onmessage({ data: { type: "editor-operation", id: "op-cap", action: "capture" } });
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-capture");
  e.Module.workshopFrame(0, 2, 2, 0);
  await new Promise(r => setTimeout(r, 10));
  assert.deepEqual(
    { type: e.events.at(-1).type, id: e.events.at(-1).id },
    { type: "operation-frame", id: "op-cap" }
  );
  e.events.length = 0;

  e.port.onmessage({
    data: {
      type: "editor-operation",
      id: "op-paint",
      action: "paint",
      frame: 0,
      layer: 0,
      layerPath: "Interior outlines/In - Board",
      pixels: [{ x: 1, y: 2, rgba: [10, 20, 30, 255] }],
    },
  });
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-paint");
  assert.equal(edit().split("\n")[0], "V4 0 1");
  assert.equal(
    edit().split("\n")[2],
    "Interior outlines/In - Board"
  );
  e.Module.workshopFrame(0, 2, 2, 1);
  await new Promise(r => setTimeout(r, 10));
  assert.equal(e.events.pop().id, "op-paint");

  e.port.onmessage({ data: {
    type: "editor-operation", id: "mixed", action: "paint", frame: 0, paletteIndex: 42,
    batches: [
      { layer: 0, pixels: [[0,0], {x:1,y:0,rgba:[1,2,3,0]}] },
      { layer: 1, paletteIndex: 0, pixels: [[2,0], {x:3,y:0,paletteIndex:9}] },
    ],
  } });
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-paint");
  assert.equal(edit(),
    "V4 0 2\n0 2\n\n0 0 42 1\n1 0 197121 0\n1 2\n\n2 0 0 1\n3 0 9 1");
  e.Module.workshopFrame(0, 2, 2, 1);
  await new Promise(r => setTimeout(r, 10));
  assert.equal(e.events.pop().id, "mixed");

  for (const paintV4 of ["S1 1 delete-layer", "V3 0 1", "V4 " + "x".repeat(2 ** 21)]) {
    e.port.onmessage({ data: { type: "editor-operation", id: "bad", action: "paint", paintV4 } });
    assert.equal(e.events.pop().type, "operation-failed");
  }

  // Sparse channel arrays must not silently encode a missing byte as zero.
  e.port.onmessage({ data: {
    type: "editor-operation", id: "missing-alpha", action: "paint", layer: 0,
    pixels: [{ x: 0, y: 0, rgba: [1, 2, 3, ,] }],
  } });
  assert.equal(e.events.pop().type, "operation-failed");

  e.port.onmessage({
    data: {
      type: "editor-operation",
      id: "op-inspect",
      action: "inspect-document",
      query: { kind: "composite", x: 0, y: 0, width: 2, height: 2 },
    },
  });
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-inspect");
  e.Module.workshopBinaryResult('{"width":2,"height":2}', 0, 16);
  const inspectEvt = e.events.pop();
  assert.equal(inspectEvt.type, "operation-binary");
  assert.equal(inspectEvt.id, "op-inspect");
  assert.equal(inspectEvt.bytes.byteLength, 16);
  assert.equal(inspectEvt.data.width, 2);

  e.port.onmessage({ data: { type: "editor-operation", id: "op-layers", action: "list-layers" } });
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-layers");
  e.Module.workshopResult('{"layerCount":2,"layers":[]}');
  assert.deepEqual(JSON.parse(JSON.stringify(e.events.pop())), {
    type: "operation-result",
    id: "op-layers",
    data: { layerCount: 2, layers: [] },
  });

  e.port.onmessage({
    data: {
      type: "editor-operation",
      id: "op-vis",
      action: "set-layer-visibility",
      layerPath: "Exterior outlines",
      visible: false,
      collapsed: true,
    },
  });
  assert.equal(e.events.pop().detail.path, "/tmp/workshop-layer-props");
  assert.equal(e.files.get("/tmp/workshop-layer-props"), "-1 0 -1 1 0 0\nExterior outlines");
  e.Module.workshopSetData('{"layer":{"name":"Exterior outlines","collapsed":true}}');
  e.Module.workshopFrame(0, 2, 2, 1);
  await new Promise(r => setTimeout(r, 10));
  const visEvt = e.events.pop();
  assert.equal(visEvt.id, "op-vis");
  assert.equal(visEvt.data.layer.collapsed, true);

  for (const [id, payload, expectedCmd] of [
    ["op-undo", { action: "undo", steps: 2 }, "undo 2"],
    ["op-redo", { action: "redo", steps: 1 }, "redo 1"],
    ["op-save", { action: "save" }, "save 1"],
  ]) {
    e.port.onmessage({ data: { type: "editor-operation", id, ...payload } });
    const dispatched = e.events.pop();
    assert.equal(dispatched.type, "readFile");
    assert.equal(dispatched.detail.path, "/tmp/workshop-command");
    assert.equal(e.files.get("/tmp/workshop-command"), expectedCmd);
    e.Module.workshopFrame(0, 2, 2, 1);
    await new Promise(r => setTimeout(r, 10));
    assert.equal(e.events.pop().id, id);
  }
});

test("Large checkpoints transfer only the pinned range and wait for the host", async () => {
  const ptr = 1024;
  const size = 2 * 1024 * 1024;
  const heap = new Uint8Array(new SharedArrayBuffer(ptr + size + 64));
  const slot = new Int32Array(heap.buffer, 4, 3);
  const document = frameWith(0x2007);
  heap.set(new Uint8Array(document), ptr);
  heap[ptr + size - 1] = 42;
  slot.set([size, ptr, 1]);
  let copies = 0;
  class Worker {
    constructor(code) {
      this.scope = { postMessage: data => this.onmessage({ data }) };
      vm.runInNewContext(code, { self: this.scope, Uint8Array });
    }
    postMessage(data) {
      copies++;
      queueMicrotask(() => this.scope.onmessage({ data }));
    }
  }
  const e = editor({
    HEAPU8: heap, Worker, CompressionStream, SharedArrayBuffer,
    Blob: class { constructor(parts) { this.code = parts.join(""); } },
    URL: { createObjectURL: blob => blob.code },
  });
  e.Module.projectFileReady();
  e.attach(e.parent, e.origin);
  e.port.onmessage({ data: { type: "open", bytes: document } });
  const saving = e.Module.persistCheckpoint(slot.byteOffset);
  await new Promise(resolve => setImmediate(resolve));
  const message = e.events.pop();
  assert.equal(copies, 1);
  assert.equal(message.type, "save");
  assert.equal(message.bytes.byteLength, size);
  assert.deepEqual(new Uint8Array(message.bytes), heap.subarray(ptr, ptr + size));
  assert.equal(slot[2], 1);
  e.port.onmessage({ data: { type: "saved", id: message.id } });
  assert.equal(await saving, true);
  assert.equal(slot[2], 0);
});

test("Native tabs wait for the shared document and keep opaque IDs out of the native queue", async () => {
  const e = editor();
  const output = [];
  e.parent.postMessage = (message, origin) => output.push({ ...message, origin });
  const own = { id: "ws://127.0.0.1:1000/documents#a?b&c", name: "Board.aseprite", writable: true };
  const peer = { id: "other:\n# % 雲", name: "Draft\n一.aseprite", writable: false };
  const set = e.window.bespritedSetTabs;
  assert.equal(set([own, peer], own.id), true);
  e.Module._enableSharedDocument = () => {};
  e.Module.projectFileReady();
  e.attach(e.parent, e.origin);
  e.port.onmessage({ data: { type: "open", bytes: frameWith(0x2007), shared: true } });
  e.events.length = 0;
  await Promise.resolve();
  assert.equal(e.events.length, 0);
  e.Module.sharedProjectOpened(true);
  await Promise.resolve();
  assert.equal(e.events.pop().detail.path, "besprited:tabs:1 3 Board.aseprite\n2 0 Draft 一.aseprite");
  assert.equal(set([own, own], own.id), false);
  assert.equal(set([peer], own.id), false);
  e.Module.hostTabAction(0, 2);
  e.Module.hostTabAction(2, 2);
  e.Module.hostTabAction(1, 0);
  assert.deepEqual(output, [
    { type: "besprited-tab", action: "select", id: peer.id, origin: e.origin },
    { type: "besprited-tab", action: "menu", id: peer.id, origin: e.origin },
    { type: "besprited-tab", action: "close", id: own.id, origin: e.origin },
  ]);
  set([own], own.id);
  set([{ ...peer, writable: true, local: true }, own], own.id);
  await Promise.resolve();
  assert.equal(e.events.length, 1);
  assert.equal(e.events.pop().detail.path, "besprited:tabs:3 6 Draft 一.aseprite\n1 3 Board.aseprite");
  e.Module.hostTabAction(1, 2);
  assert.equal(output.length, 3, "late close cannot target a replacement tab");
});

test("Standalone tab selection stays local", async () => {
  const e = editor();
  e.Module.projectFileReady();
  e.attach(e.parent, e.origin);
  e.port.onmessage({ data: { type: "open", bytes: frameWith(0x2007) } });
  e.events.length = 0;
  e.window.bespritedSetTabs([{ id: "a", name: "File.aseprite", writable: true }], "a");
  e.Module.hostTabAction(0, 1);
  await Promise.resolve();
  assert.equal(e.events.length, 0);
});
