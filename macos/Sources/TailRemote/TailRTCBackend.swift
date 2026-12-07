import AudioToolbox
import CoreMedia
import CoreVideo
import CTailRTC
import Foundation
import os
import OSLog
import ScreenCaptureKit
import VideoToolbox

final class TailRTCBackend: MediaTransportBackend {
    static let supportedCodecs: [String] = {
        if VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC) {
            return ["H265", "H264"]
        }
        return ["H264"]
    }()

    let kind: MediaTransportBackendKind = .tailrtc
    var supportedCodecs: [String] { Self.supportedCodecs }
    private let useSystemAudioCapture: Bool

    init(useSystemAudioCapture: Bool = true) {
        self.useSystemAudioCapture = useSystemAudioCapture
    }

    @MainActor
    func makeSession() throws -> any MediaTransportSession {
        try TailRTCSession(useSystemAudioCapture: useSystemAudioCapture)
    }
}

/// Self-contained zero-hot-alloc macOS AudioToolbox Opus encoder:
/// 48 kHz 2-ch Int16 interleaved PCM -> 48 kHz Opus (960 frames = 20 ms, 64 kbps).
private final class AudioToolboxOpusEncoder {
    static let frameCountPerPacket = 960
    private static let channels = 2
    private static let kNoMoreAudioData: OSStatus = 0x6E6F6D6F // 'nomo'

    private var converter: AudioConverterRef?
    private var pcmAccum: [Int16]
    private var accumFrames: Int = 0
    private var outputBuf: [UInt8]

    private struct FillContext {
        var base: UnsafeMutablePointer<Int16>
        var totalFrames: Int
        var offset: Int
    }

    init?() {
        // RFC 7587 opus/48000/2 decoders always decode 2-ch stereo Opus frames;
        // encoding 2-ch stereo preserves both L/R channels (whereas AudioConverter
        // 2-ch -> 1-ch Opus drops channel 1 without a downmix matrix).
        self.pcmAccum = [Int16](repeating: 0, count: Self.frameCountPerPacket * Self.channels)
        self.outputBuf = [UInt8](repeating: 0, count: 512)

        var inDesc = AudioStreamBasicDescription(
            mSampleRate: 48_000.0,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked,
            mBytesPerPacket: UInt32(Self.channels * MemoryLayout<Int16>.size),
            mFramesPerPacket: 1,
            mBytesPerFrame: UInt32(Self.channels * MemoryLayout<Int16>.size),
            mChannelsPerFrame: UInt32(Self.channels),
            mBitsPerChannel: 16,
            mReserved: 0
        )
        var outDesc = AudioStreamBasicDescription(
            mSampleRate: 48_000.0,
            mFormatID: kAudioFormatOpus,
            mFormatFlags: 0,
            mBytesPerPacket: 0,
            mFramesPerPacket: UInt32(Self.frameCountPerPacket),
            mBytesPerFrame: 0,
            mChannelsPerFrame: UInt32(Self.channels),
            mBitsPerChannel: 0,
            mReserved: 0
        )

        var conv: AudioConverterRef?
        let status = AudioConverterNew(&inDesc, &outDesc, &conv)
        guard status == noErr, let conv else {
            return nil
        }

        var bitrate: UInt32 = 64_000
        _ = AudioConverterSetProperty(
            conv,
            kAudioConverterEncodeBitRate,
            UInt32(MemoryLayout<UInt32>.size),
            &bitrate
        )
        self.converter = conv
    }

    deinit {
        if let converter {
            AudioConverterDispose(converter)
        }
    }

    func pushPCM(
        _ interleavedInt16: UnsafeBufferPointer<Int16>,
        onPacket: (UnsafePointer<UInt8>, Int) -> Void
    ) {
        guard let converter,
              let srcBase = interleavedInt16.baseAddress else { return }
        let totalInFrames = interleavedInt16.count / Self.channels
        guard totalInFrames > 0 else { return }

        var inFrameOffset = 0
        while inFrameOffset < totalInFrames {
            let needed = Self.frameCountPerPacket - accumFrames
            let copyFrames = min(needed, totalInFrames - inFrameOffset)
            pcmAccum.withUnsafeMutableBufferPointer { dst in
                let dstPtr = dst.baseAddress! + (accumFrames * Self.channels)
                let srcPtr = srcBase + (inFrameOffset * Self.channels)
                _ = memcpy(dstPtr, srcPtr, copyFrames * Self.channels * MemoryLayout<Int16>.size)
            }
            accumFrames += copyFrames
            inFrameOffset += copyFrames

            if accumFrames == Self.frameCountPerPacket {
                encodeAccumulatedFrame(converter: converter, onPacket: onPacket)
                accumFrames = 0
            }
        }
    }

    private func encodeAccumulatedFrame(
        converter: AudioConverterRef,
        onPacket: (UnsafePointer<UInt8>, Int) -> Void
    ) {
        var outPacketCount: UInt32 = 1
        var outPacketDesc = AudioStreamPacketDescription()
        let outCap = UInt32(outputBuf.count)

        let status: OSStatus = pcmAccum.withUnsafeMutableBufferPointer { pcmBuf in
            outputBuf.withUnsafeMutableBytes { outRaw in
                var ctx = FillContext(
                    base: pcmBuf.baseAddress!,
                    totalFrames: Self.frameCountPerPacket,
                    offset: 0
                )
                var outList = AudioBufferList(
                    mNumberBuffers: 1,
                    mBuffers: AudioBuffer(
                        mNumberChannels: UInt32(Self.channels),
                        mDataByteSize: outCap,
                        mData: outRaw.baseAddress!
                    )
                )
                return withUnsafeMutablePointer(to: &ctx) { ctxPtr in
                    AudioConverterFillComplexBuffer(
                        converter,
                        { _, ioNumberDataPackets, ioData, _, inUserData in
                            guard let inUserData else { return kAudio_ParamError }
                            let c = inUserData.assumingMemoryBound(to: FillContext.self)
                            let remaining = c.pointee.totalFrames - c.pointee.offset
                            if remaining <= 0 {
                                ioNumberDataPackets.pointee = 0
                                return AudioToolboxOpusEncoder.kNoMoreAudioData
                            }
                            let requested = Int(ioNumberDataPackets.pointee)
                            let toProvide = min(max(requested, 0), remaining)
                            if toProvide <= 0 {
                                ioNumberDataPackets.pointee = 0
                                return AudioToolboxOpusEncoder.kNoMoreAudioData
                            }
                            let sampleOffset = c.pointee.offset * AudioToolboxOpusEncoder.channels
                            let byteCount = UInt32(
                                toProvide * AudioToolboxOpusEncoder.channels * MemoryLayout<Int16>.size
                            )
                            ioNumberDataPackets.pointee = UInt32(toProvide)
                            ioData.pointee.mNumberBuffers = 1
                            ioData.pointee.mBuffers.mNumberChannels = UInt32(AudioToolboxOpusEncoder.channels)
                            ioData.pointee.mBuffers.mDataByteSize = byteCount
                            ioData.pointee.mBuffers.mData = UnsafeMutableRawPointer(c.pointee.base + sampleOffset)
                            c.pointee.offset += toProvide
                            return noErr
                        },
                        ctxPtr,
                        &outPacketCount,
                        &outList,
                        &outPacketDesc
                    )
                }
            }
        }

        guard (status == noErr || status == Self.kNoMoreAudioData), outPacketCount > 0 else { return }
        let encodedBytes = Int(outPacketDesc.mDataByteSize)
        guard encodedBytes > 0, encodedBytes <= outputBuf.count else { return }
        outputBuf.withUnsafeBufferPointer { buf in
            if let base = buf.baseAddress {
                onPacket(base, encodedBytes)
            }
        }
    }
}

