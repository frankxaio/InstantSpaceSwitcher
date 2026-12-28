import AppKit
import Carbon

class HotKeyManager {
  static let shared = HotKeyManager()

  struct Shortcut: Hashable {
    let keyCode: UInt32
    let modifiers: UInt32
    let rightOption: Bool

    init(_ combination: HotkeyCombination) {
      keyCode = combination.keyCode
      modifiers = combination.modifiers
      rightOption = combination.optionKeyKind == .right
    }

    init(keyCode: UInt32, flags: UInt64) {
      self.keyCode = keyCode
      modifiers = HotkeyModifierState.carbonMask(fromRawFlags: flags)
      rightOption = HotkeyModifierState.isRightOptionPressed(rawFlags: flags)
    }
  }

  // Coalesce only consecutive destinations of the same kind.
  struct PendingActions {
    private(set) var actions: [HotkeyIdentifier] = []

    mutating func append(_ action: HotkeyIdentifier) {
      if let previous = actions.last,
         (action.spaceIndex != nil && previous.spaceIndex != nil) ||
         (action.moveToSpaceNumber != nil && previous.moveToSpaceNumber != nil) {
        actions.removeLast()
      }
      actions.append(action)
    }
  }

  private static let relevantModifierMask: UInt64 = UInt64(
    NSEvent.ModifierFlags([.command, .option, .control, .shift]).rawValue
  )

  private var shortcuts: [Shortcut: HotkeyIdentifier] = [:]
  private var hasUnmodifiedShortcut = false
  private var keyCodeMaskLo: UInt64 = 0
  private var keyCodeMaskHi: UInt64 = 0
  private var hasHighKeyCode = false
  private var handle: ((HotkeyIdentifier) -> Void)?
  private var pending = PendingActions()
  private var eventTap: CFMachPort?
  private var runLoopSource: CFRunLoopSource?
  private var retryScheduled = false

  private init() {}

  func registerAll(from store: HotkeyStore, handler: @escaping (HotkeyIdentifier) -> Void) {
    unregisterAll()
    handle = handler
    for id in HotkeyIdentifier.allCases where store.isEnabled(id) {
      let shortcut = Shortcut(store.combination(for: id))
      // Resolve duplicate bindings in declaration order.
      if shortcuts[shortcut] == nil {
        shortcuts[shortcut] = id
        if shortcut.modifiers == 0 {
          hasUnmodifiedShortcut = true
        }
        if shortcut.keyCode < 64 {
          keyCodeMaskLo |= (UInt64(1) << shortcut.keyCode)
        } else if shortcut.keyCode < 128 {
          keyCodeMaskHi |= (UInt64(1) << (shortcut.keyCode - 64))
        } else {
          hasHighKeyCode = true
        }
      }
    }
    if shortcuts.isEmpty {
      if let eventTap, CFMachPortIsValid(eventTap) {
        CGEvent.tapEnable(tap: eventTap, enable: false)
      }
      return
    }
    installEventTap()
  }

  func unregisterAll() {
    shortcuts.removeAll(keepingCapacity: true)
    hasUnmodifiedShortcut = false
    keyCodeMaskLo = 0
    keyCodeMaskHi = 0
    hasHighKeyCode = false
    pending = PendingActions()
    handle = nil
    if let eventTap, CFMachPortIsValid(eventTap) {
      CGEvent.tapEnable(tap: eventTap, enable: false)
    }
  }

  private func installEventTap() {
    if let eventTap {
      if CFMachPortIsValid(eventTap) {
        CGEvent.tapEnable(tap: eventTap, enable: true)
        return
      }
      self.eventTap = nil
      runLoopSource = nil
    }

    let eventMask = CGEventMask(1 << CGEventType.keyDown.rawValue)
    guard
      let eventTap = CGEvent.tapCreate(
        tap: .cgSessionEventTap,
        place: .headInsertEventTap,
        options: .defaultTap,
        eventsOfInterest: eventMask,
        callback: { _, type, event, userInfo in
          guard let userInfo else { return Unmanaged.passUnretained(event) }
          let manager = Unmanaged<HotKeyManager>.fromOpaque(userInfo).takeUnretainedValue()

          if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput {
            if !manager.shortcuts.isEmpty, let eventTap = manager.eventTap {
              CGEvent.tapEnable(tap: eventTap, enable: true)
            }
            return Unmanaged.passUnretained(event)
          }

          guard type == .keyDown else {
            return Unmanaged.passUnretained(event)
          }

          if manager.dispatch(event: event) {
            return nil
          }
          return Unmanaged.passUnretained(event)
        },
        userInfo: Unmanaged.passUnretained(self).toOpaque()
      )
    else {
      print("Failed to install hotkey event tap")
      scheduleEventTapRetry()
      return
    }

    retryScheduled = false
    self.eventTap = eventTap
    runLoopSource = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, eventTap, 0)
    if let runLoopSource {
      CFRunLoopAddSource(CFRunLoopGetMain(), runLoopSource, .commonModes)
    }
    CGEvent.tapEnable(tap: eventTap, enable: true)
  }

  private func scheduleEventTapRetry() {
    guard !retryScheduled else { return }
    retryScheduled = true

    DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
      guard let self else { return }
      self.retryScheduled = false
      guard !self.shortcuts.isEmpty else { return }
      self.installEventTap()
    }
  }

  private func dispatch(event: CGEvent) -> Bool {
    let rawFlags = event.flags.rawValue
    if !hasUnmodifiedShortcut && (rawFlags & Self.relevantModifierMask) == 0 {
      return false
    }
    let keyCode = UInt32(event.getIntegerValueField(.keyboardEventKeycode))
    if keyCode < 64 {
      if (keyCodeMaskLo & (UInt64(1) << keyCode)) == 0 { return false }
    } else if keyCode < 128 {
      if (keyCodeMaskHi & (UInt64(1) << (keyCode - 64))) == 0 { return false }
    } else if !hasHighKeyCode {
      return false
    }

    let shortcut = Shortcut(keyCode: keyCode, flags: rawFlags)
    guard let action = shortcuts[shortcut] else { return false }
    if (action.spaceIndex != nil || action.moveToSpaceNumber != nil) &&
       event.getIntegerValueField(.keyboardEventAutorepeat) != 0 {
      return true
    }

    let needsDispatch = pending.actions.isEmpty
    pending.append(action)
    if needsDispatch {
      DispatchQueue.main.async { [weak self] in
        guard let self else { return }
        let actions = self.pending.actions
        self.pending = PendingActions()
        for action in actions { self.handle?(action) }
      }
    }
    return true
  }

  static func preferredCombination(
    from combinations: [HotkeyCombination], keyCode: UInt32, eventModifierFlags flags: UInt64
  ) -> HotkeyCombination? {
    let shortcut = Shortcut(keyCode: keyCode, flags: flags)
    return combinations.first { Shortcut($0) == shortcut }
  }
}
