// SPDX-License-Identifier: Apache-2.0
#if EXPORT_ICON
import AppKit

// White · primary from Brand.dc.html. Keep the 7 × 9 grid and optical offset
// of the SVG. Snap the straight edges to the final pixel grid at each size.
@main
struct Icon {
    static func main() throws {
        let directory = URL(fileURLWithPath: CommandLine.arguments[1])
        for size in [16, 32, 128, 256, 512] {
            for scale in [1, 2] {
                let pixels = size * scale
                let context = CGContext(data: nil, width: pixels, height: pixels, bitsPerComponent: 8,
                                        bytesPerRow: 0, space: CGColorSpaceCreateDeviceRGB(),
                                        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
                draw(in: context, side: CGFloat(pixels))
                let image = NSBitmapImageRep(cgImage: context.makeImage()!)
                let filename = "icon_\(size)x\(size)" + (scale == 2 ? "@2x" : "") + ".png"
                try image.representation(using: .png, properties: [:])!.write(to: directory.appendingPathComponent(filename))
            }
        }
    }

    private static func draw(in context: CGContext, side: CGFloat) {
        context.translateBy(x: 0, y: side)
        context.scaleBy(x: 1, y: -1)
        // Fit the supplied square canvas to the macOS icon grid.
        let unit = side * 0.8046875 / 1024
        let inset = (side - unit * 1024) / 2
        context.translateBy(x: inset, y: inset)
        context.scaleBy(x: unit, y: unit)
        context.move(to: CGPoint(x: 0, y: 512))
        context.addCurve(to: CGPoint(x: 512, y: 0), control1: CGPoint(x: 0, y: 61.44), control2: CGPoint(x: 61.44, y: 0))
        context.addCurve(to: CGPoint(x: 1024, y: 512), control1: CGPoint(x: 962.56, y: 0), control2: CGPoint(x: 1024, y: 61.44))
        context.addCurve(to: CGPoint(x: 512, y: 1024), control1: CGPoint(x: 1024, y: 962.56), control2: CGPoint(x: 962.56, y: 1024))
        context.addCurve(to: CGPoint(x: 0, y: 512), control1: CGPoint(x: 61.44, y: 1024), control2: CGPoint(x: 0, y: 962.56))
        context.setFillColor(gray: 1, alpha: 1)
        context.fillPath()
        // Preserve equal stem widths in Finder's 16 and 32 pixel representations.
        if side <= 32 {
            context.concatenate(context.ctm.inverted())
            context.scaleBy(x: side / 16, y: side / 16)
            context.setFillColor(gray: 0, alpha: 1)
            context.fill(CGRect(x: 5, y: 5, width: 2, height: 6))
            context.fill(CGRect(x: 7, y: 6, width: 3, height: 2))
            context.fill(CGRect(x: 9, y: 7, width: 2, height: 4))
            return
        }
        context.translateBy(x: 345.8, y: 291.7)
        context.scaleBy(x: 50, y: 50)
        context.setShouldAntialias(false)
        context.setFillColor(gray: 0, alpha: 1)
        context.addLines(between: [CGPoint(x: 0, y: 0), .init(x: 0, y: 9), .init(x: 2, y: 9), .init(x: 2, y: 7),
                                   .init(x: 6, y: 7), .init(x: 6, y: 6), .init(x: 7, y: 6), .init(x: 7, y: 0),
                                   .init(x: 5, y: 0), .init(x: 5, y: 5), .init(x: 2, y: 5), .init(x: 2, y: 0)])
        context.fillPath()
    }
}
#endif
