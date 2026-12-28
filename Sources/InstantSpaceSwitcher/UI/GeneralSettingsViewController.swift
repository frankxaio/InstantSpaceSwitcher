import AppKit
import ISS
import ServiceManagement

final class GeneralSettingsViewController: NSViewController {
  private let showOSDCheckbox = NSButton(
    checkboxWithTitle: "Show on-screen display when switching spaces", target: nil, action: nil)
  private let osdDurationPopup = NSPopUpButton()
  private let osdDurationLabel = NSTextField(labelWithString: "Duration:")
  private let overlayDetectionCheckbox = NSButton(
    checkboxWithTitle: "Enable Mission Control/Exposé detection (experimental)", target: nil, action: nil)
  private let showOSDInMissionControlCheckbox = NSButton(
    checkboxWithTitle: "Show on-screen display in Mission Control", target: nil, action: nil)
  private let swipeOverrideCheckbox = NSButton(
    checkboxWithTitle: "Override swipe gesture", target: nil, action: nil)
  private let switchOnAppActivationCheckbox = NSButton(
    checkboxWithTitle: "Switch space on Cmd+Tab / app activation", target: nil, action: nil)
  private let ignoreFinderAppActivationCheckbox = NSButton(
    checkboxWithTitle: "Don't switch space when activating Finder", target: nil, action: nil)
  private let followMovedWindowCheckbox = NSButton(
    checkboxWithTitle: "Follow window when moving to another space", target: nil, action: nil)
  private let previewCheckbox = NSButton(
    checkboxWithTitle: "Keep a window preview visible during moves", target: nil, action: nil)
  private let edgeDragSwitchCheckbox = NSButton(
    checkboxWithTitle: "Drag window to screen edge to switch space", target: nil, action: nil)
  private let topEdgeMissionControlCheckbox = NSButton(
    checkboxWithTitle: "Drag window to top edge to open Mission Control", target: nil, action: nil)
  private let carryHeldWindowCheckbox = NSButton(
    checkboxWithTitle: "Carry held window when switching spaces", target: nil, action: nil)
  private let animationSpeedPopup = NSPopUpButton()
  private let animationSpeedLabel = NSTextField(labelWithString: "Animation Speed:")
  private let launchAtLoginCheckbox = NSButton(
    checkboxWithTitle: "Launch at login", target: nil, action: nil)
  private let hideMenuBarIconCheckbox = NSButton(
    checkboxWithTitle: "Hide menu bar icon", target: nil, action: nil)

  private let durationPresets = [100, 200, 300, 500, 750, 1000]
  private let animationSpeedOptions = ["Normal", "Fast", "Faster", "Fastest", "Instant"]
  private let animationSpeedValues: [Double] = [40.0, 50.0, 60.0, 80.0, 2000.0]

  private let defaults = UserDefaults.standard

  override func loadView() {
    self.view = FormView()
  }

  override func viewDidLoad() {
    super.viewDidLoad()

    setupUI()
    loadSettings()
  }

