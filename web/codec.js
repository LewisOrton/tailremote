// H.264 level limits, in macroblocks per frame and macroblocks per second.
const levels = [
  [0x1f, 3600, 108000], [0x20, 5120, 216000], [0x28, 8192, 245760],
  [0x2a, 8704, 522240], [0x32, 22080, 589824], [0x33, 36864, 983040],
  [0x34, 36864, 2073600],
];

// HEVC Main levels through 6.2 (8K@120), in luma samples.
const hevcLevels = [
  [30, 36864, 552960], [60, 122880, 3686400], [63, 245760, 7372800],
  [90, 552960, 16588800], [93, 983040, 33177600], [120, 2228224, 66846720],
  [123, 2228224, 133693440], [150, 8912896, 267386880], [153, 8912896, 534773760],
  [156, 8912896, 1069547520], [180, 35651584, 1069547520], [183, 35651584, 2139095040],
  [186, 35651584, 4278190080],
];

function fittedSize(width, height, fps, blockSize, frame, second, maxSide = Infinity) {
  const srcW = Math.max(2, Math.floor(width / 2) * 2);
  const srcH = Math.max(2, Math.floor(height / 2) * 2);
  const budget = Math.min(frame, Math.floor(second / fps));
  const fits = (w, h) =>
    Math.ceil(w / blockSize) * Math.ceil(h / blockSize) <= budget && Math.max(w, h) <= maxSide;
  if (fits(srcW, srcH)) return [srcW, srcH];
  let low = 0, high = 1;
  for (let i = 0; i < 40; i++) {
    const scale = (low + high) / 2;
    const w = Math.max(2, Math.floor((srcW * scale) / 2) * 2);
    const h = Math.max(2, Math.floor((srcH * scale) / 2) * 2);
    if (fits(w, h)) low = scale; else high = scale;
  }
  return [
    Math.max(2, Math.floor((srcW * low) / 2) * 2),
    Math.max(2, Math.floor((srcH * low) / 2) * 2),
  ];
}

const MC_CACHE_KEY = 'tr.mc.v1';

function readMediaCapCache() {
  try {
    const raw = localStorage.getItem(MC_CACHE_KEY);
    if (!raw) return { ua: navigator.userAgent, map: {} };
    const parsed = JSON.parse(raw);
    if (parsed && parsed.ua === navigator.userAgent && parsed.map && typeof parsed.map === 'object') {
      return parsed;
    }
  } catch {}
  return { ua: navigator.userAgent, map: {} };
}

async function cachedDecodingCheck(key, video, predicate) {
  const cache = readMediaCapCache();
  if (typeof cache.map[key] === 'boolean') return cache.map[key];
  const info = await navigator.mediaCapabilities.decodingInfo({ type: 'webrtc', video }).catch(() => null);
  if (!info) return false;
  const ok = Boolean(predicate(info));
  try {
    const fresh = readMediaCapCache();
    fresh.map[key] = ok;
    localStorage.setItem(MC_CACHE_KEY, JSON.stringify(fresh));
  } catch {}
  return ok;
}

export async function supportsEfficientHEVC(hostCodecs, receiverCodecs, display, fps) {
  if (!hostCodecs.includes('H265') || !navigator.mediaCapabilities?.decodingInfo) return false;
  let maxLevel = 0;
  for (const { mimeType, sdpFmtpLine = '' } of receiverCodecs) {
    if (mimeType.toLowerCase() !== 'video/h265') continue;
    const fmtp = new Map(sdpFmtpLine.toLowerCase().split(';').map((field) => field.trim().split('=')));
    // RFC 7798 defaults: Main profile, Main tier, level 3.1, single RTP stream.
    if ((fmtp.get('profile-id') ?? '1') !== '1' || (fmtp.get('tier-flag') ?? '0') !== '0' ||
        (fmtp.get('tx-mode') ?? 'srst') !== 'srst') continue;
    const lvl = Number(fmtp.get('max-recv-level-id') ?? fmtp.get('level-id') ?? 93);
    if (lvl > maxLevel) maxLevel = lvl;
  }
  const supported = hevcLevels.filter(([lvl]) => lvl <= maxLevel);
  if (!supported.length) return false;

  const { pixelWidth: width, pixelHeight: height } = display;
  const pixels = width * height;
  const [level, frame, second] = supported.find(([, f, s]) => pixels <= f && pixels * fps <= s &&
    Math.max(width, height) <= Math.sqrt(f * 8)) ?? supported[supported.length - 1];
  const [w, h] = fittedSize(width, height, fps, 1, frame, second, Math.sqrt(frame * 8));
  const video = { contentType: 'video/H265;profile-id=1;tx-mode=SRST;level-id=' + level,
    width: w, height: h, framerate: fps, bitrate: Math.min(50000000, Math.round(w * h * fps * 0.12)) };
  return cachedDecodingCheck(`hevc:${level}:${w}x${h}@${fps}`, video,
    (info) => info.supported && info.smooth && info.powerEfficient);
}

export async function setViewerOffer(pc, display, fps, codec) {
  const offer = await pc.createOffer();
  if ((codec !== 'auto' && codec !== 'H264') || !navigator.mediaCapabilities?.decodingInfo)
    return pc.setLocalDescription(offer);

  const { pixelWidth: width, pixelHeight: height } = display;
  const blocks = Math.ceil(width / 16) * Math.ceil(height / 16);
  const targetIdx = levels.findIndex(([, frame, second]) => blocks <= frame && blocks * fps <= second);
  const maxIdx = targetIdx === -1 ? levels.length - 1 : targetIdx;
  const targetLevel = levels[maxIdx][0];

  // Chrome's default H.264 offer advertises 720p30 even on 4K60 hardware.
  // Check the actual decoder for each H.264 profile shared with VideoToolbox.
  const replacements = new Map();
  const profileIDs = new Set([...offer.sdp.matchAll(/profile-level-id=((?:42e0|640c|6400)[0-9a-f]{2})\b/gi)]
    .map((m) => m[1]));
  await Promise.all([...profileIDs].map(async (id) => {
    const currentLevel = parseInt(id.slice(-2), 16);
    if (currentLevel >= targetLevel) return;
    for (let i = maxIdx; i >= 0; i--) {
      const [lvl, frame, second] = levels[i];
      if (lvl <= currentLevel) break;
      const higher = id.slice(0, 4) + lvl.toString(16).padStart(2, '0');
      const [w, h] = fittedSize(width, height, fps, 16, frame, second);
      const video = { contentType: 'video/H264;packetization-mode=1;profile-level-id=' + higher,
        width: w, height: h, framerate: fps, bitrate: Math.min(50000000, Math.round(w * h * fps * 0.12)) };
      const ok = await cachedDecodingCheck(`h264:${higher}:${w}x${h}@${fps}`, video,
        (info) => info.supported && info.smooth);
      if (ok) {
        replacements.set(id, higher);
        break;
      }
    }
  }));
  if (!replacements.size) return pc.setLocalDescription(offer);

  const sdp = offer.sdp.split('\r\n').map((line) =>
    line.startsWith('a=fmtp:') && line.includes('packetization-mode=1') ?
      line.replace(/profile-level-id=([0-9a-f]{6})\b/i,
        (original, id) => replacements.has(id) ? 'profile-level-id=' + replacements.get(id) : original) : line
  ).join('\r\n');
  try {
    await pc.setLocalDescription({ type: offer.type, sdp });
  } catch (error) {
    // Browsers that forbid configuring fmtp through the SDP use their own offer.
    if (error.name !== 'InvalidModificationError') throw error;
    await pc.setLocalDescription(offer);
  }
}
