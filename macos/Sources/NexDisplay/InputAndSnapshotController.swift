import AppKit
import CoreGraphics
import ImageIO
import UniformTypeIdentifiers

struct DisplayDescriptor {
    let id: String
    let cgID: CGDirectDisplayID
    let name: String
    let x: Int
    let y: Int
    let width: Int           // logical points
    let height: Int          // logical points
    let physicalWidth: Int   // backing pixels (e.g. 3840 on 4K HiDPI)
    let physicalHeight: Int  // backing pixels (e.g. 2160 on 4K HiDPI)
    let scaleFactor: Double
    let primary: Bool

    func toDict() -> [String: Any] {
        [
            "id": id,
            "name": name,
            "x": x,
            "y": y,
            "width": width,
            "height": height,
            "physical_width": physicalWidth,
            "physical_height": physicalHeight,
            "scale_factor": scaleFactor,
            "primary": primary,
        ]
    }
}

final class InputAndSnapshotController {
    private static let keyNameToVirtualKey: [String: CGKeyCode] = [
        "a": 0, "s": 1, "d": 2, "f": 3, "h": 4, "g": 5, "z": 6, "x": 7, "c": 8, "v": 9,
        "b": 11, "q": 12, "w": 13, "e": 14, "r": 15, "y": 16, "t": 17,
        "1": 18, "2": 19, "3": 20, "4": 21, "6": 22, "5": 23, "=": 24, "9": 25, "7": 26,
        "-": 27, "8": 28, "0": 29, "]": 30, "o": 31, "u": 32, "[": 33, "i": 34, "p": 35,
        "return": 36, "enter": 36, "l": 37, "j": 38, "'": 39, "k": 40, ";": 41, "\\": 42,
        ",": 43, "/": 44, "n": 45, "m": 46, ".": 47, "tab": 48, "space": 49, " ": 49,
        "`": 50, "backspace": 51, "delete": 51, "escape": 53, "esc": 53,
        "f1": 122, "f2": 120, "f3": 99, "f4": 118, "f5": 96, "f6": 97,
        "f7": 98, "f8": 100, "f9": 101, "f10": 109, "f11": 103, "f12": 111,
        "left": 123, "arrowleft": 123, "right": 124, "arrowright": 124,
        "down": 125, "arrowdown": 125, "up": 126, "arrowup": 126,
        "home": 115, "end": 119, "pageup": 116, "pagedown": 121, "forwarddelete": 117
    ]

    private static func backingPixelSize(for cgID: CGDirectDisplayID, logicalW: Int, logicalH: Int, scaleFactor: Double) -> (Int, Int) {
        if let mode = CGDisplayCopyDisplayMode(cgID) {
            let pw = mode.pixelWidth
            let ph = mode.pixelHeight
            if pw > 0 && ph > 0 {
                return (pw, ph)
            }
        }
        let s = max(1.0, scaleFactor)
        return (Int((Double(logicalW) * s).rounded()), Int((Double(logicalH) * s).rounded()))
    }

    static func listDisplays() -> [DisplayDescriptor] {
        var result: [DisplayDescriptor] = []
        let mainID = CGMainDisplayID()
        let screens = NSScreen.screens
        if screens.isEmpty {
            let bounds = CGDisplayBounds(mainID)
            let lw = Int(bounds.size.width)
            let lh = Int(bounds.size.height)
            let (pw, ph) = backingPixelSize(for: mainID, logicalW: lw, logicalH: lh, scaleFactor: 2.0)
            let sf = lw > 0 ? max(1.0, Double(pw) / Double(lw)) : 2.0
            result.append(DisplayDescriptor(
                id: String(mainID),
                cgID: mainID,
                name: "Main Display",
                x: Int(bounds.origin.x),
                y: Int(bounds.origin.y),
                width: lw,
                height: lh,
                physicalWidth: pw,
                physicalHeight: ph,
                scaleFactor: sf,
                primary: true
            ))
            return result
        }
        for (idx, screen) in screens.enumerated() {
            let num = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? mainID
            let bounds = CGDisplayBounds(num)
            let lw = Int(bounds.size.width)
            let lh = Int(bounds.size.height)
            let sf = Double(screen.backingScaleFactor)
            let (pw, ph) = backingPixelSize(for: num, logicalW: lw, logicalH: lh, scaleFactor: sf)
            result.append(DisplayDescriptor(
                id: String(num),
                cgID: num,
                name: screen.localizedName.isEmpty ? "Display \(idx + 1)" : screen.localizedName,
                x: Int(bounds.origin.x),
                y: Int(bounds.origin.y),
                width: lw,
                height: lh,
                physicalWidth: pw,
                physicalHeight: ph,
                scaleFactor: sf,
                primary: num == mainID
            ))
        }
        return result
    }