  private func setupUI() {
    guard let formView = view as? FormView else { return }

    if formView.hasRows { return }

    // Targets/Actions
    showOSDCheckbox.target = self
    showOSDCheckbox.action = #selector(showOSDChanged)
    osdDurationPopup.target = self
    osdDurationPopup.action = #selector(osdDurationChanged)
    overlayDetectionCheckbox.target = self
    overlayDetectionCheckbox.action = #selector(overlayDetectionChanged)
    showOSDInMissionControlCheckbox.target = self
    showOSDInMissionControlCheckbox.action = #selector(showOSDInMissionControlChanged)
    swipeOverrideCheckbox.target = self
    swipeOverrideCheckbox.action = #selector(swipeOverrideChanged)
    switchOnAppActivationCheckbox.target = self
    switchOnAppActivationCheckbox.action = #selector(switchOnAppActivationChanged)
    ignoreFinderAppActivationCheckbox.target = self
    ignoreFinderAppActivationCheckbox.action = #selector(ignoreFinderAppActivationChanged)
    followMovedWindowCheckbox.target = self
    followMovedWindowCheckbox.action = #selector(followMovedWindowChanged)
    previewCheckbox.target = self
    previewCheckbox.action = #selector(previewChanged)
    previewCheckbox.toolTip = "Uses Screen Recording access for one still of the moved window. Nothing is saved."
    edgeDragSwitchCheckbox.target = self
    edgeDragSwitchCheckbox.action = #selector(edgeDragSwitchChanged)
    topEdgeMissionControlCheckbox.target = self
    topEdgeMissionControlCheckbox.action = #selector(topEdgeMissionControlChanged)
    carryHeldWindowCheckbox.target = self
    carryHeldWindowCheckbox.action = #selector(carryHeldWindowChanged)
    animationSpeedPopup.target = self
    animationSpeedPopup.action = #selector(animationSpeedChanged)
    launchAtLoginCheckbox.target = self
    launchAtLoginCheckbox.action = #selector(launchAtLoginChanged)
    hideMenuBarIconCheckbox.target = self
    hideMenuBarIconCheckbox.action = #selector(hideMenuBarIconChanged)

    // Populate data
    for duration in durationPresets { osdDurationPopup.addItem(withTitle: "\(duration)ms") }
    for speed in animationSpeedOptions { animationSpeedPopup.addItem(withTitle: speed) }

    // System
    let systemLabel = NSTextField(labelWithString: "System:")
    formView.addRow(label: systemLabel, control: launchAtLoginCheckbox)
    formView.addRow(label: nil, control: hideMenuBarIconCheckbox)
    formView.addRow(label: nil, control: swipeOverrideCheckbox)

    let appActivationTitle = NSMutableAttributedString(string: "Switch space on Cmd+Tab / app activation\n")
    let appActivationSublabel = NSAttributedString(
      string: "Turn off macOS \"When switching to an application, switch to a Space\" in Desktop & Dock",
      attributes: [
        .font: NSFont.systemFont(ofSize: NSFont.smallSystemFontSize),
        .foregroundColor: NSColor.secondaryLabelColor
      ])
    appActivationTitle.append(appActivationSublabel)
    switchOnAppActivationCheckbox.attributedTitle = appActivationTitle
    formView.addRow(label: nil, control: switchOnAppActivationCheckbox)
    formView.addRow(label: nil, control: ignoreFinderAppActivationCheckbox)
    formView.addRow(label: nil, control: followMovedWindowCheckbox)
    formView.addRow(label: nil, control: previewCheckbox)
    formView.addRow(label: nil, control: edgeDragSwitchCheckbox)
    formView.addRow(label: nil, control: topEdgeMissionControlCheckbox)
    formView.addRow(label: nil, control: carryHeldWindowCheckbox)

    let experimentalTitle = NSMutableAttributedString(string: "Enable Mission Control/Exposé detection\n")
    let sublabel = NSAttributedString(
      string: "Experimental—may be flaky",
      attributes: [
        .font: NSFont.systemFont(ofSize: NSFont.smallSystemFontSize),
        .foregroundColor: NSColor.secondaryLabelColor
      ])
    experimentalTitle.append(sublabel)
    overlayDetectionCheckbox.attributedTitle = experimentalTitle
    
    formView.addRow(label: nil, control: overlayDetectionCheckbox)
    formView.addSectionSpacing()

    // Animation Speed
    let animationLabel = NSTextField(labelWithString: "Animation Speed:")
    formView.addRow(label: animationLabel, control: animationSpeedPopup)
    formView.addSectionSpacing()

    // OSD
    let osdLabel = NSTextField(labelWithString: "On-Screen Display:")
    showOSDCheckbox.title = "Show for"
    showOSDInMissionControlCheckbox.title = "Show in Mission Control"
    
    let osdContainer = NSStackView()
    osdContainer.orientation = .horizontal
    osdContainer.spacing = 8
    osdContainer.addArrangedSubview(showOSDCheckbox)
    osdContainer.addArrangedSubview(osdDurationPopup)
    osdContainer.addArrangedSubview(NSTextField(labelWithString: "when switching spaces"))
    
    formView.addRow(label: osdLabel, control: osdContainer)
    formView.addRow(label: nil, control: showOSDInMissionControlCheckbox)
  }

