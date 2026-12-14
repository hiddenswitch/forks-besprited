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
        if (type === 0x2004 && (next < pos + 10 || view.getUint16(pos + 8, true) !== 0)) return true;
        pos = next;
      }
      frame = end;
    }
    return false;
  }

  let operation;
  const dispatch = path => Module.canvas.dispatchEvent(new CustomEvent('readFile', {detail:{path}}));
  Module.workshopFailed = message => {
    if (!operation) return;
    connection.postMessage({type:'operation-failed', id:operation, message});
    operation = undefined;
  };
  Module.workshopPainted = () => requestAnimationFrame(() => requestAnimationFrame(() => dispatch('/tmp/workshop-capture')));
  Module.workshopFrame = (ptr, w, h, stride) => {
    if (!operation) return;
    const id = operation;
    const pixels = new Uint8ClampedArray(w*h*4);
    for (let y = 0; y < h; y++) pixels.set(HEAPU8.subarray(ptr+y*stride, ptr+y*stride+w*4), y*w*4);
    // The SDL RGB display's fourth byte is unused on some platforms.
    for (let i = 3; i < pixels.length; i += 4) pixels[i] = 255;
    const output = document.createElement('canvas');
    output.width = w; output.height = h;
    output.getContext('2d').putImageData(new ImageData(pixels,w,h),0,0);
    output.toBlob(async blob => {
      try {
        if (!blob) throw new Error('Editor screenshot failed');
        const bytes = await blob.arrayBuffer();
        connection.postMessage({type:'operation-frame', id, bytes}, [bytes]);
        operation = undefined;
      } catch (error) { Module.workshopFailed(error.message); }
    }, 'image/png');
  };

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
        else if (data.action === 'paint') {
          const points = data.pixels;
          if (!Array.isArray(points) || !points.length || points.length > 4096) throw new Error('Invalid pixel batch');
          const integer = (n, low, high) => Number.isInteger(n) && n >= low && n <= high;
          const frame = data.frame ?? -1, layer = data.layer ?? -1;
          if (!integer(frame,-1,65535) || !integer(layer,-1,65535)) throw new Error('Invalid frame or layer');
          const lines = points.map(({x,y,rgba}) => {
            if (!integer(x,0,65535) || !integer(y,0,65535) || !Array.isArray(rgba) || rgba.length !== 4 ||
                !rgba.every(n => integer(n,0,255))) throw new Error('Invalid RGBA pixel');
            return [x,y,(rgba[0] | rgba[1]<<8 | rgba[2]<<16 | rgba[3]<<24) >>> 0].join(' ');
          });
          FS.writeFile('/tmp/workshop-paint', [frame+' '+layer+' '+lines.length,...lines].join('\n'));
          dispatch('/tmp/workshop-paint');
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
