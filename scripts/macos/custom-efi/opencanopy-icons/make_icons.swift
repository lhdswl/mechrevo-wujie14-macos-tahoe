import AppKit
import CoreGraphics
import Foundation

let outDir = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : FileManager.default.currentDirectoryPath
try? FileManager.default.createDirectory(atPath: outDir, withIntermediateDirectories: true)

func renderPNG(size: Int, draw: (CGContext, CGFloat) -> Void) -> Data {
    let s = CGFloat(size)
    let cs = CGColorSpaceCreateDeviceRGB()
    let ctx = CGContext(
        data: nil, width: size, height: size,
        bitsPerComponent: 8, bytesPerRow: 0, space: cs,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    )!
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.interpolationQuality = .high
    draw(ctx, s)
    let img = ctx.makeImage()!
    let rep = NSBitmapImageRep(cgImage: img)
    return rep.representation(using: .png, properties: [:])!
}

func drawSquircleBase(ctx: CGContext, s: CGFloat, topColor: [CGFloat], botColor: [CGFloat], borderAlpha: CGFloat = 0.25) {
    let pad = s * 0.10
    let rect = CGRect(x: pad, y: pad, width: s - pad * 2, height: s - pad * 2)
    let radius = rect.width * 0.225
    let path = CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil)

    // Soft drop shadow
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -s * 0.025), blur: s * 0.055, color: CGColor(red: 0, green: 0, blue: 0, alpha: 0.45))
    ctx.addPath(path)
    ctx.setFillColor(CGColor(red: botColor[0], green: botColor[1], blue: botColor[2], alpha: 1.0))
    ctx.fillPath()
    ctx.restoreGState()

    // Gradient fill inside squircle
    ctx.saveGState()
    ctx.addPath(path)
    ctx.clip()
    let cs = CGColorSpaceCreateDeviceRGB()
    let colors = [
        CGColor(red: topColor[0], green: topColor[1], blue: topColor[2], alpha: 1.0),
        CGColor(red: botColor[0], green: botColor[1], blue: botColor[2], alpha: 1.0),
    ] as CFArray
    let grad = CGGradient(colorsSpace: cs, colors: colors, locations: [0.0, 1.0])!
    ctx.drawLinearGradient(grad, start: CGPoint(x: s/2, y: rect.maxY), end: CGPoint(x: s/2, y: rect.minY), options: [])

    // Subtle top sheen
    let sheenRect = CGRect(x: rect.minX, y: rect.midY, width: rect.width, height: rect.height * 0.5)
    let sheenColors = [
        CGColor(red: 1, green: 1, blue: 1, alpha: 0.16),
        CGColor(red: 1, green: 1, blue: 1, alpha: 0.0),
    ] as CFArray
    let sheen = CGGradient(colorsSpace: cs, colors: sheenColors, locations: [0.0, 1.0])!
    ctx.drawLinearGradient(sheen, start: CGPoint(x: s/2, y: rect.maxY), end: CGPoint(x: s/2, y: sheenRect.minY), options: [])
    ctx.restoreGState()

    // Crisp rim highlight
    ctx.saveGState()
    ctx.addPath(path)
    ctx.setStrokeColor(CGColor(red: 1, green: 1, blue: 1, alpha: borderAlpha))
    ctx.setLineWidth(max(1.0, s * 0.012))
    ctx.strokePath()
    ctx.restoreGState()
}

// 1. Apple (macOS) icon: deep space-gray/midnight-blue squircle + official crisp white Apple symbol
func drawApple(ctx: CGContext, s: CGFloat) {
    drawSquircleBase(ctx: ctx, s: s, topColor: [0.24, 0.27, 0.34], botColor: [0.10, 0.12, 0.16], borderAlpha: 0.30)
    let font = NSFont.systemFont(ofSize: s * 0.48, weight: .regular)
    let attrs: [NSAttributedString.Key: Any] = [
        .font: font,
        .foregroundColor: NSColor.white,
    ]
    let str = NSAttributedString(string: "\u{F8FF}", attributes: attrs)
    let sz = str.size()
    let nsCtx = NSGraphicsContext(cgContext: ctx, flipped: false)
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = nsCtx
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -s * 0.015), blur: s * 0.03, color: CGColor(red: 0, green: 0, blue: 0, alpha: 0.4))
    str.draw(at: NSPoint(x: (s - sz.width) / 2.0, y: (s - sz.height) / 2.0 + s * 0.02))
    ctx.restoreGState()
    NSGraphicsContext.restoreGraphicsState()
}

