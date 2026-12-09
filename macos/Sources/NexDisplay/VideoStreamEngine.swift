import AppKit
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import IOKit.pwr_mgt
import ScreenCaptureKit
import VideoToolbox

/// Hardware-accelerated screen capture (ScreenCaptureKit) + VideoToolbox H.264/HEVC encoder
/// emitting Annex-B access units strictly matching protocol/nex_display_ipc.h VIDEO_AU (0x90).
final class VideoStreamEngine: NSObject, SCStreamOutput, SCStreamDelegate {
    private var scStream: SCStream?
    private var vtSession: VTCompressionSession?
    private let videoQueue = DispatchQueue(label: "com.nex.display.video", qos: .userInteractive)
    private let stateLock = NSLock()

    private var activeDisplayID: String?
    private var activeCodec: String = "h264"
    private var requestedWidth: Int = 0
    private var requestedHeight: Int = 0
    private var width: Int = 1280
    private var height: Int = 800
    private var fps: Int = 30
    private var bitrateBps: Int = 6_000_000
    private var paused: Bool = false
    private var forceNextIDR: Bool = true
    private var wantsStreaming: Bool = false
    private var needsRestartOnUnlock: Bool = false
    private var displaySleepAssertionID: IOPMAssertionID = 0
    private var startTimeNs: UInt64 = DispatchTime.now().uptimeNanoseconds
    private var distObservers: [NSObjectProtocol] = []
    private var wsObservers: [NSObjectProtocol] = []

    var onEncodedAU: ((_ codec: String, _ isIDR: Bool, _ ptsUs: UInt64, _ durationUs: UInt32, _ width: UInt16, _ height: UInt16, _ annexB: Data) -> Void)?
    var onStreamError: ((_ code: String, _ message: String, _ fatal: Bool) -> Void)?

    override init() {
        super.init()
        let dnc = DistributedNotificationCenter.default()
        distObservers.append(
            dnc.addObserver(forName: NSNotification.Name("com.apple.screenIsLocked"), object: nil, queue: nil) { [weak self] _ in
                self?.handleScreenLocked()
            }
        )
        distObservers.append(
            dnc.addObserver(forName: NSNotification.Name("com.apple.screenIsUnlocked"), object: nil, queue: nil) { [weak self] _ in
                self?.scheduleRestartIfNeeded()
            }
        )

        let wnc = NSWorkspace.shared.notificationCenter
        wsObservers.append(
            wnc.addObserver(forName: NSWorkspace.screensDidWakeNotification, object: nil, queue: nil) { [weak self] _ in
                self?.scheduleRestartIfNeeded()
            }
        )
        wsObservers.append(
            wnc.addObserver(forName: NSWorkspace.didWakeNotification, object: nil, queue: nil) { [weak self] _ in
                self?.scheduleRestartIfNeeded()
            }
        )
    }

    deinit {
        let dnc = DistributedNotificationCenter.default()
        for obs in distObservers { dnc.removeObserver(obs) }
        let wnc = NSWorkspace.shared.notificationCenter
        for obs in wsObservers { wnc.removeObserver(obs) }
        releaseDisplaySleepAssertion()
    }

