import XCTest
import ISS

@_silgen_name("iss_swipe_progress")
private func iss_swipe_progress(_ direction: ISSDirection, _ natural: Bool) -> Double

final class SwipeProgressTests: XCTestCase {
  func testNaturalScrollingUsesNegativeProgressForRight() {
    XCTAssertEqual(iss_swipe_progress(ISSDirectionRight, true), -0.000016)
    XCTAssertEqual(iss_swipe_progress(ISSDirectionLeft, true), 0.000016)
  }

  func testReverseScrollingInvertsBothDirections() {
    XCTAssertEqual(iss_swipe_progress(ISSDirectionRight, false), 0.000016)
    XCTAssertEqual(iss_swipe_progress(ISSDirectionLeft, false), -0.000016)
  }
}
