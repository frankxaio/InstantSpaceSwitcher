import XCTest
@testable import InstantSpaceSwitcher

final class WindowMoveSessionTests: XCTestCase {
  private func session(follow: Bool = true) -> WindowMoveSession {
    WindowMoveSession(windowID: 42, displayID: "display", follow: follow, target: 0, now: 0)
  }

  func testFirstMoveIsImmediateAndFollowUpsCoalesce() {
    var move = session()
    XCTAssertEqual(move.advance(current: 1, now: 0), .move(42, 0))
    move.request(1, now: 0.03)
    move.request(2, now: 0.06)
    XCTAssertEqual(move.advance(current: 0, now: 0.10), .wait)
    XCTAssertEqual(move.advance(current: 0, now: 0.15), .wait)
    XCTAssertEqual(move.advance(current: 0, now: 0.23), .move(42, 2))
  }

  func testRequestsDuringCaptureOnlySendLatestDestination() {
    var move = session()
    XCTAssertEqual(move.advance(current: 1, now: 0), .move(42, 0))
    move.request(1, now: 0.015)
    move.request(2, now: 0.04)
    XCTAssertEqual(move.destinationAfterCapture(now: 0.06), 2)
    XCTAssertEqual(move.advance(current: 2, now: 0.10), .wait)
    XCTAssertEqual(move.advance(current: 2, now: 0.30), .finish)
  }

  func testReversalWaitsForStableLandingAndKeepsOriginalWindow() {
    var move = session()
    move.request(2, now: 0)
    XCTAssertEqual(move.advance(current: 0, now: 0.09), .move(42, 2))
    move.request(1, now: 0.10)
    move.request(0, now: 0.12)
    XCTAssertEqual(move.advance(current: 1, now: 0.22), .wait)
    XCTAssertEqual(move.advance(current: 2, now: 0.25), .wait)
    XCTAssertEqual(move.advance(current: 1, now: 0.30), .wait)
    XCTAssertEqual(move.advance(current: 2, now: 0.39), .wait)
    XCTAssertEqual(move.advance(current: 2, now: 0.45), .wait)
    XCTAssertEqual(move.advance(current: 2, now: 0.53), .move(42, 0))
    XCTAssertEqual(move.advance(current: 0, now: 0.58), .wait)
    XCTAssertEqual(move.advance(current: 0, now: 0.72), .finish)
  }

  func testTimeoutNeverReplaysQueuedDestination() {
    var move = session()
    XCTAssertEqual(move.advance(current: 2, now: 0.09), .move(42, 0))
    move.request(1, now: 0.12)
    XCTAssertEqual(move.advance(current: 2, now: 1.31), .finish)
  }

  func testRepeatedTargetDoesNotSendSecondMove() {
    var move = session()
    XCTAssertEqual(move.advance(current: 2, now: 0.09), .move(42, 0))
    move.request(0, now: 0.10)
    XCTAssertEqual(move.advance(current: 0, now: 0.15), .wait)
    XCTAssertEqual(move.advance(current: 0, now: 0.30), .wait)
    XCTAssertEqual(move.advance(current: 0, now: 0.33), .finish)
  }

  func testMoveWithoutFollowingDoesNotWaitForSpaceChange() {
    var move = session(follow: false)
    XCTAssertEqual(move.advance(current: 2, now: 0.09), .move(42, 0))
    XCTAssertEqual(move.advance(current: 2, now: 0.15), .wait)
    XCTAssertEqual(move.advance(current: 2, now: 0.30), .finish)
  }
}

extension WindowMoveSessionTests {
  func testRapidMovesAcrossThreeSpacesAtDifferentDockSpeeds() {
    for interval in stride(from: 10, through: 190, by: 10) {
      for lag in stride(from: 20, through: 500, by: 20) {
        for offset in 0..<3 {
          simulateBurst(interval: interval, lag: lag, offset: offset)
        }
      }
    }
  }

  private func simulateBurst(interval: Int, lag: Int, offset: Int) {
    var move = WindowMoveSession(windowID: 42, displayID: "display", follow: true,
                                 target: UInt32(offset), now: 0)
    var landing = -1000
    var destination: UInt32 = 0
    var current: UInt32 = 0
    var finished = false
    let lastPress = 20 * interval
    for ms in stride(from: 0, through: lastPress + 2200, by: 10) {
      let now = Double(ms) / 1000
      if ms == landing { current = destination }
      if ms > 0 && ms % interval == 0 && ms <= lastPress {
        move.request(UInt32((ms / interval + offset) % 3), now: now)
      }
      guard ms % 40 == 0 else { continue }
      switch move.advance(current: current, now: now) {
      case .wait:
        continue
      case .finish:
        XCTAssertTrue(ms > lastPress)
        finished = true
      case .move(let id, let target):
        XCTAssertEqual(id, 42)
        XCTAssertTrue(ms >= landing + 120)
        landing = ms + (target == current ? 0 : lag)
        destination = target
      }
      if finished { break }
    }
    XCTAssertTrue(finished)
    XCTAssertEqual(current, UInt32((20 + offset) % 3))
  }
}
