import { api } from './api.js';
import { localizeError, t } from './i18n.js';

const $ = (id) => document.getElementById(id);

const MAX_CONCURRENT_UPLOADS = 2;
const SMALL_FILE_THRESHOLD = 5 * 1024 * 1024;
const TINY_JOB_MAX_BYTES = 10 * 1024 * 1024;
const TINY_JOB_MAX_FILES = 5;
const QUEUE_PROMOTE_MS = 500;
const DONE_AUTO_DISMISS_MS = 4000;

function formatBytes(bytes) {
  const n = Number(bytes) || 0;
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(1) + ' MB';
  return (n / (1024 * 1024 * 1024)).toFixed(2) + ' GB';
}

function formatSpeed(bps) {
  if (!Number.isFinite(bps) || bps <= 0) return '';
  return formatBytes(bps) + '/s';
}

function formatEta(sec) {
  if (!Number.isFinite(sec) || sec <= 0) return '';
  const s = Math.max(1, Math.round(sec));
  if (s < 60) return t('transfer.etaSeconds', { s });
  return t('transfer.etaMinutes', { m: Math.floor(s / 60), s: s % 60 });
}

function makeTransferId() {
  return `tr-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`;
}

async function readAllDirectoryEntries(dirEntry) {
  const reader = dirEntry.createReader();
  const entries = [];
  while (true) {
    const batch = await new Promise((resolve, reject) => reader.readEntries(resolve, reject));
    if (!batch || batch.length === 0) break;
    entries.push(...batch);
  }
  return entries;
}

async function walkEntry(entry, prefix, topLevel, isTopDir, out) {
  if (entry.isFile) {
    const file = await new Promise((resolve, reject) => entry.file(resolve, reject));
    const relPath = prefix ? `${prefix}/${entry.name}` : (file.name || entry.name || 'file');
    out.push({
      isDir: false,
      file,
      name: file.name || entry.name || 'file',
      relPath,
      topLevel,
      isTopDir,
      size: Number(file.size) || 0,
      uploadedBytes: 0,
      status: 'pending',
    });
    return;
  }
  if (entry.isDirectory) {
    const children = await readAllDirectoryEntries(entry);
    const nextPrefix = prefix ? `${prefix}/${entry.name}` : entry.name;
    if (children.length === 0) {
      out.push({
        isDir: true,
        file: null,
        name: entry.name || 'folder',
        relPath: nextPrefix,
        topLevel,
        isTopDir: true,
        size: 0,
        uploadedBytes: 0,
        status: 'pending',
      });
      return;
    }
    for (const child of children) {
      await walkEntry(child, nextPrefix, topLevel, true, out);
    }
  }
}

async function collectDroppedItems(entries, fallbackFiles) {
  const items = [];
  const topLevelNames = [];
  if (entries.length > 0) {
    for (const entry of entries) {
      const name = entry.name || 'file';
      const isDir = Boolean(entry.isDirectory);
      topLevelNames.push({ name, isDir });
      try {
        await walkEntry(entry, '', name, isDir, items);
      } catch {}
    }
    return { items, topLevelNames };
  }

  const seenTop = new Set();
  for (const file of fallbackFiles) {
    const relPath = file.webkitRelativePath || file.name || 'file';
    const slash = relPath.indexOf('/');
    const isTopDir = slash > 0;
    const topLevel = isTopDir ? relPath.slice(0, slash) : relPath;
    if (!seenTop.has(topLevel)) {
      seenTop.add(topLevel);
      topLevelNames.push({ name: topLevel, isDir: isTopDir });
    }
    items.push({
      file,
      relPath,
      topLevel,
      isTopDir,
      size: Number(file.size) || 0,
      uploadedBytes: 0,
      status: 'pending',
    });
  }
  return { items, topLevelNames };
}

