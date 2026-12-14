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

  function handleHostMessage({ data }) {
    if (!data || typeof data !== 'object') return;
    if (data.type === 'open' && ready && !opened && data.bytes instanceof ArrayBuffer) {
      try { copyOnly = needsConvertedCopy(data.bytes); }
      catch (error) { connection.postMessage({type: 'open-failed', message: error.message}); return; }
      if (copyOnly) connection.postMessage({type: 'conversion-required'});
      FS.writeFile(file, new Uint8Array(data.bytes));
      opened = true;
      Module.canvas.dispatchEvent(new CustomEvent('readFile', { detail: { path: file } }));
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