    static func resolveDisplay(_ displayID: String?) -> DisplayDescriptor {
        let all = listDisplays()
        if let id = displayID, !id.isEmpty, let match = all.first(where: { $0.id == id }) {
            return match
        }
        return all.first(where: { $0.primary }) ?? all[0]
    }

    /// Captures a lossless PNG screenshot (Spec 19 SNAPSHOT_RESP) with HiDPI logical dimensions.
    static func capturePNG(displayID: String?, maxWidth: Int, maxHeight: Int) -> (png: Data, logicalW: Int, logicalH: Int, imgW: Int, imgH: Int, scale: Float)? {
        let disp = resolveDisplay(displayID)
        guard let cgImg = CGDisplayCreateImage(disp.cgID) else {
            return nil
        }
        let targetImg: CGImage
        let srcW = cgImg.width
        let srcH = cgImg.height
        if (maxWidth > 0 && srcW > maxWidth) || (maxHeight > 0 && srcH > maxHeight) {
            let rw = maxWidth > 0 ? Double(maxWidth) / Double(srcW) : 1.0
            let rh = maxHeight > 0 ? Double(maxHeight) / Double(srcH) : 1.0
            let ratio = min(rw, rh)
            let nw = max(1, Int(Double(srcW) * ratio))
            let nh = max(1, Int(Double(srcH) * ratio))
            if let resized = resizeCGImage(cgImg, width: nw, height: nh) {
                targetImg = resized
            } else {
                targetImg = cgImg
            }
        } else {
            targetImg = cgImg
        }

        let mutable = NSMutableData()
        guard let dest = CGImageDestinationCreateWithData(mutable, UTType.png.identifier as CFString, 1, nil) else {
            return nil
        }
        CGImageDestinationAddImage(dest, targetImg, nil)
        guard CGImageDestinationFinalize(dest) else {
            return nil
        }
        return (
            png: mutable as Data,
            logicalW: disp.width,
            logicalH: disp.height,
            imgW: targetImg.width,
            imgH: targetImg.height,
            scale: Float(disp.scaleFactor)
        )
    }

    private static func resizeCGImage(_ img: CGImage, width: Int, height: Int) -> CGImage? {
        guard let cs = img.colorSpace ?? CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(
                data: nil,
                width: width,
                height: height,
                bitsPerComponent: 8,
                bytesPerRow: 0,
                space: cs,
                bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
              )
        else { return nil }
        ctx.interpolationQuality = .high
        ctx.draw(img, in: CGRect(x: 0, y: 0, width: width, height: height))
        return ctx.makeImage()
    }

