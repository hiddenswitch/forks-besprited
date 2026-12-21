// Loaded as Emscripten --pre-js. File permissions and revision commits belong to the host.
if (typeof window !== 'undefined' && window.parent !== window) {
  let connection;
  let shared = false;
  let minimal = /[?&]chrome=minimal(?:&|$)/.test(location.search || '');
  Module.documentIntent = (json, slot) => {
    connection.postMessage({type:'document-intent', slot, intent:JSON.parse(json)});
  };
  const file = '/tmp/project.aseprite';
  const pending = new Map();
  let serial = 0;
  let opened = false;
  let copyOnly = false;
  let ready = false;

  function needsConvertedCopy(bytes) {
    const view = new DataView(bytes);
    if (view.byteLength < 128 || view.getUint16(4, true) !== 0xa5e0)
      throw new Error('Expected an Aseprite document');
    let frame = 128;
    const known = new Set([0x0004, 0x0011, 0x2004, 0x2005, 0x2007, 0x2018, 0x2019, 0x2020, 0x2022]);
    for (let i = 0; i < view.getUint16(6, true); i++) {
      if (frame + 16 > bytes.byteLength) throw new Error('Incomplete Aseprite frame');
      const end = frame + view.getUint32(frame, true);
      if (end < frame + 16 || end > bytes.byteLength) throw new Error('Invalid Aseprite frame size');
      let pos = frame + 16;
      const count = view.getUint32(frame + 12, true) || view.getUint16(frame + 6, true);
      for (let j = 0; j < count; j++) {
        if (pos + 6 > end) throw new Error('Incomplete Aseprite chunk');
        const next = pos + view.getUint32(pos, true);
        if (next < pos + 6 || next > end) throw new Error('Invalid Aseprite chunk size');
        const type = view.getUint16(pos + 4, true);
        if (!known.has(type)) return true;
        if (type === 0x2004) {
          if (next < pos + 10) return true;
          const layerType = view.getUint16(pos + 8, true);
          if (layerType !== 0 && layerType !== 1) return true;
        }
        pos = next;
      }
      frame = end;
    }
    return false;
  }

  let operation;
  let pendingData;
  let captureCanvas;
  let captureCtx;
  let pngWorker;
  let pngWorkerSeq = 0;
  const pngWorkerCallbacks = new Map();

  function getPngWorker() {
    if (pngWorker !== undefined) return pngWorker;
    if (typeof Worker === 'undefined' || typeof Blob === 'undefined' || typeof URL === 'undefined' ||
        typeof URL.createObjectURL !== 'function' ||
        (typeof CompressionStream === 'undefined' && typeof OffscreenCanvas === 'undefined')) {
      pngWorker = null;
      return null;
    }
    try {
      const code = [
        'const crcTable = new Uint32Array(256);',
        'for (let n = 0; n < 256; n++) {',
        '  let c = n;',
        '  for (let k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);',
        '  crcTable[n] = c >>> 0;',
        '}',
        'function crc32(typeBytes, dataBytes) {',
        '  let c = 0xffffffff;',
        '  for (let i = 0; i < typeBytes.length; i++) c = crcTable[(c ^ typeBytes[i]) & 0xff] ^ (c >>> 8);',
        '  for (let i = 0; i < dataBytes.length; i++) c = crcTable[(c ^ dataBytes[i]) & 0xff] ^ (c >>> 8);',
        '  return (c ^ 0xffffffff) >>> 0;',
        '}',
        'function makeChunk(typeStr, dataBytes) {',
        '  const t = new Uint8Array([typeStr.charCodeAt(0), typeStr.charCodeAt(1), typeStr.charCodeAt(2), typeStr.charCodeAt(3)]);',
        '  const out = new Uint8Array(12 + dataBytes.length);',
        '  const dv = new DataView(out.buffer);',
        '  dv.setUint32(0, dataBytes.length, false);',
        '  out.set(t, 4);',
        '  out.set(dataBytes, 8);',
        '  dv.setUint32(8 + dataBytes.length, crc32(t, dataBytes), false);',
        '  return out;',
        '}',
        'let scanlines;',
        'async function encodePngCpu(srcBytes, width, height) {',
        '  const rowBytes = width * 4;',
        '  const stride = rowBytes + 1;',
        // The bridge waits for the PNG before allowing another operation.
        '  if (scanlines?.length !== stride * height) scanlines = new Uint8Array(stride * height);',
        '  const raw = scanlines;',
        '  for (let y = 0; y < height; y++) {',
        '    const dstOff = y * stride;',
        '    raw[dstOff] = 0;',
        '    raw.set(srcBytes.subarray(y * rowBytes, (y + 1) * rowBytes), dstOff + 1);',
        '  }',
        '  const cs = new CompressionStream("deflate");',
        '  const writer = cs.writable.getWriter();',
        '  writer.write(raw);',
        '  writer.close();',
        '  const idatPayload = new Uint8Array(await new Response(cs.readable).arrayBuffer());',
        '  const ihdr = new Uint8Array(13);',
        '  const idv = new DataView(ihdr.buffer);',
        '  idv.setUint32(0, width, false);',
        '  idv.setUint32(4, height, false);',
        '  ihdr[8] = 8;',
        '  ihdr[9] = 6;',
        '  const sig = new Uint8Array([137, 80, 78, 71, 13, 10, 26, 10]);',
        '  const cIhdr = makeChunk("IHDR", ihdr);',
        '  const cIdat = makeChunk("IDAT", idatPayload);',
        '  const cIend = makeChunk("IEND", new Uint8Array(0));',
        '  const png = new Uint8Array(sig.length + cIhdr.length + cIdat.length + cIend.length);',
        '  let off = 0;',
        '  for (const part of [sig, cIhdr, cIdat, cIend]) { png.set(part, off); off += part.length; }',
        '  return png.buffer;',
        '}',
        'let canvas, ctx;',
        'self.onmessage = async ({ data }) => {',
        '  const { seq, width, height, buffer, sharedBuffer, byteOffset } = data;',
        '  try {',
        '    if (data.checkpointSize) {',
        '      const bytes = new Uint8Array(data.checkpointSize);',
        '      bytes.set(new Uint8Array(sharedBuffer, byteOffset, data.checkpointSize));',
        '      self.postMessage({ seq, bytes: bytes.buffer }, [bytes.buffer]);',
        '      return;',
        '    }',
        '    const src = sharedBuffer ? new Uint8Array(sharedBuffer, byteOffset, width * height * 4) : new Uint8Array(buffer);',
        '    let pngBytes;',
        '    if (typeof CompressionStream !== "undefined") {',
        '      pngBytes = await encodePngCpu(src, width, height);',
        '    } else {',
        '      if (!canvas || canvas.width !== width || canvas.height !== height) {',
        '        canvas = new OffscreenCanvas(width, height);',
        '        ctx = canvas.getContext("2d");',
        '      }',
        '      const pixels = new Uint8ClampedArray(width * height * 4);',
        '      pixels.set(src);',
        '      ctx.putImageData(new ImageData(pixels, width, height), 0, 0);',
        '      const blob = await canvas.convertToBlob({ type: "image/png" });',
        '      pngBytes = await blob.arrayBuffer();',
        '    }',
        '    self.postMessage({ seq, bytes: pngBytes }, [pngBytes]);',
        '  } catch (err) {',
        '    self.postMessage({ seq, error: err && err.message ? err.message : String(err) });',
        '  }',
        '};',
      ].join('\n');
      const blobUrl = URL.createObjectURL(new Blob([code], { type: 'text/javascript' }));
      pngWorker = new Worker(blobUrl);
      pngWorker.onmessage = ({ data }) => {
        const cb = pngWorkerCallbacks.get(data.seq);
        if (!cb) return;
        pngWorkerCallbacks.delete(data.seq);
        if (data.error) cb.reject(new Error(data.error));
        else cb.resolve(data.bytes);
      };
      pngWorker.onerror = (err) => {
        for (const [, cb] of pngWorkerCallbacks) {
          cb.reject(new Error(err && err.message ? err.message : 'PNG worker failed'));
        }
        pngWorkerCallbacks.clear();
        pngWorker = null;
      };
    } catch {
      pngWorker = null;
    }
    return pngWorker;
  }

  function runBufferTask(worker, request, transfer = []) {
    const seq = ++pngWorkerSeq;
    return new Promise((resolve, reject) => {
      pngWorkerCallbacks.set(seq, { resolve, reject });
      try {
        worker.postMessage({ seq, ...request }, transfer);
      } catch (error) {
        pngWorkerCallbacks.delete(seq);
        reject(error);
      }
    });
  }

  const dispatch = path => {
    Module._recordBespritedEvent?.('bridge-dispatch', { path });
    Module.canvas.dispatchEvent(new CustomEvent('readFile', {detail:{path}, bubbles:true}));
  };
  // The editor thread sees numeric handles only. Never reinterpret an opaque
  // host ID as a file path or recycle a removed tab's handle for a new file.
  let tabHandles = new Map(), tabIds = new Map(), nextHandle = 1;
  let tabList, ownHandle, tabsQueued = false;
  function queueTabs() {
    if (!shared || openingShared || !tabList || tabsQueued) return;
    tabsQueued = true;
    queueMicrotask(() => {
      tabsQueued = false;
      dispatch('besprited:tabs:' + tabList);
    });
  }
  window.bespritedSetTabs = (tabs, ownId) => {
    if (!Array.isArray(tabs) || !tabs.length || tabs.length > 512) return false;
    const handles = new Map(), ids = new Map(), rows = [];
    for (const tab of tabs) {
      if (!tab || typeof tab.id !== 'string' || !tab.id || handles.has(tab.id) ||
          typeof tab.name !== 'string' || !tab.name || tab.name.length > 1024) return false;
      const handle = tabHandles.get(tab.id) ?? nextHandle++;
      handles.set(tab.id, handle);
      ids.set(handle, tab.id);
      const flags = (tab.id === ownId ? 1 : 0) | (tab.writable === true ? 2 : 0) | (tab.local === true ? 4 : 0);
      rows.push(handle + ' ' + flags + ' ' + tab.name.replace(/[\x00-\x1f]/g, ' '));
    }
    if (!handles.has(ownId)) return false;
    tabHandles = handles;
    tabIds = ids;
    ownHandle = handles.get(ownId);
    const list = rows.join('\n');
    if (tabList !== list) {
      tabList = list;
      queueTabs();
    }
    return true;
  };
  Module.hostTabAction = (code, handle) => {
    const id = tabIds.get(handle || ownHandle);
    const action = ['select', 'close', 'menu'][code];
    if (shared && id && action)
      parent.postMessage({type: 'besprited-tab', action, id}, location.origin);
  };
  // Let the worker finish a pan before starting a large paint or replica update.
  // The flip notification can arrive while WASM holds a lock. Only post a task.
  // The timer also releases the edit if the pointer stops moving.
  let lastPan = -Infinity;
  let pendingCommit;
  window.addEventListener('pointermove', event => {
    if (event.buttons !== 4) return;
    lastPan = performance.now();
  }, {passive: true});
  Module._postPendingEdit = () => pendingCommit?.();

  function queueEdit(body) {
    const bytes = body instanceof Uint8Array ? body : new TextEncoder().encode(body);
    const size = bytes.length;
    const ptr = Module._reserveWorkshopEdit(size);
    if (!ptr) throw new Error('Invalid edit size');
    liveHeapU8().set(bytes, ptr);

    if (size < 16384 || performance.now() - lastPan > 16) {
      dispatch('/tmp/workshop-paint');
      return;
    }
    const channel = new MessageChannel();
    const apply = () => {
      if (pendingCommit !== post) return;
      pendingCommit = undefined;
      clearTimeout(timer);
      channel.port1.close();
      channel.port2.close();
      try { dispatch('/tmp/workshop-paint'); }
      catch (error) { Module.workshopFailed(error.message); }
    };
    const post = () => channel.port2.postMessage(0);
    channel.port1.onmessage = apply;
    const timer = setTimeout(apply, 12);
    pendingCommit = post;
  }

  // The C++ editor has consumed both files by the time it acknowledges
  // the operation. Reclaim the temporary MEMFS copies on errors too.
  const replayFiles = [];
  function releaseReplayFiles() {
    while (replayFiles.length) {
      try { FS.unlink(replayFiles.pop()); } catch {}
    }
  }
  let paintDeadline = 0;
  Module.workshopFailed = message => {
    releaseReplayFiles();
    // A tool loop owns the shared scratch buffers until pointer release.
    // Retry only a pre-transaction refusal, never a failed save or a timeout.
    if (message === 'Document busy' && operation && performance.now() < paintDeadline) {
      const id = operation;
      setTimeout(() => {
        if (operation === id) dispatch('/tmp/workshop-paint');
      }, 16);
      return;
    }
    Module._recordBespritedEvent?.('bridge-failed', { id: operation, message });
    Module._workshopAsyncSave = false;
    Module._pendingWorkshopSave = undefined;
    if (!operation) return;
    pendingData = undefined;
    connection.postMessage({type:'operation-failed', id:operation, message});
    operation = undefined;
  };
  Module.workshopSetData = jsonStr => {
    try { pendingData = jsonStr ? JSON.parse(jsonStr) : undefined; }
    catch { pendingData = undefined; }
  };
  Module.workshopResult = jsonStr => {
    releaseReplayFiles();
    if (shared) Module._scheduleImmediatePresent?.();
    if (!operation) return;
    const id = operation;
    operation = undefined;
    pendingData = undefined;
    Module._recordBespritedEvent?.('bridge-result', { id });
    try {
      const data = JSON.parse(jsonStr);
      connection.postMessage({type:'operation-result', id, data});
    } catch (error) {
      connection.postMessage({type:'operation-failed', id, message: error.message});
    }
  };
  function liveHeapU8() {
    if (typeof wasmMemory !== 'undefined' && wasmMemory && wasmMemory.buffer) {
      return new Uint8Array(wasmMemory.buffer);
    }
    return HEAPU8;
  }

  Module.workshopBinaryResult = (jsonStr, ptr, byteLength) => {
    if (!operation) return;
    const id = operation;
    operation = undefined;
    pendingData = undefined;
    try {
      const data = JSON.parse(jsonStr);
      const raw = new Uint8Array(byteLength);
      if (byteLength > 0) raw.set(liveHeapU8().subarray(ptr, ptr + byteLength));
      const bytes = raw.buffer;
      connection.postMessage({type:'operation-binary', id, data, bytes}, [bytes]);
    } catch (error) {
      connection.postMessage({type:'operation-failed', id, message: error.message});
    }
  };
  Module.workshopFrame = (ptr, w, h, waitPresent) => {
    if (!operation) return;
    const id = operation;
    const data = pendingData;
    const savePromise = Module._pendingWorkshopSave;
    Module._workshopAsyncSave = false;
    Module._pendingWorkshopSave = undefined;
    pendingData = undefined;
    const byteLength = w * h * 4;
    const worker = getPngWorker();
    const heap = liveHeapU8();
    const canShareDirectly = Boolean(
      worker && typeof SharedArrayBuffer !== 'undefined' && heap.buffer instanceof SharedArrayBuffer
    );
    let fallbackPixels = null;
    if (!canShareDirectly) {
      fallbackPixels = new Uint8ClampedArray(byteLength);
      fallbackPixels.set(heap.subarray(ptr, ptr + byteLength));
    }
    const encodeAndSend = async () => {
      try {
        if (savePromise) {
          const savedOk = await savePromise;
          if (!savedOk) throw new Error('Could not save the edited document.');
        }
        let bytes;
        if (worker) {
          bytes = canShareDirectly
            ? await runBufferTask(worker, { width: w, height: h, sharedBuffer: liveHeapU8().buffer, byteOffset: ptr })
            : await runBufferTask(worker, { width: w, height: h, buffer: fallbackPixels.buffer }, [fallbackPixels.buffer]);
        } else {
          if (!captureCanvas || captureCanvas.width !== w || captureCanvas.height !== h) {
            captureCanvas = typeof OffscreenCanvas !== 'undefined'
              ? new OffscreenCanvas(w, h)
              : Object.assign(document.createElement('canvas'), { width: w, height: h });
            captureCtx = captureCanvas.getContext('2d');
          }
          captureCtx.putImageData(new ImageData(fallbackPixels, w, h), 0, 0);
          const blob = captureCanvas.convertToBlob
            ? await captureCanvas.convertToBlob({ type: 'image/png' })
            : await new Promise(resolve => captureCanvas.toBlob(resolve, 'image/png'));
          if (!blob) throw new Error('Editor screenshot failed');
          bytes = await blob.arrayBuffer();
        }
        const msg = data !== undefined
          ? {type:'operation-frame', id, bytes, data}
          : {type:'operation-frame', id, bytes};
        connection.postMessage(msg, [bytes]);
        operation = undefined;
      } catch (error) { Module.workshopFailed(error.message); }
    };
    encodeAndSend();
  };

  function paintColor(point, fallback, integer) {
    const {rgba, paletteIndex} = point;
    if (paletteIndex !== undefined) {
      if (rgba !== undefined || !integer(paletteIndex,0,255)) throw new Error('Invalid or ambiguous paletteIndex');
      return [paletteIndex,1];
    }
    if (rgba === undefined) return fallback;
    if (!Array.isArray(rgba) || rgba.length !== 4 ||
        !integer(rgba[0],0,255) || !integer(rgba[1],0,255) ||
        !integer(rgba[2],0,255) || !integer(rgba[3],0,255))
      throw new Error('Invalid RGBA pixel');
    return [(rgba[0] | rgba[1]<<8 | rgba[2]<<16 | rgba[3]<<24) >>> 0,0];
  }

  function encodePaintBatch(batch, integer, fallback) {
    const layer = batch.layer ?? -1;
    if (!integer(layer, -1, 65535)) throw new Error('Invalid frame or layer');
    const layerPath = batch.layerPath === undefined ? '' : String(batch.layerPath);
    if (layerPath.length > 1024 || /[\r\n]/.test(layerPath)) throw new Error('Invalid layerPath');
    const points = batch.pixels;
    if (!Array.isArray(points) || !points.length || points.length > 16384) throw new Error('Invalid pixel batch');
    const shared = paintColor(batch, fallback, integer);
    const lines = new Array(points.length);
    for (let i = 0; i < points.length; ++i) {
      const point = points[i];
      const pair = Array.isArray(point);
      const x = pair ? point[0] : point.x;
      const y = pair ? point[1] : point.y;
      const color = paintColor(point, shared, integer);
      if (!integer(x,0,65535) || !integer(y,0,65535) || !color || (pair && point.length !== 2))
        throw new Error('Invalid pixel');
      lines[i] = x + ' ' + y + ' ' + color[0] + ' ' + color[1];
    }
    return { header: layer + ' ' + lines.length, layerPath, lines };
  }

  // Opening a file pumps nested UI events before the document is active.
  // Hold the initial layer query until the open command has returned.
  let openingShared = false;
  let waitingForLayers = false;
  Module.sharedProjectOpened = success => {
    if (!openingShared) return;
    openingShared = false;
    const waiting = waitingForLayers;
    waitingForLayers = false;
    if (!success) {
      const message = 'Could not open the shared project.';
      if (waiting) Module.workshopFailed(message);
      connection.postMessage({ type: 'open-failed', message });
    } else {
      if (minimal) {
        if (!tabList) window.bespritedSetTabs([{id:'first', name:'Document', writable:false}], 'first');
        dispatch('besprited:workspace:initial');
      }
      queueTabs();
      if (waiting) dispatch('/tmp/workshop-layers');
    }
  };

  function handleHostMessage({ data }) {
    if (!data || typeof data !== 'object') return;
    if (data.type === 'open' && ready && !opened && data.bytes instanceof ArrayBuffer) {
      try { copyOnly = needsConvertedCopy(data.bytes); }
      catch (error) { connection.postMessage({type: 'open-failed', message: error.message}); return; }
      if (copyOnly) connection.postMessage({type: 'conversion-required'});
      if (data.shared) {
        if (data.chrome) minimal = data.chrome === 'minimal';
        openingShared = true;
        shared = true;
        Module._enableSharedDocument();
      }
      FS.writeFile(file, new Uint8Array(data.bytes));
      opened = true;
      dispatch(file);
    } else if (data.type === 'stroke-rejected' && shared && opened) {
      dispatch('besprited:stroke-rejected');
    } else if (data.type === 'editor-operation' && ready && opened && !operation && typeof data.id === 'string') {
      operation = data.id;
      paintDeadline = ['paint','structure'].includes(data.action) ? performance.now() + 2000 : 0;
      Module._pendingWorkshopSave = undefined;
      Module._workshopAsyncSave = (
        data.action === 'paint' || data.action === 'structure' ||
        data.action === 'undo' ||
        data.action === 'redo' ||
        data.action === 'save' ||
        data.action === 'set-layer-visibility'
      );
      try {
        if (shared && data.action === 'workspace') {
          if (data.chrome === 'full' || data.chrome === 'minimal') {
            dispatch('besprited:workspace:' + data.chrome);
          } else if (data.replay === true) {
            if (!Array.isArray(data.batch) || data.batch.length > 64 ||
                data.batch.some(body => typeof body !== 'string' || !body || body.includes('\0')))
              throw Error('Invalid replay batch');
            replayFiles.push('/workshop-replay');
            FS.writeFile('/workshop-replay', data.batch.join('\0'));
            if (data.bytes instanceof ArrayBuffer) {
              needsConvertedCopy(data.bytes);
              const slot = data.alternate ? 513 : 512;
              replayFiles.push('/workshop-' + slot + '-tab.aseprite');
              FS.writeFile('/workshop-' + slot + '-tab.aseprite', new Uint8Array(data.bytes));
              dispatch('besprited:workspace:replay:' + slot);
            } else dispatch('besprited:workspace:advance');
          } else if (Number.isInteger(data.slot) && data.slot >= 0 && data.slot < 512) {
            if (data.bytes instanceof ArrayBuffer && data.slot) {
              needsConvertedCopy(data.bytes);
              FS.writeFile('/workshop-' + data.slot + '-tab.aseprite', new Uint8Array(data.bytes));
            }
            dispatch('besprited:workspace:select:' + data.slot);
          } else throw Error('Invalid workspace command');
          return;
        }
        const selectionOnly = data.action === 'set-layer-visibility' && data.select === true &&
          !data.save && data.visible === undefined && data.editable === undefined && data.collapsed === undefined;
        if (shared && !selectionOnly && !['capture','list-layers','inspect-document','apply-commit'].includes(data.action))
          throw new Error('Use the document service for shared edits');
        if (shared && data.action === 'apply-commit') {
          queueEdit(data.body);
        } else if (data.action === 'structure') {
          const allowed = ['add-layer','add-group','rename-layer','delete-layer','move-layer','insert-frame','delete-frame','move-frame'];
          if (!allowed.includes(data.kind) || /[\x00-\x1f]/.test(data.name ?? '')) throw Error('Invalid structure command');
          const args = [data.index ?? -1, data.parent ?? -1, data.after ?? -1];
          if (!args.every(n => Number.isInteger(n) && n >= -1 && n <= 65535)) throw Error('Invalid index');
          queueEdit(['S1',1,data.kind,...args,-1,-1,-1,data.name ?? ''].join(' '));
        } else if (data.action === 'capture') dispatch('/tmp/workshop-capture');
        else if (data.action === 'list-layers') {
          if (openingShared) waitingForLayers = true;
          else dispatch('/tmp/workshop-layers');
        }
        else if (data.action === 'inspect-document') {
          const queryJson = JSON.stringify(data.query ?? {});
          if (queryJson.length > 2 * 1024 * 1024) throw new Error('Inspect query payload too large');
          FS.writeFile('/tmp/workshop-inspect', queryJson);
          dispatch('/tmp/workshop-inspect');
        } else if (data.action === 'paint' && data.paintV4 !== undefined) {
          // Only standalone hosts may send pre-encoded paints. Restrict the
          // shared command file to V4 so this cannot dispatch structure or
          // bypass palette checks with the native replay format.
          if (typeof data.paintV4 !== 'string' || !data.paintV4.startsWith('V4 ') ||
              data.paintV4.length > 2 * 1024 * 1024)
            throw Error('Invalid V4 paint');
          queueEdit(data.paintV4);
        } else if (data.action === 'paint') {
          const integer = (n, low, high) => Number.isInteger(n) && n >= low && n <= high;
          const frame = data.frame ?? -1;
          if (!integer(frame, -1, 65535)) throw new Error('Invalid frame or layer');
          const rawBatches = Array.isArray(data.batches) && data.batches.length > 0
            ? data.batches
            : [{ layer: data.layer, layerPath: data.layerPath, pixels: data.pixels }];
          if (rawBatches.length > 64) throw new Error('Too many paint batches');
          const fallback = paintColor(data, undefined, integer);
          const outLines = ['V4 ' + frame + ' ' + rawBatches.length];
          let totalPixels = 0;
          for (const b of rawBatches) {
            const enc = encodePaintBatch(b, integer, fallback);
            totalPixels += enc.lines.length;
            if (totalPixels > 32768) throw new Error('Total pixels in transaction exceeds 32768');
            outLines.push(enc.header, enc.layerPath, enc.lines.join('\n'));
          }
          queueEdit(outLines.join('\n'));
        } else if (data.action === 'set-layer-visibility') {
          const integer = (n, low, high) => Number.isInteger(n) && n >= low && n <= high;
          const layer = data.layer ?? -1;
          if (!integer(layer,-1,65535)) throw new Error('Invalid layer');
          const layerPath = data.layerPath === undefined ? '' : String(data.layerPath);
          if (layerPath.length > 1024 || /[\r\n]/.test(layerPath)) throw new Error('Invalid layerPath');
          const tri = v => (v === undefined ? -1 : v === true ? 1 : v === false ? 0 : null);
          const vis = tri(data.visible), edit = tri(data.editable), coll = tri(data.collapsed);
          const sel = data.select === true ? 1 : 0;
          const persist = data.save === true ? 1 : 0;
          if (vis === null || edit === null || coll === null) throw new Error('Invalid layer flag');
          FS.writeFile('/tmp/workshop-layer-props', [layer+' '+vis+' '+edit+' '+coll+' '+sel+' '+persist, layerPath].join('\n'));
          dispatch('/tmp/workshop-layer-props');
        } else if (data.action === 'undo' || data.action === 'redo' || data.action === 'save') {
          const steps = data.action === 'save' ? 1 : (data.steps ?? 1);
          if (!Number.isInteger(steps) || steps < 1 || steps > 32) throw new Error('Invalid undo or redo step count');
          FS.writeFile('/tmp/workshop-command', data.action + ' ' + steps);
          dispatch('/tmp/workshop-command');
        } else throw new Error('Unknown editor operation');
      } catch (error) { Module.workshopFailed(error.message); }
    } else if (data.type === 'editor-operation' && typeof data.id === 'string') {
      connection.postMessage({
        type: 'operation-failed',
        id: data.id,
        message: !ready || !opened ? 'Document is not open yet.' : 'Another editor operation is already in progress.',
      });
    } else if (data.type === 'saved' || data.type === 'save-failed') {
      const finish = pending.get(data.id);
      if (finish) finish(data.type === 'saved');
    }
  }

  function publishWatchdogSharedMemory() {
    try {
      if (!connection || !ready || typeof Module._getBespritedWatchdogPtr !== 'function') return;
      const ptr = Module._getBespritedWatchdogPtr() >>> 0;
      const buf = liveHeapU8().buffer;
      if (ptr && typeof SharedArrayBuffer !== 'undefined' && buf instanceof SharedArrayBuffer) {
        connection.postMessage({ type: 'watchdog-memory', sharedBuffer: buf, byteOffset: ptr });
      }
    } catch {}
  }

  window.addEventListener('message', (event) => {
    // The workspace controller owns playback and its authenticated transport.
    if (connection && shared && event.origin === location.origin && event.source === parent &&
        ['besprited:replay-state', 'besprited:replay-error'].includes(event.data?.type)) {
      parent.postMessage(event.data, location.origin);
      return;
    }
    if (connection && shared && event.origin === location.origin && event.source === parent &&
        event.data?.type === 'besprited:replay') {
      parent.postMessage({...event.data, type: 'besprited:replay-request'}, location.origin);
      return;
    }
    if (connection || event.origin !== location.origin || event.source !== parent ||
        event.data?.type !== 'besprited:connect' || event.ports.length !== 1) return;
    connection = event.ports[0];
    connection.onmessage = handleHostMessage;
    if (ready) {
      publishWatchdogSharedMemory();
      connection.postMessage({ type: 'ready', documentProtocol: 1, binaryCommits: true, paintV4: true });
    }
  });
  Module.projectFileReady = () => {
    ready = true;
    publishWatchdogSharedMemory();
    connection?.postMessage({ type: 'ready', documentProtocol: 1, binaryCommits: true, paintV4: true });
  };
  function sendSaveBufferToHost(bytes) {
    const id = ++serial;
    return new Promise(resolve => {
      const timeout = setTimeout(() => finish(false), 60000);
      function finish(success) {
        clearTimeout(timeout);
        pending.delete(id);
        resolve(success);
      }
      pending.set(id, finish);
      try { connection.postMessage({ type: copyOnly ? 'save-copy' : 'save', id, bytes }, [bytes]); }
      catch { finish(false); }
    });
  }
  Module.persistCheckpoint = async slot => {
    // The renderer keeps pumping input while a background pthread compresses.
    let saved = false;
    try {
      for (;;) {
        const heap = new Int32Array(liveHeapU8().buffer);
        const size = Atomics.load(heap, slot >>> 2);
        if (size < 0) return false;
        if (size > 0) {
          saved = await Module.persistProjectBytes(Atomics.load(heap, (slot >>> 2) + 1) >>> 0, size);
          return saved;
        }
        await new Promise(resolve => setTimeout(resolve, 2));
      }
    } finally {
      Atomics.store(new Int32Array(liveHeapU8().buffer), (slot >>> 2) + 2, 0);
      if (!saved) dispatch('/tmp/workshop-save-failed');
    }
  };
  Module.persistProjectBytes = async (ptr, byteLength) => {
    try {
      if (!connection || !opened || !ptr || byteLength < 128) return Promise.resolve(false);
      const heap = liveHeapU8();
      // The checkpoint remains pinned until the host replies. Copy large
      // documents to transferable storage without blocking pointer events.
      const worker = byteLength >= 262144 && typeof SharedArrayBuffer !== 'undefined' &&
        heap.buffer instanceof SharedArrayBuffer && getPngWorker();
      if (worker) {
        const buffer = await runBufferTask(worker, {
          checkpointSize: byteLength, sharedBuffer: heap.buffer, byteOffset: ptr,
        });
        return sendSaveBufferToHost(buffer);
      }
      const bytes = new Uint8Array(byteLength);
      bytes.set(heap.subarray(ptr, ptr + byteLength));
      return sendSaveBufferToHost(bytes.buffer);
    } catch {
      return Promise.resolve(false);
    }
  };
  Module.persistProjectFile = (path) => {
    if (!connection || !opened || path !== file) return Promise.resolve(false);
    const bytes = FS.readFile(file).slice().buffer;
    return sendSaveBufferToHost(bytes);
  };
}
