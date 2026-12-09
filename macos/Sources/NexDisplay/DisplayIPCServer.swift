import Darwin
import Foundation

/// Serves the canonical nex-display binary IPC protocol (protocol/nex_display_ipc.h)
/// either by listening as a standalone macOS app on ~/.nex/display.sock OR dialing a
/// runner-provided --ipc-socket path.
final class DisplayIPCServer {
    private let socketPath: String
    private let engine = VideoStreamEngine()
    private let ioQueue = DispatchQueue(label: "com.nex.display.ipc", qos: .userInteractive)
    private let writeLock = NSLock()

    private var listenFD: Int32 = -1
    private var activeClientFD: Int32 = -1
    private var activeDisplayID: String?
    private var hasInitialized = false
    private var running = false

    var onClientCountChange: ((Int) -> Void)?
    var onStreamActiveChange: ((Bool) -> Void)?

    init(socketPath: String) {
        self.socketPath = socketPath
        self.engine.onEncodedAU = { [weak self] codec, isIDR, ptsUs, durUs, w, h, annexB in
            guard let self = self else { return }
            let frame = NexIPCWire.encodeVideoAU(
                codec: codec,
                isIDR: isIDR,
                isHardware: true,
                ptsUs: ptsUs,
                durationUs: durUs,
                width: w,
                height: h,
                annexBData: annexB
            )
            self.sendToActiveClient(frame)
        }
        self.engine.onStreamError = { [weak self] code, message, fatal in
            guard let self = self else { return }
            let frame = NexIPCWire.encodeJSONFrame(type: .error, object: [
                "code": code,
                "message": message,
                "fatal": fatal,
            ])
            self.sendToActiveClient(frame)
        }
    }

