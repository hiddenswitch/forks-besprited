// SDL handles browser mouse events on this thread; the editor consumes its
// queue on a pthread. Wake it after the browser finishes dispatching input,
// while leaving uploads and presentation synchronized to the display.
if (typeof window !== 'undefined') {
  const channel = new MessageChannel();
  let pending = false;
  channel.port1.onmessage = () => {
    pending = false;
    if (Module._pumpBrowserInput) Module._pumpBrowserInput();
  };
  for (const event of ['mousedown', 'mousemove', 'mouseup', 'pointerdown', 'pointermove',
                       'pointerup', 'pointercancel', 'wheel', 'keydown', 'keyup']) {
    window.addEventListener(event, () => {
      if (!pending) {
        pending = true;
        channel.port2.postMessage(0);
      }
    }, {capture: true, passive: true});
  }
}
