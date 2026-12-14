// SDL handles browser mouse events on this thread; the editor consumes its
// queue on a pthread. Wake it after the browser finishes dispatching input,
// while leaving uploads and presentation synchronized to the display.
if (typeof window !== 'undefined') {
  const channel = new MessageChannel();
  let pending = false;
  let lastMouseX = -1;
  let lastMouseY = -1;
  channel.port1.onmessage = () => {
    pending = false;
    if (Module._pumpBrowserInput) Module._pumpBrowserInput();
  };
  const wake = () => {
    if (!pending) {
      pending = true;
      channel.port2.postMessage(0);
    }
  };
  window.addEventListener('mousemove', e => {
    lastMouseX = e.clientX;
    lastMouseY = e.clientY;
    wake();
  }, {capture: true, passive: true});
  window.addEventListener('wheel', e => {
    const canvas = Module.canvas;
    if (canvas && (e.clientX !== lastMouseX || e.clientY !== lastMouseY)) {
      lastMouseX = e.clientX;
      lastMouseY = e.clientY;
      canvas.dispatchEvent(new MouseEvent('mousemove', {
        clientX: e.clientX,
        clientY: e.clientY,
        ctrlKey: e.ctrlKey,
        shiftKey: e.shiftKey,
        altKey: e.altKey,
        metaKey: e.metaKey,
        bubbles: true,
        view: window,
      }));
    }
    wake();
  }, {capture: true, passive: true});
  for (const event of ['mousedown', 'mouseup', 'pointerdown', 'pointermove',
                       'pointerup', 'pointercancel', 'keydown', 'keyup']) {
    window.addEventListener(event, wake, {capture: true, passive: true});
  }
}
