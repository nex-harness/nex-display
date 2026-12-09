import AppKit
import Combine
import ServiceManagement
import SwiftUI

final class DisplayAppState: ObservableObject {
    @Published var connectedClients: Int = 0
    @Published var streamingActive: Bool = false
    @Published var screenCaptureGranted: Bool = false
    @Published var accessibilityGranted: Bool = false
    @Published var launchAtLogin: Bool = false
    @Published var socketPath: String

    init(socketPath: String) {
        self.socketPath = socketPath
        refresh()
    }

    func refresh() {
        let perms = PermissionsManager.current()
        screenCaptureGranted = perms.screenCapture
        accessibilityGranted = perms.inputInjection
        if #available(macOS 13.0, *) {
            launchAtLogin = SMAppService.mainApp.status == .enabled
        }
    }

    func toggleLaunchAtLogin(_ enable: Bool) {
        guard #available(macOS 13.0, *) else { return }
        do {
            if enable {
                try SMAppService.mainApp.register()
            } else {
                try SMAppService.mainApp.unregister()
            }
        } catch {
            fputs("LaunchAtLogin toggle failed: \(error)\n", stderr)
        }
        refresh()
    }
}

final class HUDPanelController {
    private var pillWindow: NSPanel?
    private var globalMonitor: Any?
    private var lastEscTime: TimeInterval = 0
    var onEmergencyStop: (() -> Void)?

    func installKillSwitch() {
        globalMonitor = NSEvent.addGlobalMonitorForEvents(matching: .keyDown) { [weak self] ev in
            guard let self = self else { return }
            // Cmd + .
            if ev.modifierFlags.contains(.command), ev.charactersIgnoringModifiers == "." {
                DispatchQueue.main.async { self.onEmergencyStop?() }
                return
            }
            // Double ESC within 400ms
            if ev.keyCode == 53 {
                let now = Date().timeIntervalSince1970
                if now - self.lastEscTime < 0.4 {
                    self.lastEscTime = 0
                    DispatchQueue.main.async { self.onEmergencyStop?() }
                } else {
                    self.lastEscTime = now
                }
            }
        }
    }

    func setActive(_ active: Bool) {
        DispatchQueue.main.async {
            if active {
                self.showPill()
            } else {
                self.pillWindow?.orderOut(nil)
            }
        }
    }

    private func showPill() {
        if pillWindow == nil {
            let screen = NSScreen.main?.frame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)
            let w: CGFloat = 240
            let h: CGFloat = 34
            let rect = NSRect(x: screen.midX - w / 2, y: screen.maxY - h - 42, width: w, height: h)
            let panel = NSPanel(
                contentRect: rect,
                styleMask: [.nonactivatingPanel, .borderless],
                backing: .buffered,
                defer: false
            )
            panel.level = .statusBar
            panel.backgroundColor = .clear
            panel.isOpaque = false
            panel.hasShadow = true
            panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
            panel.contentView = NSHostingView(rootView: HUDPillView { [weak self] in
                self?.onEmergencyStop?()
            })
            pillWindow = panel
        }
        pillWindow?.orderFrontRegardless()
    }
}

private struct HUDPillView: View {
    let onStop: () -> Void
    var body: some View {
        HStack(spacing: 8) {
            Circle().fill(Color.green).frame(width: 8, height: 8)
            Text("NexDisplay Active").font(.system(size: 12, weight: .medium)).foregroundColor(.white)
            Button("Stop", action: onStop)
                .buttonStyle(.borderedProminent)
                .tint(.red)
                .controlSize(.mini)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 6)
        .background(Capsule().fill(Color.black.opacity(0.82)))
        .overlay(Capsule().stroke(Color.white.opacity(0.18), lineWidth: 1))
    }
}

@main
struct NexDisplayEntry {
    static func main() {
        let args = CommandLine.arguments
        if args.contains("--probe") {
            printProbeJSON()
            exit(0)
        }
        if let idx = args.firstIndex(of: "--ipc-socket"), idx + 1 < args.count {
            let sock = args[idx + 1]
            let server = DisplayIPCServer(socketPath: sock)
            do {
                try server.connectToRunnerSocket()
                exit(0)
            } catch {
                fputs("NexDisplay CLI connect error: \(error)\n", stderr)
                exit(1)
            }
        }
        // Standalone macOS MenuBar app mode (NexDisplay.app)
        NexDisplayMenuBarApp.main()
    }

