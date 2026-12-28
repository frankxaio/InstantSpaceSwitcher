import Foundation

/// One physical window for a burst of move shortcuts. New requests replace the
/// destination, never the window while the Dock is changing frontmost apps.
struct WindowMoveSession {
  enum Step: Equatable {
    case wait
    case move(UInt32, UInt32)
    case finish
  }

  let windowID: UInt32
  let displayID: String
  let follow: Bool
  private var requested: UInt32
  private var sent: UInt32?
  private var requestedAt: TimeInterval
  private var sentAt: TimeInterval = 0
  private var landedAt: TimeInterval?
  private var synchronousLanding = false

  init(windowID: UInt32, displayID: String, follow: Bool, target: UInt32, now: TimeInterval) {
    self.windowID = windowID
    self.displayID = displayID
    self.follow = follow
    requested = target
    requestedAt = now
  }

  mutating func request(_ target: UInt32, now: TimeInterval) {
    requested = target
    requestedAt = now
  }

  mutating func markSynchronousLanding(now: TimeInterval) {
    synchronousLanding = true
    landedAt = now
  }

  func graceTimeRemaining(now: TimeInterval) -> TimeInterval? {
    guard synchronousLanding, let sent, sent == requested else { return nil }
    return max(0, 0.22 - (now - requestedAt))
  }

  mutating func advance(current: UInt32, now: TimeInterval) -> Step {
    if let sent {
      if synchronousLanding {
        if sent == requested {
          return now - requestedAt >= 0.22 ? .finish : .wait
        }
        // Synchronous SkyLight move already landed; forward immediately with no Dock debounce.
      } else {
        // A prediction or an intermediate notification is not a landing.
        // Abandon stalled transitions instead of injecting more swipes.
        if follow && current != sent {
          landedAt = nil
          return now - sentAt < 1.2 ? .wait : .finish
        }
        guard let landedAt else {
          self.landedAt = now
          return .wait
        }
        guard now - landedAt >= 0.12 else { return .wait }
        if sent == requested {
          // Passing back through this target mid-burst must not recapture
          // whatever window the Dock happens to have focused.
          return now - requestedAt >= 0.22 ? .finish : .wait
        }
        // The first keypress is immediate. Only debounce requests arriving
        // during an existing move, once the previous landing is stable.
        if now - requestedAt < 0.08 { return .wait }
      }
    }

    synchronousLanding = false
    sent = requested
    sentAt = now
    landedAt = nil
    return .move(windowID, requested)
  }
}
