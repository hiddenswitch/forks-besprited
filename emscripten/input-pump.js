// SDL handles browser mouse events on this thread; the editor consumes its
// queue on a pthread. Attach in bubble phase so SDL's #canvas handler has
// already enqueued the event, pump synchronously, and drive a sub-millisecond
// MessageChannel present poll so the worker's rendered cursor blits to WebGL
// inside the same frame (~0.4ms) without waiting for Emscripten's rAF mailbox.
if (typeof window !== 'undefined') {
  let lastMouseX = -1;
  let lastMouseY = -1;
  let presentScheduled = false;
  let pollRemaining = 0;
  const presentChannel = new MessageChannel();

  presentChannel.port1.onmessage = () => {
    presentScheduled = false;
    const presented = Module._presentPendingDisplay ? Module._presentPendingDisplay() : 0;
    if (!presented && pollRemaining > 0) {
      pollRemaining--;
      presentScheduled = true;
      presentChannel.port2.postMessage(0);
    } else {
      pollRemaining = 0;
    }
  };

  const requestFastPresent = (hops) => {
    if (hops > pollRemaining) pollRemaining = hops;
    if (!presentScheduled) {
      presentScheduled = true;
      presentChannel.port2.postMessage(0);
    }
  };

  Module._scheduleImmediatePresent = () => {
    requestFastPresent(1);
  };

  const pumpNow = () => {
    if (Module._pumpBrowserInput) Module._pumpBrowserInput();
    requestFastPresent(6);
  };

  window.addEventListener('pointerrawupdate', e => {
    if (e.pointerType !== 'mouse' || e.buttons !== 0) return;
    if (e.clientX === lastMouseX && e.clientY === lastMouseY) return;
    lastMouseX = e.clientX;
    lastMouseY = e.clientY;
    const canvas = Module.canvas;
    if (canvas && canvas.sdlEventHandlerPointerGeneric) {
      canvas.sdlEventHandlerPointerGeneric({
        pointerType: 'mouse',
        pointerId: e.pointerId || 1,
        button: -1,
        buttons: 0,
        type: 'pointermove',
        movementX: e.movementX || 0,
        movementY: e.movementY || 0,
        clientX: e.clientX,
        clientY: e.clientY,
      });
      pumpNow();
    }
  }, {capture: false, passive: true});

  window.addEventListener('pointermove', e => {
    if (e.pointerType === 'mouse') {
      lastMouseX = e.clientX;
      lastMouseY = e.clientY;
    }
    pumpNow();
  }, {capture: false, passive: true});

  window.addEventListener('wheel', e => {
    const canvas = Module.canvas;
    if (canvas && (e.clientX !== lastMouseX || e.clientY !== lastMouseY)) {
      lastMouseX = e.clientX;
      lastMouseY = e.clientY;
      canvas.dispatchEvent(new PointerEvent('pointermove', {
        pointerType: 'mouse',
        pointerId: 1,
        isPrimary: true,
        button: -1,
        buttons: e.buttons || 0,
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
    pumpNow();
  }, {capture: false, passive: true});

  for (const event of ['mousedown', 'mousemove', 'mouseup', 'pointerdown',
                       'pointerup', 'pointercancel', 'keydown', 'keyup', 'readFile']) {
    window.addEventListener(event, pumpNow, {capture: false, passive: true});
  }
}
