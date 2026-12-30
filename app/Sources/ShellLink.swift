// SPDX-License-Identifier: MIT
// Windows shortcuts: .lnk files (the Shell Link Binary File Format, [MS-SHLLINK]) and .url files (Internet
// shortcuts, an INI file), read into what Crispy needs to start the program: the target's Windows path, its arguments,
// working folder and icon. Wine-, CrossOver- and Windows-made shortcuts all keep the target in LinkInfo's local base
// path; shortcuts made from an ID list only, or with environment-variable paths (%ProgramFiles%), are read too.
import Foundation

struct ShellLink: Equatable {
   /// The target's Windows path (C:\Program Files\...\Game.exe), or nil if the shortcut doesn't name a file
   var target: String?
   var arguments = ""
   var workingDir: String?
   /// The icon's file (Windows path) and index; nil when the shortcut has none (the target's own icon is used)
   var iconLocation: String?
   var iconIndex = 0
   var description: String?
   /// The target relative to the shortcut's folder (StringData RELATIVE_PATH)
   var relativePath: String?
   /// An Internet shortcut's URL (http, steam://, file://)
   var url: String?
}

enum ShellLinkParser {
   // LinkFlags
   static let hasLinkTargetIDList = 0x1, hasLinkInfo = 0x2, hasName = 0x4, hasRelativePath = 0x8
   static let hasWorkingDir = 0x10, hasArguments = 0x20, hasIconLocation = 0x40, isUnicode = 0x80
   static let forceNoLinkInfo = 0x100, hasExpString = 0x200

   private static func u16(_ d: [UInt8], _ o: Int) -> Int? {
      o >= 0 && o + 2 <= d.count ? Int(d[o]) | Int(d[o + 1]) << 8 : nil
   }

   private static func u32(_ d: [UInt8], _ o: Int) -> Int? {
      guard let lo = u16(d, o), let hi = u16(d, o + 2) else { return nil }
      return lo | hi << 16
   }

   /// A NUL-terminated string at d[o...] (bounded by `end`): UTF-16LE or the ANSI code page (taken as CP1252)
   private static func cString(_ d: [UInt8], _ o: Int, end: Int, wide: Bool) -> String? {
      let end = min(end, d.count)
      guard o >= 0, o < end else { return nil }
      var e = o
      if wide {
         while e + 1 < end && (d[e] != 0 || d[e + 1] != 0) { e += 2 }
         return String(bytes: d[o ..< e], encoding: .utf16LittleEndian)
      }
      while e < end && d[e] != 0 { e += 1 }
      return String(bytes: d[o ..< e], encoding: .windowsCP1252)
   }

   /// Parses a .lnk or .url file; nil if it's neither
   static func parse(_ url: URL) -> ShellLink? {
      guard let data = try? Data(contentsOf: url) else { return nil }
      if url.pathExtension.lowercased() == "url" { return parseURL(data) }
      return parse(data, folder: url.deletingLastPathComponent())
   }

   /// A .lnk file's contents. `folder` (the shortcut's folder) resolves a relative-path-only shortcut.
   static func parse(_ data: Data, folder: URL? = nil) -> ShellLink? {
      let d = [UInt8](data)
      // ShellLinkHeader: size 0x4C and the shell link CLSID 00021401-0000-0000-C000-000000000046
      let clsid: [UInt8] = [0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46]
      guard d.count >= 0x4C, u32(d, 0) == 0x4C, Array(d[4 ..< 20]) == clsid, let flags = u32(d, 0x14) else { return nil }
      var link = ShellLink()
      if let index = u32(d, 0x38) { link.iconIndex = Int(Int32(truncatingIfNeeded: index)) }
      var o = 0x4C
      var idListPath: String?
      if flags & hasLinkTargetIDList != 0 {
         guard let size = u16(d, o) else { return nil }
         idListPath = idList(d, from: o + 2, end: o + 2 + size)
         o += 2 + size
      }
      var infoPath: String?
      if flags & hasLinkInfo != 0 {
         guard let size = u32(d, o), size >= 0x1C, o + size <= d.count else { return nil }
         if flags & forceNoLinkInfo == 0 { infoPath = linkInfo(d, at: o, size: size) }
         o += size
      }
      // StringData, each a character count and the characters, in this order
      let wide = flags & isUnicode != 0
      func next() -> String? {
         guard let count = u16(d, o) else { return nil }
         let bytes = count * (wide ? 2 : 1)
         guard o + 2 + bytes <= d.count else { o = d.count; return nil }
         let s = String(bytes: d[(o + 2) ..< (o + 2 + bytes)], encoding: wide ? .utf16LittleEndian : .windowsCP1252)
         o += 2 + bytes
         // Some writers (MSI's) count the terminating NUL too
         return s.map { String($0.prefix { $0 != "\0" }) }
      }
      if flags & hasName != 0 { link.description = next() }
      if flags & hasRelativePath != 0 { link.relativePath = next() }
      if flags & hasWorkingDir != 0 { link.workingDir = next().flatMap { $0.isEmpty ? nil : $0 } }
      if flags & hasArguments != 0 { link.arguments = next() ?? "" }
      if flags & hasIconLocation != 0 { link.iconLocation = next().flatMap { $0.isEmpty ? nil : $0 } }
      // ExtraData blocks: the environment-variable target (%ProgramFiles%\...) and icon
      var envTarget: String?
      while let size = u32(d, o), size >= 8, o + size <= d.count, let signature = u32(d, o + 4) {
         if signature == 0xA000_0001 || signature == 0xA000_0007, size >= 0x314 {
            // EnvironmentVariableDataBlock / IconEnvironmentDataBlock: TargetAnsi[260], TargetUnicode[520]
            let value = cString(d, o + 8 + 260, end: o + 8 + 260 + 520, wide: true).flatMap { $0.isEmpty ? nil : $0 }
               ?? cString(d, o + 8, end: o + 8 + 260, wide: false)
            if signature == 0xA000_0001 { envTarget = value } else if let value, !value.isEmpty { link.iconLocation = value }
         }
         o += size
      }
      link.target = infoPath ?? idListPath ?? envTarget
      if link.target == nil, let relative = link.relativePath, let folder {
         // A relative path from the shortcut's own folder: only a Unix-side answer, kept as such (Z: path)
         let url = folder.appendingPathComponent(relative.replacingOccurrences(of: "\\", with: "/")).standardizedFileURL
         link.target = "Z:" + url.path.replacingOccurrences(of: "/", with: "\\")
      }
      return link
   }

