import { api } from './api.js';
import { localizeError, t } from './i18n.js';

const $ = (id) => document.getElementById(id);

function formatBytes(bytes) {
  const n = Number(bytes) || 0;
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(1) + ' MB';
  return (n / (1024 * 1024 * 1024)).toFixed(2) + ' GB';
}

export function installTransfer({ stage, getCurrent, getHostName }) {
  let toastTimer = null;
  let pendingClipboardFiles = [];
  let lastLocalSig = null;
  let remoteOwnsClipboard = false;
  let remoteClipboardVersion = 0;
  let localSnapshot = Promise.resolve();

  const textSig = (text) => `text:${text.length}:${text}`;
  async function imageSig(blob, type) {
    const head = new Uint8Array(await blob.slice(0, 64).arrayBuffer());
    const tail = new Uint8Array(await blob.slice(Math.max(0, blob.size - 64)).arrayBuffer());
    let hex = '';
    for (const b of head) hex += b.toString(16).padStart(2, '0');
    hex += ':';
    for (const b of tail) hex += b.toString(16).padStart(2, '0');
    return `image:${type}:${blob.size}:${hex}`;
  }

  async function readLocalClipboard() {
    if (!navigator.clipboard) return null;
    try {
      if (navigator.clipboard.read) {
        const items = await navigator.clipboard.read();
        for (const item of items) {
          const imgType = item.types.find((t) => t === 'image/png' || t === 'image/jpeg');
          if (imgType) {
            const blob = await item.getType(imgType);
            const ext = imgType === 'image/jpeg' ? 'jpg' : 'png';
            const file = new File([blob], `clipboard-${Date.now()}.${ext}`, { type: imgType });
            return { kind: 'image', file, sig: await imageSig(blob, imgType) };
          }
        }
      }
      const text = await navigator.clipboard.readText();
      if (text) return { kind: 'text', text, sig: textSig(text) };
      return { kind: 'empty', sig: '' };
    } catch {
      return null;
    }
  }

  let toastHideTimer = null;

  function hideTransferToast() {
    clearTimeout(toastTimer);
    clearTimeout(toastHideTimer);
    const toast = $('transferToast');
    if (toast.hidden) return;
    toast.classList.remove('visible');
    toastHideTimer = setTimeout(() => {
      toast.hidden = true;
      $('transferToastAction').hidden = true;
      $('transferToastAction').onclick = null;
    }, 230);
  }

  function showTransferToast(text, { actionLabel, onAction, autoHideMs } = {}) {
    clearTimeout(toastTimer);
    clearTimeout(toastHideTimer);
    $('transferToastText').textContent = text;
    const action = $('transferToastAction');
    if (actionLabel && onAction) {
      action.textContent = actionLabel;
      action.hidden = false;
      action.onclick = () => {
        onAction();
      };
    } else {
      action.hidden = true;
      action.onclick = null;
    }
    const toast = $('transferToast');
    if (toast.hidden) {
      toast.hidden = false;
      void toast.offsetWidth;
    }
    toast.classList.add('visible');
    if (autoHideMs) {
      toastTimer = setTimeout(hideTransferToast, autoHideMs);
    }
  }

  $('transferToastDismiss').onclick = () => {
    pendingClipboardFiles = [];
    hideTransferToast();
  };

  function uploadFile(file, destination) {
    return new Promise((resolve, reject) => {
      const xhr = new XMLHttpRequest();
      xhr.open('POST', '/api/files/upload');
      xhr.setRequestHeader('X-Filename', encodeURIComponent(file.name || 'file'));
      xhr.setRequestHeader('X-Destination', destination);
      xhr.upload.onprogress = (e) => {
        if (e.lengthComputable && e.total > 0) {
          const pct = Math.min(100, Math.round((e.loaded / e.total) * 100));
          showTransferToast(t('transfer.sendingPct', { name: file.name, pct }));
        }
      };
      xhr.onload = () => {
        if (xhr.status >= 200 && xhr.status < 300) {
          try {
            resolve(JSON.parse(xhr.responseText));
          } catch {
            resolve({ name: file.name });
          }
        } else {
          let message = t('transfer.uploadFailed');
          try {
            const parsed = JSON.parse(xhr.responseText);
            if (parsed?.error) message = localizeError(parsed.error, parsed.code, xhr.status);
          } catch {}
          reject(new Error(message));
        }
      };
      xhr.onerror = () => reject(new Error(t('transfer.networkError')));
      xhr.send(file);
    });
  }

  async function uploadFiles(files, destination) {
    const uploaded = [];
    for (const file of files) {
      showTransferToast(t('transfer.sending', { name: file.name }));
      const res = await uploadFile(file, destination);
      uploaded.push(res.name);
      if (destination !== 'clipboard') {
        const label =
          destination === 'desktop'
            ? t('transfer.savedDesktop', { name: res.name })
            : t('transfer.savedDownloads', { name: res.name });
        showTransferToast(label, { autoHideMs: 3200 });
      }
    }
    if (destination === 'clipboard' && uploaded.length > 0) {
      await api('/api/clipboard', 'POST', { files: uploaded });
      const label =
        uploaded.length === 1
          ? t('transfer.pastedOne', { name: uploaded[0] })
          : t('transfer.pastedMany', { count: uploaded.length });
      showTransferToast(label, { autoHideMs: 3200 });
    }
  }

  async function syncClipboardBeforePaste() {
    if (pendingClipboardFiles.length > 0) {
      const files = pendingClipboardFiles;
      pendingClipboardFiles = [];
      try {
        await uploadFiles(files, 'clipboard');
        return true;
      } catch (err) {
        if (pendingClipboardFiles.length === 0) pendingClipboardFiles = files;
        showTransferToast(err.message, { autoHideMs: 4000 });
        return false;
      }
    }
    await localSnapshot;
    const local = await readLocalClipboard();
    if (!local || local.kind === 'empty') return true;
    if (remoteOwnsClipboard && lastLocalSig !== null && local.sig === lastLocalSig) {
      return true;
    }
    try {
      if (local.kind === 'image') {
        const res = await uploadFile(local.file, 'clipboard');
        await api('/api/clipboard', 'POST', { files: [res.name] });
        showTransferToast(t('transfer.pastedOne', { name: res.name }), { autoHideMs: 3200 });
      } else if (local.kind === 'text') {
        await api('/api/clipboard', 'POST', { text: local.text });
      }
      remoteOwnsClipboard = false;
      lastLocalSig = local.sig;
      return true;
    } catch (err) {
      showTransferToast(err.message, { autoHideMs: 4000 });
      return false;
    }
  }

  function snapshotLocalForRemoteOwnership(version) {
    remoteOwnsClipboard = true;
    localSnapshot = (async () => {
      const local = await readLocalClipboard();
      if (version === remoteClipboardVersion && local) {
        lastLocalSig = local.sig;
      }
    })();
  }

  async function handleRemoteMessage(msg) {
    if (msg.type === 'clipboard-text' || msg.type === 'clipboard-file') {
      const version = ++remoteClipboardVersion;
      if (msg.type === 'clipboard-file') {
        snapshotLocalForRemoteOwnership(version);
      }
    }
    if (msg.type === 'clipboard-text') {
      const version = remoteClipboardVersion;
      if (msg.fetch === true && typeof msg.text !== 'string') {
        try { msg = { ...msg, ...(await api('/api/clipboard')) }; }
        catch (err) { showTransferToast(err.message, { autoHideMs: 4000 }); return; }
      }
      if (version !== remoteClipboardVersion || typeof msg.text !== 'string') return;
      if (!navigator.clipboard?.writeText) {
        snapshotLocalForRemoteOwnership(version);
        return;
      }
      try {
        await navigator.clipboard.writeText(msg.text);
        if (version === remoteClipboardVersion) {
          remoteOwnsClipboard = false;
          lastLocalSig = textSig(msg.text);
        }
      } catch {
        if (version === remoteClipboardVersion) {
          snapshotLocalForRemoteOwnership(version);
        }
        showTransferToast(t('transfer.copiedOn', { name: getHostName() }), {
          actionLabel: t('transfer.copy'),
          onAction: () => navigator.clipboard?.writeText(msg.text).then(() => {
            if (version === remoteClipboardVersion) {
              remoteOwnsClipboard = false;
              lastLocalSig = textSig(msg.text);
            }
          }).catch(() => {}),
          autoHideMs: 5000,
        });
      }
      return;
    }
    if (msg.type === 'clipboard-file' && msg.token && msg.name) {
      const label = t('transfer.downloadLabel', { name: msg.name, size: formatBytes(msg.size) });
      showTransferToast(label, {
        actionLabel: t('transfer.download'),
        onAction: () => {
          const link = document.createElement('a');
          link.href = '/api/files/download?token=' + encodeURIComponent(msg.token);
          link.download = msg.name;
          document.body.append(link);
          link.click();
          link.remove();
          hideTransferToast();
        },
        autoHideMs: 12000,
      });
    }
  }

  // 3-zone drag & drop overlay: Downloads | Desktop | Clipboard (hold locally until paste).
  const dropOverlay = $('dropOverlay');
  const dropZones = [...dropOverlay.querySelectorAll('.dropZone')];
  let dragDepth = 0;

  function highlightZone(target) {
    const active = target?.closest?.('.dropZone') || null;
    for (const zone of dropZones) zone.classList.toggle('active', zone === active);
  }

  function hasFiles(event) {
    return Array.from(event.dataTransfer?.types || []).includes('Files');
  }

  window.addEventListener('dragenter', (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    dragDepth++;
    dropOverlay.hidden = false;
    highlightZone(e.target);
  });
  window.addEventListener('dragover', (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    e.dataTransfer.dropEffect = 'copy';
    highlightZone(e.target);
  });
  window.addEventListener('dragleave', (e) => {
    if (!hasFiles(e)) return;
    dragDepth = Math.max(0, dragDepth - 1);
    if (dragDepth === 0) {
      dropOverlay.hidden = true;
      highlightZone(null);
    }
  });
  window.addEventListener('drop', async (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    dragDepth = 0;
    const zone = e.target?.closest?.('.dropZone');
    const destination = zone?.dataset.dest || 'downloads';
    dropOverlay.hidden = true;
    highlightZone(null);
    const files = Array.from(e.dataTransfer?.files || []);
    if (!files.length) return;
    if (destination === 'clipboard') {
      pendingClipboardFiles = files;
      const summary = files.length === 1 ? `"${files[0].name}"` : t('transfer.fileCount', { count: files.length });
      showTransferToast(t('transfer.readyPaste', { summary }));
      stage.focus({ preventScroll: true });
      return;
    }
    try {
      await uploadFiles(files, destination);
    } catch (err) {
      showTransferToast(err.message, { autoHideMs: 4000 });
    }
  });

  return {
    showToast: (text, durationMs) => showTransferToast(text, { autoHideMs: durationMs }),
    syncClipboardBeforePaste,
    handleRemoteMessage,
  };
}
