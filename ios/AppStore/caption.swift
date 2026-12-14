// Puts a caption over each App Store screenshot, on the app icon's blue, at the screenshot's own pixel size:
//   cd ios/AppStore && swift caption.swift
// Reads screenshots/<size>/0N-<screen>.png and writes captioned/<size>/0N-<screen>.png (no alpha channel,
// which App Store Connect requires).
import AppKit
import UniformTypeIdentifiers

let captions: [String: (title: String, line: String)] = [
    "page": ("Your device’s own page", "Loaded from the device over Bluetooth"),
    "devices": ("Pick a device nearby", "Any device that serves a BLE-HTML page"),
    "pin": ("Enter the code it shows", "The first time, to check you’re at the device"),
    "start": ("Nothing goes online", "The app talks only to the device you choose"),
]

let fm = FileManager.default
let srgb = CGColorSpace(name: CGColorSpace.sRGB)!
func color(_ hex: UInt32, _ alpha: CGFloat = 1) -> CGColor {
    CGColor(srgbRed: CGFloat(hex >> 16 & 0xff) / 255, green: CGFloat(hex >> 8 & 0xff) / 255,
            blue: CGFloat(hex & 0xff) / 255, alpha: alpha)
}

func caption(_ input: URL, _ output: URL, _ text: (title: String, line: String), iPad: Bool) throws {
    guard let src = CGImageSourceCreateWithURL(input as CFURL, nil),
          let shot = CGImageSourceCreateImageAtIndex(src, 0, nil) else { throw CocoaError(.fileReadCorruptFile) }
    let w = CGFloat(shot.width), h = CGFloat(shot.height)
    let u = iPad ? 1.25 : w / 1320                        // layout unit: 1 px on the 6.9-inch iPhone
    let ctx = CGContext(data: nil, width: shot.width, height: shot.height, bitsPerComponent: 8, bytesPerRow: 0,
                        space: srgb, bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)!

    // The icon's gradient, top left to bottom right (Core Graphics counts y from the bottom)
    let gradient = CGGradient(colorsSpace: srgb, colors: [color(0x3d7bff), color(0x1c3fc2)] as CFArray,
                              locations: [0, 1])!
    ctx.drawLinearGradient(gradient, start: CGPoint(x: 0, y: h), end: CGPoint(x: w, y: 0), options: [])

    // The caption, centred, from the top down
    NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: false)
    let centred = NSMutableParagraphStyle()
    centred.alignment = .center
    let textWidth = w * 0.88
    var y = h - 140 * u
    for (string, size, weight, alpha) in [(text.title, 84 * u, NSFont.Weight.bold, 1.0),
                                          (text.line, 46 * u, NSFont.Weight.regular, 0.85)] {
        let s = NSAttributedString(string: string, attributes: [
            .font: NSFont.systemFont(ofSize: size, weight: weight),
            .foregroundColor: NSColor.white.withAlphaComponent(alpha),
            .paragraphStyle: centred,
        ])
        let height = ceil(s.boundingRect(with: NSSize(width: textWidth, height: 10_000),
                                         options: .usesLineFragmentOrigin).height)
        y -= height
        s.draw(with: NSRect(x: (w - textWidth) / 2, y: y, width: textWidth, height: height),
               options: .usesLineFragmentOrigin)
        y -= 22 * u
    }
    NSGraphicsContext.current = nil

    // The screenshot in a dark bezel, scaled to fill the rest
    let bezel = 18 * u, top = y - 80 * u, bottom = 90 * u
    let scale = (top - bottom - 2 * bezel) / h
    let screen = CGRect(x: (w - w * scale) / 2, y: bottom + bezel, width: w * scale, height: h * scale)
    let radius = (iPad ? 40 : 170) * scale                // the display's own corners, in screenshot pixels
    let frame = screen.insetBy(dx: -bezel, dy: -bezel)
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -24 * u), blur: 70 * u, color: color(0x000000, 0.35))
    ctx.addPath(CGPath(roundedRect: frame, cornerWidth: radius + bezel, cornerHeight: radius + bezel, transform: nil))
    ctx.setFillColor(color(0x0f1115))
    ctx.fillPath()
    ctx.restoreGState()
    ctx.saveGState()
    ctx.addPath(CGPath(roundedRect: screen, cornerWidth: radius, cornerHeight: radius, transform: nil))
    ctx.clip()
    ctx.interpolationQuality = .high
    ctx.draw(shot, in: screen)
    ctx.restoreGState()

    guard let image = ctx.makeImage(),
          let dest = CGImageDestinationCreateWithURL(output as CFURL, UTType.png.identifier as CFString, 1, nil)
    else { throw CocoaError(.fileWriteUnknown) }
    CGImageDestinationAddImage(dest, image, nil)
    guard CGImageDestinationFinalize(dest) else { throw CocoaError(.fileWriteUnknown) }
}

for size in try fm.contentsOfDirectory(atPath: "screenshots").sorted() where !size.hasPrefix(".") {
    let out = URL(fileURLWithPath: "captioned/\(size)")
    try fm.createDirectory(at: out, withIntermediateDirectories: true)
    for file in try fm.contentsOfDirectory(atPath: "screenshots/\(size)").sorted() where file.hasSuffix(".png") {
        let screen = String(file.dropLast(4).drop(while: { $0 != "-" }).dropFirst())   // 01-page.png -> page
        guard let text = captions[screen] else { print("no caption for \(size)/\(file)"); continue }
        try caption(URL(fileURLWithPath: "screenshots/\(size)/\(file)"), out.appendingPathComponent(file), text,
                    iPad: size.hasPrefix("ipad"))
        print("captioned/\(size)/\(file)")
    }
}
