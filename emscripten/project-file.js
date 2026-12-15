// Loaded as Emscripten --pre-js. File permissions and revision commits belong to the host.
if (typeof window !== 'undefined' && window.parent !== window) {
  let connection;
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
    if (typeof Worker === 'undefined' || typeof OffscreenCanvas === 'undefined' || typeof Blob === 'undefined' || typeof URL === 'undefined' || typeof URL.createObjectURL !== 'function') {
      pngWorker = null;
      return null;
    }
    try {
      const code = [
        'let canvas, ctx;',
        'self.onmessage = async ({ data }) => {',
        '  const { seq, width, height, buffer } = data;',
        '  try {',
        '    if (!canvas || canvas.width !== width || canvas.height !== height) {',
        '      canvas = new OffscreenCanvas(width, height);',
        '      ctx = canvas.getContext("2d");',
        '    }',
        '    ctx.putImageData(new ImageData(new Uint8ClampedArray(buffer), width, height), 0, 0);',
        '    const blob = await canvas.convertToBlob({ type: "image/png" });',
        '    const pngBytes = await blob.arrayBuffer();',
        '    self.postMessage({ seq, pngBytes }, [pngBytes]);',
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
        else cb.resolve(data.pngBytes);
      };
      pngWorker.onerror = () => {
        pngWorker = null;
      };
    } catch {
      pngWorker = null;
    }
    return pngWorker;
  }

  const dispatch = path => Module.canvas.dispatchEvent(new CustomEvent('readFile', {detail:{path}}));
  Module.workshopFailed = message => {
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
    if (!operation) return;
    const id = operation;
    operation = undefined;
    pendingData = undefined;
    try {
      const data = JSON.parse(jsonStr);
      connection.postMessage({type:'operation-result', id, data});
    } catch (error) {
      connection.postMessage({type:'operation-failed', id, message: error.message});
    }
  };
  Module.workshopBinaryResult = (jsonStr, ptr, byteLength) => {
    if (!operation) return;
    const id = operation;
    operation = undefined;
    pendingData = undefined;
    try {
      const data = JSON.parse(jsonStr);
      const raw = new Uint8Array(byteLength);
      if (byteLength > 0) raw.set(HEAPU8.subarray(ptr, ptr + byteLength));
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
    pendingData = undefined;
    const byteLength = w * h * 4;
    const pixels = new Uint8ClampedArray(byteLength);
    pixels.set(HEAPU8.subarray(ptr, ptr + byteLength));
    const encodeAndSend = async () => {
      try {
        let bytes;
        const worker = getPngWorker();
        if (worker) {
          const seq = ++pngWorkerSeq;
          bytes = await new Promise((resolve, reject) => {
            pngWorkerCallbacks.set(seq, { resolve, reject });
            worker.postMessage({ seq, width: w, height: h, buffer: pixels.buffer }, [pixels.buffer]);
          });
        } else {
          if (!captureCanvas || captureCanvas.width !== w || captureCanvas.height !== h) {
            captureCanvas = typeof OffscreenCanvas !== 'undefined'
              ? new OffscreenCanvas(w, h)
              : Object.assign(document.createElement('canvas'), { width: w, height: h });
            captureCtx = captureCanvas.getContext('2d');
          }
          captureCtx.putImageData(new ImageData(pixels, w, h), 0, 0);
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
    if (waitPresent) requestAnimationFrame(() => { encodeAndSend(); });
    else encodeAndSend();
  };

  function encodePaintBatch(batch, integer) {
    const layer = batch.layer ?? -1;
    if (!integer(layer, -1, 65535)) throw new Error('Invalid frame or layer');
    const layerPath = batch.layerPath === undefined ? '' : String(batch.layerPath);
    if (layerPath.length > 1024 || /[\r\n]/.test(layerPath)) throw new Error('Invalid layerPath');
    const points = batch.pixels;
    if (!Array.isArray(points) || !points.length || points.length > 16384) throw new Error('Invalid pixel batch');
    const lines = points.map(({x,y,rgba}) => {
      if (!integer(x,0,65535) || !integer(y,0,65535) || !Array.isArray(rgba) || rgba.length !== 4 ||
          !rgba.every(n => integer(n,0,255))) throw new Error('Invalid RGBA pixel');
      return [x,y,(rgba[0] | rgba[1]<<8 | rgba[2]<<16 | rgba[3]<<24) >>> 0].join(' ');
    });
    return { header: layer + ' ' + lines.length, layerPath, lines };
  }

  function handleHostMessage({ data }) {
    if (!data || typeof data !== 'object') return;
    if (data.type === 'open' && ready && !opened && data.bytes instanceof ArrayBuffer) {
      try { copyOnly = needsConvertedCopy(data.bytes); }
      catch (error) { connection.postMessage({type: 'open-failed', message: error.message}); return; }
      if (copyOnly) connection.postMessage({type: 'conversion-required'});
      FS.writeFile(file, new Uint8Array(data.bytes));
      opened = true;
      Module.canvas.dispatchEvent(new CustomEvent('readFile', { detail: { path: file } }));
    } else if (data.type === 'editor-operation' && ready && opened && !operation && typeof data.id === 'string') {
      operation = data.id;
      try {
        if (data.action === 'capture') dispatch('/tmp/workshop-capture');
        else if (data.action === 'list-layers') dispatch('/tmp/workshop-layers');
        else if (data.action === 'inspect-document') {
          const queryJson = JSON.stringify(data.query ?? {});
          if (queryJson.length > 2 * 1024 * 1024) throw new Error('Inspect query payload too large');
          FS.writeFile('/tmp/workshop-inspect', queryJson);
          dispatch('/tmp/workshop-inspect');
        } else if (data.action === 'paint') {
          const integer = (n, low, high) => Number.isInteger(n) && n >= low && n <= high;
          const frame = data.frame ?? -1;
          if (!integer(frame, -1, 65535)) throw new Error('Invalid frame or layer');
          const rawBatches = Array.isArray(data.batches) && data.batches.length > 0
            ? data.batches
            : [{ layer: data.layer, layerPath: data.layerPath, pixels: data.pixels }];
          if (rawBatches.length > 64) throw new Error('Too many paint batches');
          const outLines = ['V2 ' + frame + ' ' + rawBatches.length];
          let totalPixels = 0;
          for (const b of rawBatches) {
            const enc = encodePaintBatch(b, integer);
            totalPixels += enc.lines.length;
            if (totalPixels > 32768) throw new Error('Total pixels in transaction exceeds 32768');
            outLines.push(enc.header, enc.layerPath, ...enc.lines);
          }
          FS.writeFile('/tmp/workshop-paint', outLines.join('\n'));
          dispatch('/tmp/workshop-paint');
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
    } else if (data.type === 'saved' || data.type === 'save-failed') {
      const finish = pending.get(data.id);
      if (finish) finish(data.type === 'saved');
    }
  }

  window.addEventListener('message', (event) => {
    if (connection || event.origin !== location.origin || event.source !== parent ||
        event.data?.type !== 'besprited:connect' || event.ports.length !== 1) return;
    connection = event.ports[0];
    connection.onmessage = handleHostMessage;
    if (ready) connection.postMessage({ type: 'ready' });
  });
  Module.projectFileReady = () => {
    ready = true;
    connection?.postMessage({ type: 'ready' });
  };
  Module.persistProjectFile = (path) => {
    if (!connection || !opened || path !== file) return Promise.resolve(false);
    const bytes = FS.readFile(file).slice().buffer;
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
  };
}
