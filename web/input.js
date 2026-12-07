const modifierBits = {
  ShiftLeft: 1,
  ShiftRight: 1,
  ControlLeft: 2,
  ControlRight: 2,
  AltLeft: 4,
  AltRight: 4,
  MetaLeft: 8,
  MetaRight: 8,
};
const buttonBits = [1, 4, 2];
const clamp = (n) => Math.max(0, Math.min(1, n));
const BIN_MOUSE_MOVE = 0x01;
const BIN_MOUSE_DOWN = 0x02;
const BIN_MOUSE_UP = 0x03;
const BIN_WHEEL = 0x04;
const BIN_KEY_DOWN = 0x05;
const BIN_KEY_UP = 0x06;
const textEncoder = new TextEncoder();
const toU16 = (n) => Math.round(clamp(n) * 65535);

export function inputSender(channel, mouseChannel) {
  // Coalesce continuous pointer moves (hover & drag) and wheels under backpressure.
  // Keep discrete clicks, drags start/end, and keys strictly ordered.
  // High-frequency input events use compact little-endian binary frames (0x01..0x06);
  // low-frequency control messages remain JSON strings (starting with 0x7B '{').
  let pendingMove = null;
  let pendingWheel = null;
  let pointerSeq = 0;
  const moveBuf = new ArrayBuffer(10);
  const moveView = new DataView(moveBuf);
  const buttonBuf = new ArrayBuffer(11);
  const buttonView = new DataView(buttonBuf);
  const wheelBuf = new ArrayBuffer(15);
  const wheelView = new DataView(wheelBuf);
  const keyBuf = new ArrayBuffer(260);
  const keyBytes = new Uint8Array(keyBuf);
  const moveChannel = (event) => (!event.buttons && mouseChannel?.readyState === 'open' ? mouseChannel : channel);
  const nextPointerSeq = () => {
    pointerSeq = (pointerSeq + 1) >>> 0;
    if (pointerSeq === 0) pointerSeq = 1;
    return pointerSeq;
  };
  function sendMove(target, event) {
    moveView.setUint8(0, BIN_MOUSE_MOVE);
    moveView.setUint8(1, (event.modifiers || 0) & 0xff);
    moveView.setUint16(2, toU16(event.x), true);
    moveView.setUint16(4, toU16(event.y), true);
    moveView.setUint32(6, nextPointerSeq(), true);
    target.send(moveBuf);
  }
  function sendButton(event) {
    buttonView.setUint8(0, event.action === 'down' ? BIN_MOUSE_DOWN : BIN_MOUSE_UP);
    buttonView.setUint8(1, (event.modifiers || 0) & 0xff);
    buttonView.setUint8(2, (event.button || 0) & 0xff);
    buttonView.setUint16(3, toU16(event.x), true);
    buttonView.setUint16(5, toU16(event.y), true);
    buttonView.setUint32(7, nextPointerSeq(), true);
    channel.send(buttonBuf);
  }
  function sendWheel(event) {
    const hasCoords = Number.isFinite(event.x) && Number.isFinite(event.y);
    const flags = (event.pixel === false ? 0 : 1) | (hasCoords ? 2 : 0);
    wheelView.setUint8(0, BIN_WHEEL);
    wheelView.setUint8(1, (event.modifiers || 0) & 0xff);
    wheelView.setUint8(2, flags);
    wheelView.setUint16(3, hasCoords ? toU16(event.x) : 0, true);
    wheelView.setUint16(5, hasCoords ? toU16(event.y) : 0, true);
    wheelView.setFloat32(7, event.dx || 0, true);
    wheelView.setFloat32(11, event.dy || 0, true);
    channel.send(wheelBuf);
  }
  function sendKey(event) {
    const { written } = textEncoder.encodeInto(event.code, keyBytes.subarray(4, 259));
    if (written === 0) return;
    keyBytes[0] = event.action === 'down' ? BIN_KEY_DOWN : BIN_KEY_UP;
    keyBytes[1] = (event.modifiers || 0) & 0xff;
    keyBytes[2] = event.repeat ? 1 : 0;
    keyBytes[3] = written;
    channel.send(keyBytes.subarray(0, 4 + written));
  }
  channel.bufferedAmountLowThreshold = 1024;
  if (mouseChannel) mouseChannel.bufferedAmountLowThreshold = 1024;
  function flushMove() {
    if (!pendingMove) return;
    const target = moveChannel(pendingMove);
    if (target.readyState !== 'open') return;
    sendMove(target, pendingMove);
    pendingMove = null;
  }
  function flushWheel() {
    if (!pendingWheel || channel.readyState !== 'open') return;
    sendWheel(pendingWheel);
    pendingWheel = null;
  }
  function flushContinuous() {
    flushMove();
    flushWheel();
  }
  channel.onbufferedamountlow = () => {
    if (channel.readyState === 'open' && channel.bufferedAmount < 4096) flushContinuous();
  };
  if (mouseChannel) {
    mouseChannel.onbufferedamountlow = () => {
      if (mouseChannel.readyState === 'open' && mouseChannel.bufferedAmount < 4096) flushMove();
    };
  }
  return (event) => {
    if (event.type === 'pointer' && event.action === 'move') {
      const target = moveChannel(event);
      if (target.readyState !== 'open') return false;
      if (pendingWheel) flushWheel();
      if (pendingMove && (pendingMove.buttons !== event.buttons || pendingMove.modifiers !== event.modifiers)) {
        flushMove();
      }
      pendingMove = event;
      if (target.bufferedAmount < 4096) flushMove();
      return true;
    }
    if (channel.readyState !== 'open') return false;
    if (event.type === 'wheel') {
      if (pendingMove) flushMove();
      if (
        pendingWheel &&
        pendingWheel.modifiers === event.modifiers &&
        (pendingWheel.pixel !== false) === (event.pixel !== false)
      ) {
        pendingWheel = { ...event, dx: pendingWheel.dx + event.dx, dy: pendingWheel.dy + event.dy };
      } else {
        flushWheel();
        pendingWheel = event;
      }
      if (channel.bufferedAmount < 4096) flushWheel();
    } else if (event.type === 'pointer' && (event.action === 'down' || event.action === 'up')) {
      flushContinuous();
      sendButton(event);
    } else if (
      event.type === 'key' &&
      (event.action === 'down' || event.action === 'up') &&
      typeof event.code === 'string' &&
      event.code.length > 0 &&
      event.code.length <= 255
    ) {
      flushContinuous();
      sendKey(event);
    } else {
      flushContinuous();
      channel.send(JSON.stringify(event));
    }
    return true;
  };
}