private final class TailRTCSystemAudioOutput: NSObject, SCStreamOutput {
    let queue = DispatchQueue(label: "tailremote.tailrtc-system-audio", qos: .userInitiated)
    private let onPCM: (UnsafeBufferPointer<Int16>) -> Void
    private var scratch: [Int16] = [Int16](repeating: 0, count: 2048)

    init(onPCM: @escaping (UnsafeBufferPointer<Int16>) -> Void) {
        self.onPCM = onPCM
    }

    func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .audio,
              sampleBuffer.isValid,
              sampleBuffer.numSamples > 0,
              let asbd = sampleBuffer.formatDescription?.audioStreamBasicDescription,
              asbd.mFormatID == kAudioFormatLinearPCM,
              asbd.mBitsPerChannel == 32,
              asbd.mFormatFlags & kAudioFormatFlagIsFloat != 0,
              asbd.mSampleRate == 48_000,
              asbd.mChannelsPerFrame == 2 else { return }

        let frames = sampleBuffer.numSamples
        let needed = frames * 2
        if scratch.count < needed {
            scratch = [Int16](repeating: 0, count: needed)
        }
        try? sampleBuffer.withAudioBufferList { channels, _ in
            let planar = (asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0
            guard channels.count == (planar ? 2 : 1) else { return }
            if planar {
                guard let lp = channels[0].mData?.assumingMemoryBound(to: Float.self),
                      let rp = channels[1].mData?.assumingMemoryBound(to: Float.self) else { return }
                for i in 0..<frames {
                    let l = max(-1.0, min(1.0, lp[i]))
                    let r = max(-1.0, min(1.0, rp[i]))
                    scratch[i * 2] = Int16(l * 32767.0)
                    scratch[i * 2 + 1] = Int16(r * 32767.0)
                }
            } else {
                guard let sp = channels[0].mData?.assumingMemoryBound(to: Float.self) else { return }
                for i in 0..<(frames * 2) {
                    let v = max(-1.0, min(1.0, sp[i]))
                    scratch[i] = Int16(v * 32767.0)
                }
            }
            scratch.withUnsafeBufferPointer { buf in
                onPCM(UnsafeBufferPointer(start: buf.baseAddress, count: needed))
            }
        }
    }
}

private final class TailRTCCallbackBox: @unchecked Sendable {
    private let lock = NSLock()
    private weak var _session: TailRTCSession?

    init(session: TailRTCSession) {
        self._session = session
    }

    var session: TailRTCSession? {
        lock.withLock { _session }
    }

    func detach() {
        lock.withLock { _session = nil }
    }
}

private func tailrtcVTOutputCallback(
    outputCallbackRefCon: UnsafeMutableRawPointer?,
    sourceFrameRefCon _: UnsafeMutableRawPointer?,
    status: OSStatus,
    infoFlags: VTEncodeInfoFlags,
    sampleBuffer: CMSampleBuffer?
) {
    guard let outputCallbackRefCon else { return }
    let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(outputCallbackRefCon).takeUnretainedValue()
    guard let session = box.session else { return }
    guard status == noErr,
          !infoFlags.contains(.frameDropped),
          let sampleBuffer else {
        session.armKeyFrame()
        return
    }
    let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
    let rtpTs90k: UInt32
    if pts.isValid && pts.timescale > 0 {
        if pts.timescale == 1_000_000_000 {
            rtpTs90k = UInt32(truncatingIfNeeded: (UInt64(bitPattern: pts.value) &* 90) / 1_000_000)
        } else {
            let scaled = CMTimeConvertScale(pts, timescale: 90_000, method: .default)
            rtpTs90k = UInt32(truncatingIfNeeded: scaled.value)
        }
    } else {
        rtpTs90k = 0
    }
    session.handleEncodedSample(sampleBuffer, rtpTs90k: rtpTs90k)
}

private final class TailRTCSession: MediaTransportSession {
    private let useSystemAudioCapture: Bool
    @MainActor var hasAudio: Bool = false

    @MainActor var onConnected: (() -> Void)?
    @MainActor var onDisconnected: (() -> Void)?
    @MainActor var onDataChannelOpen: ((String) -> Void)?
    @MainActor var onDataChannelMessage: ((Data) -> Void)?

    private var rtc: OpaquePointer?
    private var callbackBox: TailRTCCallbackBox?
    private var callbackBoxPtr: Unmanaged<TailRTCCallbackBox>?

    @MainActor private var closed = false
    @MainActor private var negotiationComplete = false
    @MainActor private var pendingConnectedCallback = false
    @MainActor private var connected = false
    @MainActor private var negotiatedHostIPs: [String] = []
    @MainActor private var systemAudioOutput: TailRTCSystemAudioOutput?
    @MainActor private var systemAudioCaptureTask: Task<SCStream, Error>?

    private struct OwnedVTEncoder {
        let session: VTCompressionSession
        let callbackBox: TailRTCCallbackBox
        let callbackBoxRef: Unmanaged<TailRTCCallbackBox>

        func invalidateAndRelease() {
            callbackBox.detach()
            VTCompressionSessionInvalidate(session)
            callbackBoxRef.release()
        }
    }

    private static let logger = Logger(subsystem: "com.reddawn.tailremote", category: "TailRTC")
    private static let maxPendingInboundDCBytes = 4 * 1024 * 1024
    private static let maxPendingInboundDCItems: Int = 256

