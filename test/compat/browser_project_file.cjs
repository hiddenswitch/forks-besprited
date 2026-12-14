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

function editor() {
  const events = [];
  const files = new Map();
  const parent = {};
  const origin = "https://example.test";
  let connect;
  const window = { parent, addEventListener: (_, fn) => { connect = fn; } };
  const port = { postMessage: m => events.push(m) };
  const Module = { canvas: { dispatchEvent: e => events.push(e) } };
  const context = { parent, window, location: { origin }, Module, ArrayBuffer, Uint8Array, DataView, setTimeout, clearTimeout,
    CustomEvent: class {constructor(type, options) {this.type=type;this.detail=options.detail;}},
    FS: { writeFile: (path,data) => files.set(path, data), readFile: path => files.get(path) } };
  vm.runInNewContext(fs.readFileSync(resolve(__dirname, "../../emscripten/project-file.js"), "utf8"), context);
  const attach = (source, senderOrigin) => connect({origin: senderOrigin,source,data:{type:"besprited:connect"},ports:[port]});
  return { Module, attach, origin, parent, port, events, files };
}

for (const [chunkType, command] of [[0x2007, "save"], [0x2023, "save-copy"]]) {
  test("Host handshake and " + command, async () => {
    const e = editor();
    e.attach(e.parent, "https://other.test");
    assert.equal(e.port.onmessage, undefined);
    e.attach({}, e.origin);
    assert.equal(e.port.onmessage, undefined);
    e.Module.projectFileReady();
    e.attach(e.parent, e.origin);
    assert.equal(e.events.pop().type, "ready");
    const data = frameWith(chunkType);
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
