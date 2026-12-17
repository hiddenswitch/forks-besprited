// SDL handles browser mouse events on this thread; the editor consumes its
// queue on a pthread. Attach in bubble phase so SDL's #canvas handler has
// already enqueued the event, update the 120 Hz HiDPI compositor cursor overlay
// synchronously on the main thread (zero worker wait), pump input immediately,
// and drive a deadline-bounded MessageChannel present poller so rendered frames
// blit to WebGL at 120+ Hz without waiting for 60 Hz requestAnimationFrame.
if (typeof window !== 'undefined') {
  // On touch WebKit even a tiny WebGL present can delay the next input
  // by a frame. Publish dirty RGBA rectangles directly on the SDL canvas.
  Module._initTouchCanvas = () => {
    if (navigator.vendor !== 'Apple Computer, Inc.' || !navigator.maxTouchPoints) return false;
    const ctx = Module.canvas.getContext('2d', {alpha: false});
    if (!ctx) return false;
    const tiles = new Map();
    let scratch;
    Module._putTouchPixels = (ptr, pitch, x, y, w, h, scale) => {
      // ImageData cannot wrap the shared WASM heap. Keep at most 1 MiB
      // of small reusable tiles plus the most recent large update.
      const key = w * h > 16384 ? 'large' : w + ':' + h;
      let image = tiles.get(key);
      if (!image || image.width !== w || image.height !== h) {
        image = ctx.createImageData(w, h);
        if (key === 'large' || tiles.size < 16) tiles.set(key, image);
      }
      const start = ptr + y * pitch + x * 4;
      const stride = w * 4;
      if (stride === pitch) {
        image.data.set(HEAPU8.subarray(start, start + stride * h));
      } else {
        for (let row = 0, pos = start; row < h; ++row, pos += pitch)
          image.data.set(HEAPU8.subarray(pos, pos + stride), row * stride);
      }
      if (scale === 1) {
        ctx.putImageData(image, x, y);
      } else {
        // putImageData ignores transforms. Scale through an offscreen
        // tile so input coordinates still use the full backing size.
        if (!scratch) scratch = document.createElement('canvas');
        if (scratch.width < w) scratch.width = w;
        if (scratch.height < h) scratch.height = h;
        scratch.getContext('2d', {alpha: false}).putImageData(image, 0, 0);
        ctx.imageSmoothingEnabled = false;
        ctx.drawImage(scratch, 0, 0, w, h, x * scale, y * scale, w * scale, h * scale);
      }
    };
    return true;
  };

  let lastMouseX = -1;
  let lastMouseY = -1;
  let pointerInside = false;
  let presentScheduled = false;
  let pendingHops = 0;
  let chaseTimerId = 0;
  let chaseDeadlineMs = 0;
  const presentChannel = new MessageChannel();

  // Prevent native browser context menu from stealing pointer grab on right-click
  // (especially on Linux/macOS where contextmenu fires on right-button mousedown).
  window.addEventListener('contextmenu', e => {
    e.preventDefault();
  }, { capture: true });

  // Main-thread 120 Hz HiDPI canvas cursor overlay state (updated by C++ Editor/BrushPreview/UISystem).
  const cursorCfg = {
    mode: 0, // 0 = UI/native cursor, 1 = brush crosshair, 2 = selection crosshair, 3 = custom HiDPI bitmap cursor
    uiScale: 2,
    displayScale: 1,
    clipX: 0,
    clipY: 0,
    clipW: 0,
    clipH: 0,
    showSubpixelDot: 0,
    nativeCssCursor: 'default',
    bitmapGen: 0,
    bitmapW: 0,
    bitmapH: 0,
    bitmapFocusX: 0,
    bitmapFocusY: 0,
  };

  let overlayEl = null;
  let overlayCanvas = null;
  let overlayCtx = null;
  let renderedSpriteKey = '';
  let spriteHalfPx = 0;
  let overlayVisible = false;
  let bitmapCanvas = null;
  let bitmapCtx = null;

  function ensureOverlayElement() {
    if (overlayEl && overlayCanvas && overlayCtx) return overlayEl;
    if (typeof document === 'undefined' || !document.body) return null;
    overlayEl = document.getElementById('cursor-overlay');
    if (!overlayEl) {
      overlayEl = document.createElement('div');
      overlayEl.id = 'cursor-overlay';
      overlayEl.setAttribute('aria-hidden', 'true');
      overlayEl.style.cssText =
        'position:fixed;left:0;top:0;pointer-events:none;z-index:20;display:none;will-change:transform;image-rendering:pixelated';
      document.body.appendChild(overlayEl);
    }
    if (!overlayCanvas) {
      overlayCanvas = document.createElement('canvas');
      overlayCanvas.style.cssText =
        'width:100%;height:100%;display:block;pointer-events:none;image-rendering:-moz-crisp-edges;image-rendering:crisp-edges;image-rendering:pixelated';
      // Attach inside a closed ShadowRoot so Playwright/DOM queries for `canvas` continue to resolve uniquely to #canvas.
      if (typeof overlayEl.attachShadow === 'function') {
        const shadow = overlayEl.attachShadow({ mode: 'closed' });
        shadow.appendChild(overlayCanvas);
      } else {
        overlayEl.appendChild(overlayCanvas);
      }
      Object.defineProperty(overlayEl, 'width', {
        configurable: true,
        get: () => (overlayCanvas ? overlayCanvas.width : 0),
      });
      Object.defineProperty(overlayEl, 'height', {
        configurable: true,
        get: () => (overlayCanvas ? overlayCanvas.height : 0),
      });
    }
    overlayCtx = overlayCanvas.getContext('2d');
    return overlayEl;
  }

  function setOverlayBitmapSize(w, h, sx, sy) {
    if (!overlayEl || !overlayCanvas) return;
    overlayCanvas.width = w;
    overlayCanvas.height = h;
    const cssW = (w / (sx || 1)) + 'px';
    const cssH = (h / (sy || 1)) + 'px';
    overlayEl.style.width = cssW;
    overlayEl.style.height = cssH;
  }

  function rebuildCursorSprite(mode, uiScale, showDot, sx, sy) {
    const el = ensureOverlayElement();
    if (!el || !overlayCtx) return;
    const s = Math.max(1, uiScale | 0);
    const key = `${mode}:${s}:${showDot}:${sx.toFixed(3)}:${sy.toFixed(3)}`;
    if (key === renderedSpriteKey) return;
    renderedSpriteKey = key;

    // Odd pixel dimension so exact hotspot pixel sits dead-center at (half, half) with 0.0px offset.
    const armOuter = (mode === 2 ? 4 : 3) * s + 1;
    const armInner = Math.max(2, Math.round(1.5 * s));
    const half = armOuter + 2;
    const dim = half * 2 + 1;
    spriteHalfPx = half;

    setOverlayBitmapSize(dim, dim, sx, sy);

    overlayCtx.clearRect(0, 0, dim, dim);
    const spineHalf = s >= 4 ? 1 : 0; // 1px at 1x, 3px symmetric [-1,0,+1] at 4x..6x HiDPI

    // High-contrast dark halo so crosshair is clearly visible over both white paper and dark outlines
    overlayCtx.fillStyle = 'rgba(0, 0, 0, 0.88)';
    const drawArms = (pad) => {
      const thick = (spineHalf + pad) * 2 + 1;
      const len = armOuter - armInner + 1 + pad * 2;
      // Top & bottom arms
      overlayCtx.fillRect(half - spineHalf - pad, half - armOuter - pad, thick, len);
      overlayCtx.fillRect(half - spineHalf - pad, half + armInner - pad, thick, len);
      // Left & right arms
      overlayCtx.fillRect(half - armOuter - pad, half - spineHalf - pad, len, thick);
      overlayCtx.fillRect(half + armInner - pad, half - spineHalf - pad, len, thick);
      if (showDot) {
        const dotR = (s >= 4 ? 1 : 0) + pad;
        overlayCtx.fillRect(half - dotR, half - dotR, dotR * 2 + 1, dotR * 2 + 1);
      }
    };
    drawArms(1);
    overlayCtx.fillStyle = 'rgba(255, 255, 255, 0.98)';
    drawArms(0);
  }

  function syncCursorOverlayPosition(clientX, clientY) {
    const canvas = Module.canvas;
    const el = ensureOverlayElement();
    if (!canvas || !el || clientX < 0 || clientY < 0 || !pointerInside) {
      if (overlayVisible && el) {
        el.style.display = 'none';
        overlayVisible = false;
      }
      return;
    }

    const r = canvas.getBoundingClientRect();
    if (!r.width || !r.height) return;
    const physPerCssX = (canvas.width || r.width) / r.width;
    const physPerCssY = (canvas.height || r.height) / r.height;
    const dispScale = Math.max(1, cursorCfg.displayScale | 0);
    const localCssX = clientX - r.left;
    const localCssY = clientY - r.top;
    const surfX = Math.floor((localCssX * physPerCssX) / dispScale);
    const surfY = Math.floor((localCssY * physPerCssY) / dispScale);

    const isCustomBitmap = cursorCfg.mode === 3 && bitmapCanvas && cursorCfg.bitmapW > 0 && cursorCfg.bitmapH > 0;
    const insideEditorClip =
      isCustomBitmap
        ? (surfX >= 0 && surfY >= 0 && localCssX < r.width && localCssY < r.height)
        : (cursorCfg.mode > 0 &&
           cursorCfg.clipW > 0 &&
           cursorCfg.clipH > 0 &&
           surfX >= cursorCfg.clipX &&
           surfX < cursorCfg.clipX + cursorCfg.clipW &&
           surfY >= cursorCfg.clipY &&
           surfY < cursorCfg.clipY + cursorCfg.clipH);

    if (!insideEditorClip) {
      if (overlayVisible) {
        el.style.display = 'none';
        overlayVisible = false;
      }
      if (canvas.style.cursor !== cursorCfg.nativeCssCursor) {
        canvas.style.cursor = cursorCfg.nativeCssCursor;
      }
      return;
    }

    const surfPerCssX = physPerCssX / dispScale;
    const surfPerCssY = physPerCssY / dispScale;
    let focusX = 0;
    let focusY = 0;
    if (isCustomBitmap) {
      const key = `bmp:${cursorCfg.bitmapGen}:${surfPerCssX.toFixed(3)}:${surfPerCssY.toFixed(3)}`;
      if (key !== renderedSpriteKey && overlayCtx) {
        renderedSpriteKey = key;
        setOverlayBitmapSize(cursorCfg.bitmapW, cursorCfg.bitmapH, surfPerCssX, surfPerCssY);
        overlayCtx.clearRect(0, 0, cursorCfg.bitmapW, cursorCfg.bitmapH);
        overlayCtx.drawImage(bitmapCanvas, 0, 0);
      }
      focusX = cursorCfg.bitmapFocusX;
      focusY = cursorCfg.bitmapFocusY;
    } else {
      rebuildCursorSprite(cursorCfg.mode, cursorCfg.uiScale, cursorCfg.showSubpixelDot, surfPerCssX, surfPerCssY);
      focusX = spriteHalfPx;
      focusY = spriteHalfPx;
    }

    // Place exact hotspot pixel (focusX, focusY) onto surface coordinate (surfX, surfY)
    const tx = r.left + (surfX - focusX) / surfPerCssX;
    const ty = r.top + (surfY - focusY) / surfPerCssY;
    el.style.transform = `translate3d(${tx.toFixed(3)}px, ${ty.toFixed(3)}px, 0)`;
    if (!overlayVisible) {
      el.style.display = 'block';
      overlayVisible = true;
    }
    if (canvas.style.cursor !== 'none') {
      canvas.style.cursor = 'none';
    }
    if (typeof window.__recordCursorOverlayCommit === 'function') {
      window.__recordCursorOverlayCommit(surfX * dispScale, surfY * dispScale);
    }
  }

  Module._hasMainThreadCursorOverlay = true;

  Module._setNativeCssCursor = (cssStr) => {
    cursorCfg.nativeCssCursor = cssStr || 'default';
    syncCursorOverlayPosition(lastMouseX, lastMouseY);
  };

  Module._updateCanvasCursorState = (mode, uiScale, displayScale, clipX, clipY, clipW, clipH, showDot) => {
    const nextMode = mode | 0;
    if (nextMode === 0 && cursorCfg.mode === 3) {
      return;
    }
    cursorCfg.mode = nextMode;
    cursorCfg.uiScale = Math.max(1, uiScale | 0);
    cursorCfg.displayScale = Math.max(1, displayScale | 0);
    cursorCfg.clipX = clipX | 0;
    cursorCfg.clipY = clipY | 0;
    cursorCfg.clipW = clipW | 0;
    cursorCfg.clipH = clipH | 0;
    cursorCfg.showSubpixelDot = showDot ? 1 : 0;
    syncCursorOverlayPosition(lastMouseX, lastMouseY);
  };

  Module._setCustomBitmapCursor = (gen, rgbaPtr, w, h, focusX, focusY, displayScale) => {
    const width = w | 0;
    const height = h | 0;
    if (width <= 0 || height <= 0 || !rgbaPtr || typeof HEAPU8 === 'undefined') return;
    if (!bitmapCanvas) {
      bitmapCanvas = document.createElement('canvas');
      bitmapCtx = bitmapCanvas.getContext('2d');
    }
    if (!bitmapCtx) return;
    bitmapCanvas.width = width;
    bitmapCanvas.height = height;
    const byteLen = width * height * 4;
    const copy = new Uint8ClampedArray(byteLen);
    const heap = (typeof wasmMemory !== 'undefined' && wasmMemory && wasmMemory.buffer)
      ? new Uint8Array(wasmMemory.buffer)
      : HEAPU8;
    copy.set(heap.subarray(rgbaPtr, rgbaPtr + byteLen));
    bitmapCtx.putImageData(new ImageData(copy, width, height), 0, 0);
    cursorCfg.mode = 3;
    cursorCfg.bitmapGen = gen | 0;
    cursorCfg.bitmapW = width;
    cursorCfg.bitmapH = height;
    cursorCfg.bitmapFocusX = focusX | 0;
    cursorCfg.bitmapFocusY = focusY | 0;
    cursorCfg.displayScale = Math.max(1, displayScale | 0);
    syncCursorOverlayPosition(lastMouseX, lastMouseY);
  };

  Module._clearCustomBitmapCursor = () => {
    if (cursorCfg.mode === 3) {
      cursorCfg.mode = 0;
      syncCursorOverlayPosition(lastMouseX, lastMouseY);
    }
  };

  const recentEvents = (window.__bespritedRecentEvents = window.__bespritedRecentEvents || []);
  const recordInputEvent = (kind, detail) => {
    recentEvents.push({
      t: Math.round(performance.now() * 100) / 100,
      kind,
      ...(detail || {}),
    });
    if (recentEvents.length > 96) recentEvents.splice(0, recentEvents.length - 96);
  };
  Module._recordBespritedEvent = recordInputEvent;

  let wasmMainBusy = false;
  const safePresentPending = () => {
    if (wasmMainBusy || !Module._presentPendingDisplay) return 0;
    wasmMainBusy = true;
    try {
      return Module._presentPendingDisplay() | 0;
    } finally {
      wasmMainBusy = false;
    }
  };

  const safePumpInput = () => {
    if (wasmMainBusy || !Module._pumpBrowserInput) return false;
    wasmMainBusy = true;
    try {
      Module._pumpBrowserInput();
      return true;
    } finally {
      wasmMainBusy = false;
    }
  };

  const scheduleChaseTimer = (windowMs) => {
    const target = performance.now() + windowMs;
    if (target > chaseDeadlineMs) chaseDeadlineMs = target;
    if (!chaseTimerId) {
      chaseTimerId = setTimeout(function chaseTick() {
        chaseTimerId = 0;
        safePresentPending();
        if (performance.now() < chaseDeadlineMs) {
          chaseTimerId = setTimeout(chaseTick, 2);
        }
      }, 1);
    }
  };

  presentChannel.port1.onmessage = () => {
    presentScheduled = false;
    const presented = safePresentPending();
    if (!presented && pendingHops > 0) {
      pendingHops--;
      presentScheduled = true;
      presentChannel.port2.postMessage(0);
    } else {
      pendingHops = 0;
      if (!presented) {
        scheduleChaseTimer(80);
      }
    }
  };

  const requestFastPresent = (hops) => {
    if (hops > pendingHops) pendingHops = hops;
    if (!presentScheduled) {
      presentScheduled = true;
      presentChannel.port2.postMessage(0);
    }
  };

  Module._scheduleImmediatePresent = () => {
    // CRITICAL: Never invoke WASM exports synchronously here! MAIN_THREAD_ASYNC_EM_ASM
    // callbacks can execute inside emscripten_futex_wait -> emscripten_main_thread_process_queued_calls()
    // while ChromeMain already holds a non-recursive mutex (such as m_presentMutex).
    // Schedule via MessageChannel so presentation always runs on a clean top-level macrotask turn.
    requestFastPresent(3);
    Module._postPendingEdit?.();
  };

  const pumpNow = () => {
    if (!safePumpInput()) {
      requestFastPresent(4);
      return;
    }
    requestFastPresent(4);
    scheduleChaseTimer(80);
  };

  Module._pumpDirectInput = pumpNow;

  const capturedPointers = new Set();
  let lastDragSample;
  const bindCanvasPointerCapture = () => {
    const canvas = Module.canvas;
    if (!canvas || canvas._bespritedCaptureBound) return;
    canvas._bespritedCaptureBound = true;
    canvas.addEventListener('pointerdown', e => {
      if (e.pointerType === 'mouse') lastDragSample = undefined;
      recordInputEvent('pointerdown', {
        x: Math.round(e.clientX),
        y: Math.round(e.clientY),
        button: e.button,
        buttons: e.buttons,
        ctrl: e.ctrlKey,
        shift: e.shiftKey,
        alt: e.altKey,
      });
      if (e.target === canvas && typeof canvas.setPointerCapture === 'function') {
        try {
          canvas.setPointerCapture(e.pointerId);
          capturedPointers.add(e.pointerId);
        } catch {}
      }
    }, {capture: true, passive: true});

    const releaseCaptureForEvent = (e, kind) => {
      if (e.pointerType === 'mouse') lastDragSample = undefined;
      recordInputEvent(kind, {
        x: Math.round(e.clientX),
        y: Math.round(e.clientY),
        button: e.button,
        buttons: e.buttons,
      });
      if (capturedPointers.has(e.pointerId)) {
        capturedPointers.delete(e.pointerId);
        try {
          if (canvas.hasPointerCapture?.(e.pointerId)) {
            canvas.releasePointerCapture(e.pointerId);
          }
        } catch {}
      }
    };
    canvas.addEventListener('pointerup', e => releaseCaptureForEvent(e, 'pointerup'), {capture: true, passive: true});
    canvas.addEventListener('pointercancel', e => releaseCaptureForEvent(e, 'pointercancel'), {capture: true, passive: true});
    canvas.addEventListener('lostpointercapture', e => {
      if (e.pointerType === 'mouse') lastDragSample = undefined;
      capturedPointers.delete(e.pointerId);
      recordInputEvent('lostpointercapture', { pointerId: e.pointerId, buttons: e.buttons });
    }, {capture: true, passive: true});
  };

  const handleWindowFocusLoss = (reason) => {
    recordInputEvent('focus-lost', { reason });
    const canvas = Module.canvas;
    if (canvas && capturedPointers.size > 0) {
      for (const pid of Array.from(capturedPointers)) {
        capturedPointers.delete(pid);
        try {
          if (canvas.hasPointerCapture?.(pid)) canvas.releasePointerCapture(pid);
        } catch {}
      }
    }
    if (!wasmMainBusy && Module._notifyBrowserFocusLost) {
      wasmMainBusy = true;
      try {
        Module._notifyBrowserFocusLost();
      } finally {
        wasmMainBusy = false;
      }
    } else if (Module._notifyBrowserFocusLost) {
      setTimeout(() => {
        if (!wasmMainBusy && Module._notifyBrowserFocusLost) {
          wasmMainBusy = true;
          try {
            Module._notifyBrowserFocusLost();
          } finally {
            wasmMainBusy = false;
          }
        }
        pumpNow();
      }, 0);
      return;
    }
    pumpNow();
  };

  window.addEventListener('blur', () => handleWindowFocusLoss('window-blur'), {capture: false, passive: true});
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) handleWindowFocusLoss('document-hidden');
  }, {capture: false, passive: true});

  // A compositor-paced pointermove can arrive a refresh after the same
  // raw sample. Deliver captured primary mouse drags to SDL once, in order.
  if ('onpointerrawupdate' in window) {
    const feedDrag = e => {
      const canvas = Module.canvas;
      if (!e.isTrusted || e.pointerType !== 'mouse' || e.buttons !== 1 ||
          !capturedPointers.has(e.pointerId) || e.target !== canvas || !canvas?.sdlEventHandlerPointerGeneric)
        return;
      // SDL's canvas handler would replay the coalesced samples again.
      e.stopPropagation();
      Module._onPointerEvent?.(0, 0);
      const samples = e.getCoalescedEvents?.();
      let moved = false;
      for (const sample of samples?.length ? samples : [e]) {
        if (lastDragSample && (sample.timeStamp < lastDragSample.timeStamp ||
            (sample.timeStamp === lastDragSample.timeStamp && sample.clientX === lastDragSample.clientX &&
             sample.clientY === lastDragSample.clientY))) continue;
        lastDragSample = {timeStamp: sample.timeStamp, clientX: sample.clientX, clientY: sample.clientY};
        moved = true;
        canvas.sdlEventHandlerPointerGeneric({
          pointerType: 'mouse', pointerId: e.pointerId, button: -1, buttons: 1, type: 'pointermove',
          movementX: sample.movementX, movementY: sample.movementY,
          clientX: sample.clientX, clientY: sample.clientY,
        });
      }
      if (!moved) return;
      pointerInside = true;
      lastMouseX = lastDragSample.clientX;
      lastMouseY = lastDragSample.clientY;
      syncCursorOverlayPosition(lastMouseX, lastMouseY);
      pumpNow();
    };
    for (const type of ['pointerrawupdate', 'pointermove'])
      window.addEventListener(type, feedDrag, {capture: true, passive: true});
  }

  window.addEventListener('pointerrawupdate', e => {
    bindCanvasPointerCapture();
    if (e.pointerType !== 'mouse') return;
    pointerInside = true;
    if (e.clientX === lastMouseX && e.clientY === lastMouseY && e.buttons === 0) return;
    lastMouseX = e.clientX;
    lastMouseY = e.clientY;
    syncCursorOverlayPosition(e.clientX, e.clientY);
    if (e.buttons !== 0) return;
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
    bindCanvasPointerCapture();
    if (e.pointerType === 'mouse') {
      pointerInside = true;
      lastMouseX = e.clientX;
      lastMouseY = e.clientY;
      syncCursorOverlayPosition(e.clientX, e.clientY);
      const canvas = Module.canvas;
      // Forward outside-canvas drag moves when DOM pointer capture wasn't active (e.g. synthetic events)
      // so near/outside-edge strokes preserve exact negative or >width/height canvas coordinates.
      if (e.buttons !== 0 && canvas && e.target !== canvas && canvas.sdlEventHandlerPointerGeneric) {
        canvas.sdlEventHandlerPointerGeneric({
          pointerType: 'mouse',
          pointerId: e.pointerId || 1,
          button: -1,
          buttons: e.buttons,
          type: 'pointermove',
          movementX: e.movementX || 0,
          movementY: e.movementY || 0,
          clientX: e.clientX,
          clientY: e.clientY,
        });
      }
    }
    pumpNow();
  }, {capture: false, passive: true});

  window.addEventListener('pointerleave', () => {
    pointerInside = false;
    syncCursorOverlayPosition(-1, -1);
  }, {capture: false, passive: true});

  window.addEventListener('wheel', e => {
    bindCanvasPointerCapture();
    recordInputEvent('wheel', {
      x: Math.round(e.clientX),
      y: Math.round(e.clientY),
      dy: Math.round(e.deltaY * 10) / 10,
      ctrl: e.ctrlKey,
    });
    const canvas = Module.canvas;
    if (canvas && (e.clientX !== lastMouseX || e.clientY !== lastMouseY)) {
      pointerInside = true;
      lastMouseX = e.clientX;
      lastMouseY = e.clientY;
      syncCursorOverlayPosition(e.clientX, e.clientY);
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

  window.addEventListener('keydown', e => {
    recordInputEvent('keydown', { key: e.key, code: e.code, ctrl: e.ctrlKey, shift: e.shiftKey, alt: e.altKey });
  }, {capture: true, passive: true});

  window.addEventListener('keyup', e => {
    recordInputEvent('keyup', { key: e.key, code: e.code, ctrl: e.ctrlKey, shift: e.shiftKey, alt: e.altKey });
  }, {capture: true, passive: true});

  for (const event of ['mousedown', 'mousemove', 'mouseup', 'pointerdown',
                       'pointerup', 'pointercancel', 'keydown', 'keyup', 'readFile']) {
    window.addEventListener(event, () => {
      bindCanvasPointerCapture();
      pumpNow();
    }, {capture: false, passive: true});
  }
}