    private let encodeLock = NSLock()
    private let audioLock = NSLock()
    private let inboundDCLock = NSLock()
    private let keyFrameLock = NSLock()
    private let bitrateLock = NSLock()
    private let pacerActive = OSAllocatedUnfairLock(initialState: false)
    private var isClosed = false
    private var opusEncoder: AudioToolboxOpusEncoder?
    private var audioRtpTimestamp: UInt32 = 0
    private var lastAudioHostTimeNs: UInt64 = 0
    private var pendingInboundDCBytes: Int = 0
    private var pendingInboundDCItems: Int = 0
    private var vtEncoder: OwnedVTEncoder?
    private var vtWidth: Int32 = 0
    private var vtHeight: Int32 = 0
    private var targetFps: Int = 30
    private var lastEncodeTimestampNs: Int64 = 0
    private var smoothedEncodeFps: Double = 30.0
    private var appliedExpectedFps: Int = 30
    private var targetBitrateBps: Int = 4_000_000
    private var maxBitrateCapBps: Int = 25_000_000
    private var fixedBenchmarkBitrateBps: Int?
    private var pendingBitrateBps: Int?
    private var isHEVC: Bool = false
    private var profileLevel: CFString = kVTProfileLevel_H264_High_5_0
    private var encoderDisplayName: String = "VideoToolbox Low Latency"
    private var pendingKeyFrame = false
    private var contiguousScratch: [UInt8] = []

    private var framesEncoded: Int = 0
    private var firstFrameUptimeNs: UInt64 = 0
    private var lastFrameUptimeNs: UInt64 = 0

    @MainActor
    init(useSystemAudioCapture: Bool = true) throws {
        self.useSystemAudioCapture = useSystemAudioCapture
        var cfg = tailrtc_config_t()
        let box = TailRTCCallbackBox(session: self)
        let unmanagedBox = Unmanaged.passRetained(box)
        self.callbackBox = box
        self.callbackBoxPtr = unmanagedBox
        cfg.user_data = unmanagedBox.toOpaque()
        cfg.on_connected = { userData in
            guard let userData else { return }
            let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(userData).takeUnretainedValue()
            guard let session = box.session else { return }
            Task { @MainActor in
                session.handleConnectedFromC()
            }
        }
        cfg.on_disconnected = { userData in
            guard let userData else { return }
            let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(userData).takeUnretainedValue()
            guard let session = box.session else { return }
            Task { @MainActor in
                session.handleDisconnectedFromC()
            }
        }
        cfg.on_request_keyframe = { userData in
            guard let userData else { return }
            let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(userData).takeUnretainedValue()
            guard let session = box.session else { return }
            session.keyFrameLock.withLock {
                session.pendingKeyFrame = true
            }
        }
        cfg.on_target_bitrate = { userData, bps in
            guard let userData else { return }
            let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(userData).takeUnretainedValue()
            guard let session = box.session else { return }
            session.enqueueTargetBitrate(Int(bps))
        }
        cfg.on_datachannel_open = { userData, labelPtr in
            guard let userData else { return }
            let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(userData).takeUnretainedValue()
            guard let session = box.session else { return }
            let labelBytes = labelPtr.map { strlen($0) } ?? 0
            guard session.reserveInboundDCBudget(bytes: labelBytes) else {
                TailRTCSession.logger.warning(
                    "Dropping inbound DataChannel open (\(labelBytes) bytes): pending delivery ceiling reached"
                )
                return
            }
            let label = labelPtr.map { String(cString: $0) } ?? ""
            Task { @MainActor in
                defer { session.releaseInboundDCBudget(bytes: labelBytes) }
                session.handleDataChannelOpenFromC(label)
            }
        }
        cfg.on_datachannel_message = { userData, dataPtr, len in
            guard let userData else { return }
            let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(userData).takeUnretainedValue()
            guard let session = box.session else { return }
            guard session.reserveInboundDCBudget(bytes: len) else {
                TailRTCSession.logger.warning(
                    "Dropping inbound DataChannel message (\(len) bytes): pending delivery ceiling reached"
                )
                return
            }
            let payload: Data
            if let dataPtr, len > 0 {
                payload = Data(bytes: dataPtr, count: len)
            } else {
                payload = Data()
            }
            Task { @MainActor in
                defer { session.releaseInboundDCBudget(bytes: len) }
                session.handleDataChannelMessageFromC(payload)
            }
        }
        cfg.max_bitrate_bps = 25_000_000
        cfg.min_bitrate_bps = 300_000
        cfg.mtu = 1200

        guard let created = tailrtc_create(&cfg) else {
            box.detach()
            unmanagedBox.release()
            self.callbackBox = nil
            self.callbackBoxPtr = nil
            throw MediaError("Failed to initialize TailRTC engine.")
        }
        self.rtc = created
        pacerActive.withLock { $0 = true }
        HTTPTransferPacer.shared.sessionStarted()
    }

    deinit {
        endPacerSessionIfNeeded()
        callbackBox?.detach()
        if let rtc {
            tailrtc_destroy(rtc)
        }
        vtEncoder?.invalidateAndRelease()
        if let ptr = callbackBoxPtr {
            ptr.release()
        }
    }

    private func endPacerSessionIfNeeded() {
        let shouldEnd = pacerActive.withLock { active -> Bool in
            guard active else { return false }
            active = false
            return true
        }
        if shouldEnd {
            HTTPTransferPacer.shared.sessionEnded()
        }
    }

    fileprivate func armKeyFrame() {
        keyFrameLock.withLock { pendingKeyFrame = true }
    }

    @MainActor
    private func handleConnectedFromC() {
        guard !closed else { return }
        connected = true
        keyFrameLock.withLock {
            pendingKeyFrame = true
        }
        if negotiationComplete {
            onConnected?()
        } else {
            pendingConnectedCallback = true
        }
    }

    @MainActor
    private func handleDisconnectedFromC() {
        guard !closed else { return }
        connected = false
        pendingConnectedCallback = false
        onDisconnected?()
    }

    @MainActor
    private func handleDataChannelOpenFromC(_ label: String) {
        guard !closed else { return }
        onDataChannelOpen?(label)
    }

    @MainActor
    private func handleDataChannelMessageFromC(_ data: Data) {
        guard !closed else { return }
        onDataChannelMessage?(data)
    }

    private func reserveInboundDCBudget(bytes: Int) -> Bool {
        inboundDCLock.withLock {
            let cost = max(bytes, 1)
            if pendingInboundDCItems + 1 > Self.maxPendingInboundDCItems ||
                pendingInboundDCBytes + cost > Self.maxPendingInboundDCBytes {
                return false
            }
            pendingInboundDCItems += 1
            pendingInboundDCBytes += cost
            return true
        }
    }

    private func releaseInboundDCBudget(bytes: Int) {
        inboundDCLock.withLock {
            let cost = max(bytes, 1)
            pendingInboundDCItems = max(0, pendingInboundDCItems - 1)
            pendingInboundDCBytes = max(0, pendingInboundDCBytes - cost)
        }
    }