    static func injectMouse(_ pkt: NexMousePacket, displayID: String?) {
        let disp = resolveDisplay(displayID)
        let clampedX = max(0.0, min(1.0, Double(pkt.xNorm)))
        let clampedY = max(0.0, min(1.0, Double(pkt.yNorm)))
        let pt = CGPoint(
            x: Double(disp.x) + clampedX * Double(disp.width),
            y: Double(disp.y) + clampedY * Double(disp.height)
        )
        let flags = cgFlags(from: pkt.modifiers)

        guard let et = NexMouseEventType(rawValue: pkt.eventType) else { return }
        switch et {
        case .move:
            let ev = CGEvent(mouseEventSource: nil, mouseType: .mouseMoved, mouseCursorPosition: pt, mouseButton: .left)
            ev?.flags = flags
            ev?.post(tap: .cghidEventTap)
        case .down:
            let (mType, btn) = mapMouseButton(pkt.button, down: true)
            let ev = CGEvent(mouseEventSource: nil, mouseType: mType, mouseCursorPosition: pt, mouseButton: btn)
            ev?.flags = flags
            ev?.post(tap: .cghidEventTap)
        case .up:
            let (mType, btn) = mapMouseButton(pkt.button, down: false)
            let ev = CGEvent(mouseEventSource: nil, mouseType: mType, mouseCursorPosition: pt, mouseButton: btn)
            ev?.flags = flags
            ev?.post(tap: .cghidEventTap)
        case .wheel:
            if let moveEv = CGEvent(mouseEventSource: nil, mouseType: .mouseMoved, mouseCursorPosition: pt, mouseButton: .left) {
                moveEv.post(tap: .cghidEventTap)
            }
            let dy = Int32(pkt.deltaY.rounded())
            let dx = Int32(pkt.deltaX.rounded())
            if let scroll = CGEvent(scrollWheelEvent2Source: nil, units: .line, wheelCount: 2, wheel1: dy, wheel2: dx, wheel3: 0) {
                scroll.flags = flags
                scroll.post(tap: .cghidEventTap)
            }
        }
    }

    static func injectKey(code: String, key: String, modifiers: UInt16, down: Bool) {
        let lookup = key.lowercased().isEmpty ? code.lowercased() : key.lowercased()
        let keyCode = keyNameToVirtualKey[lookup] ?? mapDOMCode(code) ?? 0
        let flags = cgFlags(from: modifiers)
        if let ev = CGEvent(keyboardEventSource: nil, virtualKey: keyCode, keyDown: down) {
            ev.flags = flags
            ev.post(tap: .cghidEventTap)
        }
    }

    static func injectText(_ text: String) {
        guard !text.isEmpty else { return }
        let utf16 = Array(text.utf16)
        // Chunk Unicode string for CGEventKeyboardSetUnicodeString (max ~20 UTF-16 units per event)
        var offset = 0
        while offset < utf16.count {
            let end = min(offset + 16, utf16.count)
            var chunk = Array(utf16[offset..<end])
            if let down = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: true),
               let up = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: false) {
                down.keyboardSetUnicodeString(stringLength: chunk.count, unicodeString: &chunk)
                up.keyboardSetUnicodeString(stringLength: chunk.count, unicodeString: &chunk)
                down.post(tap: .cghidEventTap)
                up.post(tap: .cghidEventTap)
            }
            offset = end
        }
    }

    static func setClipboard(_ text: String) {
        DispatchQueue.main.async {
            let pb = NSPasteboard.general
            pb.clearContents()
            pb.setString(text, forType: .string)
        }
    }

    private static func mapMouseButton(_ raw: UInt8, down: Bool) -> (CGEventType, CGMouseButton) {
        switch NexMouseButton(rawValue: raw) ?? .left {
        case .right:
            return (down ? .rightMouseDown : .rightMouseUp, .right)
        case .middle:
            return (down ? .otherMouseDown : .otherMouseUp, .center)
        default:
            return (down ? .leftMouseDown : .leftMouseUp, .left)
        }
    }

    private static func cgFlags(from mask: UInt16) -> CGEventFlags {
        var flags: CGEventFlags = []
        if (mask & NexModMask.shift) != 0 { flags.insert(.maskShift) }
        if (mask & NexModMask.ctrl) != 0 { flags.insert(.maskControl) }
        if (mask & NexModMask.alt) != 0 { flags.insert(.maskAlternate) }
        if (mask & NexModMask.meta) != 0 { flags.insert(.maskCommand) }
        return flags
    }

    private static func mapDOMCode(_ code: String) -> CGKeyCode? {
        let c = code.lowercased()
        if c.hasPrefix("key"), c.count == 4 {
            return keyNameToVirtualKey[String(c.last!)]
        }
        if c.hasPrefix("digit"), c.count == 6 {
            return keyNameToVirtualKey[String(c.last!)]
        }
        return keyNameToVirtualKey[c]
    }
}