export function installInput({ stage, zoom, touchViewer, touchCursor, softKeyboard, send, mode, onBeforePaste, onRemoteClipboardAction }) {
  const transmit = send;
  let pendingInput = null;
  let inputGeneration = 0;
  let queuedMove = null;
  let pendingMove = null;
  let pendingMoveRaf = 0;
  function clearPendingMove() {
    if (pendingMoveRaf) {
      cancelAnimationFrame(pendingMoveRaf);
      pendingMoveRaf = 0;
    }
    pendingMove = null;
  }
  function flushPendingMove() {
    if (pendingMoveRaf) {
      cancelAnimationFrame(pendingMoveRaf);
      pendingMoveRaf = 0;
    }
    if (!pendingMove) return;
    const latest = pendingMove;
    pendingMove = null;
    send(latest);
  }
  function enqueue(command) {
    if (!pendingInput) {
      const result = command();
      if (!result?.then) return result;
      pendingInput = result;
    } else {
      const generation = inputGeneration;
      pendingInput = pendingInput.then(() => {
        if (generation === inputGeneration) return command();
      });
    }
    const tail = pendingInput;
    tail.finally(() => { if (pendingInput === tail) pendingInput = null; });
  }
  send = (event) => {
    if (pendingMove && !(event.type === 'pointer' && event.action === 'move')) {
      flushPendingMove();
    }
    if (pendingInput && event.type === 'pointer' && event.action === 'move') {
      if (
        queuedMove &&
        queuedMove.event.buttons === event.buttons &&
        queuedMove.event.modifiers === event.modifiers
      ) {
        queuedMove.event = event;
      } else {
        const slot = { event };
        queuedMove = slot;
        enqueue(() => {
          if (queuedMove === slot) queuedMove = null;
          transmit(slot.event);
        });
      }
      return;
    }
    queuedMove = null;
    enqueue(() => transmit(event));
  };
  function paste(command, payloadPromise) {
    const generation = inputGeneration;
    enqueue(async () => {
      const payload = payloadPromise ? await payloadPromise : undefined;
      if (generation !== inputGeneration) return;
      let proceed;
      try { proceed = await onBeforePaste(payload); } catch { proceed = false; }
      if (generation === inputGeneration && proceed !== false) command();
    });
  }
  function mimeToExt(type) {
    const sub = String(type || '').toLowerCase().split('/')[1]?.split(';')[0]?.split('+')[0] || '';
    if (sub === 'jpeg') return 'jpg';
    if (/^[a-z0-9]+$/.test(sub)) return sub;
    return 'png';
  }
  const hasHtmlMedia = (html) => /<(?:img|svg|picture|canvas|video|object)\b|data:image\//i.test(html);
  function extractClipboardData(dt) {
    if (!dt) return { kind: 'empty' };
    const rawFiles = Array.from(dt.files || []);
    if (!rawFiles.length && dt.items) {
      for (const item of dt.items) {
        if (item.kind === 'file') {
          const f = item.getAsFile();
          if (f) rawFiles.push(f);
        }
      }
    }
    if (rawFiles.length) {
      const ts = Date.now();
      const files = rawFiles.map((file, i) => {
        if (file.name && file.name.trim()) return file;
        const ext = mimeToExt(file.type);
        const suffix = rawFiles.length > 1 ? `-${i + 1}` : '';
        return new File([file], `clipboard-${ts}${suffix}.${ext}`, {
          type: file.type,
          lastModified: file.lastModified,
        });
      });
      return { kind: 'files', files };
    }
    const html = dt.getData('text/html');
    const text = dt.getData('text/plain');
    if (html && (hasHtmlMedia(html) || !text)) return { kind: 'html', html, text };
    if (text) return { kind: 'text', text };
    return { kind: 'empty' };
  }
  let pendingPaste = null;
  function clearPendingPaste() {
    if (!pendingPaste) return;
    const entry = pendingPaste;
    pendingPaste = null;
    clearTimeout(entry.timer);
    entry.resolve(undefined);
  }
  const mouseDock = document.getElementById('mouseDock');
  const statsHud = document.getElementById('statsHud');
  let dockRect = null;
  let hudRect = null;
  const invalidateDockRect = () => { dockRect = null; };
  const invalidateHudRect = () => { hudRect = null; };
  if (mouseDock) {
    window.addEventListener('resize', invalidateDockRect, { passive: true });
    window.visualViewport?.addEventListener('resize', invalidateDockRect, { passive: true });
    new MutationObserver(invalidateDockRect).observe(mouseDock, { attributes: true, attributeFilter: ['hidden'] });
  }
  if (statsHud) {
    window.addEventListener('resize', invalidateHudRect, { passive: true });
    window.visualViewport?.addEventListener('resize', invalidateHudRect, { passive: true });
    new MutationObserver(invalidateHudRect).observe(statsHud, {
      attributes: true,
      attributeFilter: ['hidden'],
      childList: true,
      subtree: true,
      characterData: true,
    });
  }
  function updateHudAvoidance(cx, cy) {
    if (!statsHud || statsHud.hidden) return;
    if (!hudRect) hudRect = statsHud.getBoundingClientRect();
    const pad = 12;
    const near =
      cx >= hudRect.left - pad &&
      cx <= hudRect.right + pad &&
      cy >= hudRect.top - pad &&
      cy <= hudRect.bottom + pad;
    statsHud.classList.toggle('cursor-near', near);
  }
  let pos = { x: 0.5, y: 0.5 };
  let buttons = 0;
  let lastClick = { button: -1, count: 0 };
  let clickPulseTimer = null;
  function renderCursor() {
    if (!touchCursor) return;
    const { frame, viewport } = zoom;
    const visible = Boolean(touchViewer && mode() !== 'direct' && frame && viewport);
    touchCursor.hidden = !visible;
    if (!visible) {
      mouseDock?.classList.remove('cursor-under');
      if (touchViewer) statsHud?.classList.remove('cursor-near');
      return;
    }
    const x = frame.left - viewport.left + pos.x * frame.width;
    const y = frame.top - viewport.top + pos.y * frame.height;
    const z = zoom.scale || 1;
    const cursorScale = 0.42 + 0.58 * Math.min(1, Math.max(0, (z - 1) / 2));
    touchCursor.style.transform =
      'translate3d(' + x.toFixed(1) + 'px,' + y.toFixed(1) + 'px,0) scale(' + cursorScale.toFixed(3) + ')';
    if (mouseDock && !mouseDock.hidden) {
      if (!dockRect) dockRect = mouseDock.getBoundingClientRect();
      const r = dockRect;
      const cx = viewport.left + x;
      const cy = viewport.top + y;
      let under = cx >= r.left && cx <= r.right && cy >= r.top && cy <= r.bottom;
      if (under) {
        // Match the arched mouse-top silhouette (76px top corner radius) instead of empty bbox corners.
        const rx = Math.min(76, r.width / 2);
        const ry = Math.min(76, r.height);
        if (cy < r.top + ry) {
          const leftCx = r.left + rx;
          const rightCx = r.right - rx;
          const archCy = r.top + ry;
          if (cx < leftCx) {
            const dx = (cx - leftCx) / rx;
            const dy = (cy - archCy) / ry;
            under = dx * dx + dy * dy <= 1;
          } else if (cx > rightCx) {
            const dx = (cx - rightCx) / rx;
            const dy = (cy - archCy) / ry;
            under = dx * dx + dy * dy <= 1;
          }
        }
      }
      mouseDock.classList.toggle('cursor-under', under);
    }
    updateHudAvoidance(viewport.left + x, viewport.top + y);
    if (buttons !== 0) {
      clearTimeout(clickPulseTimer);
      touchCursor.classList.add('pressed');
    } else if (!clickPulseTimer) {
      touchCursor.classList.remove('pressed');
    }
  }
  function pulseCursorClick() {
    if (!touchCursor || touchCursor.hidden) return;
    clearTimeout(clickPulseTimer);
    touchCursor.classList.add('pressed');
    clickPulseTimer = setTimeout(() => {
      clickPulseTimer = null;
      if (buttons === 0) touchCursor.classList.remove('pressed');
    }, 95);
  }
  if (touchViewer && 'onChange' in zoom) zoom.onChange = renderCursor;
  const held = new Set(),
    latched = new Set();
  function modifiers(event) {
    let flags =
      (event?.shiftKey ? 1 : 0) |
      (event?.ctrlKey ? 2 : 0) |
      (event?.altKey ? 4 : 0) |
      (event?.metaKey ? 8 : 0) |
      (event?.getModifierState?.('CapsLock') ? 16 : 0);
    for (const code of latched) flags |= modifierBits[code];
    return flags;
  }
  function key(action, code, flags, repeat = false) {
    send({ type: 'key', action, code, modifiers: flags, repeat });
  }
  function keyTap(code) {
    key('down', code, modifiers());
    key('up', code, modifiers());
  }
  function toggleModifier(code) {
    if (!modifierBits[code]) return;
    if (latched.has(code)) {
      latched.delete(code);
      key('up', code, modifiers());
    } else {
      latched.add(code);
      key('down', code, modifiers());
    }
  }
  function pointAt(clientX, clientY, crop = false) {
    const frame = zoom.frame;
    if (!frame) return null;
    const { viewport } = zoom;
    if (!crop && (clientX < viewport.left || clientX >= viewport.left + viewport.width ||
                  clientY < viewport.top || clientY >= viewport.top + viewport.height)) return null;
    const x = (clientX - frame.left) / frame.width,
      y = (clientY - frame.top) / frame.height;
    if (!crop && (x < 0 || x > 1 || y < 0 || y > 1)) return null;
    return { x: clamp(x), y: clamp(y) };
  }
  function pointer(action, button, flags = 0, detail = 0) {
    if (action === 'down') {
      const now = performance.now();
      const frame = zoom.frame;
      const adjacent =
        frame &&
        Math.abs(lastClick.x - pos.x) * frame.width < 5 &&
        Math.abs(lastClick.y - pos.y) * frame.height < 5;
      const count =
        detail ||
        (lastClick.button === button && now - lastClick.at < 480 && adjacent
          ? Math.min(3, lastClick.count + 1)
          : 1);
      lastClick = { ...pos, button, count, at: now };
      buttons |= buttonBits[button];
    } else if (action === 'up') {
      buttons &= ~buttonBits[button];
    }
    const event = {
      type: 'pointer',
      action,
      ...pos,
      button,
      buttons,
      clickCount: detail || lastClick.count || 1,
      modifiers: flags,
    };
    if (action === 'move' && !touchViewer && buttons === 0) {
      if (!pendingMoveRaf) {
        send(event);
        pendingMoveRaf = requestAnimationFrame(() => {
          pendingMoveRaf = 0;
          flushPendingMove();
        });
      } else {
        pendingMove = event;
      }
      renderCursor();
      return;
    }
    send(event);
    renderCursor();
  }

  // Mouse events supply the OS multi-click count. Keep a drag active across the video edges.
  stage.addEventListener('mousedown', (event) => {
    const p = pointAt(event.clientX, event.clientY);
    if (!p || event.button > 2) return;
    event.preventDefault();
    stage.focus({ preventScroll: true });
    pos = p;
    pointer('down', event.button, modifiers(event), event.detail);
  });
  window.addEventListener('mousemove', (event) => {
    updateHudAvoidance(event.clientX, event.clientY);
    if (!buttons && !stage.contains(event.target)) return;
    const p = pointAt(event.clientX, event.clientY, Boolean(buttons));
    if (!p) return;
    pos = p;
    pointer('move', 0, modifiers(event));
  });
  document.addEventListener('mouseleave', () => statsHud?.classList.remove('cursor-near'));
  window.addEventListener('mouseup', (event) => {
    if (!(buttons & buttonBits[event.button])) return;
    pos = pointAt(event.clientX, event.clientY, true) || pos;
    pointer('up', event.button, modifiers(event), event.detail);
  });
  stage.addEventListener('contextmenu', (event) => event.preventDefault());
  let pinch, pinchTimer;
  function changePinch(point, amount) {
    if (!pinch) send({ type: 'magnify', phase: 'begin', ...point, amount: 0 });
    pinch = point;
    if (amount) send({ type: 'magnify', phase: 'change', ...point, amount });
  }
  function endPinch() {
    if (pinch) send({ type: 'magnify', phase: 'end', ...pinch, amount: 0 });
    pinch = null;
    clearTimeout(pinchTimer);
  }

  if (!touchViewer) {
    // Safari reports the scale since the start; macOS expects each step.
    let scale = 1;
    stage.addEventListener('gesturestart', (event) => {
      const point = pointAt(event.clientX, event.clientY);
      if (!point) return;
      event.preventDefault();
      scale = 1;
      changePinch(point, 0);
    });
    stage.addEventListener('gesturechange', (event) => {
      if (!pinch) return;
      event.preventDefault();
      changePinch(pointAt(event.clientX, event.clientY, true) || pinch, event.scale / scale - 1);
      scale = event.scale;
    });
    stage.addEventListener('gestureend', (event) => {
      if (!pinch) return;
      event.preventDefault();
      endPinch();
    });
  }

  stage.addEventListener(
    'wheel',
    (event) => {
      if (event.defaultPrevented) return;
      const p = pointAt(event.clientX, event.clientY);
      if (!p) return;
      event.preventDefault();
      const unit = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? stage.clientHeight : 1;
      if (!touchViewer && event.ctrlKey) {
        changePinch(p, Math.expm1((-event.deltaY * unit) / 100));
        clearTimeout(pinchTimer);
        pinchTimer = setTimeout(endPinch, 120);
        return;
      }
      send({
        type: 'wheel',
        ...p,
        dx: event.deltaX * unit,
        dy: event.deltaY * unit,
        modifiers: modifiers(event),
      });
    },
    { passive: false },
  );

  function hardwareKey(event) {
    if (event.isComposing || !event.code || event.code === 'Unidentified' || event.keyCode === 229)
      return;
    const down = event.type === 'keydown';
    if (down && !event.repeat && onBeforePaste && event.code === 'KeyV' &&
        (event.metaKey || event.ctrlKey) && !event.altKey && !event.shiftKey) {
      const mods = modifiers(event);
      held.add(event.code);
      clearPendingPaste();
      let resolvePaste;
      const payloadPromise = new Promise((resolve) => { resolvePaste = resolve; });
      const entry = {
        resolve(payload) {
          if (pendingPaste === entry) pendingPaste = null;
          clearTimeout(entry.timer);
          resolvePaste(payload);
        },
        timer: setTimeout(() => entry.resolve(undefined), 80),
      };
      pendingPaste = entry;
      paste(
        () => transmit({ type: 'key', action: 'down', code: 'KeyV', modifiers: mods, repeat: false }),
        payloadPromise,
      );
      return;
    }
    if (down && !event.repeat && onRemoteClipboardAction &&
        (event.code === 'KeyC' || event.code === 'KeyX') &&
        (event.metaKey || event.ctrlKey) && !event.altKey && !event.shiftKey) {
      enqueue(() => onRemoteClipboardAction());
    }
    event.preventDefault();
    if (down) held.add(event.code);
    else held.delete(event.code);
    key(down ? 'down' : 'up', event.code, modifiers(event), event.repeat);
  }
  stage.addEventListener('keydown', hardwareKey);
  stage.addEventListener('keyup', hardwareKey);
  window.addEventListener('paste', (event) => {
    if (!onBeforePaste || !pendingPaste) return;
    if (document.activeElement !== stage && !stage.contains(document.activeElement)) return;
    event.preventDefault();
    pendingPaste.resolve(extractClipboardData(event.clipboardData));
  });

  let gesture;
  let holdTimer;
  function clampCursorToViewport() {
    const { frame, viewport } = zoom;
    if (!frame || !viewport) return;
    const left = Math.max(0, (viewport.left - frame.left) / frame.width);
    const right = Math.min(1, (viewport.right - frame.left) / frame.width);
    const top = Math.max(0, (viewport.top - frame.top) / frame.height);
    const bottom = Math.min(1, (viewport.bottom - frame.top) / frame.height);
    pos = {
      x: Math.max(left, Math.min(right, pos.x)),
      y: Math.max(top, Math.min(bottom, pos.y)),
    };
    renderCursor();
  }
  function moveTrackpad(dx, dy) {
    const { frame, viewport } = zoom;
    if (!frame || !viewport) return;
    pos = {
      x: clamp(pos.x + dx / frame.width),
      y: clamp(pos.y + dy / frame.height),
    };
    if (zoom.isZoomed && (dx || dy)) {
      const sx = frame.left + frame.width * pos.x;
      const sy = frame.top + frame.height * pos.y;
      const margin = Math.min(32, viewport.width * 0.12, viewport.height * 0.12);
      let panX = 0,
        panY = 0;
      if (sx < viewport.left + margin) panX = viewport.left + margin - sx;
      else if (sx > viewport.right - margin) panX = viewport.right - margin - sx;
      if (sy < viewport.top + margin) panY = viewport.top + margin - sy;
      else if (sy > viewport.bottom - margin) panY = viewport.bottom - margin - sy;
      if (panX || panY) zoom.panBy(panX, panY);
    }
    renderCursor();
  }
  function center(touches) {
    let x = 0,
      y = 0;
    for (const t of touches) {
      x += t.clientX;
      y += t.clientY;
    }
    return { x: x / touches.length, y: y / touches.length };
  }
  function span(touches) {
    return Math.hypot(
      touches[1].clientX - touches[0].clientX,
      touches[1].clientY - touches[0].clientY,
    );
  }
  function endDrag() {
    if (gesture?.drag) pointer('up', 0, modifiers());
    clearTimeout(holdTimer);
  }
  stage.addEventListener(
    'touchstart',
    (event) => {
      if (!touchViewer || !zoom.frame) return;
      event.preventDefault();
      endDrag();
      const touches = event.targetTouches;
      const count = touches.length;
      if (!count) return;
      const p = center(touches);
      const direct = mode() === 'direct' && !buttons;
      if (document.activeElement !== softKeyboard) stage.focus({ preventScroll: true });
      gesture = { count, last: p, start: p, direct, moved: false, drag: false };
      if (count >= 3) {
        gesture.kind = 'pan';
      } else if (count === 2) {
        gesture.kind = 'pair';
        gesture.span = span(touches);
        gesture.startSpan = gesture.span;
        gesture.target = direct ? pointAt(p.x, p.y) : pos;
        if (gesture.target) pos = gesture.target;
      } else if (direct) {
        const target = pointAt(p.x, p.y);
        if (target) pos = target;
        else gesture = null;
      } else {
        moveTrackpad(0, 0);
        pointer('move', 0, modifiers());
        if (!buttons) {
          holdTimer = setTimeout(() => {
            gesture.drag = true;
            pointer('down', 0, modifiers());
          }, 480);
        }
      }
    },
    { passive: false },
  );

  stage.addEventListener(
    'touchmove',
    (event) => {
      if (!gesture || !zoom.frame) return;
      event.preventDefault();
      const g = gesture;
      const touches = event.targetTouches;
      if (touches.length !== g.count) return;
      const p = center(touches);
      const dx = p.x - g.last.x,
        dy = p.y - g.last.y;
      const travel = Math.hypot(dx, dy);
      if (g.count === 2) {
        const distance = span(touches);
        if (g.kind === 'pair') {
          const totalSpread = Math.abs(distance - g.startSpan);
          const totalTravel = Math.hypot(p.x - g.start.x, p.y - g.start.y);
          if (Math.max(totalSpread, totalTravel) < 12) return;
          // Lock once using cumulative motion: spread zooms, parallel motion scrolls.
          g.kind = totalSpread >= totalTravel * 0.7 && totalSpread >= 10 ? 'pinch' : 'scroll';
        }
        if (g.kind === 'pinch') {
          if (g.span > 0) zoom.zoomAt((zoom.scale * distance) / g.span, g.last, p);
          if (!g.direct) {
            clampCursorToViewport();
          }
        } else if (g.target) {
          send({ type: 'wheel', ...pos, dx: -dx, dy: -dy, modifiers: modifiers() });
        }
        g.span = distance;
      } else {
        if (!g.moved && travel < 3) return;
        clearTimeout(holdTimer);
        if (g.kind === 'pan') {
          zoom.panBy(dx, dy);
        } else {
          if (g.direct) {
            if (!g.drag) pointer('down', 0, modifiers());
            g.drag = true;
            pos = pointAt(p.x, p.y, true);
          } else {
            moveTrackpad(dx, dy);
          }
          pointer('move', 0, modifiers());
        }
      }
      g.moved = true;
      g.last = p;
    },
    { passive: false },
  );

  stage.addEventListener(
    'touchend',
    (event) => {
      if (!gesture) return;
      event.preventDefault();
      clearTimeout(holdTimer);
      if (event.targetTouches.length) return;
      if (gesture.drag) endDrag();
      else if (gesture.kind === 'pinch' || gesture.kind === 'pan') {
        if (!gesture.direct) {
          clampCursorToViewport();
          pointer('move', 0, modifiers());
        }
      } else if (
        !gesture.moved &&
        (gesture.count === 1 || gesture.target)
      ) {
        const button = gesture.count === 2 ? 2 : 0;
        pulseCursorClick();
        pointer('down', button, modifiers());
        pointer('up', button, modifiers());
      }
      gesture = null;
    },
    { passive: false },
  );
  stage.addEventListener('touchcancel', () => {
    endDrag();
    gesture = null;
  });

  // The spacer gives mobile keyboards something to delete when the remote caret moves.
  const spacer = '\u200b';
  function resetField() {
    softKeyboard.value = spacer;
    softKeyboard.setSelectionRange(1, 1);
  }
  function flushText() {
    const value = softKeyboard.value.replace(/^\u200b/, '');
    if (value) {
      if (latched.size && /^[a-z\d]$/i.test(value)) {
        const code = /[a-z]/i.test(value) ? 'Key' + value.toUpperCase() : 'Digit' + value;
        const mods = modifiers();
        if (onBeforePaste && code === 'KeyV' && (mods & 10) && !(mods & 5)) {
          paste(() => {
            transmit({ type: 'key', action: 'down', code, modifiers: mods, repeat: false });
            transmit({ type: 'key', action: 'up', code, modifiers: mods, repeat: false });
          });
        } else {
          if (onRemoteClipboardAction && (code === 'KeyC' || code === 'KeyX') && (mods & 10) && !(mods & 5)) {
            enqueue(() => onRemoteClipboardAction());
          }
          keyTap(code);
        }
      }
      else {
        let chunk = '';
        for (const character of value) {
          if (chunk.length + character.length > 1024) {
            send({ type: 'text', text: chunk });
            chunk = '';
          }
          chunk += character;
        }
        if (chunk) send({ type: 'text', text: chunk });
      }
    }
    resetField();
  }
  softKeyboard.addEventListener('beforeinput', (event) => {
    if (event.isComposing) return;
    const special = {
      deleteContentBackward: 'Backspace',
      deleteContentForward: 'Delete',
      insertLineBreak: 'Enter',
      insertParagraph: 'Enter',
    }[event.inputType];
    if (special && event.cancelable) {
      event.preventDefault();
      keyTap(special);
    }
  });
  softKeyboard.addEventListener('input', (event) => {
    if (!event.isComposing) flushText();
  });
  softKeyboard.addEventListener('compositionend', () => setTimeout(flushText, 0));
  function releaseAll({ cancelPaste = false } = {}) {
    clearPendingMove();
    if (cancelPaste) {
      inputGeneration++;
      clearPendingPaste();
      pendingInput = null;
      queuedMove = null;
    }
    endPinch();
    for (const code of held) key('up', code, 0);
    for (const code of latched) key('up', code, 0);
    held.clear();
    latched.clear();
    for (let button = 0; button < buttonBits.length; button++)
      if (buttons & buttonBits[button]) pointer('up', button);
    clearTimeout(holdTimer);
    gesture = null;
  }
  // Release device state on deactivation; modifier-up can go to another window.
  window.addEventListener('blur', () => releaseAll({ cancelPaste: true }));
  stage.addEventListener('blur', () => {
    for (const code of held) key('up', code, 0);
    held.clear();
  });
  return {
    releaseAll,
    openSoftKeyboard() {
      resetField();
      softKeyboard.focus({ preventScroll: true });
    },
    closeSoftKeyboard() {
      if (document.activeElement === softKeyboard) stage.focus({ preventScroll: true });
    },
    isSoftKeyboardOpen: () => document.activeElement === softKeyboard,
    keyTap,
    keyCombo(modCode, keyCode) {
      const bit = modifierBits[modCode] || 0;
      const mods = modifiers() | bit;
      const pressed = !latched.has(modCode);
      const combo = () => {
        const emit = (action, code, flags) => transmit({ type: 'key', action, code, modifiers: flags, repeat: false });
        if (pressed) emit('down', modCode, mods);
        emit('down', keyCode, mods);
        emit('up', keyCode, mods);
        if (pressed) emit('up', modCode, mods & ~bit);
      };
      if (onBeforePaste && keyCode === 'KeyV' && (bit === 2 || bit === 8)) paste(combo);
      else if (onRemoteClipboardAction && (keyCode === 'KeyC' || keyCode === 'KeyX') && (bit === 2 || bit === 8)) {
        enqueue(() => {
          onRemoteClipboardAction();
          combo();
        });
      } else enqueue(combo);
    },
    toggleModifier,
    hasModifier: (code) => latched.has(code),
    showCursor() {
      if (zoom.frame) {
        moveTrackpad(0, 0);
        pointer('move', 0, modifiers());
      } else {
        renderCursor();
      }
    },
    syncCursor() {
      renderCursor();
    },
    mouseButtonDown(button) {
      if (!zoom.frame) return;
      moveTrackpad(0, 0);
      if (!(buttons & buttonBits[button])) pointer('down', button, modifiers());
    },
    mouseButtonUp(button) {
      if (buttons & buttonBits[button]) pointer('up', button, modifiers());
    },
    scroll(dx, dy) {
      if (!zoom.frame) return;
      send({ type: 'wheel', ...pos, dx, dy, modifiers: modifiers() });
    },
  };
}
