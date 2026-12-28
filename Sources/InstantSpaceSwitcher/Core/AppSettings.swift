import Foundation

@MainActor
final class AppSettings {
  static let shared = AppSettings()

  private let defaults: UserDefaults

  var showOSD: Bool {
    didSet { defaults.set(showOSD, forKey: "showOSD") }
  }
  var osdDurationMs: Int {
    didSet { defaults.set(osdDurationMs, forKey: "osdDurationMs") }
  }
  var showOSDInMissionControl: Bool {
    didSet { defaults.set(showOSDInMissionControl, forKey: "showOSDInMissionControl") }
  }
  var overlayDetectionEnabled: Bool {
    didSet { defaults.set(overlayDetectionEnabled, forKey: "overlayDetectionEnabled") }
  }
  var swipeOverride: Bool {
    didSet { defaults.set(swipeOverride, forKey: "swipeOverride") }
  }
  var switchSpaceOnAppActivation: Bool {
    didSet { defaults.set(switchSpaceOnAppActivation, forKey: "switchSpaceOnAppActivation") }
  }
  var ignoreFinderAppActivation: Bool {
    didSet { defaults.set(ignoreFinderAppActivation, forKey: "ignoreFinderAppActivation") }
  }
  var followMovedWindow: Bool {
    didSet { defaults.set(followMovedWindow, forKey: "followMovedWindow") }
  }
  var edgeDragSwitch: Bool {
    didSet { defaults.set(edgeDragSwitch, forKey: "edgeDragSwitch") }
  }
  var topEdgeMissionControl: Bool {
    didSet { defaults.set(topEdgeMissionControl, forKey: "topEdgeMissionControl") }
  }
  var carryHeldWindow: Bool {
    didSet { defaults.set(carryHeldWindow, forKey: "carryHeldWindow") }
  }
  var gestureSpeed: Double {
    didSet { defaults.set(gestureSpeed, forKey: "gestureSpeed") }
  }
  var hideMenuBarIcon: Bool {
    didSet { defaults.set(hideMenuBarIcon, forKey: "hideMenuBarIcon") }
  }

  init(defaults: UserDefaults = .standard) {
    self.defaults = defaults
    showOSD = defaults.bool(forKey: "showOSD")
    osdDurationMs = defaults.object(forKey: "osdDurationMs") as? Int ?? 200
    showOSDInMissionControl = defaults.bool(forKey: "showOSDInMissionControl")
    overlayDetectionEnabled = defaults.object(forKey: "overlayDetectionEnabled") as? Bool ?? true
    swipeOverride = defaults.bool(forKey: "swipeOverride")
    switchSpaceOnAppActivation = defaults.object(forKey: "switchSpaceOnAppActivation") as? Bool ?? true
    ignoreFinderAppActivation = defaults.object(forKey: "ignoreFinderAppActivation") as? Bool ?? true
    followMovedWindow = defaults.object(forKey: "followMovedWindow") as? Bool ?? true
    edgeDragSwitch = defaults.bool(forKey: "edgeDragSwitch")
    topEdgeMissionControl = defaults.object(forKey: "topEdgeMissionControl") as? Bool ?? true
    carryHeldWindow = defaults.object(forKey: "carryHeldWindow") as? Bool ?? true
    gestureSpeed = defaults.double(forKey: "gestureSpeed")
    hideMenuBarIcon = defaults.bool(forKey: "hideMenuBarIcon")
  }
}