  private func loadSettings() {
    let showOSD = defaults.bool(forKey: "showOSD")
    showOSDCheckbox.state = showOSD ? .on : .off

    let durationMs = defaults.object(forKey: "osdDurationMs") as? Int ?? 200
    if let index = durationPresets.firstIndex(of: durationMs) {
      osdDurationPopup.selectItem(at: index)
    } else {
      osdDurationPopup.selectItem(at: 1)
    }

    osdDurationPopup.isEnabled = showOSD
    overlayDetectionCheckbox.state = defaults.object(forKey: "overlayDetectionEnabled") as? Bool ?? true ? .on : .off
    let overlayDetectionEnabled = overlayDetectionCheckbox.state == .on
    showOSDInMissionControlCheckbox.isEnabled = showOSD && overlayDetectionEnabled
    showOSDInMissionControlCheckbox.state = defaults.bool(forKey: "showOSDInMissionControl") ? .on : .off

    hideMenuBarIconCheckbox.state = defaults.bool(forKey: "hideMenuBarIcon") ? .on : .off
    swipeOverrideCheckbox.state = defaults.bool(forKey: "swipeOverride") ? .on : .off
    let switchOnAppActivation = defaults.object(forKey: "switchSpaceOnAppActivation") as? Bool ?? true
    switchOnAppActivationCheckbox.state = switchOnAppActivation ? .on : .off
    ignoreFinderAppActivationCheckbox.state = (defaults.object(forKey: "ignoreFinderAppActivation") as? Bool ?? true) ? .on : .off
    ignoreFinderAppActivationCheckbox.isEnabled = switchOnAppActivation
    followMovedWindowCheckbox.state = (defaults.object(forKey: "followMovedWindow") as? Bool ?? true) ? .on : .off
    previewCheckbox.state = WindowMovePreview.enabled ? .on : .off
    previewCheckbox.isEnabled = followMovedWindowCheckbox.state == .on
    edgeDragSwitchCheckbox.state = defaults.bool(forKey: "edgeDragSwitch") ? .on : .off
    topEdgeMissionControlCheckbox.state = (defaults.object(forKey: "topEdgeMissionControl") as? Bool ?? true) ? .on : .off
    carryHeldWindowCheckbox.state = (defaults.object(forKey: "carryHeldWindow") as? Bool ?? true) ? .on : .off

    let animationSpeedValue = defaults.double(forKey: "gestureSpeed")
    if animationSpeedValue > 0 {
      if let index = animationSpeedValues.firstIndex(where: { $0 == animationSpeedValue }) {
        animationSpeedPopup.selectItem(at: index)
      } else {
        animationSpeedPopup.selectItem(at: 4)
      }
    } else {
      animationSpeedPopup.selectItem(at: 4)
    }

    launchAtLoginCheckbox.state = SMAppService.mainApp.status == .enabled ? .on : .off
  }

  @objc private func showOSDChanged(_ sender: NSButton) {
    let isEnabled = sender.state == .on
    defaults.set(isEnabled, forKey: "showOSD")
    osdDurationPopup.isEnabled = isEnabled
    let overlayDetectionEnabled = overlayDetectionCheckbox.state == .on
    showOSDInMissionControlCheckbox.isEnabled = isEnabled && overlayDetectionEnabled
  }