// 2. Windows 11 icon: vibrant Microsoft Azure blue squircle + crisp 4-tile grid
func drawWindows(ctx: CGContext, s: CGFloat) {
    drawSquircleBase(ctx: ctx, s: s, topColor: [0.16, 0.67, 0.98], botColor: [0.02, 0.40, 0.80], borderAlpha: 0.32)
    let grid = s * 0.42
    let gap = s * 0.035
    let tile = (grid - gap) / 2.0
    let startX = (s - grid) / 2.0
    let startY = (s - grid) / 2.0
    let r = tile * 0.12

    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -s * 0.015), blur: s * 0.025, color: CGColor(red: 0, green: 0.1, blue: 0.3, alpha: 0.35))
    ctx.setFillColor(CGColor(red: 1, green: 1, blue: 1, alpha: 0.96))
    for row in 0..<2 {
        for col in 0..<2 {
            let rx = startX + CGFloat(col) * (tile + gap)
            let ry = startY + CGFloat(row) * (tile + gap)
            let p = CGPath(roundedRect: CGRect(x: rx, y: ry, width: tile, height: tile), cornerWidth: r, cornerHeight: r, transform: nil)
            ctx.addPath(p)
        }
    }
    ctx.fillPath()
    ctx.restoreGState()
}

// 3. Ubuntu icon: signature Ubuntu Orange squircle + crisp white Circle-of-Friends emblem
func drawUbuntu(ctx: CGContext, s: CGFloat) {
    drawSquircleBase(ctx: ctx, s: s, topColor: [0.95, 0.40, 0.16], botColor: [0.78, 0.22, 0.09], borderAlpha: 0.30)
    let cx = s / 2.0, cy = s / 2.0
    let ringR = s * 0.175
    let ringW = s * 0.062
    let dotR  = s * 0.056
    let gapR  = s * 0.082
    let angles: [CGFloat] = [.pi, .pi / 3.0, -.pi / 3.0] // left, top-right, bottom-right

    // Draw into an isolated transparency layer so gap cutouts only cut the white ring, not the orange background
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -s * 0.015), blur: s * 0.025, color: CGColor(red: 0.25, green: 0.05, blue: 0, alpha: 0.35))
    ctx.beginTransparencyLayer(auxiliaryInfo: nil)

    // Main white ring
    ctx.setStrokeColor(CGColor(red: 1, green: 1, blue: 1, alpha: 0.97))
    ctx.setLineWidth(ringW)
    ctx.addArc(center: CGPoint(x: cx, y: cy), radius: ringR, startAngle: 0, endAngle: .pi * 2, clockwise: false)
    ctx.strokePath()

    // Cut 3 clean radial slits + circular halos around the 3 nodes
    ctx.setBlendMode(.clear)
    for a in angles {
        let nx = cx + cos(a) * ringR
        let ny = cy + sin(a) * ringR
        ctx.addArc(center: CGPoint(x: nx, y: ny), radius: gapR, startAngle: 0, endAngle: .pi * 2, clockwise: false)
        ctx.fillPath()
    }
    // 3 crisp radial dividers on the opposite angles (0, 120, 240 deg)
    ctx.setLineWidth(s * 0.022)
    for a in [CGFloat(0), 2 * .pi / 3.0, -2 * .pi / 3.0] {
        ctx.move(to: CGPoint(x: cx + cos(a) * (ringR - ringW), y: cy + sin(a) * (ringR - ringW)))
        ctx.addLine(to: CGPoint(x: cx + cos(a) * (ringR + ringW), y: cy + sin(a) * (ringR + ringW)))
        ctx.strokePath()
    }

    // Draw the 3 white node dots
    ctx.setBlendMode(.normal)
    ctx.setFillColor(CGColor(red: 1, green: 1, blue: 1, alpha: 0.98))
    for a in angles {
        let nx = cx + cos(a) * (ringR + s * 0.012)
        let ny = cy + sin(a) * (ringR + s * 0.012)
        ctx.addArc(center: CGPoint(x: nx, y: ny), radius: dotR, startAngle: 0, endAngle: .pi * 2, clockwise: false)
        ctx.fillPath()
    }

    ctx.endTransparencyLayer()
    ctx.restoreGState()
}

func writeICNS(name: String, draw: (CGContext, CGFloat) -> Void) {
    let png128 = renderPNG(size: 128, draw: draw)
    let png256 = renderPNG(size: 256, draw: draw)
    try! png256.write(to: URL(fileURLWithPath: "\(outDir)/\(name)_256.png"))

    var body = Data()
    func appendChunk(_ tag: String, _ payload: Data) {
        body.append(tag.data(using: .ascii)!)
        var len = UInt32(payload.count + 8).bigEndian
        body.append(Data(bytes: &len, count: 4))
        body.append(payload)
    }
    appendChunk("ic07", png128)
    appendChunk("ic13", png256)

    var icns = Data("icns".data(using: .ascii)!)
    var total = UInt32(body.count + 8).bigEndian
    icns.append(Data(bytes: &total, count: 4))
    icns.append(body)
    try! icns.write(to: URL(fileURLWithPath: "\(outDir)/\(name).icns"))
    print("Generated \(name).icns (\(icns.count) bytes)")
}

writeICNS(name: "Apple", draw: drawApple)
writeICNS(name: "Windows", draw: drawWindows)
writeICNS(name: "Ubuntu", draw: drawUbuntu)
