import Foundation

// Canonical wire framing strictly matching protocol/nex_display_ipc.h (Protocol v1).
enum NexIPCVersion {
    static let current: UInt8 = 0x01
    static let headerSize = 8
    static let maxPayloadSize: UInt32 = 32 * 1024 * 1024
}

enum NexIPCMsgType: UInt8 {
    // Runner -> Adaptor
    case `init`        = 0x01
    case stop          = 0x02
    case resize        = 0x03
    case setBitrate    = 0x04
    case forceIDR      = 0x05
    case setFPS        = 0x06
    case pauseStream   = 0x07
    case inputMouse    = 0x10
    case inputKey      = 0x11
    case inputText     = 0x12
    case clipboardSet  = 0x13
    case snapshotReq   = 0x20
    case ping          = 0x30

    // Adaptor -> Runner
    case ready            = 0x81
    case error            = 0x82
    case geometryChanged  = 0x83
    case videoAU          = 0x90
    case cursorShape      = 0x91
    case clipboardChanged = 0x92
    case snapshotResp     = 0xA0
    case pong             = 0xB0
}

enum NexVideoFlags {
    static let codecH264: UInt16 = 0x0001
    static let codecH265: UInt16 = 0x0002
    static let codecAV1: UInt16  = 0x0003
    static let idr: UInt16       = 0x0008
    static let hardware: UInt16  = 0x0010
}

enum NexMouseEventType: UInt8 {
    case move  = 1
    case down  = 2
    case up    = 3
    case wheel = 4
}

enum NexMouseButton: UInt8 {
    case none    = 0
    case left    = 1
    case middle  = 2
    case right   = 3
    case back    = 4
    case forward = 5
}

enum NexModMask {
    static let shift: UInt16 = 1 << 0
    static let ctrl: UInt16  = 1 << 1
    static let alt: UInt16   = 1 << 2
    static let meta: UInt16  = 1 << 3
}

struct NexIPCFrame {
    let type: UInt8
    let flags: UInt16
    let payload: Data
}

struct NexMousePacket {
    let eventType: UInt8
    let button: UInt8
    let modifiers: UInt16
    let xNorm: Float
    let yNorm: Float
    let deltaX: Float
    let deltaY: Float

    static func decode(_ data: Data) -> NexMousePacket? {
        guard data.count >= 20 else { return nil }
        return data.withUnsafeBytes { raw in
            let et = raw.load(fromByteOffset: 0, as: UInt8.self)
            let btn = raw.load(fromByteOffset: 1, as: UInt8.self)
            let mods = UInt16(littleEndian: raw.loadUnaligned(fromByteOffset: 2, as: UInt16.self))
            let xn = Float(bitPattern: UInt32(littleEndian: raw.loadUnaligned(fromByteOffset: 4, as: UInt32.self)))
            let yn = Float(bitPattern: UInt32(littleEndian: raw.loadUnaligned(fromByteOffset: 8, as: UInt32.self)))
            let dx = Float(bitPattern: UInt32(littleEndian: raw.loadUnaligned(fromByteOffset: 12, as: UInt32.self)))
            let dy = Float(bitPattern: UInt32(littleEndian: raw.loadUnaligned(fromByteOffset: 16, as: UInt32.self)))
            return NexMousePacket(eventType: et, button: btn, modifiers: mods, xNorm: xn, yNorm: yn, deltaX: dx, deltaY: dy)
        }
    }
}

enum NexIPCWire {
    static func encodeFrame(type: NexIPCMsgType, flags: UInt16 = 0, payload: Data = Data()) -> Data {
        var out = Data(capacity: NexIPCVersion.headerSize + payload.count)
        var lenLE = UInt32(payload.count).littleEndian
        withUnsafeBytes(of: &lenLE) { out.append(contentsOf: $0) }
        out.append(NexIPCVersion.current)
        out.append(type.rawValue)
        var flagsLE = flags.littleEndian
        withUnsafeBytes(of: &flagsLE) { out.append(contentsOf: $0) }
        out.append(payload)
        return out
    }

    static func encodeJSONFrame(type: NexIPCMsgType, flags: UInt16 = 0, object: [String: Any]) -> Data {
        let data = (try? JSONSerialization.data(withJSONObject: object, options: [])) ?? Data("{}".utf8)
        return encodeFrame(type: type, flags: flags, payload: data)
    }

    static func encodeVideoAU(
        codec: String,
        isIDR: Bool,
        isHardware: Bool,
        ptsUs: UInt64,
        durationUs: UInt32,
        width: UInt16,
        height: UInt16,
        annexBData: Data
    ) -> Data {
        var flags: UInt16 = (codec.lowercased() == "h265" || codec.lowercased() == "hevc")
            ? NexVideoFlags.codecH265
            : NexVideoFlags.codecH264
        if isIDR { flags |= NexVideoFlags.idr }
        if isHardware { flags |= NexVideoFlags.hardware }

        var payload = Data(capacity: 16 + annexBData.count)
        var ptsLE = ptsUs.littleEndian
        var durLE = durationUs.littleEndian
        var wLE = width.littleEndian
        var hLE = height.littleEndian
        withUnsafeBytes(of: &ptsLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &durLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &wLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &hLE) { payload.append(contentsOf: $0) }
        payload.append(annexBData)
        return encodeFrame(type: .videoAU, flags: flags, payload: payload)
    }

    static func encodeSnapshotResp(
        reqID: UInt32,
        logicalW: UInt16,
        logicalH: UInt16,
        imgW: UInt16,
        imgH: UInt16,
        scaleFactor: Float,
        pngData: Data
    ) -> Data {
        var payload = Data(capacity: 16 + pngData.count)
        var reqLE = reqID.littleEndian
        var lwLE = logicalW.littleEndian
        var lhLE = logicalH.littleEndian
        var iwLE = imgW.littleEndian
        var ihLE = imgH.littleEndian
        var scaleBitsLE = scaleFactor.bitPattern.littleEndian
        withUnsafeBytes(of: &reqLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &lwLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &lhLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &iwLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &ihLE) { payload.append(contentsOf: $0) }
        withUnsafeBytes(of: &scaleBitsLE) { payload.append(contentsOf: $0) }
        payload.append(pngData)
        return encodeFrame(type: .snapshotResp, flags: 0, payload: payload)
    }
}