   /// LinkInfo's local base path (Unicode when given) and common path suffix
   private static func linkInfo(_ d: [UInt8], at o: Int, size: Int) -> String? {
      guard let headerSize = u32(d, o + 4), let infoFlags = u32(d, o + 8), infoFlags & 0x1 != 0 else { return nil }
      let end = o + size
      func at(_ field: Int, wide: Bool) -> String? {
         guard let offset = u32(d, o + field), offset > 0, offset < size else { return nil }
         return cString(d, o + offset, end: end, wide: wide)
      }
      let wideFields = headerSize >= 0x24
      let base = (wideFields ? at(28, wide: true) : nil) ?? at(16, wide: false)
      guard let base, !base.isEmpty else { return nil }
      let suffix = (wideFields ? at(32, wide: true) : nil) ?? at(24, wide: false) ?? ""
      if suffix.isEmpty { return base }
      return base.hasSuffix("\\") ? base + suffix : base + "\\" + suffix
   }

   /// A path from the ID list: My Computer, a drive item ("C:\"), then file system items, each with its long name
   /// (the 0xBEEF0004 extension block) or its short name
   private static func idList(_ d: [UInt8], from start: Int, end: Int) -> String? {
      var o = start, parts: [String] = [], drive: String?
      while o + 2 <= min(end, d.count), let size = u16(d, o), size >= 3, o + size <= d.count {
         let type = Int(d[o + 2])
         if type & 0x70 == 0x20, drive == nil {
            // Drive item: "C:\" from offset 3
            if let name = cString(d, o + 3, end: o + size, wide: false), name.count >= 2, name.dropFirst().first == ":" {
               drive = String(name.prefix(2))
            }
         } else if type & 0x70 == 0x30, drive != nil {
            // File entry: size(2) type(1) unknown(1) file size(4) date(4) attributes(2), short name (ANSI or
            // Unicode when type & 4), then extension blocks
            let unicodeName = type & 0x4 != 0
            let nameStart = o + 14
            var name = cString(d, nameStart, end: o + size, wide: unicodeName) ?? ""
            // Look for the BEEF0004 extension block with the long name
            var p = nameStart
            while p + 8 <= o + size {
               if u32(d, p + 4) == 0xBEEF_0004, let blockSize = u16(d, p), blockSize >= 0x14, p + blockSize <= o + size,
                  let version = u16(d, p + 2) {
                  // The long name follows the times and, from version 7, the file reference: 0x14 (versions 3-6),
                  // 0x26 (7), 0x2A (8), 0x2E (9 and later)
                  let nameOffset = version >= 9 ? 0x2E : version >= 8 ? 0x2A : version >= 7 ? 0x26 : 0x14
                  if let long = cString(d, p + nameOffset, end: p + blockSize, wide: true), !long.isEmpty {
                     name = long
                  }
                  break
               }
               p += 2
            }
            if !name.isEmpty { parts.append(name) }
         }
         o += size
      }
      guard let drive else { return nil }
      return drive + "\\" + parts.joined(separator: "\\")
   }