  @objc private func overlayDetectionChanged(_ sender: NSButton) {
    let isEnabled = sender.state == .on
    defaults.set(isEnabled, forKey: "overlayDetectionEnabled")
    let showOSDEnabled = showOSDCheckbox.state == .on
    showOSDInMissionControlCheckbox.isEnabled = showOSDEnabled && isEnabled
    iss_set_overlay_detection_enabled(isEnabled)
  }

  @objc private func showOSDInMissionControlChanged(_ sender: NSButton) {
    defaults.set(sender.state == .on, forKey: "showOSDInMissionControl")
  }

  @objc private func osdDurationChanged(_ sender: NSPopUpButton) {
    let index = sender.indexOfSelectedItem
    guard index >= 0 && index < durationPresets.count else { return }
    let duration = durationPresets[index]
    defaults.set(duration, forKey: "osdDurationMs")
  }

  @objc private func swipeOverrideChanged(_ sender: NSButton) {
    let isEnabled = sender.state == .on
    defaults.set(isEnabled, forKey: "swipeOverride")
    iss_set_swipe_override(isEnabled)
  }

  @objc private func switchOnAppActivationChanged(_ sender: NSButton) {
    let isEnabled = sender.state == .on
    defaults.set(isEnabled, forKey: "switchSpaceOnAppActivation")
    ignoreFinderAppActivationCheckbox.isEnabled = isEnabled
  }

  @objc private func ignoreFinderAppActivationChanged(_ sender: NSButton) {
    defaults.set(sender.state == .on, forKey: "ignoreFinderAppActivation")
  }

  @objc private func followMovedWindowChanged(_ sender: NSButton) {
    defaults.set(sender.state == .on, forKey: "followMovedWindow")
    previewCheckbox.isEnabled = sender.state == .on
  }

  @objc private func previewChanged(_ sender: NSButton) {
    defaults.set(sender.state == .on, forKey: WindowMovePreview.setting)
    WindowMovePreview.requestAccessIfNeeded()
  }

  @objc private func edgeDragSwitchChanged(_ sender: NSButton) {
    let isEnabled = sender.state == .on
    defaults.set(isEnabled, forKey: "edgeDragSwitch")
    iss_set_edge_drag_enabled(isEnabled)
  }

  @objc private func topEdgeMissionControlChanged(_ sender: NSButton) {
    let isEnabled = sender.state == .on
    defaults.set(isEnabled, forKey: "topEdgeMissionControl")
    iss_set_top_edge_mission_control_enabled(isEnabled)
  }

  @objc private func carryHeldWindowChanged(_ sender: NSButton) {
    let isEnabled = sender.state == .on
    defaults.set(isEnabled, forKey: "carryHeldWindow")
    iss_set_carry_held_window_enabled(isEnabled)
  }

  @objc private func animationSpeedChanged(_ sender: NSPopUpButton) {
    let index = sender.indexOfSelectedItem
    guard index >= 0 && index < animationSpeedOptions.count else { return }

    var velocity: Double
    if index < animationSpeedValues.count {
      velocity = animationSpeedValues[index]
    } else {
      velocity = 2000.0
    }

    defaults.set(velocity, forKey: "gestureSpeed")
    iss_set_gesture_speed(velocity)
  }

  @objc private func hideMenuBarIconChanged(_ sender: NSButton) {
    let hide = sender.state == .on
    defaults.set(hide, forKey: "hideMenuBarIcon")
    (NSApp.delegate as? AppDelegate)?.setMenuBarIconVisible(!hide)
  }

  @objc private func launchAtLoginChanged(_ sender: NSButton) {
    let shouldEnable = sender.state == .on

    do {
      if shouldEnable {
        try SMAppService.mainApp.register()
      } else {
        try SMAppService.mainApp.unregister()
      }
    } catch {
      NSSound.beep()
      sender.state = shouldEnable ? .off : .on

      let alert = NSAlert()
      alert.messageText = "Failed to \(shouldEnable ? "enable" : "disable") launch at login"
      alert.informativeText = error.localizedDescription
      alert.alertStyle = .warning
      alert.runModal()
    }
  }
}