    static func isScreenLocked() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else {
            return false
        }
        return (dict["CGSSessionScreenIsLocked"] as? Bool) ?? false
    }

    private func acquireDisplaySleepAssertion() {
        stateLock.lock()
        let alreadyHeld = (displaySleepAssertionID != 0)
        stateLock.unlock()
        if alreadyHeld { return }

        var aid: IOPMAssertionID = 0
        let status = IOPMAssertionCreateWithName(
            kIOPMAssertionTypePreventUserIdleDisplaySleep as CFString,
            IOPMAssertionLevel(kIOPMAssertionLevelOn),
            "NexDisplay active screen stream" as CFString,
            &aid
        )
        if status == kIOReturnSuccess {
            stateLock.lock()
            if displaySleepAssertionID == 0 {
                displaySleepAssertionID = aid
                aid = 0
            }
            stateLock.unlock()
            if aid != 0 {
                IOPMAssertionRelease(aid)
            }
        }
    }

    private func releaseDisplaySleepAssertion() {
        stateLock.lock()
        let aid = displaySleepAssertionID
        displaySleepAssertionID = 0
        stateLock.unlock()
        if aid != 0 {
            IOPMAssertionRelease(aid)
        }
    }

    private func handleScreenLocked() {
        let (shouldNotify, cb) = stateLock.withLock { () -> (Bool, ((String, String, Bool) -> Void)?) in
            guard wantsStreaming else { return (false, nil) }
            needsRestartOnUnlock = true
            return (!paused, onStreamError)
        }
        if shouldNotify {
            cb?("screen_locked", "macOS screen is locked; unlock Mac to resume display streaming", false)
        }
    }

    private func scheduleRestartIfNeeded() {
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.5) { [weak self] in
            guard let self = self else { return }
            guard !Self.isScreenLocked() else { return }
            let params = self.stateLock.withLock { () -> (String?, String, Int, Int, Int, Int, Bool)? in
                guard self.wantsStreaming, (self.needsRestartOnUnlock || self.scStream == nil) else {
                    return nil
                }
                return (self.activeDisplayID, self.activeCodec, self.fps, self.bitrateBps, self.requestedWidth, self.requestedHeight, self.paused)
            }
            if let p = params {
                self.start(displayID: p.0, codec: p.1, maxFPS: p.2, bitrateBps: p.3, width: p.4, height: p.5, startPaused: p.6)
            }
        }
    }

    static func supportedCodecs() -> [[String: Any]] {
        [
            ["codec": "h264", "hardware": true, "software": false, "hw_driver": "videotoolbox", "accel": "hardware", "encoder": "videotoolbox_h264", "priority": 90],
            ["codec": "h265", "hardware": true, "software": false, "hw_driver": "videotoolbox", "accel": "hardware", "encoder": "videotoolbox_hevc", "priority": 100],
        ]
    }

    func isPaused() -> Bool {
        stateLock.withLock { paused }
    }

    func start(displayID: String?, codec: String, maxFPS: Int, bitrateBps: Int, width: Int = 0, height: Int = 0, startPaused: Bool = false) {
        stop()
        let disp = InputAndSnapshotController.resolveDisplay(displayID)
        // Use native backing pixel dimensions on HiDPI displays (e.g. 3840x2160 on 4K Retina @2x)
        // so text and UI render razor-sharp instead of downscaling to logical points (1920x1080).
        let nativeW = disp.physicalWidth > 0 ? disp.physicalWidth : disp.width
        let nativeH = disp.physicalHeight > 0 ? disp.physicalHeight : disp.height
        let targetW = width > 0 ? width : nativeW
        let targetH = height > 0 ? height : nativeH
        let normCodec = (codec.lowercased() == "h265" || codec.lowercased() == "hevc") ? "h265" : "h264"

        let alignedW = max(320, (targetW / 2) * 2)
        let alignedH = max(240, (targetH / 2) * 2)
        let clampedFPS = max(1, min(60, maxFPS > 0 ? maxFPS : 30))
        // Scale bitrate floor for HiDPI / 4K streams so high pixel counts stay crisp.
        let defaultBitrate: Int
        if alignedW * alignedH >= 3840 * 2160 {
            defaultBitrate = 18_000_000
        } else if alignedW * alignedH >= 2560 * 1440 {
            defaultBitrate = 12_000_000
        } else {
            defaultBitrate = 6_000_000
        }
        let effBitrate = max(500_000, bitrateBps > 0 ? max(bitrateBps, defaultBitrate) : defaultBitrate)

        let errCb: ((String, String, Bool) -> Void)? = stateLock.withLock {
            self.activeDisplayID = displayID
            self.activeCodec = normCodec
            self.requestedWidth = width
            self.requestedHeight = height
            self.width = alignedW
            self.height = alignedH
            self.fps = clampedFPS
            self.bitrateBps = effBitrate
            self.paused = startPaused
            self.forceNextIDR = true
            self.wantsStreaming = true
            self.needsRestartOnUnlock = false
            self.startTimeNs = DispatchTime.now().uptimeNanoseconds
            return self.onStreamError
        }

        if !startPaused {
            acquireDisplaySleepAssertion()
        }

        if Self.isScreenLocked() {
            stateLock.withLock {
                self.needsRestartOnUnlock = true
            }
            errCb?("screen_locked", "macOS screen is locked; unlock Mac to resume display streaming", false)
            return
        }

        setupVideoToolbox(width: alignedW, height: alignedH, codec: normCodec, fps: clampedFPS, bitrate: effBitrate)

        Task {
            do {
                let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
                guard let scDisplay = content.displays.first(where: { $0.displayID == disp.cgID }) ?? content.displays.first else {
                    return
                }
                let filter = SCContentFilter(display: scDisplay, excludingWindows: [])
                let cfg = SCStreamConfiguration()
                cfg.width = alignedW
                cfg.height = alignedH
                cfg.scalesToFit = true
                cfg.minimumFrameInterval = CMTime(value: 1, timescale: CMTimeScale(clampedFPS))
                cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                cfg.showsCursor = true
                cfg.queueDepth = 3

                let stream = SCStream(filter: filter, configuration: cfg, delegate: self)
                try stream.addStreamOutput(self, type: .screen, sampleHandlerQueue: videoQueue)
                try await stream.startCapture()
                self.setStream(stream)
            } catch {
                fputs("NexDisplay SCStream start failed: \(error)\n", stderr)
                let cb = self.stateLock.withLock { () -> ((String, String, Bool) -> Void)? in
                    self.needsRestartOnUnlock = true
                    return self.onStreamError
                }
                if Self.isScreenLocked() {
                    cb?("screen_locked", "macOS screen is locked; unlock Mac to resume display streaming", false)
                } else {
                    cb?("stream_start_failed", error.localizedDescription, false)
                }
            }
        }
    }

    private func setStream(_ stream: SCStream) {
        stateLock.withLock {
            self.scStream = stream
            self.needsRestartOnUnlock = false
        }
    }

    func stop() {
        stateLock.lock()
        wantsStreaming = false
        needsRestartOnUnlock = false
        let stream = scStream
        scStream = nil
        let vt = vtSession
        vtSession = nil
        stateLock.unlock()

        releaseDisplaySleepAssertion()

        if let s = stream {
            Task { try? await s.stopCapture() }
        }
        if let vt = vt {
            VTCompressionSessionInvalidate(vt)
        }
    }

    func setPaused(_ p: Bool) {
        let needRestart = stateLock.withLock { () -> Bool in
            paused = p
            if !p {
                forceNextIDR = true
                return wantsStreaming && (needsRestartOnUnlock || scStream == nil)
            }
            return false
        }
        if p {
            releaseDisplaySleepAssertion()
        } else {
            acquireDisplaySleepAssertion()
            if needRestart {
                scheduleRestartIfNeeded()
            }
        }
    }

    func requestIDR() {
        stateLock.lock()
        forceNextIDR = true
        stateLock.unlock()
    }

    func setBitrate(_ bps: Int) {
        stateLock.lock()
        bitrateBps = max(300_000, bps)
        let vt = vtSession
        stateLock.unlock()
        if let vt = vt {
            VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_AverageBitRate, value: NSNumber(value: bps))
        }
    }

    func setFPS(_ newFPS: Int) {
        let clamped = max(1, min(60, newFPS))
        let snap = stateLock.withLock { () -> (String?, String, Int, Int, Int, Bool) in
            self.fps = clamped
            return (self.activeDisplayID, self.activeCodec, self.bitrateBps, self.width, self.height, self.paused)
        }
        start(displayID: snap.0, codec: snap.1, maxFPS: clamped, bitrateBps: snap.2, width: snap.3, height: snap.4, startPaused: snap.5)
    }

    func resize(width newW: Int, height newH: Int) {
        let snap = stateLock.withLock { () -> (String?, String, Int, Int, Bool) in
            (self.activeDisplayID, self.activeCodec, self.fps, self.bitrateBps, self.paused)
        }
        start(displayID: snap.0, codec: snap.1, maxFPS: snap.2, bitrateBps: snap.3, width: newW, height: newH, startPaused: snap.4)
    }

    private func setupVideoToolbox(width: Int, height: Int, codec: String, fps: Int, bitrate: Int) {
        let codecType: CMVideoCodecType = (codec == "h265") ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264
        var session: VTCompressionSession?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let status = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: Int32(width),
            height: Int32(height),
            codecType: codecType,
            encoderSpecification: nil,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: vtOutputCallback,
            refcon: refcon,
            compressionSessionOut: &session
        )
        guard status == noErr, let vt = session else {
            fputs("NexDisplay VTCompressionSessionCreate failed: \(status)\n", stderr)
            return
        }
        VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_RealTime, value: kCFBooleanTrue)
        VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_AllowFrameReordering, value: kCFBooleanFalse)
        VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_ExpectedFrameRate, value: NSNumber(value: fps))
        VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_MaxKeyFrameInterval, value: NSNumber(value: fps * 2))
        VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_AverageBitRate, value: NSNumber(value: bitrate))
        if codec == "h264" {
            VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_ProfileLevel, value: kVTProfileLevel_H264_High_AutoLevel)
        } else {
            VTSessionSetProperty(vt, key: kVTCompressionPropertyKey_ProfileLevel, value: kVTProfileLevel_HEVC_Main_AutoLevel)
        }
        VTCompressionSessionPrepareToEncodeFrames(vt)

        stateLock.lock()
        vtSession = vt
        stateLock.unlock()
    }

    func stream(_ stream: SCStream, didStopWithError error: Error) {
        fputs("NexDisplay SCStream didStopWithError: \(error)\n", stderr)
        let cb = stateLock.withLock { () -> ((String, String, Bool) -> Void)? in
            if scStream === stream {
                scStream = nil
            }
            if wantsStreaming {
                needsRestartOnUnlock = true
            }
            return wantsStreaming ? onStreamError : nil
        }
        if Self.isScreenLocked() {
            cb?("screen_locked", "macOS screen is locked; unlock Mac to resume display streaming", false)
        } else {
            cb?("stream_interrupted", error.localizedDescription, false)
        }
    }

    func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, CMSampleBufferIsValid(sampleBuffer),
              let pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer)
        else { return }

        stateLock.lock()
        let isPaused = paused
        let vt = vtSession
        let wantIDR = forceNextIDR
        if wantIDR { forceNextIDR = false }
        let curFPS = fps
        stateLock.unlock()

        if isPaused { return }
        guard let vt = vt else { return }

        let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        let dur = CMTime(value: 1, timescale: CMTimeScale(max(1, curFPS)))
        var frameProps: CFDictionary? = nil
        if wantIDR {
            let dict: [CFString: Any] = [kVTEncodeFrameOptionKey_ForceKeyFrame: kCFBooleanTrue as Any]
            frameProps = dict as CFDictionary
        }
        VTCompressionSessionEncodeFrame(vt, imageBuffer: pixelBuffer, presentationTimeStamp: pts, duration: dur, frameProperties: frameProps, sourceFrameRefcon: nil, infoFlagsOut: nil)
    }

    fileprivate func handleEncodedSampleBuffer(_ sampleBuffer: CMSampleBuffer) {
        guard let dataBuffer = CMSampleBufferGetDataBuffer(sampleBuffer) else { return }
        let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[CFString: Any]]
        let notSync = (attachments?.first?[kCMSampleAttachmentKey_NotSync] as? Bool) ?? false
        let isIDR = !notSync

        stateLock.lock()
        let codec = activeCodec
        let w = UInt16(width)
        let h = UInt16(height)
        let curFPS = fps
        let startNs = startTimeNs
        let callback = onEncodedAU
        stateLock.unlock()

        guard let cb = callback else { return }

        var annexB = Data()
        let startCode: [UInt8] = [0x00, 0x00, 0x00, 0x01]

        // Prepend SPS/PPS (H.264) or VPS/SPS/PPS (HEVC) on every IDR frame for WebRTC decoding.
        if isIDR, let fmt = CMSampleBufferGetFormatDescription(sampleBuffer) {
            if codec == "h265" {
                var paramCount = 0
                CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil, parameterSetCountOut: &paramCount, nalUnitHeaderLengthOut: nil)
                for idx in 0..<paramCount {
                    var ptr: UnsafePointer<UInt8>?
                    var size = 0
                    if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, parameterSetIndex: idx, parameterSetPointerOut: &ptr, parameterSetSizeOut: &size, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil) == noErr,
                       let p = ptr {
                        annexB.append(contentsOf: startCode)
                        annexB.append(p, count: size)
                    }
                }
            } else {
                var paramCount = 0
                CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil, parameterSetCountOut: &paramCount, nalUnitHeaderLengthOut: nil)
                for idx in 0..<paramCount {
                    var ptr: UnsafePointer<UInt8>?
                    var size = 0
                    if CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, parameterSetIndex: idx, parameterSetPointerOut: &ptr, parameterSetSizeOut: &size, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil) == noErr,
                       let p = ptr {
                        annexB.append(contentsOf: startCode)
                        annexB.append(p, count: size)
                    }
                }
            }
        }

        // Convert length-prefixed AVCC/HVCC NAL units into Annex-B start-code stream.
        var totalLen = 0
        var dataPtr: UnsafeMutablePointer<Int8>?
        guard CMBlockBufferGetDataPointer(dataBuffer, atOffset: 0, lengthAtOffsetOut: nil, totalLengthOut: &totalLen, dataPointerOut: &dataPtr) == kCMBlockBufferNoErr,
              let base = dataPtr
        else { return }

        var offset = 0
        while offset + 4 <= totalLen {
            var nalLenBE: UInt32 = 0
            memcpy(&nalLenBE, base.advanced(by: offset), 4)
            let nalLen = Int(UInt32(bigEndian: nalLenBE))
            offset += 4
            if nalLen <= 0 || offset + nalLen > totalLen { break }
            annexB.append(contentsOf: startCode)
            base.advanced(by: offset).withMemoryRebound(to: UInt8.self, capacity: nalLen) { u8 in
                annexB.append(u8, count: nalLen)
            }
            offset += nalLen
        }

        let nowNs = DispatchTime.now().uptimeNanoseconds
        let ptsUs = (nowNs >= startNs) ? (nowNs - startNs) / 1000 : 0
        let durUs = UInt32(1_000_000 / max(1, curFPS))
        cb(codec, isIDR, ptsUs, durUs, w, h, annexB)
    }
}

private let vtOutputCallback: VTCompressionOutputCallback = { refcon, _, status, _, sampleBuffer in
    guard status == noErr, let refcon = refcon, let sb = sampleBuffer else { return }
    let engine = Unmanaged<VideoStreamEngine>.fromOpaque(refcon).takeUnretainedValue()
    engine.handleEncodedSampleBuffer(sb)
}