    func startListening() throws {
        let dir = (socketPath as NSString).deletingLastPathComponent
        try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        unlink(socketPath)

        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else {
            throw NSError(domain: "NexDisplay", code: Int(errno), userInfo: [NSLocalizedDescriptionKey: "socket() failed"])
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = socketPath.utf8CString
        withUnsafeMutableBytes(of: &addr.sun_path) { dst in
            bytes.withUnsafeBytes { src in
                let count = min(src.count, dst.count - 1)
                dst.copyBytes(from: src.prefix(count))
            }
        }
        let bindRes = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                bind(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bindRes == 0 else {
            close(fd)
            throw NSError(domain: "NexDisplay", code: Int(errno), userInfo: [NSLocalizedDescriptionKey: "bind(\(socketPath)) failed"])
        }
        chmod(socketPath, 0o600)
        guard listen(fd, 8) == 0 else {
            close(fd)
            throw NSError(domain: "NexDisplay", code: Int(errno), userInfo: [NSLocalizedDescriptionKey: "listen() failed"])
        }

        listenFD = fd
        running = true
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            self?.acceptLoop()
        }
    }

    /// CLI mode: connect to a runner-owned socket (`--ipc-socket <path>`).
    func connectToRunnerSocket() throws {
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else {
            throw NSError(domain: "NexDisplay", code: Int(errno), userInfo: [NSLocalizedDescriptionKey: "socket() failed"])
        }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = socketPath.utf8CString
        withUnsafeMutableBytes(of: &addr.sun_path) { dst in
            bytes.withUnsafeBytes { src in
                let count = min(src.count, dst.count - 1)
                dst.copyBytes(from: src.prefix(count))
            }
        }
        let res = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard res == 0 else {
            close(fd)
            throw NSError(domain: "NexDisplay", code: Int(errno), userInfo: [NSLocalizedDescriptionKey: "connect(\(socketPath)) failed"])
        }
        handleClient(fd: fd)
    }

    func stop() {
        running = false
        engine.stop()
        writeLock.lock()
        let cfd = activeClientFD
        activeClientFD = -1
        writeLock.unlock()
        if cfd >= 0 { close(cfd) }
        if listenFD >= 0 {
            close(listenFD)
            listenFD = -1
            unlink(socketPath)
        }
    }

    func emergencyStop() {
        engine.stop()
        DispatchQueue.main.async { self.onStreamActiveChange?(false) }
    }

    private func acceptLoop() {
        while running && listenFD >= 0 {
            let cfd = accept(listenFD, nil, nil)
            if cfd < 0 {
                if !running { break }
                continue
            }
            ioQueue.async { [weak self] in
                self?.handleClient(fd: cfd)
            }
        }
    }

    private func handleClient(fd: Int32) {
        writeLock.lock()
        let prev = activeClientFD
        activeClientFD = fd
        writeLock.unlock()
        if prev >= 0 { close(prev) }

        DispatchQueue.main.async { self.onClientCountChange?(1) }

        defer {
            engine.stop()
            hasInitialized = false
            writeLock.lock()
            if activeClientFD == fd { activeClientFD = -1 }
            writeLock.unlock()
            close(fd)
            DispatchQueue.main.async {
                self.onClientCountChange?(0)
                self.onStreamActiveChange?(false)
            }
        }

        while let frame = readFrame(fd: fd) {
            handleFrame(frame, fd: fd)
        }
    }

    private func handleFrame(_ frame: NexIPCFrame, fd: Int32) {
        guard let msg = NexIPCMsgType(rawValue: frame.type) else { return }
        switch msg {
        case .`init`:
            let obj = (try? JSONSerialization.jsonObject(with: frame.payload)) as? [String: Any] ?? [:]
            let displayID = obj["display_id"] as? String
            let codec = (obj["codec"] as? String) ?? "h264"
            let maxFPS = (obj["max_fps"] as? Int) ?? 30
            let bitrate = (obj["bitrate_bps"] as? Int) ?? 6_000_000
            let reqW = (obj["width"] as? Int) ?? 0
            let reqH = (obj["height"] as? Int) ?? 0
            activeDisplayID = displayID

            let disp = InputAndSnapshotController.resolveDisplay(displayID)
            let perms = PermissionsManager.current()
            let displays = InputAndSnapshotController.listDisplays().map { $0.toDict() }

            let version = (Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String) ?? "0.1.0"
            let ready: [String: Any] = [
                "version": version,
                "backend": "macos_sck",
                "has_gpu": true,
                "codec": codec == "h265" ? "h265" : "h264",
                "codec_tier": "hardware",
                "encoder_name": codec == "h265" ? "videotoolbox_hevc" : "videotoolbox_h264",
                "logical_width": disp.width,
                "logical_height": disp.height,
                "physical_width": disp.physicalWidth,
                "physical_height": disp.physicalHeight,
                "scale_factor": disp.scaleFactor,
                "codecs": VideoStreamEngine.supportedCodecs(),
                "displays": displays,
                "permissions": [
                    "screen_capture": perms.screenCapture,
                    "input_injection": perms.inputInjection,
                    "screen_recording": perms.screenCapture,
                    "accessibility": perms.inputInjection
                ]
            ]
            sendData(NexIPCWire.encodeJSONFrame(type: .ready, object: ready), fd: fd)
            if perms.screenCapture {
                let keepPaused = hasInitialized ? engine.isPaused() : true
                hasInitialized = true
                engine.start(displayID: displayID, codec: codec, maxFPS: maxFPS, bitrateBps: bitrate, width: reqW, height: reqH, startPaused: keepPaused)
            }

        case .stop:
            engine.stop()
            DispatchQueue.main.async { self.onStreamActiveChange?(false) }

        case .pauseStream:
            let paused = (frame.payload.first ?? 0) != 0
            engine.setPaused(paused)
            DispatchQueue.main.async { self.onStreamActiveChange?(!paused) }

        case .forceIDR:
            engine.requestIDR()

        case .setBitrate:
            if frame.payload.count >= 4 {
                let bps = frame.payload.withUnsafeBytes { UInt32(littleEndian: $0.loadUnaligned(as: UInt32.self)) }
                engine.setBitrate(Int(bps))
            }

        case .setFPS:
            if frame.payload.count >= 2 {
                let newFPS = frame.payload.withUnsafeBytes { UInt16(littleEndian: $0.loadUnaligned(as: UInt16.self)) }
                engine.setFPS(Int(newFPS))
            }

        case .resize:
            if let obj = (try? JSONSerialization.jsonObject(with: frame.payload)) as? [String: Any] {
                let w = (obj["width"] as? Int) ?? 0
                let h = (obj["height"] as? Int) ?? 0
                if w > 0 && h > 0 {
                    engine.resize(width: w, height: h)
                }
            }

        case .inputMouse:
            if let pkt = NexMousePacket.decode(frame.payload) {
                InputAndSnapshotController.injectMouse(pkt, displayID: activeDisplayID)
            }

        case .inputKey:
            if let obj = (try? JSONSerialization.jsonObject(with: frame.payload)) as? [String: Any] {
                let code = (obj["code"] as? String) ?? ""
                let key = (obj["key"] as? String) ?? ""
                let mods = UInt16((obj["modifiers"] as? Int) ?? 0)
                let down = (obj["down"] as? Bool) ?? true
                InputAndSnapshotController.injectKey(code: code, key: key, modifiers: mods, down: down)
            }

        case .inputText:
            if let text = String(data: frame.payload, encoding: .utf8) {
                InputAndSnapshotController.injectText(text)
            }

        case .clipboardSet:
            if let text = String(data: frame.payload, encoding: .utf8) {
                InputAndSnapshotController.setClipboard(text)
            }

        case .snapshotReq:
            let obj = (try? JSONSerialization.jsonObject(with: frame.payload)) as? [String: Any] ?? [:]
            let reqID = UInt32((obj["req_id"] as? Int) ?? 0)
            let maxW = (obj["max_width"] as? Int) ?? 0
            let maxH = (obj["max_height"] as? Int) ?? 0
            if let snap = InputAndSnapshotController.capturePNG(displayID: activeDisplayID, maxWidth: maxW, maxHeight: maxH) {
                let resp = NexIPCWire.encodeSnapshotResp(
                    reqID: reqID,
                    logicalW: UInt16(snap.logicalW),
                    logicalH: UInt16(snap.logicalH),
                    imgW: UInt16(snap.imgW),
                    imgH: UInt16(snap.imgH),
                    scaleFactor: snap.scale,
                    pngData: snap.png
                )
                sendData(resp, fd: fd)
            } else {
                sendData(NexIPCWire.encodeJSONFrame(type: .error, object: [
                    "code": "permission_denied",
                    "message": "Screen Recording permission required to capture snapshot",
                    "fatal": false
                ]), fd: fd)
            }

        case .ping:
            sendData(NexIPCWire.encodeFrame(type: .pong, payload: frame.payload), fd: fd)

        default:
            break
        }
    }

    private func sendToActiveClient(_ data: Data) {
        writeLock.lock()
        let fd = activeClientFD
        writeLock.unlock()
        if fd >= 0 {
            sendData(data, fd: fd)
        }
    }

    private func sendData(_ data: Data, fd: Int32) {
        writeLock.lock()
        defer { writeLock.unlock() }
        data.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var remaining = raw.count
            var offset = 0
            while remaining > 0 {
                let n = Darwin.write(fd, base.advanced(by: offset), remaining)
                if n <= 0 { break }
                offset += n
                remaining -= n
            }
        }
    }

    private func readExact(fd: Int32, count: Int) -> Data? {
        var buf = Data(count: count)
        let ok = buf.withUnsafeMutableBytes { raw -> Bool in
            guard let base = raw.baseAddress else { return false }
            var got = 0
            while got < count {
                let n = Darwin.read(fd, base.advanced(by: got), count - got)
                if n <= 0 { return false }
                got += n
            }
            return true
        }
        return ok ? buf : nil
    }

    private func readFrame(fd: Int32) -> NexIPCFrame? {
        guard let hdr = readExact(fd: fd, count: NexIPCVersion.headerSize) else { return nil }
        let len = hdr.withUnsafeBytes { UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: 0, as: UInt32.self)) }
        let ver = hdr[4]
        let type = hdr[5]
        let flags = hdr.withUnsafeBytes { UInt16(littleEndian: $0.loadUnaligned(fromByteOffset: 6, as: UInt16.self)) }
        guard ver == NexIPCVersion.current, len <= NexIPCVersion.maxPayloadSize else { return nil }
        let payload = len > 0 ? (readExact(fd: fd, count: Int(len)) ?? Data()) : Data()
        if len > 0 && payload.count != Int(len) { return nil }
        return NexIPCFrame(type: type, flags: flags, payload: payload)
    }
}