export function installTransfer({ stage, getCurrent, getHostName }) {
  let toastTimer = null;
  let toastHideTimer = null;
  let lastLocalSig = null;
  let remoteOwnsClipboard = false;
  let leftSinceRemoteOwnership = false;
  let remoteClipboardVersion = 0;
  let localSnapshot = Promise.resolve();

  const jobs = [];
  let nextJobId = 0;
  let activeUploads = 0;
  let queueCollapsed = false;
  let renderScheduled = false;

  const queueEl = $('transferQueue');
  const queueTitleEl = $('transferQueueTitle');
  const queueListEl = $('transferQueueList');
  const queueToggleEl = $('transferQueueToggle');

  window.addEventListener('blur', () => {
    if (remoteOwnsClipboard) leftSinceRemoteOwnership = true;
  });
  document.addEventListener('visibilitychange', () => {
    if (document.hidden && remoteOwnsClipboard) leftSinceRemoteOwnership = true;
  });

  const hasHtmlMedia = (html) => /<(?:img|svg|picture|canvas|video|object)\b|data:image\//i.test(html);
  const textSig = (text) => `text:${text.length}:${text}`;
  const htmlSig = (html, text) => `html:${html.length}:${html}|${text.length}:${text}`;
  const filesSig = (files) => 'files:' + files.map((f) => `${f.name}:${f.size}:${f.lastModified}`).join('|');

  function mimeToExt(type) {
    const sub = String(type || '').toLowerCase().split('/')[1]?.split(';')[0]?.split('+')[0] || '';
    if (sub === 'jpeg') return 'jpg';
    if (/^[a-z0-9]+$/.test(sub)) return sub;
    return 'png';
  }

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
          const imgType =
            item.types.find((type) => type === 'image/png') ||
            item.types.find((type) => type === 'image/jpeg') ||
            item.types.find((type) => type.startsWith('image/'));
          if (imgType) {
            const blob = await item.getType(imgType);
            const ext = mimeToExt(imgType);
            const file = new File([blob], `clipboard-${Date.now()}.${ext}`, { type: imgType });
            return { kind: 'files', files: [file], sig: await imageSig(blob, imgType) };
          }
        }
        for (const item of items) {
          if (item.types.includes('text/html')) {
            const html = await (await item.getType('text/html')).text();
            let text = '';
            if (item.types.includes('text/plain')) {
              text = await (await item.getType('text/plain')).text();
            } else if (navigator.clipboard.readText) {
              try { text = await navigator.clipboard.readText(); } catch {}
            }
            if (html && (hasHtmlMedia(html) || !text)) {
              return { kind: 'html', html, text, sig: htmlSig(html, text) };
            }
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

  $('transferToastDismiss').onclick = () => hideTransferToast();

  if (queueToggleEl) {
    queueToggleEl.onclick = () => {
      queueCollapsed = !queueCollapsed;
      queueEl.classList.toggle('collapsed', queueCollapsed);
      queueToggleEl.setAttribute('aria-expanded', String(!queueCollapsed));
      queueToggleEl.setAttribute('aria-label', queueCollapsed ? t('transfer.expand') : t('transfer.collapse'));
    };
  }

  function destinationBadgeLabel(dest) {
    if (dest === 'desktop') return t('drop.desktop.title');
    if (dest === 'clipboard') return t('drop.clipboard.title');
    return t('drop.downloads.title');
  }

  function destinationDoneLabel(dest) {
    if (dest === 'desktop') return t('transfer.savedToDesktop');
    if (dest === 'clipboard') return t('transfer.copiedToClipboard');
    return t('transfer.savedToDownloads');
  }

  function jobSummaryName(job) {
    const roots = job.topLevelNames;
    if (roots.length === 1) {
      return roots[0].isDir ? `${roots[0].name}/` : roots[0].name;
    }
    return t('transfer.fileCount', { count: job.items.length });
  }

  function jobTitle(job) {
    const roots = job.topLevelNames;
    if (roots.length === 1 && !roots[0].isDir && job.items.length === 1) {
      return roots[0].name;
    }
    if (roots.length === 1 && roots[0].isDir) {
      return t('transfer.folderProgress', {
        name: roots[0].name,
        done: job.completedFiles,
        total: job.items.length,
      });
    }
    return t('transfer.multiProgress', {
      count: roots.length,
      done: job.completedFiles,
      total: job.items.length,
    });
  }

  function toastDoneMessage(job) {
    const summary = jobSummaryName(job);
    if (job.destination === 'desktop') return t('transfer.toastSavedDesktop', { summary });
    if (job.destination === 'clipboard') return t('transfer.toastCopiedClipboard', { summary });
    return t('transfer.toastSavedDownloads', { summary });
  }

  function removeJob(job) {
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    const idx = jobs.indexOf(job);
    if (idx !== -1) jobs.splice(idx, 1);
    scheduleRenderQueue();
  }

  function cancelJob(job) {
    if (job.status === 'committing') return;
    if (job.status !== 'queued' && job.status !== 'running') {
      removeJob(job);
      return;
    }
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    job.status = 'cancelled';
    for (const item of job.items) {
      if (item.status === 'pending') item.status = 'cancelled';
    }
    for (const xhr of Array.from(job.xhrs)) {
      try { xhr.abort(); } catch {}
    }
    job.xhrs.clear();
    scheduleRenderQueue();
    pumpScheduler();
  }

  function scheduleRenderQueue() {
    if (renderScheduled) return;
    renderScheduled = true;
    requestAnimationFrame(() => {
      renderScheduled = false;
      renderQueue();
    });
  }

  function renderQueue() {
    if (!queueEl || !queueListEl) return;
    const visible = jobs.filter((j) => j.showInQueue);
    if (visible.length === 0) {
      queueEl.hidden = true;
      queueListEl.textContent = '';
      return;
    }
    queueEl.hidden = false;
    const activeCount = visible.filter((j) => j.status === 'running' || j.status === 'committing').length;
    queueTitleEl.textContent = activeCount > 0
      ? t('transfer.queueTitle', { active: activeCount })
      : t('transfer.queueDone');

    const frag = document.createDocumentFragment();
    for (const job of visible) {
      const row = document.createElement('div');
      row.className = `tqRow status-${job.status}`;

      const top = document.createElement('div');
      top.className = 'tqTop';

      const badge = document.createElement('span');
      badge.className = `tqBadge dest-${job.destination}`;
      badge.textContent = destinationBadgeLabel(job.destination);

      const title = document.createElement('span');
      title.className = 'tqTitle';
      title.textContent = jobTitle(job);
      title.title = title.textContent;

      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'tqCancel';
      btn.textContent = '×';
      if (job.status === 'committing') {
        btn.disabled = true;
        btn.hidden = true;
      } else {
        btn.setAttribute('aria-label', job.status === 'running' ? t('transfer.cancel') : t('toast.dismiss'));
        btn.onclick = () => cancelJob(job);
      }

      top.append(badge, title, btn);

      const pct = job.totalBytes > 0
        ? Math.min(100, Math.round((job.uploadedBytes / job.totalBytes) * 100))
        : (job.status === 'done' || job.status === 'committing'
          ? 100
          : Math.round((job.completedFiles / Math.max(1, job.items.length)) * 100));

      const track = document.createElement('div');
      track.className = 'tqTrack';
      const fill = document.createElement('div');
      fill.className = 'tqFill';
      fill.style.width = `${job.status === 'done' || job.status === 'committing' ? 100 : pct}%`;
      track.append(fill);

      const meta = document.createElement('div');
      meta.className = 'tqMeta';
      const metaLeft = document.createElement('span');
      const metaRight = document.createElement('span');
      metaRight.className = 'tqMetaRight';

      if (job.status === 'running' || job.status === 'committing') {
        const sizeStr = job.totalBytes > 0
          ? `${formatBytes(job.uploadedBytes)} / ${formatBytes(job.totalBytes)}`
          : `${job.completedFiles}/${job.items.length}`;
        metaLeft.textContent = `${pct}% · ${sizeStr}`;
        const parts = [];
        const spd = formatSpeed(job.speedBps);
        const eta = formatEta(job.etaSec);
        if (spd) parts.push(spd);
        if (eta) parts.push(eta);
        metaRight.textContent = parts.join(' · ');
      } else if (job.status === 'done') {
        metaLeft.textContent = destinationDoneLabel(job.destination);
        metaRight.textContent = formatBytes(job.totalBytes);
      } else if (job.status === 'cancelled') {
        metaLeft.textContent = t('transfer.cancelled');
      } else {
        metaLeft.textContent = job.errorMessage || t('transfer.uploadFailed');
      }

      meta.append(metaLeft, metaRight);
      row.append(top, track, meta);
      frag.append(row);
    }
    queueListEl.replaceChildren(frag);
  }

  function updateJobProgress(job) {
    let uploaded = 0;
    for (const item of job.items) uploaded += item.uploadedBytes;
    job.uploadedBytes = Math.min(job.totalBytes, uploaded);

    const now = performance.now();
    const dtMs = now - job.lastSampleAt;
    if (dtMs >= 250) {
      const deltaBytes = Math.max(0, job.uploadedBytes - job.lastSampleBytes);
      const instBps = (deltaBytes * 1000) / dtMs;
      job.speedBps = job.speedBps === 0 ? instBps : (job.speedBps * 0.7 + instBps * 0.3);
      job.lastSampleAt = now;
      job.lastSampleBytes = job.uploadedBytes;
      const remaining = Math.max(0, job.totalBytes - job.uploadedBytes);
      job.etaSec = job.speedBps > 0 ? remaining / job.speedBps : null;
    }
    if (job.showInQueue) scheduleRenderQueue();
  }

  function sendUploadXhr({ file, isDir = false, name = '', relPath, destination, transferId, onProgress, onRegister }) {
    return new Promise((resolve, reject) => {
      const xhr = new XMLHttpRequest();
      if (onRegister) onRegister(xhr);
      xhr.open('POST', '/api/files/upload');
      const leafName = isDir ? (name || 'folder') : (file?.name || name || 'file');
      xhr.setRequestHeader('X-Filename', encodeURIComponent(leafName));
      if (isDir) xhr.setRequestHeader('X-Entry-Type', 'directory');
      if (relPath) xhr.setRequestHeader('X-Relative-Path', encodeURIComponent(relPath));
      if (transferId) xhr.setRequestHeader('X-Transfer-Id', transferId);
      xhr.setRequestHeader('X-Destination', destination);
      xhr.upload.onprogress = (e) => {
        if (onProgress && e.lengthComputable) onProgress(e.loaded, e.total);
      };
      xhr.onload = () => {
        if (xhr.status >= 200 && xhr.status < 300) {
          try {
            resolve(JSON.parse(xhr.responseText));
          } catch {
            resolve({ name: leafName, path: relPath || leafName });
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
      xhr.onabort = () => reject(Object.assign(new Error(t('transfer.cancelled')), { aborted: true }));
      xhr.send(isDir ? null : file);
    });
  }

  async function finalizeJob(job) {
    if (job.status !== 'running') return;
    clearTimeout(job.queueTimer);

    if (job.destination === 'clipboard' && job.failedFiles === 0 && job.clipboardPaths.size > 0) {
      job.status = 'committing';
      if (job.showInQueue) scheduleRenderQueue();
      try {
        await api('/api/clipboard', 'POST', { files: Array.from(job.clipboardPaths) });
        remoteOwnsClipboard = false;
        leftSinceRemoteOwnership = false;
      } catch (err) {
        job.failedFiles++;
        job.errorMessage = err.message;
      }
    }

    if (job.status !== 'running' && job.status !== 'committing') return;

    if (job.failedFiles > 0) {
      job.status = 'error';
      job.showInQueue = true;
      scheduleRenderQueue();
      return;
    }

    job.status = 'done';
    job.uploadedBytes = job.totalBytes;
    job.etaSec = 0;

    if (!job.showInQueue) {
      removeJob(job);
      showTransferToast(toastDoneMessage(job), { autoHideMs: 2500 });
    } else {
      scheduleRenderQueue();
      job.dismissTimer = setTimeout(() => removeJob(job), DONE_AUTO_DISMISS_MS);
    }
  }

  function pickNextPendingItem() {
    let best = null;
    for (const job of jobs) {
      if (job.status !== 'running') continue;
      for (const item of job.items) {
        if (item.status !== 'pending') continue;
        if (!best) {
          best = { job, item };
          continue;
        }
        const candSmall = item.size < SMALL_FILE_THRESHOLD;
        const bestSmall = best.item.size < SMALL_FILE_THRESHOLD;
        if (candSmall !== bestSmall) {
          if (candSmall) best = { job, item };
          continue;
        }
        if (item.size < best.item.size) {
          best = { job, item };
        }
      }
    }
    return best;
  }

  function pumpScheduler() {
    while (activeUploads < MAX_CONCURRENT_UPLOADS) {
      const next = pickNextPendingItem();
      if (!next) break;
      const { job, item } = next;
      item.status = 'uploading';
      activeUploads++;

      let xhrRef = null;
      sendUploadXhr({
        file: item.file,
        isDir: Boolean(item.isDir),
        name: item.name,
        relPath: item.relPath,
        destination: job.destination,
        transferId: job.transferId,
        onRegister: (xhr) => {
          xhrRef = xhr;
          job.xhrs.add(xhr);
        },
        onProgress: (loaded) => {
          if (job.status !== 'running') return;
          item.uploadedBytes = item.size > 0 ? Math.min(item.size, loaded) : loaded;
          updateJobProgress(job);
        },
      })
        .then((res) => {
          if (job.status !== 'running') return;
          item.status = 'done';
          item.uploadedBytes = item.size;
          job.completedFiles++;
          if (job.destination === 'clipboard') {
            if (item.isTopDir) {
              job.clipboardPaths.add(`${job.transferId}/${item.topLevel}`);
            } else {
              const stored = res?.path || `${job.transferId}/${res?.name || item.file.name}`;
              job.clipboardPaths.add(stored);
            }
          }
          updateJobProgress(job);
        })
        .catch((err) => {
          if (err?.aborted || job.status !== 'running') return;
          item.status = 'error';
          job.failedFiles++;
          if (!job.errorMessage) job.errorMessage = err.message;
          updateJobProgress(job);
        })
        .finally(() => {
          if (xhrRef) job.xhrs.delete(xhrRef);
          activeUploads = Math.max(0, activeUploads - 1);
          if (job.status === 'running' && job.completedFiles + job.failedFiles >= job.items.length) {
            void finalizeJob(job);
          }
          pumpScheduler();
        });
    }
  }

  function enqueueDropJob(items, topLevelNames, destination) {
    const totalBytes = items.reduce((sum, it) => sum + it.size, 0);
    const now = performance.now();
    const isLargeOrMany = totalBytes >= TINY_JOB_MAX_BYTES || items.length >= TINY_JOB_MAX_FILES;

    const job = {
      id: ++nextJobId,
      transferId: makeTransferId(),
      destination,
      items,
      topLevelNames,
      totalBytes,
      uploadedBytes: 0,
      completedFiles: 0,
      failedFiles: 0,
      status: 'running',
      errorMessage: '',
      startedAt: now,
      lastSampleAt: now,
      lastSampleBytes: 0,
      speedBps: 0,
      etaSec: null,
      xhrs: new Set(),
      clipboardPaths: new Set(),
      showInQueue: isLargeOrMany,
      queueTimer: null,
      dismissTimer: null,
    };

    jobs.push(job);
    if (isLargeOrMany) {
      scheduleRenderQueue();
    } else {
      job.queueTimer = setTimeout(() => {
        if (job.status === 'running') {
          job.showInQueue = true;
          scheduleRenderQueue();
        }
      }, QUEUE_PROMOTE_MS);
    }
    pumpScheduler();
  }

  async function uploadPastedFiles(files) {
    const transferId = makeTransferId();
    const uploadedPaths = [];
    for (const file of files) {
      const res = await sendUploadXhr({
        file,
        relPath: '',
        destination: 'clipboard',
        transferId,
      });
      uploadedPaths.push(res?.path || `${transferId}/${res?.name || file.name}`);
    }
    if (uploadedPaths.length > 0) {
      await api('/api/clipboard', 'POST', { files: uploadedPaths });
    }
  }

  async function syncClipboardBeforePaste(pastedPayload) {
    await localSnapshot;
    let local;
    if (pastedPayload !== undefined) {
      if (pastedPayload?.kind === 'files' && pastedPayload.files?.length > 0) {
        const { files } = pastedPayload;
        const sig =
          files.length === 1 && files[0].type?.startsWith('image/')
            ? await imageSig(files[0], files[0].type)
            : filesSig(files);
        local = { kind: 'files', files, sig };
      } else if (pastedPayload?.kind === 'html' && pastedPayload.html) {
        const text = pastedPayload.text || '';
        local = { kind: 'html', html: pastedPayload.html, text, sig: htmlSig(pastedPayload.html, text) };
      } else if (pastedPayload?.kind === 'text' && pastedPayload.text) {
        local = { kind: 'text', text: pastedPayload.text, sig: textSig(pastedPayload.text) };
      } else {
        local = { kind: 'empty', sig: '' };
      }
    } else {
      local = await readLocalClipboard();
    }
    if (!local || local.kind === 'empty') return true;
    if (remoteOwnsClipboard && !leftSinceRemoteOwnership) return true;
    if (lastLocalSig !== null && local.sig === lastLocalSig) return true;
    try {
      if (local.kind === 'files') {
        await uploadPastedFiles(local.files);
      } else if (local.kind === 'html') {
        await api('/api/clipboard', 'POST', { html: local.html, text: local.text });
      } else if (local.kind === 'text') {
        await api('/api/clipboard', 'POST', { text: local.text });
      }
      remoteOwnsClipboard = false;
      leftSinceRemoteOwnership = false;
      lastLocalSig = local.sig;
      return true;
    } catch (err) {
      showTransferToast(err.message, { autoHideMs: 4000 });
      return false;
    }
  }

  function snapshotLocalForRemoteOwnership(version) {
    remoteOwnsClipboard = true;
    leftSinceRemoteOwnership = Boolean(document.hidden || (typeof document.hasFocus === 'function' && !document.hasFocus()));
    localSnapshot = (async () => {
      const local = await readLocalClipboard();
      if (version === remoteClipboardVersion && local && local.kind !== 'empty') {
        lastLocalSig = local.sig;
      }
    })();
  }

  async function handleRemoteMessage(msg) {
    if (msg.type === 'clipboard-rich') {
      snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
      return;
    }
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
          leftSinceRemoteOwnership = false;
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
              leftSinceRemoteOwnership = false;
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

  // Non-blocking compact bottom drop dock: Downloads (default) | Desktop | Clipboard
  const dropDock = $('dropDock');
  const dropZones = [...dropDock.querySelectorAll('.dropZone')];
  const defaultZone = dropZones.find((z) => z.dataset.dest === 'downloads') || dropZones[0] || null;
  let dragDepth = 0;

  function highlightZone(target) {
    const hovered = target?.closest?.('.dropZone') || null;
    const active = hovered || (dragDepth > 0 ? defaultZone : null);
    for (const zone of dropZones) zone.classList.toggle('active', zone === active);
  }

  function hasFiles(event) {
    return Array.from(event.dataTransfer?.types || []).includes('Files');
  }

  function clearDragVisuals() {
    dragDepth = 0;
    dropDock.hidden = true;
    stage.classList.remove('drag-active');
    highlightZone(null);
  }

  window.addEventListener('dragenter', (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    dragDepth++;
    dropDock.hidden = false;
    stage.classList.add('drag-active');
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
    if (dragDepth === 0) clearDragVisuals();
  });
  window.addEventListener('drop', async (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    const zone = e.target?.closest?.('.dropZone');
    const destination = zone?.dataset.dest || 'downloads';
    // Synchronously snapshot DataTransfer entries/files before any await.
    const entries = Array.from(e.dataTransfer?.items || [])
      .map((item) => (typeof item.webkitGetAsEntry === 'function' ? item.webkitGetAsEntry() : null))
      .filter(Boolean);
    const fallbackFiles = Array.from(e.dataTransfer?.files || []);
    clearDragVisuals();

    const { items, topLevelNames } = await collectDroppedItems(entries, fallbackFiles);
    if (items.length === 0) {
      if (topLevelNames.length > 0) {
        showTransferToast(t('transfer.emptyFolder'), { autoHideMs: 3000 });
      }
      return;
    }
    enqueueDropJob(items, topLevelNames, destination);
    if (destination === 'clipboard') {
      stage.focus({ preventScroll: true });
    }
  });

  function noteRemoteClipboardAction() {
    snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
  }

  return {
    showToast: (text, durationMs) => showTransferToast(text, { autoHideMs: durationMs }),
    syncClipboardBeforePaste,
    noteRemoteClipboardAction,
    handleRemoteMessage,
  };
}