    private static func samples48k(forNanoseconds ns: UInt64) -> UInt32 {
        let wholeMs = ns / 1_000_000
        let remNs = ns % 1_000_000
        let samples = (wholeMs &* 48) &+ ((remNs &* 48) / 1_000_000)
        return UInt32(truncatingIfNeeded: samples)
    }

    @MainActor
    private func enableAudioPipeline() {
        audioLock.withLock {
            if opusEncoder == nil {
                if lastAudioHostTimeNs != 0 {
                    let nowNs = DispatchTime.now().uptimeNanoseconds
                    if nowNs > lastAudioHostTimeNs {
                        audioRtpTimestamp &+= Self.samples48k(forNanoseconds: nowNs - lastAudioHostTimeNs)
                        lastAudioHostTimeNs = nowNs
                    }
                }
                opusEncoder = AudioToolboxOpusEncoder()
            }
        }
        hasAudio = true
        guard useSystemAudioCapture, systemAudioCaptureTask == nil else { return }
        let output = TailRTCSystemAudioOutput { [weak self] pcm in
            self?.pushAudioPCM(pcm, hostTime: 0)
        }
        systemAudioOutput = output
        systemAudioCaptureTask = Task {
            let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
            try Task.checkCancellation()
            guard let display = content.displays.first else {
                throw MediaError("No display available for system audio capture.")
            }
            let filter = SCContentFilter(display: display, excludingWindows: [])
            let config = SCStreamConfiguration()
            config.width = 2
            config.height = 2
            config.minimumFrameInterval = CMTime(value: 1, timescale: 1)
            config.capturesAudio = true
            config.excludesCurrentProcessAudio = true
            config.sampleRate = 48_000
            config.channelCount = 2

            let stream = SCStream(filter: filter, configuration: config, delegate: nil)
            try stream.addStreamOutput(output, type: .audio, sampleHandlerQueue: output.queue)
            try await stream.startCapture()
            return stream
        }
    }

    @MainActor
    private func stopSystemAudioCapture() {
        if let task = systemAudioCaptureTask {
            task.cancel()
            Task { try? await task.value.stopCapture() }
        }
        systemAudioCaptureTask = nil
        systemAudioOutput = nil
    }

    @MainActor
    private func disableAudioPipeline() {
        stopSystemAudioCapture()
        audioLock.withLock {
            opusEncoder = nil
        }
        hasAudio = false
    }

    private static func callOfferAPI(
        offerSDP: String,
        hostIPs: [String],
        _ body: (UnsafePointer<CChar>, UnsafePointer<UnsafePointer<CChar>?>?, Int, UnsafeMutablePointer<CChar>, Int) -> Int32
    ) -> (rc: Int32, answerSDP: String) {
        var answerBuf = [CChar](repeating: 0, count: 16_384)
        let cStrings: [UnsafeMutablePointer<CChar>] = hostIPs.compactMap { strdup($0) }
        defer {
            for ptr in cStrings { free(ptr) }
        }
        let cConstPtrs: [UnsafePointer<CChar>?] = cStrings.map { UnsafePointer($0) }
        let rc: Int32 = offerSDP.withCString { offerPtr in
            cConstPtrs.withUnsafeBufferPointer { ipsBuf in
                body(offerPtr, ipsBuf.baseAddress, ipsBuf.count, &answerBuf, answerBuf.count)
            }
        }
        return (rc, rc == 0 ? String(cString: answerBuf) : "")
    }

