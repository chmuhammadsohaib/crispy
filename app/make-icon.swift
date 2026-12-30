// SPDX-License-Identifier: MIT
// Draws Crispy's app icon at every .iconset size: a golden, saddle-shaped potato crisp, lit from the upper left, on a
// charcoal rounded square.
//   swift make-icon.swift <output.iconset> [<single PNG, 1024 px>]
import AppKit

let out = URL(fileURLWithPath: CommandLine.arguments[1])
try? FileManager.default.createDirectory(at: out, withIntermediateDirectories: true)

func color(_ hex: UInt32, _ alpha: CGFloat = 1) -> NSColor {
   NSColor(srgbRed: CGFloat(hex >> 16 & 0xFF) / 255, green: CGFloat(hex >> 8 & 0xFF) / 255,
           blue: CGFloat(hex & 0xFF) / 255, alpha: alpha)
}

struct V {
   var x, y, z: Double
   static func - (a: V, b: V) -> V { V(x: a.x - b.x, y: a.y - b.y, z: a.z - b.z) }
   static func + (a: V, b: V) -> V { V(x: a.x + b.x, y: a.y + b.y, z: a.z + b.z) }
   func cross(_ b: V) -> V { V(x: y * b.z - z * b.y, y: z * b.x - x * b.z, z: x * b.y - y * b.x) }
   func dot(_ b: V) -> Double { x * b.x + y * b.y + z * b.z }
   var unit: V { let l = max(dot(self).squareRoot(), 1e-9); return V(x: x / l, y: y / l, z: z / l) }
}

/// The crisp: an oval saddle (a hyperbolic paraboloid), its long ends curling up and its short sides down. r 0...1 from
/// the middle to the edge, t the angle round it.
func surface(_ r: Double, _ t: Double) -> V {
   V(x: r * cos(t), y: 0.74 * r * sin(t), z: 0.42 * r * r * cos(2 * t))
}

/// Turned a little and tipped away from the viewer; z is towards the viewer
func view(_ p: V) -> V {
   let yaw = 0.12, pitch = -0.85
   let x1 = p.x * cos(yaw) - p.y * sin(yaw), y1 = p.x * sin(yaw) + p.y * cos(yaw)
   return V(x: x1, y: y1 * cos(pitch) - p.z * sin(pitch), z: y1 * sin(pitch) + p.z * cos(pitch))
}

/// Golden in the light, toasted towards the edge, with faint bubbles
func shade(_ n: V, _ r: Double, _ t: Double, bubbles: Bool) -> NSColor {
   let light = V(x: -0.45, y: 0.62, z: 0.64).unit
   let n = n.z < 0 ? V(x: -n.x, y: -n.y, z: -n.z) : n
   let diffuse = max(0, n.dot(light)), half = (light + V(x: 0, y: 0, z: 1)).unit
   let spec = pow(max(0, n.dot(half)), 36)
   let k = 0.35 + 0.65 * diffuse
   var rgb = (0.80 + 0.20 * k, 0.43 + 0.43 * k, 0.07 + 0.36 * k * k)
   let toast = max(0, min(1, (r - 0.80) / 0.20)) * 0.30
   rgb = (rgb.0 * (1 - toast * 0.25), rgb.1 * (1 - toast * 0.75), rgb.2 * (1 - toast))
   if bubbles {
      // Small toasted bubbles, scattered (a hash of the piece, not a pattern)
      let h = abs(sin(r * 127.1 + t * 311.7) * 43758.5453).truncatingRemainder(dividingBy: 1)
      if h > 0.985 && r < 0.9 { rgb = (rgb.0 * 0.97, rgb.1 * 0.86, rgb.2 * 0.70) }
   }
   return NSColor(srgbRed: min(1, rgb.0 + 0.42 * spec), green: min(1, rgb.1 + 0.40 * spec),
                  blue: min(1, rgb.2 + 0.34 * spec), alpha: 1)
}