    private static func printProbeJSON() {
        let perms = PermissionsManager.current()
        let displays = InputAndSnapshotController.listDisplays().map { $0.toDict() }
        let version = (Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String) ?? "0.1.0"
        let probe: [String: Any] = [
            "version": version,
            "platform": "darwin",
            "arch": "arm64",
            "backend": "macos_sck",
            "has_gpu": true,
            "codecs": VideoStreamEngine.supportedCodecs(),
            "displays": displays,
            "permissions": [
                "screen_capture": perms.screenCapture,
                "input_injection": perms.inputInjection,
                "screen_recording": perms.screenCapture,
                "accessibility": perms.inputInjection
            ]
        ]
        if let data = try? JSONSerialization.data(withJSONObject: probe, options: [.prettyPrinted]),
           let str = String(data: data, encoding: .utf8) {
            print(str)
        }
    }
}

struct NexDisplayMenuBarApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var delegate

    var body: some Scene {
        MenuBarExtra("NexDisplay", systemImage: delegate.state.streamingActive ? "display.trianglebadge.exclamationmark" : "display") {
            MenuContentView(state: delegate.state, onEmergencyStop: {
                delegate.emergencyStop()
            })
        }
        .menuBarExtraStyle(.menu)
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    let state: DisplayAppState
    private let server: DisplayIPCServer
    private let hud = HUDPanelController()
    private var timer: Timer?

    override init() {
        let defaultSock = ProcessInfo.processInfo.environment["NEX_DISPLAY_SOCKET"]
            ?? (NSHomeDirectory() + "/.nex/display.sock")
        self.state = DisplayAppState(socketPath: defaultSock)
        self.server = DisplayIPCServer(socketPath: defaultSock)
        super.init()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)
        hud.installKillSwitch()
        hud.onEmergencyStop = { [weak self] in self?.emergencyStop() }

        server.onClientCountChange = { [weak self] count in
            self?.state.connectedClients = count
        }
        server.onStreamActiveChange = { [weak self] active in
            self?.state.streamingActive = active
            self?.hud.setActive(active)
        }
        do {
            try server.startListening()
        } catch {
            fputs("NexDisplay IPC server failed: \(error)\n", stderr)
        }

        timer = Timer.scheduledTimer(withTimeInterval: 3.0, repeats: true) { [weak self] _ in
            self?.state.refresh()
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        timer?.invalidate()
        server.stop()
    }

    func emergencyStop() {
        server.emergencyStop()
        hud.setActive(false)
    }
}

private struct MenuContentView: View {
    @ObservedObject var state: DisplayAppState
    let onEmergencyStop: () -> Void

    var body: some View {
        Text("NexDisplay (Standalone)")
        Text(state.connectedClients > 0 ? "Runner Connected" : "Waiting for nex-runner...")
        if state.streamingActive {
            Button("Emergency Stop (Cmd+.)") { onEmergencyStop() }
        }
        Divider()
        Text("Screen Recording: \(state.screenCaptureGranted ? "Granted" : "Missing")")
        if !state.screenCaptureGranted {
            Button("Grant Screen Recording...") {
                PermissionsManager.requestScreenCapture()
                PermissionsManager.openScreenRecordingSettings()
            }
        }
        Text("Accessibility: \(state.accessibilityGranted ? "Granted" : "Missing")")
        if !state.accessibilityGranted {
            Button("Grant Accessibility...") {
                PermissionsManager.requestAccessibility()
                PermissionsManager.openAccessibilitySettings()
            }
        }
        Divider()
        Toggle("Launch at Login", isOn: Binding(
            get: { state.launchAtLogin },
            set: { state.toggleLaunchAtLogin($0) }
        ))
        Button("Refresh Status") { state.refresh() }
        Divider()
        Button("Quit NexDisplay") { NSApp.terminate(nil) }
    }
}
