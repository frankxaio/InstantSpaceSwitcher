import AppKit
import ISS

enum MenuBarIconRenderer {
  static func renderIcon(for info: ISSSpaceInfo) -> NSImage? {
    let iconSize: CGFloat = 18
    let cornerRadius: CGFloat = 6
    let displayText = String(Int(info.currentIndex) + 1)

    let image = NSImage(size: NSSize(width: iconSize, height: iconSize), flipped: false) { rect in
      guard let context = NSGraphicsContext.current?.cgContext else {
        return false
      }

      context.beginTransparencyLayer(auxiliaryInfo: nil)

      let path = NSBezierPath(roundedRect: rect, xRadius: cornerRadius, yRadius: cornerRadius)
      NSColor.black.setFill()
      path.fill()

      context.setBlendMode(.destinationOut)

      let attributes: [NSAttributedString.Key: Any] = [
        .font: NSFont.systemFont(ofSize: iconSize * 0.6, weight: .bold),
        .foregroundColor: NSColor.white,
      ]

      let textSize = displayText.size(withAttributes: attributes)
      let textRect = NSRect(
        x: (iconSize - textSize.width) / 2,
        y: (iconSize - textSize.height) / 2,
        width: textSize.width,
        height: textSize.height
      )

      displayText.draw(in: textRect, withAttributes: attributes)

      context.endTransparencyLayer()
      return true
    }

    image.isTemplate = true
    return image
  }
}
