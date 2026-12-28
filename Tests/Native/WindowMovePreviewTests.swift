// Run in a graphical session on macOS 27. Captures only this test's own panel.
// swiftc -parse-as-library Sources/InstantSpaceSwitcher/Core/WindowMovePreview.swift Tests/Native/WindowMovePreviewTests.swift -o /tmp/iss-preview-tests && /tmp/iss-preview-tests
import AppKit
import ScreenCaptureKit

@main
struct WindowMovePreviewTests {
  @MainActor static func main() async throws {
    NSApplication.shared.setActivationPolicy(.prohibited)
    let source = NSPanel(contentRect: CGRect(x: 100, y: 120, width: 120, height: 70),
                         styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
    source.hidesOnDeactivate = false
    source.ignoresMouseEvents = true
    source.animationBehavior = .none
    source.isReleasedWhenClosed = false
    source.backgroundColor = .darkGray
    source.orderFrontRegardless()
    defer { source.close() }
    try await Task.sleep(for: .milliseconds(80))
    let id = CGWindowID(source.windowNumber)
    let windows = try await SCShareableContent.currentProcess.windows
    guard let window = windows.first(where: { $0.windowID == id }),
          let snapshot = try await WindowMovePreview.capture(window) else {
      fatalError("Could not capture the test panel")
    }
    let preview = WindowMovePreview()
    preview.show(snapshot)
    await preview.waitUntilVisible()
    guard let panel = preview.panel else { fatalError("Missing preview") }
    let previewID = CGWindowID(panel.windowNumber)
    assert(WindowMovePreview.isOnScreen(previewID))
    assert(panel.frame == source.frame && !panel.isKeyWindow && panel.ignoresMouseEvents)
    assert(panel.collectionBehavior.contains([.canJoinAllSpaces, .stationary]))
    assert((panel.contentView as? NSImageView)?.image != nil)

    // Force the nine-frame gap observed in the 60 fps recording.
    source.orderOut(nil)
    for _ in 0..<9 {
      try await Task.sleep(for: .milliseconds(17))
      assert(!WindowMovePreview.isOnScreen(id) && WindowMovePreview.isOnScreen(previewID))
    }
    source.orderFrontRegardless()
    for _ in 0..<20 where !WindowMovePreview.isOnScreen(id) {
      try await Task.sleep(for: .milliseconds(5))
    }
    assert(WindowMovePreview.isOnScreen(id))
    preview.hide()
    assert(!panel.isVisible && preview.panel == nil && panel.contentView == nil)

    // An old dismissal must not hide a replacement preview. A stalled
    // transition must release the image even without a completion callback.
    preview.show(snapshot)
    try await Task.sleep(for: .milliseconds(300))
    preview.show(snapshot)
    try await Task.sleep(for: .milliseconds(400))
    assert(preview.panel?.isVisible == true)
    try await Task.sleep(for: .milliseconds(300))
    assert(preview.panel == nil)
    print("Window preview tests passed")
  }
}
