import AppKit
import ApplicationServices
import Combine
import ISS

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
  private let menuBarController = MenuBarController()
  private let hotkeyStore = HotkeyStore.shared
  private lazy var preferencesWindowController = PreferencesWindowController()
  private let movePreview = WindowMovePreview()
  private var moveSession: WindowMoveSession?
  private var moveTask: Task<Void, Never>?
  private var moveStartedAt: TimeInterval = 0
  private var currentSpaceIndex: UInt32?
  private var lastSpaceIndex: UInt32?
  private var cancellables = Set<AnyCancellable>()
  private var spaceChangeObserver: Any?
  private var appActivationObserver: Any?
  private var suppressAppActivationUntil: Date = .distantPast
  private var activationGuardStart: Date = .distantPast
  private var lastRegularAppPid: pid_t = 0
  private var pendingSwitchApp: NSRunningApplication?
  private var pendingSwitchPreviousPid: pid_t = 0
  private var pendingSwitchTargetIndex: UInt32?
  private var pendingSwitchDeadline: Date = .distantPast
  private var pendingSwitchGeneration: UInt64 = 0

  func applicationWillFinishLaunching(_ notification: Notification) {
    NSAppleEventManager.shared().setEventHandler(
      self,
      andSelector: #selector(handleReopen),
      forEventClass: kCoreEventClass,
      andEventID: kAEReopenApplication
    )
  }

  @objc private func handleReopen(_ event: NSAppleEventDescriptor, withReplyEvent replyEvent: NSAppleEventDescriptor) {
    preferencesWindowController.present()
  }

  func applicationDidFinishLaunching(_ notification: Notification) {
    ensureAccessibilityPermission()

    retryIssInit()

    if UserDefaults.standard.bool(forKey: "swipeOverride") {
      iss_set_swipe_override(true)
    }

    let gestureSpeed = UserDefaults.standard.double(forKey: "gestureSpeed")
    if gestureSpeed > 0 {
      iss_set_gesture_speed(gestureSpeed)
    }

    if UserDefaults.standard.object(forKey: "overlayDetectionEnabled") as? Bool ?? true {
      iss_set_overlay_detection_enabled(true)
    }

    iss_set_edge_drag_enabled(UserDefaults.standard.bool(forKey: "edgeDragSwitch"))
    iss_set_top_edge_mission_control_enabled(UserDefaults.standard.object(forKey: "topEdgeMissionControl") as? Bool ?? true)
    iss_set_carry_held_window_enabled(UserDefaults.standard.object(forKey: "carryHeldWindow") as? Bool ?? true)

    iss_set_switch_callback { newSpaceIndex in
      DispatchQueue.main.async {
        if let delegate = NSApp.delegate as? AppDelegate {
          delegate.handleExternalSwitchCallback()
        }
        OSDWindow.shared.show(message: "\(newSpaceIndex + 1)")
      }
    }

    setupMainMenu()
    menuBarController.delegate = self
    menuBarController.setup()

    if UserDefaults.standard.bool(forKey: "hideMenuBarIcon") {
      menuBarController.setIconVisible(false)
    }

    bindHotkeys()
    observeSpaceChanges()
    observeAppActivation()
    refreshSpaceInfo()

    if let appIcon = Bundle.main.image(forResource: "ISS") ?? NSImage(named: "ISS") {
      NSApp.applicationIconImage = appIcon
    }
  }

  func applicationWillTerminate(_ notification: Notification) {
    cancelWindowMove()
    iss_destroy()
    stopObservingSpaceChanges()
    stopObservingAppActivation()
  }

  private func retryIssInit() {
    if iss_init() {
      WindowMovePreview.requestAccessIfNeeded()
      return
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
      self?.retryIssInit()
    }
  }

  private func ensureAccessibilityPermission() {
    guard !AXIsProcessTrusted() else { return }

    if let bundleId = Bundle.main.bundleIdentifier {
      let task = Process()
      task.executableURL = URL(fileURLWithPath: "/usr/bin/tccutil")
      task.arguments = ["reset", "Accessibility", bundleId]
      try? task.run()
      task.waitUntilExit()
    }

    let promptKey = kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String
    let options = [promptKey: true] as CFDictionary
    _ = AXIsProcessTrustedWithOptions(options)
  }

  private func setupMainMenu() {
    let mainMenu = NSMenu()

    // App menu
    let appMenuItem = NSMenuItem()
    mainMenu.addItem(appMenuItem)

    let appMenu = NSMenu(title: Constants.appName)
    appMenuItem.submenu = appMenu

    let aboutItem = NSMenuItem(
      title: "About", action: #selector(openAbout(_:)), keyEquivalent: "")
    aboutItem.target = self
    aboutItem.image = NSImage(systemSymbolName: "info.circle", accessibilityDescription: nil)
    appMenu.addItem(aboutItem)

    appMenu.addItem(NSMenuItem.separator())

    let preferencesItem = NSMenuItem(
      title: "Settings…", action: #selector(openPreferences(_:)), keyEquivalent: ",")
    preferencesItem.target = self
    preferencesItem.image = NSImage(systemSymbolName: "gearshape", accessibilityDescription: nil)
    appMenu.addItem(preferencesItem)

    appMenu.addItem(NSMenuItem.separator())

    let servicesItem = NSMenuItem(title: "Services", action: nil, keyEquivalent: "")
    let servicesMenu = NSMenu()
    servicesItem.submenu = servicesMenu
    NSApp.servicesMenu = servicesMenu
    appMenu.addItem(servicesItem)

    appMenu.addItem(NSMenuItem.separator())

    let hideItem = NSMenuItem(
      title: "Hide \(Constants.appName)", action: #selector(NSApplication.hide(_:)),
      keyEquivalent: "h")
    hideItem.target = NSApp
    appMenu.addItem(hideItem)

    let hideOthersItem = NSMenuItem(
      title: "Hide Others", action: #selector(NSApplication.hideOtherApplications(_:)),
      keyEquivalent: "h")
    hideOthersItem.keyEquivalentModifierMask = [.command, .option]
    hideOthersItem.target = NSApp
    appMenu.addItem(hideOthersItem)

    let showAllItem = NSMenuItem(
      title: "Show All", action: #selector(NSApplication.unhideAllApplications(_:)),
      keyEquivalent: "")
    showAllItem.target = NSApp
    appMenu.addItem(showAllItem)

    appMenu.addItem(NSMenuItem.separator())

    let quitItem = NSMenuItem(
      title: "Quit", action: #selector(NSApplication.terminate(_:)),
      keyEquivalent: "q")
    quitItem.target = NSApp
    appMenu.addItem(quitItem)

    // File menu
    let fileMenuItem = NSMenuItem()
    mainMenu.addItem(fileMenuItem)

    let fileMenu = NSMenu(title: "File")
    fileMenuItem.submenu = fileMenu

    let closeItem = NSMenuItem(
      title: "Close Window", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
    fileMenu.addItem(closeItem)

    NSApp.mainMenu = mainMenu
  }

  @objc private func openPreferences(_ sender: Any?) {
    preferencesWindowController.present()
  }

  @objc private func openAbout(_ sender: Any?) {
    NSApp.activate(ignoringOtherApps: true)
    NSApp.orderFrontStandardAboutPanel(sender)
    // Ensure window comes to front if already open
    NSApp.windows.first(where: { $0.title.contains("About") })?.makeKeyAndOrderFront(nil)
  }

  private func bindHotkeys() {
    reregisterAllHotkeys()
    // Published properties notify before assignment. Read the completed batch once.
    hotkeyStore.objectWillChange.debounce(for: .zero, scheduler: RunLoop.main)
      .sink { [weak self] in self?.reregisterAllHotkeys() }
      .store(in: &cancellables)
  }

  func setMenuBarIconVisible(_ visible: Bool) {
    menuBarController.setIconVisible(visible)
  }

  func reregisterAllHotkeys() {
    menuBarController.updateShortcuts()
    HotKeyManager.shared.registerAll(from: hotkeyStore) { [weak self] identifier in
      guard let self else { return }
      switch identifier {
      case .left:
        self.performSpaceSwitch(ISSDirectionLeft)
      case .right:
        self.performSpaceSwitch(ISSDirectionRight)
      case .lastSpace:
        self.performSpaceLastSpace()
      case .hideOthersInCurrentSpace:
        self.performHideOthersInCurrentSpace()
      default:
        if let index = identifier.spaceIndex {
          self.performSpaceSwitchToIndex(UInt32(index))
        } else if let number = identifier.moveToSpaceNumber {
          self.performMoveWindowToIndex(UInt32(number - 1))
        }
      }
    }
  }

  private func performSpaceSwitch(_ direction: ISSDirection) {
    cancelWindowMove()
    clearPendingAppSwitch()
    if !iss_switch(direction) { NSSound.beep() }
  }

  private func performSpaceSwitchToIndex(_ index: UInt32) {
    cancelWindowMove()
    clearPendingAppSwitch()
    if !iss_switch_to_index(index) { NSSound.beep() }
  }

  private func performSpaceLastSpace() {
    guard let lastSpaceIndex, lastSpaceIndex != currentSpaceIndex else {
      NSSound.beep()
      return
    }

    performSpaceSwitchToIndex(lastSpaceIndex)
  }

  private func cancelWindowMove() {
    iss_cancel_window_transfer()
    moveTask?.cancel()
    moveTask = nil
    movePreview.hide()
    moveSession = nil
  }

  private func performMoveWindowToIndex(_ index: UInt32) {
    clearPendingAppSwitch()
    let now = ProcessInfo.processInfo.systemUptime
    if moveSession != nil && !clickedSinceMove(now) {
      moveSession?.request(index, now: now)
      return
    }
    cancelWindowMove()
    var info = ISSSpaceInfo()
    guard iss_get_space_info(&info), index < info.spaceCount else { NSSound.beep(); return }
    let windowID = iss_focused_window_id()
    guard windowID != 0 else { NSSound.beep(); return }

    let follow = UserDefaults.standard.object(forKey: "followMovedWindow") as? Bool ?? true
    moveStartedAt = now
    moveSession = WindowMoveSession(windowID: windowID, displayID: displayID(&info),
                                    follow: follow, target: index, now: now)
    moveTask = Task { @MainActor [weak self] in
      guard !Task.isCancelled else { return }
      await self?.advanceWindowMove()
      while !Task.isCancelled, let self, self.moveSession != nil {
        // Check visibility only while a transfer is outstanding.
        // The normal Space notification can also complete it between ticks.
        switch iss_update_window_transfer() {
        case ISSTransferWaiting:
          try? await Task.sleep(nanoseconds: 4_000_000)
        case ISSTransferCancelled:
          self.cancelWindowMove()
        default:
          if self.movePreview.panel != nil {
            // The bridge dispatches asynchronously. Wait for the real window
            // to be on screen and raised, then allow a compositor frame.
            if self.clickedSinceMove(ProcessInfo.processInfo.systemUptime) {
              self.cancelWindowMove()
              return
            }
            if iss_window_focus_pending() || !WindowMovePreview.isOnScreen(windowID) {
              try? await Task.sleep(for: .milliseconds(12))
              continue
            }
            try? await Task.sleep(for: .milliseconds(32))
            guard !Task.isCancelled else { return }
            if !WindowMovePreview.isOnScreen(windowID) { continue }
            self.movePreview.hide()
          } else {
            try? await Task.sleep(for: .milliseconds(40))
          }
          if !Task.isCancelled { await self.advanceWindowMove() }
        }
      }
    }
  }

  private func displayID(_ info: inout ISSSpaceInfo) -> String {
    withUnsafeBytes(of: &info.displayID) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
  }

  private func clickedSinceMove(_ now: TimeInterval) -> Bool {
    CGEventSource.secondsSinceLastEventType(.combinedSessionState, eventType: .leftMouseDown)
      < now - moveStartedAt
  }

  private func advanceWindowMove() async {
    let now = ProcessInfo.processInfo.systemUptime
    var info = ISSSpaceInfo()
    guard let session = moveSession, !clickedSinceMove(now), iss_get_space_info(&info),
          displayID(&info) == session.displayID else {
      cancelWindowMove()
      return
    }
    switch moveSession?.advance(current: info.currentIndex, now: now) {
    case .move(let window, let target):
      var index = target
      if session.follow, index != info.currentIndex, index < info.spaceCount, WindowMovePreview.enabled {
        let snapshot = await WindowMovePreview.prepare(windowID: window)
        guard !Task.isCancelled else { return }
        // Recheck even if capture failed. A click or display change while
        // waiting must never send the original window to a different Space.
        var current = ISSSpaceInfo()
        guard !clickedSinceMove(ProcessInfo.processInfo.systemUptime),
              iss_get_space_info(&current), current.currentIndex == info.currentIndex,
              displayID(&current) == session.displayID,
              iss_focused_window_id() == window else {
          cancelWindowMove()
          return
        }
        index = moveSession?.destinationAfterCapture(now: ProcessInfo.processInfo.systemUptime) ?? target
        if let snapshot, index != current.currentIndex, WindowMovePreview.enabled,
           NSWorkspace.shared.frontmostApplication?.processIdentifier == snapshot.owner {
          movePreview.show(snapshot)
          await movePreview.waitUntilVisible()
          guard !Task.isCancelled else { return }
          if clickedSinceMove(ProcessInfo.processInfo.systemUptime) {
            cancelWindowMove()
            return
          }
        }
      }
      guard index < info.spaceCount, iss_move_window_to_index(window, index, session.follow) else {
        cancelWindowMove()
        NSSound.beep()
        return
      }
    case .finish, nil:
      cancelWindowMove()
    case .wait:
      break
    }
  }

  private func performHideOthersInCurrentSpace() {
    cancelWindowMove()
    guard let frontmost = NSWorkspace.shared.frontmostApplication else { return }
    _ = iss_hide_others_in_current_space(
      frontmost.processIdentifier,
      { pid in
        guard let app = NSRunningApplication(processIdentifier: pid) else { return false }
        return app.activationPolicy == .regular
      },
      { pid in
        if let app = NSRunningApplication(processIdentifier: pid), !app.isHidden {
          app.hide()
        }
      }
    )
  }

  private func clearPendingAppSwitch() {
    pendingSwitchApp = nil
    pendingSwitchPreviousPid = 0
    pendingSwitchTargetIndex = nil
    pendingSwitchDeadline = .distantPast
    pendingSwitchGeneration &+= 1
  }

  private func guardTransition(for duration: TimeInterval) {
    let now = Date()
    if now >= suppressAppActivationUntil { activationGuardStart = now }
    suppressAppActivationUntil = max(suppressAppActivationUntil, now.addingTimeInterval(duration))
  }

  private func isTransitionActivation(at now: Date) -> Bool {
    guard now < suppressAppActivationUntil else { return false }
    // Ignore Dock focus changes, but respect fresh input such as Cmd+Tab.
    let elapsed = now.timeIntervalSince(activationGuardStart)
    let state = CGEventSourceStateID.combinedSessionState
    if CGEventSource.secondsSinceLastEventType(state, eventType: .keyDown) < elapsed ||
       CGEventSource.secondsSinceLastEventType(state, eventType: .leftMouseDown) < elapsed {
      suppressAppActivationUntil = .distantPast
      return false
    }
    return true
  }

  private func handleExternalSwitchCallback() {
    if pendingSwitchApp == nil && !iss_window_focus_pending() {
      activationGuardStart = Date()
      guardTransition(for: 0.6)
    }
    // The Space notification will refresh the menu bar. Don't query the
    // display layout ahead of a move while the Dock is switching Spaces.
    if moveSession?.follow != true { refreshSpaceInfo() }
  }

  private func reinforcePendingAppFocus(_ app: NSRunningApplication, generation: UInt64, delay: TimeInterval) {
    DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
      guard let self,
            self.pendingSwitchGeneration == generation,
            !app.isTerminated else { return }
      if NSWorkspace.shared.frontmostApplication?.processIdentifier != app.processIdentifier {
        app.activate(options: [])
      }
    }
  }

  private func refreshSpaceInfo() {
    var info = ISSSpaceInfo()
    if iss_get_menubar_space_info(&info) {
      if currentSpaceIndex != info.currentIndex {
        lastSpaceIndex = currentSpaceIndex
        currentSpaceIndex = info.currentIndex
      }

      menuBarController.updateWithSpaceInfo(info)
    } else {
      menuBarController.updateWithSpaceInfo(nil)
    }
  }

  private func observeSpaceChanges() {
    stopObservingSpaceChanges()
    spaceChangeObserver = NSWorkspace.shared.notificationCenter.addObserver(
      forName: NSWorkspace.activeSpaceDidChangeNotification,
      object: nil,
      queue: .main
    ) { [weak self] _ in
      Task { @MainActor [weak self] in
        guard let self else { return }
        if iss_update_window_transfer() == ISSTransferCancelled {
          self.cancelWindowMove()
        }
        if iss_window_focus_pending() {
          iss_try_pending_focus()
        } else {
          self.guardTransition(for: 0.35)
        }
        self.refreshSpaceInfo()
        iss_reset_predictions()
        if let pendingApp = self.pendingSwitchApp,
           Date() < self.pendingSwitchDeadline,
           let targetIndex = self.pendingSwitchTargetIndex,
           self.currentSpaceIndex == targetIndex {
          let gen = self.pendingSwitchGeneration
          let postLandingDeadline = Date().addingTimeInterval(0.25)
          if postLandingDeadline < self.pendingSwitchDeadline {
            self.pendingSwitchDeadline = postLandingDeadline
          }
          if NSWorkspace.shared.frontmostApplication?.processIdentifier != pendingApp.processIdentifier {
            pendingApp.activate(options: [])
          }
          self.reinforcePendingAppFocus(pendingApp, generation: gen, delay: 0.06)
        }
        self.menuBarController.scheduleRefresh(after: 0.2)
      }
    }
  }

  private func stopObservingSpaceChanges() {
    if let observer = spaceChangeObserver {
      NSWorkspace.shared.notificationCenter.removeObserver(observer)
      spaceChangeObserver = nil
    }
  }

  // Only the expensive all-windows snapshot runs off the main actor. Resolve
  // against live Space state after returning, in case the user moved meanwhile.
  private nonisolated static func allWindows(for pid: pid_t) async -> CFArray? {
    iss_copy_app_windows(pid, false)
  }

  private func observeAppActivation() {
    stopObservingAppActivation()
    lastRegularAppPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
    appActivationObserver = NSWorkspace.shared.notificationCenter.addObserver(
      forName: NSWorkspace.didActivateApplicationNotification,
      object: nil,
      queue: .main
    ) { [weak self] notification in
      let app = notification.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
      Task { @MainActor [weak self] in
        guard let self else { return }
        defer { self.menuBarController.scheduleRefresh(after: 0.1) }

        guard let app,
              app.activationPolicy == .regular,
              app.processIdentifier != ProcessInfo.processInfo.processIdentifier else {
          return
        }

        let now = Date()
        let previousPid = self.lastRegularAppPid

        if let pendingApp = self.pendingSwitchApp, now < self.pendingSwitchDeadline {
          if app.processIdentifier == pendingApp.processIdentifier {
            self.lastRegularAppPid = app.processIdentifier
            return
          }
          // macOS Dock swipes often briefly reactivate Finder or the app from the previous space
          // during/right after the transition; ignore that pullback and keep the target app focused.
          if app.processIdentifier == self.pendingSwitchPreviousPid ||
             app.bundleIdentifier == "com.apple.finder" {
            pendingApp.activate(options: [])
            return
          }
          // User explicitly switched to a different third app; cancel the pending guard and proceed.
          self.clearPendingAppSwitch()
        } else if self.pendingSwitchApp != nil {
          self.clearPendingAppSwitch()
        }

        self.lastRegularAppPid = app.processIdentifier

        guard self.moveSession == nil, !iss_window_focus_pending(),
              !self.isTransitionActivation(at: now),
              UserDefaults.standard.object(forKey: "switchSpaceOnAppActivation") as? Bool ?? true else {
          return
        }

        if app.bundleIdentifier == "com.apple.finder",
           UserDefaults.standard.object(forKey: "ignoreFinderAppActivation") as? Bool ?? true {
          return
        }

        self.pendingSwitchGeneration &+= 1
        let lookup = self.pendingSwitchGeneration
        let pid = app.processIdentifier
        if let visible = iss_copy_app_windows(pid, true),
           iss_find_space_index_for_windows(visible, nil) { return }

        guard let windows = await Self.allWindows(for: pid),
              lookup == self.pendingSwitchGeneration, !app.isTerminated,
              NSWorkspace.shared.frontmostApplication?.processIdentifier == pid,
              !self.isTransitionActivation(at: Date()), !iss_window_focus_pending(),
              UserDefaults.standard.object(forKey: "switchSpaceOnAppActivation") as? Bool ?? true
        else { return }
        var targetIndex: UInt32 = 0
        if iss_find_space_index_for_windows(windows, &targetIndex) {
          self.pendingSwitchApp = app
          self.pendingSwitchPreviousPid = previousPid
          self.pendingSwitchTargetIndex = targetIndex
          self.pendingSwitchDeadline = Date().addingTimeInterval(0.7)
          self.pendingSwitchGeneration &+= 1
          let gen = self.pendingSwitchGeneration
          guard iss_switch_to_index(targetIndex) else {
            self.clearPendingAppSwitch()
            return
          }
          self.reinforcePendingAppFocus(app, generation: gen, delay: 0.12)
        }
      }
    }
  }

  private func stopObservingAppActivation() {
    if let observer = appActivationObserver {
      NSWorkspace.shared.notificationCenter.removeObserver(observer)
      appActivationObserver = nil
    }
  }

}

extension AppDelegate: MenuBarControllerDelegate {
  func menuBarControllerDidRequestSwitchLeft(_ controller: MenuBarController) {
    performSpaceSwitch(ISSDirectionLeft)
  }

  func menuBarControllerDidRequestSwitchRight(_ controller: MenuBarController) {
    performSpaceSwitch(ISSDirectionRight)
  }

  func menuBarControllerDidRequestPreferences(_ controller: MenuBarController) {
    preferencesWindowController.present()
  }

  func menuBarController(
    _ controller: MenuBarController, didRequestSwitchToSpaceAtIndex index: UInt32
  ) {
    performSpaceSwitchToIndex(index)
    controller.scheduleRefresh(after: 0.25)
  }

  func menuBarControllerDidRequestRefresh(_ controller: MenuBarController) {
    refreshSpaceInfo()
  }
}
