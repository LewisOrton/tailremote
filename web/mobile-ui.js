import { t } from './i18n.js';

const $ = (id) => document.getElementById(id);

function el(tag, text, css) {
  const n = document.createElement(tag);
  if (text) n.textContent = text;
  if (css) n.className = css;
  return n;
}

export function installMobileUI({
  touchViewer,
  input,
  getHost,
  getPrefs,
  save,
  closePanel,
}) {
  const mouseDock = $('mouseDock');
  const mouseButton = $('mouseButton');
  const keyBar = $('keyBar');
  const softKeyboard = $('softKeyboard');

  function refreshTouchMode() {
    if (!touchViewer) {
      mouseDock.hidden = true;
      return;
    }
    const prefs = getPrefs();
    if (!prefs) return;
    const mouseOn = prefs.touch !== 'direct';
    mouseDock.hidden = !mouseOn;
    mouseButton.setAttribute('aria-pressed', String(mouseOn));
    if (mouseOn) input.showCursor();
    else input.syncCursor();
  }

  mouseButton.onclick = () => {
    const prefs = getPrefs();
    if (!prefs) return;
    prefs.touch = prefs.touch === 'direct' ? 'trackpad' : 'direct';
    save();
    refreshTouchMode();
  };

  for (const btn of mouseDock.querySelectorAll('[data-mouse-btn]')) {
    const code = Number(btn.dataset.mouseBtn);
    const release = (e) => {
      if (!btn.classList.contains('held')) return;
      btn.classList.remove('held');
      if (e?.pointerId != null && btn.hasPointerCapture?.(e.pointerId)) {
        btn.releasePointerCapture(e.pointerId);
      }
      input.mouseButtonUp(code);
    };
    btn.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      e.stopPropagation();
      btn.classList.add('held');
      try { btn.setPointerCapture?.(e.pointerId); } catch {}
      input.mouseButtonDown(code);
    });
    btn.addEventListener('pointerup', release);
    btn.addEventListener('pointercancel', release);
    btn.addEventListener('lostpointercapture', release);
  }

  const mouseWheel = $('mouseWheel');
  if (mouseWheel) {
    let wheelDrag = null;
    let wheelOffset = 0;
    const tickWheelHold = (now) => {
      if (!wheelDrag) return;
      const dt = Math.min(0.05, Math.max(0, (now - wheelDrag.lastTickAt) / 1000));
      wheelDrag.lastTickAt = now;
      const offset = wheelDrag.currentY - wheelDrag.startY;
      const absOffset = Math.abs(offset);
      if (absOffset >= 20 && now - wheelDrag.lastMoveAt >= 280 && dt > 0) {
        const excess = Math.min(48, absOffset - 20);
        const speed = 110 + excess * 9;
        const step = Math.sign(offset) * speed * dt;
        wheelOffset = (wheelOffset + step * 0.45) % 600;
        mouseWheel.style.setProperty('--wheel-offset', wheelOffset.toFixed(1) + 'px');
        input.scroll(0, step);
      }
      wheelDrag.autoRaf = requestAnimationFrame(tickWheelHold);
    };
    const endWheel = (e, triggerTap) => {
      if (!wheelDrag || (e && wheelDrag.id !== e.pointerId)) return;
      const wasScrolled = wheelDrag.scrolled;
      if (wheelDrag.autoRaf) cancelAnimationFrame(wheelDrag.autoRaf);
      if (e?.pointerId != null && mouseWheel.hasPointerCapture?.(e.pointerId)) {
        mouseWheel.releasePointerCapture(e.pointerId);
      }
      mouseWheel.classList.remove('held', 'scrolling');
      wheelDrag = null;
      if (triggerTap && !wasScrolled) {
        input.mouseButtonDown(1);
        input.mouseButtonUp(1);
      }
    };
    mouseWheel.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      e.stopPropagation();
      try { mouseWheel.setPointerCapture?.(e.pointerId); } catch {}
      mouseWheel.classList.add('held');
      const now = performance.now();
      wheelDrag = {
        id: e.pointerId,
        startY: e.clientY,
        lastY: e.clientY,
        currentY: e.clientY,
        scrolled: false,
        lastMoveAt: now,
        lastTickAt: now,
        autoRaf: 0,
      };
    });
    mouseWheel.addEventListener('pointermove', (e) => {
      if (!wheelDrag || wheelDrag.id !== e.pointerId) return;
      e.preventDefault();
      e.stopPropagation();
      const dy = e.clientY - wheelDrag.lastY;
      wheelDrag.currentY = e.clientY;
      if (!wheelDrag.scrolled) {
        if (Math.abs(e.clientY - wheelDrag.startY) < 4) return;
        wheelDrag.scrolled = true;
        mouseWheel.classList.remove('held');
        mouseWheel.classList.add('scrolling');
        wheelDrag.lastTickAt = performance.now();
        wheelDrag.autoRaf = requestAnimationFrame(tickWheelHold);
      }
      if (Math.abs(dy) >= 0.5) {
        wheelDrag.lastMoveAt = performance.now();
      }
      wheelDrag.lastY = e.clientY;
      wheelOffset = (wheelOffset + dy) % 600;
      mouseWheel.style.setProperty('--wheel-offset', wheelOffset.toFixed(1) + 'px');
      input.scroll(0, dy * 2.2);
    });
    mouseWheel.addEventListener('pointerup', (e) => endWheel(e, true));
    mouseWheel.addEventListener('pointercancel', (e) => endWheel(e, false));
    mouseWheel.addEventListener('lostpointercapture', (e) => endWheel(e, false));
  }

  function syncKeyBarPosition() {
    if (window.scrollY !== 0 || window.scrollX !== 0) window.scrollTo(0, 0);
    const vv = window.visualViewport;
    const kbOffset = vv ? Math.max(0, window.innerHeight - vv.height - vv.offsetTop) : 0;
    keyBar.style.setProperty('--kb-offset', kbOffset + 'px');
    const stageBottom = keyBar.hidden ? 0 : kbOffset + (keyBar.offsetHeight || 44);
    $('viewer').style.setProperty('--stage-bottom', stageBottom + 'px');
  }
  window.visualViewport?.addEventListener('resize', syncKeyBarPosition);
  window.visualViewport?.addEventListener('scroll', syncKeyBarPosition);

  function buildKeyBar() {
    keyBar.replaceChildren();
    const isWin = getHost()?.platform === 'windows';
    const mods = isWin
      ? [
          ['ControlLeft', 'Ctrl'],
          ['MetaLeft', 'Win'],
          ['AltLeft', 'Alt'],
          ['ShiftLeft', '⇧'],
        ]
      : [
          ['MetaLeft', '⌘'],
          ['ControlLeft', '⌃'],
          ['AltLeft', '⌥'],
          ['ShiftLeft', '⇧'],
        ];
    const combos = isWin
      ? [
          ['ControlLeft', 'KeyC', 'Ctrl+C'],
          ['ControlLeft', 'KeyV', 'Ctrl+V'],
          ['ControlLeft', 'KeyZ', 'Ctrl+Z'],
          ['AltLeft', 'Tab', 'Alt+Tab'],
        ]
      : [
          ['MetaLeft', 'KeyC', '⌘C'],
          ['MetaLeft', 'KeyV', '⌘V'],
          ['MetaLeft', 'KeyZ', '⌘Z'],
          ['MetaLeft', 'Space', '⌘Space'],
        ];

    const preventBlur = (btn) => {
      btn.addEventListener('pointerdown', (e) => e.preventDefault());
      btn.addEventListener('mousedown', (e) => e.preventDefault());
    };

    const addTap = (code, label) => {
      const b = el('button', label);
      b.type = 'button';
      preventBlur(b);
      b.onclick = () => input.keyTap(code);
      keyBar.append(b);
    };

    addTap('Escape', 'Esc');
    addTap('Tab', 'Tab');

    for (const [code, label] of mods) {
      const b = el('button', label);
      b.type = 'button';
      b.setAttribute('aria-pressed', String(input.hasModifier(code)));
      preventBlur(b);
      b.onclick = () => {
        input.toggleModifier(code);
        b.setAttribute('aria-pressed', String(input.hasModifier(code)));
      };
      keyBar.append(b);
    }

    keyBar.append(el('span', null, 'keyBarSep'));
    for (const [code, label] of [
      ['ArrowLeft', '←'],
      ['ArrowDown', '↓'],
      ['ArrowUp', '↑'],
      ['ArrowRight', '→'],
    ]) {
      addTap(code, label);
    }

    keyBar.append(el('span', null, 'keyBarSep'));
    for (const [modCode, keyCode, label] of combos) {
      const b = el('button', label);
      b.type = 'button';
      preventBlur(b);
      b.onclick = () => input.keyCombo(modCode, keyCode);
      keyBar.append(b);
    }

    keyBar.append(el('span', null, 'keyBarSep'));
    const hideBtn = el('button', '⌄');
    hideBtn.type = 'button';
    hideBtn.setAttribute('aria-label', t('keys.hide'));
    preventBlur(hideBtn);
    hideBtn.onclick = () => {
      input.closeSoftKeyboard();
      keyBar.hidden = true;
      $('keyboardButton').setAttribute('aria-pressed', 'false');
    };
    keyBar.append(hideBtn);
  }

  softKeyboard.addEventListener('focus', () => {
    if (!touchViewer) return;
    buildKeyBar();
    keyBar.hidden = false;
    mouseDock.hidden = true;
    $('keyboardButton').setAttribute('aria-pressed', 'true');
    syncKeyBarPosition();
    setTimeout(syncKeyBarPosition, 120);
  });
  softKeyboard.addEventListener('blur', () => {
    keyBar.hidden = true;
    $('keyboardButton').setAttribute('aria-pressed', 'false');
    $('viewer').style.setProperty('--stage-bottom', '0px');
    refreshTouchMode();
  });

  $('keyboardButton').onclick = () => {
    closePanel();
    if (input.isSoftKeyboardOpen()) {
      input.closeSoftKeyboard();
    } else {
      input.openSoftKeyboard();
    }
  };

  return { refreshTouchMode };
}
