// H.264 level limits, in macroblocks per frame and macroblocks per second.
const levels = [
  [0x1f, 3600, 108000], [0x20, 5120, 216000], [0x28, 8192, 245760],
  [0x2a, 8704, 522240], [0x32, 22080, 589824], [0x33, 36864, 983040],
  [0x34, 36864, 2073600],
];

// HEVC Main levels through 5.2 (4K@120), in luma samples.
const hevcLevels = [
  [30, 36864, 552960], [60, 122880, 3686400], [63, 245760, 7372800],
  [90, 552960, 16588800], [93, 983040, 33177600], [120, 2228224, 66846720],
  [123, 2228224, 133693440], [150, 8912896, 267386880], [153, 8912896, 534773760],
  [156, 8912896, 1069547520],
];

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
  const { pixelWidth: width, pixelHeight: height } = display;
  const pixels = width * height;
  const level = hevcLevels.find(([, frame, second]) => pixels <= frame && pixels * fps <= second &&
    Math.max(width, height) <= Math.sqrt(frame * 8))?.[0];
  if (!level) return false;
  const main = receiverCodecs.some(({ mimeType, sdpFmtpLine = '' }) => {
    if (mimeType.toLowerCase() !== 'video/h265') return false;
    const fmtp = new Map(sdpFmtpLine.toLowerCase().split(';').map((field) => field.trim().split('=')));
    // RFC 7798 defaults: Main profile, Main tier, level 3.1, single RTP stream.
    const maxLevel = Number(fmtp.get('max-recv-level-id') ?? fmtp.get('level-id') ?? 93);
    return (fmtp.get('profile-id') ?? '1') === '1' && (fmtp.get('tier-flag') ?? '0') === '0' &&
      (fmtp.get('tx-mode') ?? 'srst') === 'srst' && maxLevel >= level;
  });
  if (!main) return false;
  const video = { contentType: 'video/H265;profile-id=1;tx-mode=SRST;level-id=' + level,
    width, height, framerate: fps, bitrate: Math.min(50000000, Math.round(pixels * fps * 0.12)) };
  return cachedDecodingCheck(`hevc:${level}:${width}x${height}@${fps}`, video,
    (info) => info.supported && info.smooth && info.powerEfficient);
}

export async function setViewerOffer(pc, display, fps, codec) {
  const offer = await pc.createOffer();
  if ((codec !== 'auto' && codec !== 'H264') || !navigator.mediaCapabilities?.decodingInfo)
    return pc.setLocalDescription(offer);

  const { pixelWidth: width, pixelHeight: height } = display;
  const blocks = Math.ceil(width / 16) * Math.ceil(height / 16);
  const level = levels.find(([, frame, second]) => blocks <= frame && blocks * fps <= second)?.[0];
  if (!level) return pc.setLocalDescription(offer);

  // Chrome's default H.264 offer advertises 720p30 even on 4K60 hardware.
  // Check the actual decoder for each H.264 profile shared with VideoToolbox.
  const replacements = new Map();
  const profileIDs = new Set([...offer.sdp.matchAll(/profile-level-id=((?:42e0|640c|6400)[0-9a-f]{2})\b/gi)]
    .map((m) => m[1]));
  await Promise.all([...profileIDs].map(async (id) => {
    if (parseInt(id.slice(-2), 16) >= level) return;
    const higher = id.slice(0, 4) + level.toString(16);
    const video = { contentType: 'video/H264;packetization-mode=1;profile-level-id=' + higher,
      width, height, framerate: fps, bitrate: Math.min(50000000, Math.round(width * height * fps * 0.12)) };
    const ok = await cachedDecodingCheck(`h264:${higher}:${width}x${height}@${fps}`, video,
      (info) => info.supported && info.smooth);
    if (ok) replacements.set(id, higher);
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