   /// An Internet shortcut: [InternetShortcut] URL=..., IconFile=, IconIndex=
   static func parseURL(_ data: Data) -> ShellLink? {
      guard let text = String(data: data, encoding: .utf8) ?? String(data: data, encoding: .windowsCP1252) else { return nil }
      var link = ShellLink(), section = ""
      for raw in text.split(whereSeparator: \.isNewline) {
         let line = raw.trimmingCharacters(in: .whitespaces)
         if line.hasPrefix("[") { section = line.lowercased(); continue }
         guard section == "[internetshortcut]", let eq = line.firstIndex(of: "=") else { continue }
         let key = line[..<eq].lowercased(), value = String(line[line.index(after: eq)...])
         switch key {
         case "url": link.url = value
         case "iconfile": link.iconLocation = value.isEmpty ? nil : value
         case "iconindex": link.iconIndex = Int(value) ?? 0
         case "workingdirectory": link.workingDir = value.isEmpty ? nil : value
         default: break
         }
      }
      guard let url = link.url else { return nil }
      // file:///C:/Games/Game.exe (or file://C:\...) names a local program; other schemes (http, steam://) don't
      if url.lowercased().hasPrefix("file:") {
         var path = String(url.dropFirst(5))
         while path.hasPrefix("/") { path.removeFirst() }
         path = path.removingPercentEncoding ?? path
         link.target = path.replacingOccurrences(of: "/", with: "\\")
      }
      return link
   }
}

// MARK: - Windows paths in a bottle

enum WindowsPath {
   /// A target as written in a shortcut: quotes and the \\?\ prefix off, environment variables expanded for the
   /// prefix's user (`user`, the name of its folder under C:\users)
   static func normalize(_ path: String, user: String?) -> String {
      var p = path.trimmingCharacters(in: .whitespaces)
      if p.hasPrefix("\""), p.hasSuffix("\""), p.count >= 2 { p = String(p.dropFirst().dropLast()) }
      if p.hasPrefix("\\\\?\\") { p = String(p.dropFirst(4)) }
      p = p.replacingOccurrences(of: "/", with: "\\")
      // Doubled separators (Launcher\\LauncherPatcher.exe, as some installers write them) count as one
      while p.contains("\\\\") { p = p.replacingOccurrences(of: "\\\\", with: "\\") }
      guard p.contains("%") else { return p }
      let home = "C:\\users\\\(user ?? "Public")"
      let vars: [String: String] = [
         "programfiles": "C:\\Program Files", "programw6432": "C:\\Program Files",
         "programfiles(x86)": "C:\\Program Files (x86)", "commonprogramfiles": "C:\\Program Files\\Common Files",
         "commonprogramfiles(x86)": "C:\\Program Files (x86)\\Common Files", "systemroot": "C:\\windows",
         "windir": "C:\\windows", "systemdrive": "C:", "programdata": "C:\\ProgramData", "allusersprofile": "C:\\ProgramData",
         "public": "C:\\users\\Public", "userprofile": home, "appdata": home + "\\AppData\\Roaming",
         "localappdata": home + "\\AppData\\Local", "homedrive": "C:", "homepath": "\\users\\\(user ?? "Public")",
      ]
      var out = "", rest = Substring(p)
      while let start = rest.firstIndex(of: "%") {
         out += rest[..<start]
         let after = rest.index(after: start)
         guard let end = rest[after...].firstIndex(of: "%") else { out += rest[start...]; rest = ""; break }
         let name = rest[after ..< end].lowercased()
         if let value = vars[name] { out += value } else { out += rest[start ... end] }
         rest = rest[rest.index(after: end)...]
      }
      return out + rest
   }

   /// A Windows path in the prefix as the Unix file it names: the drive through dosdevices, then each folder found
   /// without regard to case (as Windows does), so C:\PROGRAM FILES\Game\game.EXE finds Program Files/Game/Game.exe.
   /// Missing parts keep their spelling (the result then doesn't exist).
   static func unixURL(_ windows: String, in prefix: URL, user: String? = nil) -> URL? {
      let path = normalize(windows, user: user).replacingOccurrences(of: "\\", with: "/")
      guard path.count >= 2, path.dropFirst().first == ":", let letter = path.first?.lowercased(),
            letter.first?.isLetter == true else { return nil }
      let drive = prefix.appendingPathComponent("dosdevices/\(letter):").resolvingSymlinksInPath()
      var url = drive
      let fm = FileManager.default
      for part in path.dropFirst(2).split(separator: "/") where !part.isEmpty && part != "." {
         if part == ".." { url.deleteLastPathComponent(); continue }
         let exact = url.appendingPathComponent(String(part))
         if fm.fileExists(atPath: exact.path) { url = exact; continue }
         let lower = part.lowercased()
         if let match = (try? fm.contentsOfDirectory(atPath: url.path))?.first(where: { $0.lowercased() == lower }) {
            url.appendPathComponent(match)
         } else {
            url = exact
         }
      }
      return url
   }
}