func draw(_ pixels: Int) -> Data? {
   let size = CGFloat(pixels)
   guard let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: pixels, pixelsHigh: pixels, bitsPerSample: 8,
                                    samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                                    bytesPerRow: 0, bitsPerPixel: 0),
         let context = NSGraphicsContext(bitmapImageRep: rep) else { return nil }
   NSGraphicsContext.saveGraphicsState()
   defer { NSGraphicsContext.restoreGraphicsState() }
   NSGraphicsContext.current = context

   func shadow(_ c: NSColor, _ dy: CGFloat, _ blur: CGFloat) {
      let s = NSShadow()
      s.shadowColor = c
      s.shadowOffset = NSSize(width: 0, height: dy * size)
      s.shadowBlurRadius = blur * size
      s.set()
   }

   // The tile
   let inset = size * 0.098
   let tile = NSRect(x: inset, y: inset, width: size - 2 * inset, height: size - 2 * inset)
   let shape = NSBezierPath(roundedRect: tile, xRadius: tile.width * 0.225, yRadius: tile.width * 0.225)
   NSGraphicsContext.saveGraphicsState()
   shadow(color(0x000000, 0.35), -0.01, 0.02)
   color(0x0E0F12).setFill()
   shape.fill()
   NSGraphicsContext.restoreGraphicsState()
   NSGradient(colors: [color(0x3B3F48), color(0x23262D), color(0x121418)])!.draw(in: shape, angle: -70)

   // The crisp's outline on screen, to fit it into the tile
   let rim = (0 ... 360).map { view(surface(1, Double($0) / 360 * 2 * .pi)) }
   let minX = rim.map(\.x).min()!, maxX = rim.map(\.x).max()!, minY = rim.map(\.y).min()!, maxY = rim.map(\.y).max()!
   let scale = Double(tile.width) * 0.80 / max(maxX - minX, maxY - minY)
   let cx = Double(tile.midX) - (minX + maxX) / 2 * scale, cy = Double(tile.midY) - (minY + maxY) / 2 * scale + Double(size) * 0.01
   func screen(_ v: V) -> NSPoint { NSPoint(x: cx + v.x * scale, y: cy + v.y * scale) }

   // Its shadow on the tile
   let outline = NSBezierPath()
   for (i, p) in rim.enumerated() { if i == 0 { outline.move(to: screen(p)) } else { outline.line(to: screen(p)) } }
   outline.close()
   NSGraphicsContext.saveGraphicsState()
   shadow(color(0x050506, 0.65), -0.028, 0.04)
   color(0xC9821A).setFill()
   outline.fill()
   NSGraphicsContext.restoreGraphicsState()

   // The surface, in small pieces drawn back to front
   let rings = pixels >= 128 ? 36 : 16, spokes = pixels >= 128 ? 144 : 64
   var pieces: [(depth: Double, path: NSBezierPath, color: NSColor)] = []
   for i in 0 ..< rings {
      for j in 0 ..< spokes {
         let r0 = Double(i) / Double(rings), r1 = Double(i + 1) / Double(rings)
         let t0 = Double(j) / Double(spokes) * 2 * .pi, t1 = Double(j + 1) / Double(spokes) * 2 * .pi
         let corners = [(r0, t0), (r1, t0), (r1, t1), (r0, t1)].map { view(surface($0.0, $0.1)) }
         let rm = (r0 + r1) / 2, tm = (t0 + t1) / 2, e = 1e-3
         let c = view(surface(rm, tm))
         let du = view(surface(rm + e, tm)) - c, dv = view(surface(rm, tm + e)) - c
         let path = NSBezierPath()
         path.move(to: screen(corners[0]))
         for k in 1 ..< 4 { path.line(to: screen(corners[k])) }
         path.close()
         pieces.append((corners.map(\.z).reduce(0, +) / 4, path,
                        shade(du.cross(dv).unit, rm, tm, bubbles: pixels >= 128)))
      }
   }
   for piece in pieces.sorted(by: { $0.depth < $1.depth }) {
      piece.color.setFill()
      piece.color.setStroke()
      piece.path.lineWidth = max(0.6, size / 700)
      piece.path.fill()
      piece.path.stroke()
   }
   // A thin toasted rim
   outline.lineWidth = max(0.6, size * 0.004)
   color(0xA9520C, 0.55).setStroke()
   outline.stroke()
   return rep.representation(using: .png, properties: [:])
}

for base in [16, 32, 128, 256, 512] {
   for scale in [1, 2] {
      let name = scale == 1 ? "icon_\(base)x\(base).png" : "icon_\(base)x\(base)@2x.png"
      try draw(base * scale)?.write(to: out.appendingPathComponent(name))
   }
}
if CommandLine.arguments.count > 2 { try draw(1024)?.write(to: URL(fileURLWithPath: CommandLine.arguments[2])) }
