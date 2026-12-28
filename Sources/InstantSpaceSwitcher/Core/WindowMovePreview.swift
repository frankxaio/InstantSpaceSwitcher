import AppKit
import ScreenCaptureKit
import OSLog

/// Hold a single still of the moved window across the two independent Dock
/// operations. No display capture, stream, audio, or file output.
@MainActor
final class WindowMovePreview {
  static let setting = "showWindowMovePreview"

  static var enabled: Bool { UserDefaults.standard.bool(forKey: setting) }

  static func requestAccessIfNeeded() {
    guard enabled else { return }
    if CGPreflightScreenCaptureAccess() || CGRequestScreenCaptureAccess() {
      Logger().notice("Window move previews ready")
    } else {
      Logger().notice("Window move previews unavailable without Screen Recording access")
    }
  }

  struct Snapshot {
    let image: CGImage
    let bounds: CGRect
    let owner: pid_t
  }

  private(set) var panel: NSPanel?
  private var expiry: Task<Void, Never>?

  static func capture(_ window: SCWindow) async throws -> Snapshot? {
    guard let owner = window.owningApplication, window.isOnScreen,
          window.windowLayer == 0, !window.frame.isEmpty else { return nil }
    let filter = SCContentFilter(desktopIndependentWindow: window)
    let config = SCScreenshotConfiguration()
    config.showsCursor = false
    config.includeChildWindows = false
    config.ignoreShadows = true
    config.displayIntent = .local
    config.dynamicRange = .sdr
    let result = try await SCScreenshotManager.captureScreenshot(
      contentFilter: filter, configuration: config)
    guard let image = result.sdrImage else { return nil }
    return Snapshot(image: image, bounds: window.frame, owner: owner.processID)
  }

  // Never make the shortcut wait indefinitely for ScreenCaptureKit. A late
  // result can only enter the expired stream, never order a panel on screen.
  static func prepare(windowID: CGWindowID) async -> Snapshot? {
    guard enabled, CGPreflightScreenCaptureAccess(),
          let owner = NSWorkspace.shared.frontmostApplication?.processIdentifier else { return nil }
    let (stream, continuation) = AsyncStream<Snapshot>.makeStream()
    let request = Task {
      defer { continuation.finish() }
      guard let content = try? await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true),
            !Task.isCancelled,
            let window = content.windows.first(where: { $0.windowID == windowID }),
            window.owningApplication?.processID == owner,
            let snapshot = try? await capture(window) else { return }
      continuation.yield(snapshot)
    }
    let timeout = Task {
      try? await Task.sleep(for: .milliseconds(150))
      continuation.finish()
    }
    defer { request.cancel(); timeout.cancel() }
    var iterator = stream.makeAsyncIterator()
    return await iterator.next()
  }

  static func isOnScreen(_ id: CGWindowID) -> Bool {
    let windows = CGWindowListCopyWindowInfo(.optionIncludingWindow, id) as? [[String: Any]]
    return windows?.first?[kCGWindowIsOnscreen as String] as? Bool == true
  }

  func show(_ snapshot: Snapshot) {
    hide()
    // ScreenCaptureKit uses a top-left origin relative to the primary screen.
    var frame = snapshot.bounds
    frame.origin.y = CGDisplayBounds(CGMainDisplayID()).height - frame.maxY
    let panel = NSPanel(contentRect: frame, styleMask: [.borderless, .nonactivatingPanel],
                        backing: .buffered, defer: false)
    panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]
    panel.hidesOnDeactivate = false
    panel.ignoresMouseEvents = true
    panel.animationBehavior = .none
    panel.level = .floating
    panel.isOpaque = false
    panel.backgroundColor = .clear
    panel.hasShadow = false
    panel.isReleasedWhenClosed = false
    let view = NSImageView(frame: CGRect(origin: .zero, size: frame.size))
    view.imageScaling = .scaleAxesIndependently
    view.image = NSImage(cgImage: snapshot.image, size: frame.size)
    panel.contentView = view
    panel.orderFrontRegardless()
    panel.displayIfNeeded()
    CATransaction.flush()
    self.panel = panel
    expiry = Task { [weak self] in
      try? await Task.sleep(for: .milliseconds(650))
      if !Task.isCancelled { self?.hide() }
    }
  }

  // AppKit can return from orderFront before WindowServer presents the panel.
  func waitUntilVisible() async {
    guard let panel else { return }
    let id = CGWindowID(panel.windowNumber)
    for _ in 0..<8 {
      if Task.isCancelled || Self.isOnScreen(id) { return }
      try? await Task.sleep(for: .milliseconds(2))
    }
  }

  func hide() {
    expiry?.cancel()
    expiry = nil
    panel?.orderOut(nil)
    panel?.contentView = nil
    panel?.close()
    panel = nil
  }
}