    @MainActor
    func negotiateOffer(
        _ options: MediaTransportOfferOptions,
        onNegotiated: ((CaptureLimits) async throws -> Void)?
    ) async throws -> MediaTransportAnswerResult {
        guard !closed, let rtc else { throw MediaError("Session closed.") }
        guard !options.hostIPs.isEmpty else {
            throw MediaError("No host IP available for TailRTC negotiation.")
        }

        let capMbps = min(max(options.maxBitrateMbps ?? 25, 1), 50)
        let capBps = capMbps * 1_000_000
        let fixedBps = options.fixedBenchmarkBitrateBps
        let initialBitrateBps = fixedBps ?? min(capBps, 4_000_000)

        let requestedRaw = (options.codec ?? "auto").trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        let preferredRaw = (options.preferredCodec ?? "H264").trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        let wantHEVC: Bool
        if requestedRaw == "H265" || requestedRaw == "HEVC" {
            wantHEVC = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)
        } else if requestedRaw == "AUTO" && (preferredRaw == "H265" || preferredRaw == "HEVC") {
            wantHEVC = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)
        } else {
            wantHEVC = false
        }

        tailrtc_set_preferred_codec(rtc, wantHEVC ? "H265" : "H264")
        tailrtc_set_tailscale_only(rtc, options.direct ? 0 : 1)
        if let fixedBps {
            tailrtc_set_bitrate_limits(rtc, UInt32(fixedBps), UInt32(fixedBps))
        } else {
            tailrtc_set_bitrate_limits(rtc, 300_000, UInt32(capBps))
        }

        let (rc, answerSDP) = Self.callOfferAPI(offerSDP: options.sdp, hostIPs: options.hostIPs) { offerPtr, ips, count, buf, cap in
            tailrtc_handle_offer(rtc, offerPtr, ips, count, buf, cap)
        }
        guard rc == 0 else {
            throw MediaError("TailRTC failed to negotiate SDP offer (rc=\(rc)).")
        }

        var stats = tailrtc_stats_t()
        tailrtc_get_stats(rtc, &stats)

        let negotiatedHEVC = (stats.negotiated_codec == TAILRTC_CODEC_H265)
        let resolvedProfile: CFString
        let limits: CaptureLimits
        let encName: String

        if negotiatedHEVC {
            resolvedProfile = kVTProfileLevel_HEVC_Main_AutoLevel
            encName = "VideoToolbox HEVC"
            let fmtpStr = withUnsafePointer(to: &stats.negotiated_fmtp) { ptr -> String in
                ptr.withMemoryRebound(to: CChar.self, capacity: 128) { cstr in
                    String(cString: cstr)
                }
            }
            limits = Self.resolveHEVCLimits(fmtp: fmtpStr)
        } else {
            let profileID = withUnsafePointer(to: &stats.negotiated_profile_level_id) { ptr -> String in
                ptr.withMemoryRebound(to: CChar.self, capacity: 16) { cstr in
                    String(cString: cstr).lowercased()
                }
            }
            (resolvedProfile, limits) = Self.resolveH264ProfileAndLimits(profileID)
            encName = "VideoToolbox Low Latency"
        }

        bitrateLock.withLock {
            self.maxBitrateCapBps = capBps
            self.fixedBenchmarkBitrateBps = fixedBps
            self.targetBitrateBps = initialBitrateBps
            self.pendingBitrateBps = nil
        }
        encodeLock.withLock {
            self.isHEVC = negotiatedHEVC
            self.targetFps = max(1, options.fps)
            self.profileLevel = resolvedProfile
            self.encoderDisplayName = encName
        }
        keyFrameLock.withLock {
            self.pendingKeyFrame = true
        }

        try await onNegotiated?(limits)
        guard !closed else { throw MediaError("Session closed.") }

        negotiatedHostIPs = options.hostIPs
        if stats.audio_enabled != 0 {
            enableAudioPipeline()
        }

        negotiationComplete = true
        let fireConnected = pendingConnectedCallback && connected
        pendingConnectedCallback = false
        if fireConnected {
            onConnected?()
        }

        return MediaTransportAnswerResult(sdp: answerSDP, captureLimits: limits)
    }

    @MainActor
    func renegotiateAudio(offerSDP: String) async throws -> String? {
        guard !closed, negotiationComplete, let activeRTC = rtc, !negotiatedHostIPs.isEmpty else {
            return nil
        }

        let (rc, answerSDP) = Self.callOfferAPI(offerSDP: offerSDP, hostIPs: negotiatedHostIPs) { offerPtr, ips, count, buf, cap in
            tailrtc_renegotiate_offer(activeRTC, offerPtr, ips, count, buf, cap)
        }
        guard rc == 0 else {
            throw MediaError("TailRTC failed to renegotiate audio offer (rc=\(rc)).")
        }

        var stats = tailrtc_stats_t()
        tailrtc_get_stats(activeRTC, &stats)
        if stats.audio_enabled != 0 {
            enableAudioPipeline()
        } else {
            disableAudioPipeline()
        }

        return answerSDP
    }

    @MainActor
    func updateStream(maxBitrateMbps: Int?, updateBitrate: Bool, fps: Int?) -> Bool {
        guard !closed, negotiationComplete else { return false }
        let activeRTC: OpaquePointer? = encodeLock.withLock {
            if let fps, fps > 0 {
                targetFps = fps
                smoothedEncodeFps = min(smoothedEncodeFps, Double(fps))
            }
            return rtc
        }
        var shouldUpdateLimits = false
        var newCapBps = 0
        bitrateLock.withLock {
            if updateBitrate {
                let capMbps = min(max(maxBitrateMbps ?? 25, 1), 50)
                newCapBps = capMbps * 1_000_000
                maxBitrateCapBps = newCapBps
                let currentEffectiveBps = pendingBitrateBps ?? targetBitrateBps
                if currentEffectiveBps > newCapBps {
                    targetBitrateBps = newCapBps
                    pendingBitrateBps = newCapBps
                } else if targetBitrateBps > newCapBps {
                    targetBitrateBps = newCapBps
                }
                if fixedBenchmarkBitrateBps == nil {
                    shouldUpdateLimits = true
                }
            }
        }
        if shouldUpdateLimits, let activeRTC {
            tailrtc_set_bitrate_limits(activeRTC, 300_000, UInt32(newCapBps))
        }
        return true
    }

    @MainActor
    @discardableResult
    func sendDataChannelText(_ text: String) -> Bool {
        guard !closed else { return false }
        let activeRTC: OpaquePointer? = encodeLock.withLock { isClosed ? nil : rtc }
        guard let activeRTC else { return false }
        let utf8 = Array(text.utf8)
        if utf8.isEmpty {
            return tailrtc_send_datachannel(activeRTC, "", 0) == 0
        }
        return utf8.withUnsafeBufferPointer { buf in
            buf.baseAddress!.withMemoryRebound(to: CChar.self, capacity: buf.count) { cptr in
                tailrtc_send_datachannel(activeRTC, cptr, buf.count) == 0
            }
        }
    }

    private func encoderSnapshot() -> (width: Int, height: Int, frames: Int, fps: Double, name: String) {
        encodeLock.withLock {
            let elapsedSec = lastFrameUptimeNs > firstFrameUptimeNs
                ? Double(lastFrameUptimeNs - firstFrameUptimeNs) / 1_000_000_000.0
                : 0.0
            let avgFps = elapsedSec > 0.05 ? Double(framesEncoded) / elapsedSec : 0.0
            return (Int(vtWidth), Int(vtHeight), framesEncoded, avgFps, encoderDisplayName)
        }
    }

    @MainActor
    func snapshot() async -> MediaTransportSessionSnapshot {
        guard !closed, let rtc else {
            return MediaTransportSessionSnapshot(
                connectionState: "closed",
                iceState: "closed",
                encoder: nil,
                width: nil,
                height: nil,
                framesEncoded: nil,
                fps: nil
            )
        }
        var st = tailrtc_stats_t()
        tailrtc_get_stats(rtc, &st)
        let encSnap = encoderSnapshot()
        return MediaTransportSessionSnapshot(
            connectionState: st.connected != 0 ? "connected" : "connecting",
            iceState: st.ice_connected != 0 ? "connected" : "checking",
            encoder: encSnap.name,
            width: encSnap.width > 0 ? encSnap.width : nil,
            height: encSnap.height > 0 ? encSnap.height : nil,
            framesEncoded: encSnap.frames,
            fps: encSnap.fps
        )
    }

    @MainActor
    func stats(includeExtended: Bool) async -> [String: Any] {
        guard !closed, let rtc else { return [:] }
        var st = tailrtc_stats_t()
        tailrtc_get_stats(rtc, &st)
        let encSnap = encoderSnapshot()
        let currentTargetBps = bitrateLock.withLock { targetBitrateBps }

        var result: [String: Any] = [
            "encoderImplementation": encSnap.name,
            "powerEfficientEncoder": true,
            "framesPerSecond": encSnap.fps,
            "frameWidth": encSnap.width,
            "frameHeight": encSnap.height,
            "framesEncoded": encSnap.frames,
            "qualityLimitationReason": "none"
        ]
        if includeExtended {
            result["framesSent"] = Int(st.frames_sent)
            result["keyFramesEncoded"] = Int(st.keyframes_sent)
            result["packetsSent"] = Int(st.packets_sent)
            result["bytesSent"] = Int(st.bytes_sent)
            result["pliCount"] = Int(st.pli_count)
            result["nackCount"] = Int(st.nack_count)
            result["retransmittedPacketsSent"] = Int(st.retransmitted_packets_sent)
            result["retransmittedBytesSent"] = Int(st.retransmitted_bytes_sent)
            result["currentRoundTripTime"] = st.rtt_ms / 1000.0
            result["availableOutgoingBitrate"] = Double(st.available_outgoing_bitrate_bps)
            result["targetBitrate"] = Int(st.target_bitrate_bps > 0 ? st.target_bitrate_bps : UInt32(currentTargetBps))
            if st.audio_enabled != 0 || st.audio_packets_sent > 0 {
                result["audioPacketsSent"] = Int(st.audio_packets_sent)
                result["audioBytesSent"] = Int(st.audio_bytes_sent)
            }
        }
        return result
    }

    @MainActor
    func close() {
        guard !closed else { return }
        closed = true
        endPacerSessionIfNeeded()
        connected = false
        pendingConnectedCallback = false
        disableAudioPipeline()

        let (encoderToInvalidate, activeRTC): (OwnedVTEncoder?, OpaquePointer?) = encodeLock.withLock {
            isClosed = true
            let enc = vtEncoder
            vtEncoder = nil
            let r = rtc
            rtc = nil
            return (enc, r)
        }
        encoderToInvalidate?.invalidateAndRelease()
        callbackBox?.detach()
        if let activeRTC {
            tailrtc_destroy(activeRTC)
        }
        if let ptr = callbackBoxPtr {
            callbackBoxPtr = nil
            callbackBox = nil
            ptr.release()
        }
    }

    private static func resolveHEVCLimits(fmtp: String) -> CaptureLimits {
        var levelId: Int?
        var maxRecvLevelId: Int?
        for part in fmtp.split(separator: ";") {
            let kv = part.trimmingCharacters(in: .whitespaces).split(separator: "=", maxSplits: 1)
            guard kv.count == 2,
                  let val = Int(kv[1].trimmingCharacters(in: .whitespaces)) else { continue }
            switch kv[0].trimmingCharacters(in: .whitespaces).lowercased() {
            case "max-recv-level-id": maxRecvLevelId = val
            case "level-id": levelId = val
            default: break
            }
        }
        if let level = maxRecvLevelId ?? levelId {
            let key = CaptureLimits.hevcLevels.keys.filter { $0 <= level }.max() ?? CaptureLimits.hevcLevels.keys.min()!
            return CaptureLimits.hevcLevels[key]!
        }
        return CaptureLimits.hevcLevels[153]!
    }

    private static func resolveH264ProfileAndLimits(_ profileID: String) -> (CFString, CaptureLimits) {
        let lower = profileID.lowercased()
        let levelHex = lower.count == 6 ? String(lower.suffix(2)) : "32"
        let limits = (H264HighLevel.formats["6400" + levelHex] ?? H264HighLevel.formats["640032"]!).captureLimits

        let profileIdc = lower.count == 6 ? String(lower.prefix(2)) : "64"
        let vtProfile: CFString
        switch profileIdc {
        case "42":
            switch levelHex {
            case "1e": vtProfile = kVTProfileLevel_H264_Baseline_3_0
            case "1f": vtProfile = kVTProfileLevel_H264_Baseline_3_1
            case "20": vtProfile = kVTProfileLevel_H264_Baseline_3_2
            case "28": vtProfile = kVTProfileLevel_H264_Baseline_4_0
            case "29": vtProfile = kVTProfileLevel_H264_Baseline_4_1
            case "2a": vtProfile = kVTProfileLevel_H264_Baseline_4_2
            case "32": vtProfile = kVTProfileLevel_H264_Baseline_5_0
            case "33": vtProfile = kVTProfileLevel_H264_Baseline_5_1
            case "34": vtProfile = kVTProfileLevel_H264_Baseline_5_2
            default:   vtProfile = kVTProfileLevel_H264_Baseline_AutoLevel
            }
        case "4d":
            switch levelHex {
            case "1e": vtProfile = kVTProfileLevel_H264_Main_3_0
            case "1f": vtProfile = kVTProfileLevel_H264_Main_3_1
            case "20": vtProfile = kVTProfileLevel_H264_Main_3_2
            case "28": vtProfile = kVTProfileLevel_H264_Main_4_0
            case "29": vtProfile = kVTProfileLevel_H264_Main_4_1
            case "2a": vtProfile = kVTProfileLevel_H264_Main_4_2
            case "32": vtProfile = kVTProfileLevel_H264_Main_5_0
            case "33": vtProfile = kVTProfileLevel_H264_Main_5_1
            case "34": vtProfile = kVTProfileLevel_H264_Main_5_2
            default:   vtProfile = kVTProfileLevel_H264_Main_AutoLevel
            }
        case "64":
            vtProfile = (H264HighLevel.formats["6400" + levelHex] ?? H264HighLevel.formats["640032"]!).profile
        default:
            vtProfile = kVTProfileLevel_H264_Baseline_AutoLevel
        }
        return (vtProfile, limits)
    }

    private func applyBitrateProperties(_ vtSession: VTCompressionSession, bps: Int, isFixed: Bool = false) {
        // Reserve headroom for RTP/SRTP/UDP/RTX overhead and VideoToolbox low-latency rate-control
        // overshoot so wire throughput tracks BWE cleanly under bottleneck links.
        let effectiveBps = isFixed ? bps : Int(Double(bps) * 0.80)
        let clamped = max(300_000, effectiveBps)
        _ = VTSessionSetProperty(
            vtSession,
            key: kVTCompressionPropertyKey_AverageBitRate,
            value: NSNumber(value: clamped)
        )
        let bytesPerSecLimit = max(45_000, Int(Double(clamped) / 8.0 * 1.20))
        let dataRateLimits: [NSNumber] = [NSNumber(value: bytesPerSecLimit), NSNumber(value: 1.0)]
        _ = VTSessionSetProperty(
            vtSession,
            key: kVTCompressionPropertyKey_DataRateLimits,
            value: dataRateLimits as CFArray
        )
    }

    private func enqueueTargetBitrate(_ bps: Int) {
        guard bps > 0 else { return }
        let dropped = bitrateLock.withLock { () -> Bool in
            guard fixedBenchmarkBitrateBps == nil else { return false }
            let effectivePrev = min(targetBitrateBps, maxBitrateCapBps)
            let clamped = min(max(bps, 300_000), maxBitrateCapBps)
            targetBitrateBps = clamped
            pendingBitrateBps = clamped
            return effectivePrev > 0 && clamped * 100 <= effectivePrev * 95
        }
        if dropped {
            HTTPTransferPacer.shared.noteCongestion()
        }
    }

    private static let forceKeyFrameProps: CFDictionary = [
        kVTEncodeFrameOptionKey_ForceKeyFrame: kCFBooleanTrue!
    ] as CFDictionary

    private func ensureEncoderLocked(
        width: Int32,
        height: Int32
    ) -> (session: VTCompressionSession?, oldEncoder: OwnedVTEncoder?) {
        if let vtEncoder, vtWidth == width, vtHeight == height {
            return (vtEncoder.session, nil)
        }
        let oldEncoder = vtEncoder
        vtEncoder = nil
        vtWidth = 0
        vtHeight = 0

        let codecType: CMVideoCodecType = isHEVC ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264
        let lowLatencySpec: [CFString: Any] = [
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true,
            kVTVideoEncoderSpecification_EnableLowLatencyRateControl: true
        ]
        let fallbackSpec: [CFString: Any] = [
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true
        ]
        let attrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
            kCVPixelBufferIOSurfacePropertiesKey: [:]
        ]

        let encBox = TailRTCCallbackBox(session: self)
        let encBoxRef = Unmanaged.passRetained(encBox)
        let refcon = encBoxRef.toOpaque()
        var newSession: VTCompressionSession?
        var status = VTCompressionSessionCreate(
            allocator: nil,
            width: width,
            height: height,
            codecType: codecType,
            encoderSpecification: lowLatencySpec as CFDictionary,
            imageBufferAttributes: attrs as CFDictionary,
            compressedDataAllocator: nil,
            outputCallback: tailrtcVTOutputCallback,
            refcon: refcon,
            compressionSessionOut: &newSession
        )
        if status != noErr || newSession == nil {
            newSession = nil
            status = VTCompressionSessionCreate(
                allocator: nil,
                width: width,
                height: height,
                codecType: codecType,
                encoderSpecification: fallbackSpec as CFDictionary,
                imageBufferAttributes: attrs as CFDictionary,
                compressedDataAllocator: nil,
                outputCallback: tailrtcVTOutputCallback,
                refcon: refcon,
                compressionSessionOut: &newSession
            )
        }
        guard status == noErr, let created = newSession else {
            encBox.detach()
            encBoxRef.release()
            return (nil, oldEncoder)
        }

        let initExpectedFps = min(12, max(1, targetFps))
        let coreProps: [(CFString, CFTypeRef)] = [
            (kVTCompressionPropertyKey_RealTime, kCFBooleanTrue),
            (kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse),
            (kVTCompressionPropertyKey_ProfileLevel, profileLevel),
            (kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2),
            (kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2),
            (kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2),
            (kVTCompressionPropertyKey_ExpectedFrameRate, NSNumber(value: initExpectedFps)),
            (kVTCompressionPropertyKey_MaxKeyFrameInterval, NSNumber(value: 7200)),
            (kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, NSNumber(value: 240))
        ]
        for (key, value) in coreProps {
            _ = VTSessionSetProperty(created, key: key, value: value)
        }
        let (initBps, initFixed) = bitrateLock.withLock { (targetBitrateBps, fixedBenchmarkBitrateBps != nil) }
        applyBitrateProperties(created, bps: initBps, isFixed: initFixed)

        let optionalProps: [(CFString, CFTypeRef)] = [
            (kVTCompressionPropertyKey_MaxFrameDelayCount, NSNumber(value: 0)),
            (kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue)
        ]
        for (key, value) in optionalProps {
            _ = VTSessionSetProperty(created, key: key, value: value)
        }

        VTCompressionSessionPrepareToEncodeFrames(created)

        vtEncoder = OwnedVTEncoder(session: created, callbackBox: encBox, callbackBoxRef: encBoxRef)
        vtWidth = width
        vtHeight = height
        lastEncodeTimestampNs = 0
        smoothedEncodeFps = Double(initExpectedFps)
        appliedExpectedFps = initExpectedFps
        return (created, oldEncoder)
    }

    func pushVideoFrame(_ pixelBuffer: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool) {
        let width = Int32(CVPixelBufferGetWidth(pixelBuffer))
        let height = Int32(CVPixelBufferGetHeight(pixelBuffer))
        guard width > 0, height > 0 else { return }

        let (session, oldEncoder, shouldForceKF, frameDurationNs, expectedFpsUpdate): (VTCompressionSession?, OwnedVTEncoder?, Bool, Int64, Int?) = encodeLock.withLock {
            guard !isClosed, rtc != nil else { return (nil, nil, false, 0, nil) }
            let (enc, old) = ensureEncoderLocked(width: width, height: height)
            let kf = keyFrameLock.withLock { () -> Bool in
                let result = forceKeyFrame || pendingKeyFrame
                pendingKeyFrame = false
                return result
            }
            guard enc != nil else { return (nil, old, kf, 0, nil) }

            let encFps = max(1, targetFps)
            let minDeltaNs = Int64(1_000_000_000 / encFps)
            let clampedDeltaNs: Int64
            if lastEncodeTimestampNs > 0 && timestampNs > lastEncodeTimestampNs {
                let deltaNs = timestampNs - lastEncodeTimestampNs
                clampedDeltaNs = min(max(deltaNs, minDeltaNs), max(minDeltaNs, 250_000_000))
                let instFps = 1_000_000_000.0 / Double(clampedDeltaNs)
                if deltaNs >= 500_000_000 {
                    smoothedEncodeFps = min(smoothedEncodeFps, 1_000_000_000.0 / Double(deltaNs))
                } else if instFps > smoothedEncodeFps {
                    if !kf {
                        smoothedEncodeFps = instFps >= smoothedEncodeFps * 1.5
                            ? instFps
                            : 0.5 * instFps + 0.5 * smoothedEncodeFps
                    }
                } else {
                    smoothedEncodeFps = 0.15 * instFps + 0.85 * smoothedEncodeFps
                }
            } else {
                clampedDeltaNs = minDeltaNs
            }
            if timestampNs > lastEncodeTimestampNs {
                lastEncodeTimestampNs = timestampNs
            }

            let desiredExpectedFps = min(encFps, max(min(12, encFps), Int(smoothedEncodeFps.rounded())))
            let nextExpectedFps: Int?
            if abs(desiredExpectedFps - appliedExpectedFps) >= 4 ||
                ((kf || appliedExpectedFps > encFps) && desiredExpectedFps != appliedExpectedFps) {
                appliedExpectedFps = desiredExpectedFps
                nextExpectedFps = desiredExpectedFps
            } else {
                nextExpectedFps = nil
            }
            return (enc, old, kf, clampedDeltaNs, nextExpectedFps)
        }

        if let oldEncoder {
            oldEncoder.invalidateAndRelease()
        }
        guard let session else { return }

        // Apply any pending BWE bitrate / dynamic FPS updates OUTSIDE encodeLock on the encoder submission thread.
        let newBps: Int? = bitrateLock.withLock {
            let b = pendingBitrateBps
            pendingBitrateBps = nil
            return b
        }
        if let newBps {
            applyBitrateProperties(session, bps: newBps)
        }
        if let expectedFpsUpdate {
            _ = VTSessionSetProperty(
                session,
                key: kVTCompressionPropertyKey_ExpectedFrameRate,
                value: NSNumber(value: expectedFpsUpdate)
            )
        }

        let pts = CMTime(value: timestampNs, timescale: 1_000_000_000)
        let frameDuration = CMTime(value: frameDurationNs, timescale: 1_000_000_000)
        let encStatus = VTCompressionSessionEncodeFrame(
            session,
            imageBuffer: pixelBuffer,
            presentationTimeStamp: pts,
            duration: frameDuration,
            frameProperties: shouldForceKF ? Self.forceKeyFrameProps : nil,
            sourceFrameRefcon: nil,
            infoFlagsOut: nil
        )
        if encStatus != noErr && shouldForceKF {
            armKeyFrame()
        }
    }

    fileprivate func handleEncodedSample(_ sample: CMSampleBuffer, rtpTs90k: UInt32) {
        guard let block = CMSampleBufferGetDataBuffer(sample),
              let format = CMSampleBufferGetFormatDescription(sample) else { return }

        let isKeyframe: Bool = {
            guard let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false),
                  CFArrayGetCount(attachments) > 0,
                  let dictPtr = CFArrayGetValueAtIndex(attachments, 0) else {
                return true
            }
            let dict = Unmanaged<CFDictionary>.fromOpaque(dictPtr).takeUnretainedValue()
            let keyPtr = Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque()
            guard let valPtr = CFDictionaryGetValue(dict, keyPtr) else {
                return true
            }
            let cfBool = Unmanaged<CFBoolean>.fromOpaque(valPtr).takeUnretainedValue()
            return !CFBooleanGetValue(cfBool)
        }()

        let sampleIsHEVC = CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC

        var vpsPtr: UnsafePointer<UInt8>? = nil
        var vpsLen: Int = 0
        var spsPtr: UnsafePointer<UInt8>? = nil
        var spsLen: Int = 0
        var ppsPtr: UnsafePointer<UInt8>? = nil
        var ppsLen: Int = 0

        if isKeyframe {
            if sampleIsHEVC {
                var paramCount: Int = 0
                _ = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                    format, parameterSetIndex: 0,
                    parameterSetPointerOut: nil, parameterSetSizeOut: nil,
                    parameterSetCountOut: &paramCount, nalUnitHeaderLengthOut: nil
                )
                for idx in 0..<min(paramCount, 8) {
                    var p: UnsafePointer<UInt8>? = nil
                    var l: Int = 0
                    if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                        format, parameterSetIndex: idx,
                        parameterSetPointerOut: &p, parameterSetSizeOut: &l,
                        parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil
                    ) == noErr, let p, l >= 2 {
                        let nalType = (p[0] >> 1) & 0x3F
                        if nalType == 32 && vpsPtr == nil {
                            vpsPtr = p; vpsLen = l
                        } else if nalType == 33 && spsPtr == nil {
                            spsPtr = p; spsLen = l
                        } else if nalType == 34 && ppsPtr == nil {
                            ppsPtr = p; ppsLen = l
                        }
                    }
                }
            } else {
                _ = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    format, parameterSetIndex: 0,
                    parameterSetPointerOut: &spsPtr, parameterSetSizeOut: &spsLen,
                    parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil
                )
                _ = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    format, parameterSetIndex: 1,
                    parameterSetPointerOut: &ppsPtr, parameterSetSizeOut: &ppsLen,
                    parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil
                )
            }
        }

        var lengthAtOffset: Int = 0
        var totalLen: Int = 0
        var dataPtr: UnsafeMutablePointer<CChar>? = nil
        let ptrStatus = CMBlockBufferGetDataPointer(
            block,
            atOffset: 0,
            lengthAtOffsetOut: &lengthAtOffset,
            totalLengthOut: &totalLen,
            dataPointerOut: &dataPtr
        )
        let isContiguous = (ptrStatus == kCMBlockBufferNoErr && dataPtr != nil && lengthAtOffset == totalLen && totalLen > 0)
        if !isContiguous {
            totalLen = CMBlockBufferGetDataLength(block)
            guard totalLen > 0 else { return }
        }

        let nowNs = DispatchTime.now().uptimeNanoseconds
        encodeLock.withLock {
            guard !isClosed, let activeRTC = self.rtc else { return }
            var frame = tailrtc_video_frame_t()
            frame.codec = sampleIsHEVC ? TAILRTC_CODEC_H265 : TAILRTC_CODEC_H264
            frame.len = totalLen
            frame.is_avcc = 1
            frame.rtp_timestamp_90khz = rtpTs90k
            frame.is_keyframe = isKeyframe ? 1 : 0
            frame.vps = vpsPtr
            frame.vps_len = vpsLen
            frame.sps = spsPtr
            frame.sps_len = spsLen
            frame.pps = ppsPtr
            frame.pps_len = ppsLen

            let sendRc: Int32
            if isContiguous, let dataPtr {
                sendRc = dataPtr.withMemoryRebound(to: UInt8.self, capacity: totalLen) { u8Ptr in
                    frame.data = UnsafePointer(u8Ptr)
                    return tailrtc_send_video_frame_ex(activeRTC, &frame)
                }
            } else {
                if contiguousScratch.count < totalLen {
                    contiguousScratch = [UInt8](repeating: 0, count: totalLen)
                }
                let copyStatus = contiguousScratch.withUnsafeMutableBytes { dst in
                    CMBlockBufferCopyDataBytes(
                        block,
                        atOffset: 0,
                        dataLength: totalLen,
                        destination: dst.baseAddress!
                    )
                }
                guard copyStatus == kCMBlockBufferNoErr else { return }
                sendRc = contiguousScratch.withUnsafeBufferPointer { buf in
                    frame.data = buf.baseAddress
                    return tailrtc_send_video_frame_ex(activeRTC, &frame)
                }
            }
            if sendRc <= 0 {
                keyFrameLock.withLock {
                    pendingKeyFrame = true
                }
                return
            }
            if firstFrameUptimeNs == 0 {
                firstFrameUptimeNs = nowNs
            }
            lastFrameUptimeNs = nowNs
            framesEncoded += 1
        }
    }

    func pushAudioPCM(_ interleavedInt16: UnsafeBufferPointer<Int16>, hostTime _: UInt64) {
        let activeRTC: OpaquePointer? = encodeLock.withLock { isClosed ? nil : rtc }
        guard let activeRTC else { return }
        audioLock.withLock {
            guard let encoder = opusEncoder else { return }
            let nowNs = DispatchTime.now().uptimeNanoseconds
            if lastAudioHostTimeNs != 0 && nowNs > lastAudioHostTimeNs {
                let gapNs = nowNs - lastAudioHostTimeNs
                if gapNs > 100_000_000 {
                    audioRtpTimestamp &+= Self.samples48k(forNanoseconds: gapNs)
                    lastAudioHostTimeNs = nowNs
                }
            }
            encoder.pushPCM(interleavedInt16) { opusPtr, opusLen in
                let ts = audioRtpTimestamp
                audioRtpTimestamp &+= UInt32(AudioToolboxOpusEncoder.frameCountPerPacket)
                lastAudioHostTimeNs = nowNs
                _ = tailrtc_send_audio_packet(activeRTC, opusPtr, opusLen, ts)
            }
        }
    }
}
