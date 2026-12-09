import { installTouchInput } from './input-touch.js';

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
  const state = {
    pos: { x: 0.5, y: 0.5 },
    buttons: 0,
    latched: new Set(),
  };
  let lastClick = { button: -1, count: 0 };
  const held = new Set();
  const { latched } = state;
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
        Math.abs(lastClick.x - state.pos.x) * frame.width < 5 &&
        Math.abs(lastClick.y - state.pos.y) * frame.height < 5;
      const count =
        detail ||
        (lastClick.button === button && now - lastClick.at < 480 && adjacent
          ? Math.min(3, lastClick.count + 1)
          : 1);
      lastClick = { ...state.pos, button, count, at: now };
      state.buttons |= buttonBits[button];
    } else if (action === 'up') {
      state.buttons &= ~buttonBits[button];
    }
    const event = {
      type: 'pointer',
      action,
      ...state.pos,
      button,
      buttons: state.buttons,
      clickCount: detail || lastClick.count || 1,
      modifiers: flags,
    };
    if (action === 'move' && !touchViewer && state.buttons === 0) {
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
    state.pos = p;
    pointer('down', event.button, modifiers(event), event.detail);
  });
  window.addEventListener('mousemove', (event) => {
    updateHudAvoidance(event.clientX, event.clientY);
    if (!state.buttons && !stage.contains(event.target)) return;
    const p = pointAt(event.clientX, event.clientY, Boolean(state.buttons));
    if (!p) return;
    state.pos = p;
    pointer('move', 0, modifiers(event));
  });
  document.addEventListener('mouseleave', () => clearHudAvoidance());
  window.addEventListener('mouseup', (event) => {
    if (!(state.buttons & buttonBits[event.button])) return;
    state.pos = pointAt(event.clientX, event.clientY, true) || state.pos;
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

  // Safari reports the scale since the start; macOS expects each step.
  let scale = 1;
  stage.addEventListener('gesturestart', (event) => {
    event.preventDefault();
    if (isTouchGestureActive()) return;
    const point = pointAt(event.clientX, event.clientY);
    if (!point) return;
    scale = 1;
    changePinch(point, 0);
  });
  stage.addEventListener('gesturechange', (event) => {
    event.preventDefault();
    if (isTouchGestureActive() || !pinch) return;
    changePinch(pointAt(event.clientX, event.clientY, true) || pinch, event.scale / scale - 1);
    scale = event.scale;
  });
  stage.addEventListener('gestureend', (event) => {
    event.preventDefault();
    if (!pinch) return;
    endPinch();
  });

  stage.addEventListener(
    'wheel',
    (event) => {
      if (event.defaultPrevented) return;
      if (event.ctrlKey) event.preventDefault();
      const p = pointAt(event.clientX, event.clientY);
      if (!p) return;
      event.preventDefault();
      const unit = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? stage.clientHeight : 1;
      if (event.ctrlKey) {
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
    if (!event.code || event.code === 'Unidentified') return;
    const down = event.type === 'keydown';
    const imeBlocked = event.isComposing || (event.keyCode === 229 && event.key !== 'Dead');
    if (imeBlocked && (down || !held.has(event.code))) return;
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

  const {
    renderCursor,
    updateHudAvoidance,
    clearHudAvoidance,
    moveTrackpad,
    cancelGesture,
    isTouchGestureActive,
    openSoftKeyboard,
    closeSoftKeyboard,
    isSoftKeyboardOpen,
  } = installTouchInput({
    stage,
    zoom,
    touchViewer,
    touchCursor,
    softKeyboard,
    mode,
    state,
    modifiers,
    pointAt,
    pointer,
    send,
    transmit,
    enqueue,
    paste,
    keyTap,
    onBeforePaste,
    onRemoteClipboardAction,
  });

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
      if (state.buttons & buttonBits[button]) pointer('up', button);
    cancelGesture();
  }
  // Release device state on deactivation; modifier-up can go to another window.
  window.addEventListener('blur', () => releaseAll({ cancelPaste: true }));
  stage.addEventListener('blur', () => {
    for (const code of held) key('up', code, 0);
    held.clear();
  });
  return {
    releaseAll,
    openSoftKeyboard,
    closeSoftKeyboard,
    isSoftKeyboardOpen,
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
      if (!(state.buttons & buttonBits[button])) pointer('down', button, modifiers());
    },
    mouseButtonUp(button) {
      if (state.buttons & buttonBits[button]) pointer('up', button, modifiers());
    },
    scroll(dx, dy) {
      if (!zoom.frame) return;
      send({ type: 'wheel', ...state.pos, dx, dy, modifiers: modifiers() });
    },
  };
}
