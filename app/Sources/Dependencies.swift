// SPDX-License-Identifier: MIT
// Recommended dependencies for bottles (as CrossOver's): Microsoft's core web fonts, Wine Mono, Wine Gecko, the Visual
// C++ runtimes and the DirectX June 2010 extras. Each one is found installed by its files or registry entries, so a
// second install skips what's there. Downloads are kept in ~/Library/Caches/Crispy/deps and must match the size and
// SHA-256 recorded here (checked against winetricks' and Wine's own hashes when they were recorded). Installs run
// through crispy.sh in the bottle, each Wine step with a timeout: one that hangs is stopped, marked failed with the
// reason, and the others go on.
import CryptoKit
import Foundation
import SwiftUI

// MARK: - Downloads

/// A download: where from, and the size and SHA-256 it must have
struct DepFile: Hashable {
   let name: String
   let urls: [String]
   let size: Int64
   let sha256: String
   /// The URL serves Microsoft's newest build (aka.ms): a different Windows program is taken, and its hash recorded in
   /// the cache's verified.json so the cached copy is accepted later
   var floating = false
   /// Places a verified copy may already be (Wine's own download cache)
   var elsewhere: [URL] = []
}

struct DepError: LocalizedError {
   let message: String
   init(_ message: String) { self.message = message }
   var errorDescription: String? { message }
}

enum DepCache {
   static var folder: URL { Paths.depsCache }
   private static var manifest: URL { folder.appendingPathComponent("verified.json") }

   /// SHA-256 of a file, read 1 MB at a time
   static func sha256(_ url: URL) -> String? {
      guard let handle = try? FileHandle(forReadingFrom: url) else { return nil }
      defer { try? handle.close() }
      var hasher = SHA256()
      while let chunk = try? handle.read(upToCount: 1 << 20), !chunk.isEmpty { hasher.update(data: chunk) }
      return hasher.finalize().map { String(format: "%02x", $0) }.joined()
   }

   /// Hashes taken for floating downloads (file name → SHA-256)
   static func verified() -> [String: String] {
      (try? JSONDecoder().decode([String: String].self, from: Data(contentsOf: manifest))) ?? [:]
   }

   private static func record(_ name: String, _ sha: String) {
      var all = verified()
      all[name] = sha
      try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
      if let data = try? JSONEncoder().encode(all) { try? data.write(to: manifest, options: .atomic) }
   }

   /// Whether a file is the one recorded: its size and hash, or for a floating download the hash taken when it was
   /// downloaded
   static func matches(_ file: DepFile, _ url: URL) -> Bool {
      guard let size = (try? FileManager.default.attributesOfItem(atPath: url.path))?[.size] as? Int64 else { return false }
      if size == file.size, sha256(url) == file.sha256 { return true }
      guard file.floating, let recorded = verified()[file.name] else { return false }
      return sha256(url) == recorded
   }

   /// A verified copy already on disk: the cache, then the other places (a bad cached copy is removed)
   static func cached(_ file: DepFile) -> URL? {
      let url = folder.appendingPathComponent(file.name)
      if FileManager.default.fileExists(atPath: url.path) {
         if matches(file, url) { return url }
         try? FileManager.default.removeItem(at: url)
      }
      return file.elsewhere.first { FileManager.default.fileExists(atPath: $0.path) && matches(file, $0) }
   }

   /// The file, downloaded into the cache if it isn't there, with progress (0...1). A download that doesn't match is
   /// deleted and the next URL tried.
   static func fetch(_ file: DepFile, progress: @escaping @Sendable (Double) -> Void) async throws -> URL {
      if let url = cached(file) { return url }
      let fm = FileManager.default
      try fm.createDirectory(at: folder, withIntermediateDirectories: true)
      let target = folder.appendingPathComponent(file.name)
      let part = folder.appendingPathComponent(file.name + ".part")
      var problems: [String] = []
      for source in file.urls {
         guard let url = URL(string: source) else { continue }
         do {
            try? fm.removeItem(at: part)
            _ = try await Downloader(destination: part, expected: file.size, progress: progress).start(url)
            let size = (try? fm.attributesOfItem(atPath: part.path))?[.size] as? Int64 ?? -1
            let sha = sha256(part) ?? ""
            if sha == file.sha256 && size == file.size {
               // the recorded file
            } else if file.floating, size > 100_000, (try? FileHandle(forReadingFrom: part).read(upToCount: 2)) == Data([0x4D, 0x5A]) {
               record(file.name, sha)  // Microsoft's newer build: kept, and its hash taken
            } else {
               try? fm.removeItem(at: part)
               problems.append("\(url.host ?? source): got \(size) bytes, SHA-256 \(sha.prefix(12))…, expected \(file.size) bytes, \(file.sha256.prefix(12))…")
               continue
            }
            try? fm.removeItem(at: target)
            try fm.moveItem(at: part, to: target)
            return target
         } catch {
            try? fm.removeItem(at: part)
            problems.append("\(url.host ?? source): \(error.localizedDescription)")
         }
      }
      throw DepError("download of \(file.name) failed (\(problems.joined(separator: "; ")))")
   }
}

/// One download with progress, into a file
final class Downloader: NSObject, URLSessionDownloadDelegate, @unchecked Sendable {
   private let destination: URL
   private let expected: Int64
   private let progress: @Sendable (Double) -> Void
   private var continuation: CheckedContinuation<URL, Error>?
   private let lock = NSLock()
   private var lastReport = Date.distantPast

   init(destination: URL, expected: Int64, progress: @escaping @Sendable (Double) -> Void) {
      self.destination = destination
      self.expected = expected
      self.progress = progress
   }

   func start(_ url: URL) async throws -> URL {
      try await withCheckedThrowingContinuation { (c: CheckedContinuation<URL, Error>) in
         lock.lock(); continuation = c; lock.unlock()
         let configuration = URLSessionConfiguration.ephemeral
         configuration.timeoutIntervalForRequest = 60
         let session = URLSession(configuration: configuration, delegate: self, delegateQueue: nil)
         session.downloadTask(with: url).resume()
         session.finishTasksAndInvalidate()
      }
   }

   private func finish(_ result: Result<URL, Error>) {
      lock.lock()
      let c = continuation
      continuation = nil
      lock.unlock()
      c?.resume(with: result)
   }

   func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask, didWriteData _: Int64,
                   totalBytesWritten written: Int64, totalBytesExpectedToWrite total: Int64) {
      let whole = total > 0 ? total : expected
      guard whole > 0, Date().timeIntervalSince(lastReport) > 0.2 else { return }
      lastReport = Date()
      progress(min(1, Double(written) / Double(whole)))
   }

   func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask, didFinishDownloadingTo location: URL) {
      if let http = downloadTask.response as? HTTPURLResponse, !(200 ..< 300).contains(http.statusCode) {
         return finish(.failure(DepError("HTTP \(http.statusCode)")))
      }
      do {
         try? FileManager.default.removeItem(at: destination)
         try FileManager.default.moveItem(at: location, to: destination)
         progress(1)
         finish(.success(destination))
      } catch {
         finish(.failure(error))
      }
   }

   func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
      if let error { finish(.failure(error)) }
   }
}

// MARK: - Registry

/// Wine's registry files (system.reg, user.reg), read as text
enum Registry {
   /// Every key's values: lower-cased key path (as in the file, backslashes single) → lower-cased value name → data
   /// (strings unescaped, other types as written; "@" is the default value)
   static func read(_ url: URL) -> [String: [String: String]] {
      guard let text = (try? String(contentsOf: url, encoding: .utf8)) ?? (try? String(contentsOf: url, encoding: .isoLatin1))
      else { return [:] }
      var out: [String: [String: String]] = [:]
      var key: String?
      for raw in text.split(separator: "\n", omittingEmptySubsequences: true) {
         let line = Substring(raw)
         if line.hasPrefix("[") {
            guard let end = line.lastIndex(of: "]") else { key = nil; continue }
            key = unescape(line[line.index(after: line.startIndex) ..< end]).lowercased()
         } else if let k = key, line.hasPrefix("\"") || line.hasPrefix("@=") {
            var name: String, rest: Substring
            if line.hasPrefix("@=") {
               name = "@"
               rest = line.dropFirst(2)
            } else {
               guard let (n, after) = quoted(line), after.hasPrefix("=") else { continue }
               name = n.lowercased()
               rest = after.dropFirst()
            }
            let value = rest.hasPrefix("\"") ? quoted(rest)?.0 ?? "" : String(rest)
            out[k, default: [:]][name] = value
         }
      }
      return out
   }

   /// A quoted string at the start (escapes undone) and what follows it
   private static func quoted(_ s: Substring) -> (String, Substring)? {
      var i = s.index(after: s.startIndex), escaped = false
      while i < s.endIndex {
         let c = s[i]
         if escaped { escaped = false } else if c == "\\" { escaped = true } else if c == "\"" { break }
         i = s.index(after: i)
      }
      guard i < s.endIndex else { return nil }
      return (unescape(s[s.index(after: s.startIndex) ..< i]), s[s.index(after: i)...])
   }

   private static func unescape(_ s: Substring) -> String {
      guard s.contains("\\") else { return String(s) }
      let chars = Array(s)
      var out = "", i = 0
      while i < chars.count {
         let c = chars[i]
         i += 1
         guard c == "\\", i < chars.count else { out.append(c); continue }
         let n = chars[i]
         i += 1
         switch n {
         case "n": out.append("\n")
         case "t": out.append("\t")
         case "r": out.append("\r")
         case "0": out.append("\0")
         case "x":
            // \x followed by up to four hex digits: a UTF-16 code unit
            var hex = ""
            while hex.count < 4, i < chars.count, chars[i].isHexDigit { hex.append(chars[i]); i += 1 }
            if let v = UInt32(hex, radix: 16), let u = UnicodeScalar(v) { out.append(Character(u)) }
         default: out.append(n)
         }
      }
      return out
   }
}

/// What a prefix has installed: its registry and its C: drive, read once per check
struct PrefixSnapshot {
   let prefix: URL
   let system: [String: [String: String]]
   let user: [String: [String: String]]

   init(_ prefix: URL) {
      self.prefix = prefix
      system = Registry.read(prefix.appendingPathComponent("system.reg"))
      user = Registry.read(prefix.appendingPathComponent("user.reg"))
   }

   /// Installed programs (Add/Remove Programs): every Uninstall key's DisplayName and DisplayVersion, 32- and 64-bit
   var programs: [(name: String, version: String)] {
      system.filter { $0.key.contains("\\uninstall\\") }.compactMap { key, values in
         values["displayname"].map { ($0, values["displayversion"] ?? "") }
      }
   }

   func hasProgram(_ test: (String) -> Bool) -> Bool { programs.contains { test($0.name) } }

   /// The DLL override set for a DLL in the prefix (HKCU\Software\Wine\DllOverrides)
   func override(_ dll: String) -> String? { user["software\\wine\\dlloverrides"]?[dll.lowercased()] }

   /// A path under drive_c, found case-insensitively as Windows would
   func find(_ relative: String) -> URL? {
      var url = prefix.appendingPathComponent("drive_c")
      for part in relative.split(separator: "/") {
         let direct = url.appendingPathComponent(String(part))
         if FileManager.default.fileExists(atPath: direct.path) { url = direct; continue }
         guard let match = (try? FileManager.default.contentsOfDirectory(atPath: url.path))?
            .first(where: { $0.caseInsensitiveCompare(String(part)) == .orderedSame }) else { return nil }
         url = url.appendingPathComponent(match)
      }
      return url
   }

   func exists(_ relative: String) -> Bool { find(relative) != nil }

   /// A real DLL (a Microsoft one, say), not the placeholder Wine puts in system32 for its builtins
   func native(_ relative: String) -> Bool {
      guard let url = find(relative), let handle = try? FileHandle(forReadingFrom: url) else { return false }
      defer { try? handle.close() }
      let head = (try? handle.read(upToCount: 0x80)) ?? Data()
      return head.count == 0x80 && head.prefix(2) == Data([0x4D, 0x5A]) && head.range(of: Data("Wine ".utf8)) == nil
   }
}

// MARK: - The dependencies

/// One step of an install: work on the Mac side (extracting, copying) or a crispy.sh run in the bottle
enum DepStep {
   case local(String, () throws -> Void)
   case wine(String, [String])
}

struct Dependency: Identifiable {
   let id: String
   let name: String
   let detail: String
   let files: [DepFile]
   /// Each Wine step's limit; a step that takes longer is stopped as hung
   var timeout: TimeInterval = 600
   let isInstalled: (PrefixSnapshot) -> Bool
   /// The steps, given the downloaded files (by name), the prefix and a scratch folder
   let steps: (_ files: [String: URL], _ prefix: URL, _ work: URL) -> [DepStep]

   var downloadSize: Int64 { files.reduce(0) { $0 + $1.size } }
}

enum Dependencies {
   static var all: [Dependency] { testExtras + [coreFonts, wineMono, wineGecko] + visualCpp + [directX] }

   /// The selftest's own (a step that hangs), listed first while it runs
   nonisolated(unsafe) static var testExtras: [Dependency] = []

   static func named(_ id: String) -> Dependency? { all.first { $0.id == id } }

   /// bsdtar (part of macOS) extracts Microsoft's cabinets, self-extracting ones included
   static func extract(_ archive: URL, into folder: URL) throws {
      try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
      let task = Process()
      task.executableURL = URL(fileURLWithPath: "/usr/bin/bsdtar")
      task.arguments = ["-xf", archive.path, "-C", folder.path]
      let errors = Pipe()
      task.standardError = errors
      task.standardOutput = FileHandle.nullDevice
      try task.run()
      let message = String(data: errors.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
      task.waitUntilExit()
      guard task.terminationStatus == 0 else {
         throw DepError("couldn't extract \(archive.lastPathComponent): \(message.trimmingCharacters(in: .whitespacesAndNewlines))")
      }
   }

   /// Copies a file into the prefix by replacing, never overwriting (a running program may have the old one mapped)
   static func place(_ source: URL, _ target: URL) throws {
      let fm = FileManager.default
      try fm.createDirectory(at: target.deletingLastPathComponent(), withIntermediateDirectories: true)
      let temp = target.appendingPathExtension("new")
      try? fm.removeItem(at: temp)
      try fm.copyItem(at: source, to: temp)
      if fm.fileExists(atPath: target.path) {
         _ = try fm.replaceItemAt(target, withItemAt: temp)
      } else {
         try fm.moveItem(at: temp, to: target)
      }
   }

   /// A .reg file regedit imports (REGEDIT4: plain text, backslashes and quotes escaped)
   static func regFile(_ keys: [(key: String, values: [(String, String)])]) -> String {
      func esc(_ s: String) -> String { s.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\"") }
      var out = "REGEDIT4\n\n"
      for (key, values) in keys {
         out += "[\(key)]\n"
         for (name, value) in values { out += "\"\(esc(name))\"=\"\(esc(value))\"\n" }
         out += "\n"
      }
      return out
   }

   /// Files in a folder (recursively) whose name matches, keyed by lower-cased name
   static func files(in folder: URL, _ test: (String) -> Bool) -> [String: URL] {
      var out: [String: URL] = [:]
      let walk = FileManager.default.enumerator(at: folder, includingPropertiesForKeys: nil)
      while let url = walk?.nextObject() as? URL {
         let name = url.lastPathComponent.lowercased()
         if test(name) { out[name] = url }
      }
      return out
   }

   // MARK: Core fonts

   /// Microsoft's core fonts for the web: each installer (a cabinet) and the fonts in it, with their registry names
   static let fontPackages: [(file: DepFile, fonts: [(String, String)])] = [
      ("andale32.exe", 198_384, "0524fe42951adc3a7eb870e32f0920313c71f170c859b5f770d82b4ee111e970", [("andalemo.ttf", "Andale Mono")]),
      ("arial32.exe", 554_208, "85297a4d146e9c87ac6f74822734bdee5f4b2a722d7eaa584b7f2cbf76f478f6",
       [("arial.ttf", "Arial"), ("arialbd.ttf", "Arial Bold"), ("arialbi.ttf", "Arial Bold Italic"), ("ariali.ttf", "Arial Italic")]),
      ("arialb32.exe", 168_176, "a425f0ffb6a1a5ede5b979ed6177f4f4f4fdef6ae7c302a7b7720ef332fec0a8", [("ariblk.ttf", "Arial Black")]),
      ("comic32.exe", 246_008, "9c6df3feefde26d4e41d4a4fe5db2a89f9123a772594d7f59afd062625cd204e",
       [("comic.ttf", "Comic Sans MS"), ("comicbd.ttf", "Comic Sans MS Bold")]),
      ("courie32.exe", 646_368, "bb511d861655dde879ae552eb86b134d6fae67cb58502e6ff73ec5d9151f3384",
       [("cour.ttf", "Courier New"), ("courbd.ttf", "Courier New Bold"), ("courbi.ttf", "Courier New Bold Italic"),
        ("couri.ttf", "Courier New Italic")]),
      ("georgi32.exe", 392_440, "2c2c7dcda6606ea5cf08918fb7cd3f3359e9e84338dc690013f20cd42e930301",
       [("georgia.ttf", "Georgia"), ("georgiab.ttf", "Georgia Bold"), ("georgiai.ttf", "Georgia Italic"),
        ("georgiaz.ttf", "Georgia Bold Italic")]),
      ("impact32.exe", 173_288, "6061ef3b7401d9642f5dfdb5f2b376aa14663f6275e60a51207ad4facf2fccfb", [("impact.ttf", "Impact")]),
      ("times32.exe", 661_728, "db56595ec6ef5d3de5c24994f001f03b2a13e37cee27bc25c58f6f43e8f807ab",
       [("times.ttf", "Times New Roman"), ("timesbd.ttf", "Times New Roman Bold"), ("timesbi.ttf", "Times New Roman Bold Italic"),
        ("timesi.ttf", "Times New Roman Italic")]),
      ("trebuc32.exe", 357_200, "5a690d9bb8510be1b8b4fe49f1f2319651fe51bbe54775ddddd8ef0bd07fdac9",
       [("trebuc.ttf", "Trebuchet MS"), ("trebucbd.ttf", "Trebuchet MS Bold"), ("trebucbi.ttf", "Trebuchet MS Bold Italic"),
        ("trebucit.ttf", "Trebuchet MS Italic")]),
      ("verdan32.exe", 351_992, "c1cb61255e363166794e47664e2f21af8e3a26cb6346eb8d2ae2fa85dd5aad96",
       [("verdana.ttf", "Verdana"), ("verdanab.ttf", "Verdana Bold"), ("verdanai.ttf", "Verdana Italic"),
        ("verdanaz.ttf", "Verdana Bold Italic")]),
      ("webdin32.exe", 185_072, "64595b5abc1080fba8610c5c34fab5863408e806aafe84653ca8575bed17d75a", [("webdings.ttf", "Webdings")]),
   ].map { name, size, sha, fonts in
      // SourceForge's corefonts project (the original redistributable installers), then a mirror of the same files
      (DepFile(name: name, urls: ["https://downloads.sourceforge.net/corefonts/\(name)",
                                  "https://github.com/pushcx/corefonts/raw/master/\(name)"], size: size, sha256: sha), fonts)
   }

   static let coreFonts = Dependency(
      id: "corefonts", name: "Core fonts",
      detail: "Arial, Times New Roman, Courier New, Verdana, Georgia, Trebuchet, Comic Sans, Impact, Andale Mono, Webdings",
      files: fontPackages.map(\.file), timeout: 180,
      isInstalled: { snapshot in
         fontPackages.allSatisfy { $0.fonts.allSatisfy { snapshot.exists("windows/Fonts/\($0.0)") } }
      },
      steps: { files, prefix, work in
         let reg = work.appendingPathComponent("corefonts.reg")
         return [
            .local("Copying the fonts into C:\\windows\\Fonts") {
               let fonts = prefix.appendingPathComponent("drive_c/windows/Fonts")
               for package in fontPackages {
                  guard let exe = files[package.file.name] else { throw DepError("\(package.file.name) wasn't downloaded") }
                  let folder = work.appendingPathComponent(package.file.name)
                  try extract(exe, into: folder)
                  let found = Dependencies.files(in: folder) { $0.hasSuffix(".ttf") }
                  for (font, _) in package.fonts {
                     guard let source = found[font] else { throw DepError("\(font) isn't in \(package.file.name)") }
                     try place(source, fonts.appendingPathComponent(font))
                  }
               }
               let values = fontPackages.flatMap(\.fonts).map { ("\($0.1) (TrueType)", $0.0) }
               try regFile([("HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", values),
                            ("HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows\\CurrentVersion\\Fonts", values)])
                  .write(to: reg, atomically: true, encoding: .utf8)
            },
            .wine("Registering the fonts", ["run", "regedit", "/S", WinePrefix.windowsPath(reg)]),
         ]
      })

   // MARK: Wine Mono and Gecko

   /// Wine's download cache, where Wine's own add-on installer keeps Mono and Gecko
   static let wineCache = Paths.home.appendingPathComponent(".cache/wine")

   /// The Wine Mono build this Wine asks for (dlls/appwiz.cpl/addons.c: MONO_VERSION, arm64 for an aarch64 Wine; it
   /// carries the x86 and x86_64 runtimes too)
   static let monoVersion = "11.3.0"
   static let monoFile = DepFile(
      name: "wine-mono-\(monoVersion)-arm64.msi",
      urls: ["https://dl.winehq.org/wine/wine-mono/\(monoVersion)/wine-mono-\(monoVersion)-arm64.msi"],
      size: 89_109_504, sha256: "b0c47d374efaf22cbff76cb10488ac2d1627b067e085aef7acec573884120e0f",
      elsewhere: [wineCache.appendingPathComponent("wine-mono-\(monoVersion)-arm64.msi")])

   static let wineMono = Dependency(
      id: "mono", name: "Wine Mono (.NET)", detail: "Wine's .NET Framework runtime, \(monoVersion)",
      files: [monoFile], timeout: 600,
      isInstalled: { s in
         s.programs.contains { $0.name == "Wine Mono Runtime" && $0.version == monoVersion } &&
            s.hasProgram { $0 == "Wine Mono Windows Support" } && s.exists("windows/mono/mono-2.0/bin/libmono-2.0-x86_64.dll")
      },
      steps: { files, _, _ in
         guard let msi = files[monoFile.name] else { return [] }
         // The runtime, then mscoree's registration, which installs its support package and registers the CLR's COM
         // classes (crispy.sh's prefix setup keeps mscoree off only while Mono is missing)
         return [.wine("Installing the runtime", ["run", "msiexec", "/i", WinePrefix.windowsPath(msi), "/qn"]),
                 .wine("Registering mscoree", ["run", "regsvr32", "/s", "mscoree.dll"])]
      })

   /// Wine Gecko (dlls/mshtml/nsembed.c GECKO_VERSION). Only its 32-bit build: Wine's arm64 and ARM64EC HTML engine
   /// has no Gecko, so only 32-bit programs can use one
   static let geckoVersion = "2.47.4"
   static let geckoFile = DepFile(
      name: "wine-gecko-\(geckoVersion)-x86.msi",
      urls: ["https://dl.winehq.org/wine/wine-gecko/\(geckoVersion)/wine-gecko-\(geckoVersion)-x86.msi"],
      size: 55_187_968, sha256: "26cecc47706b091908f7f814bddb074c61beb8063318e9efc5a7f789857793d6",
      elsewhere: [wineCache.appendingPathComponent("wine-gecko-\(geckoVersion)-x86.msi")])

   static let wineGecko = Dependency(
      id: "gecko", name: "Wine Gecko (HTML)", detail: "Wine's HTML engine for 32-bit programs, \(geckoVersion)",
      files: [geckoFile], timeout: 600,
      isInstalled: { $0.exists("windows/syswow64/gecko/\(geckoVersion)/wine_gecko") },
      steps: { files, _, _ in
         guard let msi = files[geckoFile.name] else { return [] }
         return [.wine("Installing Gecko", ["run", "msiexec", "/i", WinePrefix.windowsPath(msi), "/qn"]),
                 .wine("Registering mshtml (32-bit)", ["run", "C:\\windows\\syswow64\\regsvr32.exe", "/s", "mshtml.dll"])]
      })

   // MARK: Visual C++

   /// Microsoft's redistributables, x86 and x64 each, from Microsoft's own download URLs
   static var visualCpp: [Dependency] {
      let ms = "https://download.microsoft.com/download/"
      let old = ["/q"], newer = ["/install", "/quiet", "/norestart"]
      return [
         vc("2005", "2005",
            DepFile(name: "vcredist2005_x86.exe", urls: [ms + "8/B/4/8B42259F-5D70-43F4-AC2E-4B208FD8D66A/vcredist_x86.EXE"],
                    size: 2_710_520, sha256: "8648c5fc29c44b9112fe52f9a33f80e7fc42d10f3b5b42b2121542a13e44adfd"),
            DepFile(name: "vcredist2005_x64.exe", urls: [ms + "8/B/4/8B42259F-5D70-43F4-AC2E-4B208FD8D66A/vcredist_x64.EXE"],
                    size: 3_179_000, sha256: "4487570bd86e2e1aac29db2a1d0a91eb63361fcaac570808eb327cd4e0e2240d"), old),
         vc("2008", "2008",
            DepFile(name: "vcredist2008_x86.exe", urls: [ms + "5/D/8/5D8C65CB-C849-4025-8E95-C3966CAFD8AE/vcredist_x86.exe"],
                    size: 4_483_040, sha256: "8742bcbf24ef328a72d2a27b693cc7071e38d3bb4b9b44dec42aa3d2c8d61d92"),
            DepFile(name: "vcredist2008_x64.exe", urls: [ms + "5/D/8/5D8C65CB-C849-4025-8E95-C3966CAFD8AE/vcredist_x64.exe"],
                    size: 5_211_080, sha256: "c5e273a4a16ab4d5471e91c7477719a2f45ddadb76c7f98a38fa5074a6838654"), old,
            msiInside: true),
         vc("2010", "2010",
            DepFile(name: "vcredist2010_x86.exe", urls: [ms + "5/B/C/5BC5DBB3-652D-4DCE-B14A-475AB85EEF6E/vcredist_x86.exe"],
                    size: 5_076_456, sha256: "31d32fa39d52cac9a765a43660431f7a127eee784b54b2f5e2af3e2b763a1af8"),
            DepFile(name: "vcredist2010_x64.exe", urls: [ms + "A/8/0/A80747C3-41BD-45DF-B505-E9710D2744E0/vcredist_x64.exe"],
                    size: 5_677_032, sha256: "2fddbc3aaaab784c16bc673c3bae5f80929d5b372810dbc28649283566d33255"), ["/q", "/norestart"],
            msiInside: true),
         vc("2012", "2012",
            DepFile(name: "vcredist2012_x86.exe", urls: [ms + "1/6/B/16B06F60-3B20-4FF2-B699-5E9B7962F9AE/VSU_4/vcredist_x86.exe"],
                    size: 6_554_576, sha256: "b924ad8062eaf4e70437c8be50fa612162795ff0839479546ce907ffa8d6e386"),
            DepFile(name: "vcredist2012_x64.exe", urls: [ms + "1/6/B/16B06F60-3B20-4FF2-B699-5E9B7962F9AE/VSU_4/vcredist_x64.exe"],
                    size: 7_186_992, sha256: "681be3e5ba9fd3da02c09d7e565adfa078640ed66a0d58583efad2c1e3cc4064"), newer),
         vc("2013", "2013",
            DepFile(name: "vcredist2013_x86.exe", urls: [ms + "0/5/6/056dcda9-d667-4e27-8001-8a0c6971d6b1/vcredist_x86.exe"],
                    size: 6_510_544, sha256: "89f4e593ea5541d1c53f983923124f9fd061a1c0c967339109e375c661573c17"),
            DepFile(name: "vcredist2013_x64.exe", urls: [ms + "0/5/6/056dcda9-d667-4e27-8001-8a0c6971d6b1/vcredist_x64.exe"],
                    size: 7_201_032, sha256: "20e2645b7cd5873b1fa3462b99a665ac8d6e14aae83ded9d875fea35ffdd7d7e"), newer),
         vc("2015-2022", "2022",
            DepFile(name: "vc_redist2022_x86.exe", urls: ["https://aka.ms/vs/17/release/vc_redist.x86.exe"],
                    size: 13_953_392, sha256: "0c09f2611660441084ce0df425c51c11e147e6447963c3690f97e0b25c55ed64", floating: true),
            DepFile(name: "vc_redist2022_x64.exe", urls: ["https://aka.ms/vs/17/release/vc_redist.x64.exe"],
                    size: 25_635_768, sha256: "cc0ff0eb1dc3f5188ae6300faef32bf5beeba4bdd6e8e445a9184072096b713b", floating: true),
            newer),
      ]
   }

   /// Whether Add/Remove Programs lists the runtime: "Microsoft Visual C++ <year> ..." with x64 in its name for the
   /// x64 one (2005's x86 entry names no architecture)
   static func hasVisualCpp(_ s: PrefixSnapshot, _ year: String, x64: Bool) -> Bool {
      s.hasProgram { name in
         let lower = name.lowercased()
         return lower.contains("visual c++ \(year)") || lower.contains("visual c++ 2015-\(year)") ? lower.contains("x64") == x64 : false
      }
   }

   /// `msiInside`: 2008's and 2010's installers are Microsoft's self-extracting packages, which our Wine can't start
   /// (the loader dies with a bus error), so their vc_red.msi is taken out (bsdtar) and installed with msiexec, as the
   /// package itself would (with the property its bootstrapper sets)
   static func vc(_ label: String, _ year: String, _ x86: DepFile, _ x64: DepFile, _ args: [String],
                  msiInside: Bool = false) -> Dependency {
      Dependency(
         id: "vcrun\(label.replacingOccurrences(of: "2015-", with: ""))", name: "Visual C++ \(label)",
         detail: "Microsoft Visual C++ \(label) runtime, x86 and x64", files: [x86, x64], timeout: 600,
         isInstalled: { hasVisualCpp($0, year, x64: false) && hasVisualCpp($0, year, x64: true) },
         steps: { files, _, work in
            [x86, x64].flatMap { file -> [DepStep] in
               guard let exe = files[file.name] else { return [] }
               let arch = file.name.contains("x64") ? "x64" : "x86"
               guard msiInside else { return [.wine("Installing \(arch)", ["run", exe.path] + args)] }
               let folder = work.appendingPathComponent("vc-\(arch)")
               return [
                  .local("Unpacking \(arch)") {
                     let unpacked = work.appendingPathComponent("unpacked-\(arch)")
                     try extract(exe, into: unpacked)
                     let found = Dependencies.files(in: unpacked) { $0 == "vc_red.msi" || $0 == "vc_red.cab" }
                     guard let msi = found["vc_red.msi"] else { throw DepError("no vc_red.msi in \(file.name)") }
                     try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
                     try FileManager.default.moveItem(at: msi, to: folder.appendingPathComponent("vc_red.msi"))
                     if let cab = found["vc_red.cab"] {
                        try FileManager.default.moveItem(at: cab, to: folder.appendingPathComponent("vc_red.cab"))
                     }
                  },
                  // USING_EXUIH=1 says the package's own bootstrapper started it (2008's launch condition)
                  .wine("Installing \(arch)", ["run", "msiexec", "/i",
                                              WinePrefix.windowsPath(folder.appendingPathComponent("vc_red.msi")), "/qn",
                                              "USING_EXUIH=1"]),
               ]
            }
         })
   }

   // MARK: DirectX

   static let directXFile = DepFile(
      name: "directx_Jun2010_redist.exe",
      urls: ["https://download.microsoft.com/download/8/4/A/84A35BF1-DAFE-4AE8-82AF-AD2AE20B6B14/directx_Jun2010_redist.exe"],
      size: 100_275_120, sha256: "053f76dcbb28802e23341b6a787e3b0791c0fa5c8d4d011b1044172dbf89c73b")

   /// The DirectX extras from the June 2010 redistributable, only the DLLs (as winetricks' d3dx9/d3dx10/d3dx11/
   /// d3dcompiler/xact): D3DX 9/10/11 and D3DCompiler for 32- and 64-bit games, XAudio2/X3DAudio/XAPOFX/XACT for
   /// 32-bit ones (Microsoft's 64-bit XACT doesn't work on Wine), each set to native-then-builtin. XInput stays Wine's
   /// (its controller support).
   static let directX = Dependency(
      id: "directx", name: "DirectX extras (June 2010)",
      detail: "D3DX 9/10/11, D3DCompiler 43, XAudio2 2.7, X3DAudio, XACT (from Microsoft's redistributable)",
      files: [directXFile], timeout: 300,
      isInstalled: { s in
         s.native("windows/syswow64/d3dx9_43.dll") && s.native("windows/system32/d3dx9_43.dll") &&
            s.native("windows/system32/d3dx11_43.dll") && s.native("windows/syswow64/d3dcompiler_43.dll") &&
            s.native("windows/syswow64/xaudio2_7.dll") && s.override("d3dx9_43")?.hasPrefix("native") == true &&
            s.override("xaudio2_7")?.hasPrefix("native") == true
      },
      steps: { files, prefix, work in
         let reg = work.appendingPathComponent("directx.reg")
         var steps: [DepStep] = [
            .local("Extracting the DLLs into system32 and syswow64") {
               guard let redist = files[directXFile.name] else { throw DepError("the redistributable wasn't downloaded") }
               let outer = work.appendingPathComponent("redist")
               try extract(redist, into: outer)
               let windows = prefix.appendingPathComponent("drive_c/windows")
               let graphics = try NSRegularExpression(pattern: "_(d3dx9_\\d+|d3dx10(_\\d+)?|d3dx11_\\d+|d3dcompiler_\\d+)_(x86|x64)\\.cab$",
                                                      options: .caseInsensitive)
               let audio = try NSRegularExpression(pattern: "_(xaudio|x3daudio|xact)_x86\\.cab$", options: .caseInsensitive)
               var dlls = Set<String>()
               for (name, cab) in Dependencies.files(in: outer, { $0.hasSuffix(".cab") }).sorted(by: { $0.key < $1.key }) {
                  let range = NSRange(name.startIndex..., in: name)
                  guard graphics.firstMatch(in: name, range: range) != nil || audio.firstMatch(in: name, range: range) != nil
                  else { continue }
                  let folder = work.appendingPathComponent("cab-" + name)
                  try extract(cab, into: folder)
                  let system = windows.appendingPathComponent(name.contains("_x64.") ? "system32" : "syswow64")
                  for (dll, url) in Dependencies.files(in: folder, { $0.hasSuffix(".dll") }) {
                     try place(url, system.appendingPathComponent(dll))
                     dlls.insert(String(dll.dropLast(4)))
                  }
               }
               guard dlls.contains("d3dx9_43") else { throw DepError("d3dx9_43.dll isn't in the redistributable") }
               try regFile([("HKEY_CURRENT_USER\\Software\\Wine\\DllOverrides", dlls.sorted().map { ($0, "native,builtin") })])
                  .write(to: reg, atomically: true, encoding: .utf8)
            },
            .wine("Setting the DLLs to native, then builtin", ["run", "regedit", "/S", WinePrefix.windowsPath(reg)]),
         ]
         // XAudio2 and XACT are COM servers: the 32-bit ones are registered (regsvr32 goes on past any it can't)
         let comDlls = ["xaudio2_0", "xaudio2_1", "xaudio2_2", "xaudio2_3", "xaudio2_4", "xaudio2_5", "xaudio2_6", "xaudio2_7",
                        "xactengine2_0", "xactengine2_1", "xactengine2_2", "xactengine2_3", "xactengine2_4", "xactengine2_5",
                        "xactengine2_6", "xactengine2_7", "xactengine2_8", "xactengine2_9", "xactengine2_10",
                        "xactengine3_0", "xactengine3_1", "xactengine3_2", "xactengine3_3", "xactengine3_4", "xactengine3_5",
                        "xactengine3_6", "xactengine3_7"].map { "\($0).dll" }
         steps.append(.wine("Registering XAudio2 and XACT (32-bit)", ["run", "C:\\windows\\syswow64\\regsvr32.exe", "/s"] + comDlls))
         return steps
      })
}

// MARK: - Installing

@MainActor
final class DependencyJob: ObservableObject {
   enum Row: Equatable {
      case checking, installed, missing, queued, downloading(Double), installing(String), done, failed(String), skipped

      var text: String {
         switch self {
         case .checking: return "Checking…"
         case .installed: return "Installed"
         case .missing: return "Missing"
         case .queued: return "Waiting"
         case .downloading(let p): return "Downloading \(Int(p * 100))%"
         case .installing(let step): return step
         case .done: return "Installed now"
         case .failed(let why): return "Failed: \(why)"
         case .skipped: return "Skipped"
         }
      }

      var isPresent: Bool { self == .installed || self == .done }

      var isFailure: Bool {
         if case .failed = self { return true }
         return false
      }
   }

   @Published private(set) var rows: [String: Row] = [:]
   /// The bottle shown (nil: Default)
   @Published private(set) var bottle: UUID?
   @Published private(set) var running = false
   @Published private(set) var message: String?
   private var cancelled = false
   private var checkGeneration = 0

   /// Rereads which dependencies the bottle has, in the background
   func check(_ id: UUID?, store: BottleStore) {
      guard !running else { return }
      bottle = id
      message = nil
      let prefix = store.prefix(id)
      checkGeneration += 1
      let generation = checkGeneration
      for dep in Dependencies.all { rows[dep.id] = .checking }
      Task.detached(priority: .userInitiated) {
         let snapshot = PrefixSnapshot(prefix)
         let found = Dependencies.all.map { ($0.id, $0.isInstalled(snapshot)) }
         await MainActor.run {
            guard generation == self.checkGeneration, !self.running else { return }
            for (id, present) in found { self.rows[id] = present ? .installed : .missing }
         }
      }
   }

   /// The ones to install: missing, or failed last time
   var missing: [Dependency] { Dependencies.all.filter { rows[$0.id] == .missing || rows[$0.id]?.isFailure == true } }

   /// Stops after the current dependency (a Wine step running keeps its timeout)
   func cancel() { cancelled = true }

   /// The environment a bottle's installs run with: its WINEPREFIX, no menu entries, and the Wine its games use when
   /// they all name one (CRISPY_ROOT in their extra environment), so the prefix isn't updated by another Wine
   static func environment(_ id: UUID?, store: BottleStore, library: Library?) -> [String: String] {
      var env = store.environment(id).merging(["WINEDLLOVERRIDES": "winemenubuilder.exe=d"]) { $1 }
      let roots = Set((library?.games ?? []).filter { $0.bottle == id }.compactMap { $0.settings.extraValue("CRISPY_ROOT") })
      if roots.count == 1, let root = roots.first { env["CRISPY_ROOT"] = root }
      return env
   }

   /// Installs the missing ones of `only` (all by default) into the bottle, one after another; `done` gets the rows
   func install(_ id: UUID?, only: [String]? = nil, store: BottleStore, library: Library?, runner: Runner,
                done: (@MainActor ([String: Row]) -> Void)? = nil) {
      guard !running else { return }
      let chosen = Dependencies.all.filter { only?.contains($0.id) ?? true }
      bottle = id
      message = nil
      cancelled = false
      running = true
      checkGeneration += 1
      for dep in chosen { rows[dep.id] = .checking }
      let prefix = store.prefix(id), name = store.name(id)
      let env = Self.environment(id, store: store, library: library)
      Task { @MainActor in
         defer {
            running = false
            done?(rows)
         }
         guard !runner.isBusy else { message = "Something else is running in Crispy: try again when it's finished"; return }
         guard WinePrefix.isPrefix(prefix) else { message = "\(name) isn't a set-up prefix"; return }
         let busy = await Task.detached { () -> Bool in
            for _ in 0 ..< 12 where WinePrefix.isRunning(prefix) { try? await Task.sleep(nanoseconds: 500_000_000) }
            return WinePrefix.isRunning(prefix)
         }.value
         guard !busy else {
            message = "Wine is running in \(name): quit its programs first"
            for dep in chosen { rows[dep.id] = .skipped }
            return
         }
         runner.resetLog("▶︎ Dependencies for \(name)\n")
         let before = await Task.detached { PrefixSnapshot(prefix) }.value
         for dep in chosen { rows[dep.id] = dep.isInstalled(before) ? .installed : .queued }
         for dep in chosen where rows[dep.id] == .queued {
            if cancelled { rows[dep.id] = .skipped; continue }
            runner.append("\n■ \(dep.name)\n")
            rows[dep.id] = await installOne(dep, prefix: prefix, env: env, runner: runner)
            runner.append("■ \(dep.name): \(rows[dep.id]?.text ?? "")\n")
         }
         let failed = chosen.filter { rows[$0.id]?.isFailure == true }
         message = failed.isEmpty ? "Done" : "\(failed.count) of \(chosen.count) didn't install: \(failed.map(\.name).joined(separator: ", "))"
         runner.append("\n— Dependencies for \(name): \(message ?? "")\n")
      }
   }

   private func installOne(_ dep: Dependency, prefix: URL, env: [String: String], runner: Runner) async -> Row {
      let fm = FileManager.default
      let work = fm.temporaryDirectory.appendingPathComponent("crispy-deps-\(UUID().uuidString)")
      defer { try? fm.removeItem(at: work) }
      do {
         try fm.createDirectory(at: work, withIntermediateDirectories: true)
         var fetched: [String: URL] = [:]
         var doneBytes: Int64 = 0
         let total = max(dep.downloadSize, 1)
         rows[dep.id] = .downloading(0)
         for file in dep.files {
            let base = doneBytes, id = dep.id
            let url = try await DepCache.fetch(file) { [weak self] p in
               Task { @MainActor in
                  self?.rows[id] = .downloading(min(1, (Double(base) + p * Double(file.size)) / Double(total)))
               }
            }
            fetched[file.name] = url
            doneBytes += file.size
         }
         runner.append("downloads verified (\(dep.files.count) file\(dep.files.count == 1 ? "" : "s"), SHA-256)\n")
         var notes: [String] = []
         for step in dep.steps(fetched, prefix, work) {
            switch step {
            case .local(let title, let body):
               rows[dep.id] = .installing(title)
               runner.append("→ \(title)\n")
               try await Task.detached { try body() }.value
            case .wine(let title, let args):
               rows[dep.id] = .installing(title)
               let (status, timedOut) = await wine(args, title: "\(dep.name): \(title)", env: env, timeout: dep.timeout, runner: runner)
               if timedOut {
                  await Self.settle(prefix, env: env)
                  return .failed("\(title) hung (stopped after \(Int(dep.timeout)) s)")
               }
               // Installers' own codes vary (3010: restart needed, 1638: newer one there): what's installed decides
               if status != 0 { notes.append("\(title) exited \(status)") }
            }
         }
         await Self.settle(prefix, env: env)
         let after = await Task.detached { PrefixSnapshot(prefix) }.value
         if dep.isInstalled(after) { return .done }
         return .failed((notes.isEmpty ? "" : notes.joined(separator: ", ") + "; ") + "not found installed afterwards")
      } catch {
         await Self.settle(prefix, env: env)
         return .failed(error.localizedDescription)
      }
   }

   /// A crispy.sh run in the bottle, stopped (wineserver -k) when it takes longer than the timeout
   private func wine(_ args: [String], title: String, env: [String: String], timeout: TimeInterval,
                     runner: Runner) async -> (Int32, Bool) {
      final class Box { var status: Int32? }
      let box = Box()
      runner.run(args, title: title, environment: env, continueLog: true) { box.status = $0 }
      let deadline = Date().addingTimeInterval(timeout)
      while box.status == nil && Date() < deadline { try? await Task.sleep(nanoseconds: 250_000_000) }
      guard box.status == nil else { return (box.status ?? -1, false) }
      runner.append("\n— \(title): no exit after \(Int(timeout)) s, stopping it\n")
      runner.stopSession()
      let grace = Date().addingTimeInterval(30)
      while box.status == nil && Date() < grace { try? await Task.sleep(nanoseconds: 250_000_000) }
      return (box.status ?? -1, true)
   }

   /// Waits for the bottle's wineserver to exit (it writes the registry out then), at most a minute, then ends it
   nonisolated static func settle(_ prefix: URL, env: [String: String], timeout: TimeInterval = 60) async {
      let root = env["CRISPY_ROOT"].map { URL(fileURLWithPath: $0) } ?? Paths.wineRoot
      let server = root.appendingPathComponent("install/bin/wineserver")
      await Task.detached {
         var serverEnv = ProcessInfo.processInfo.environment
         serverEnv["WINEPREFIX"] = prefix.path
         func run(_ args: [String]) -> Process? {
            let p = Process()
            p.executableURL = server
            p.arguments = args
            p.environment = serverEnv
            p.standardOutput = FileHandle.nullDevice
            p.standardError = FileHandle.nullDevice
            return (try? p.run()) != nil ? p : nil
         }
         guard let wait = run(["-w"]) else { return }
         let deadline = Date().addingTimeInterval(timeout)
         while wait.isRunning && Date() < deadline { try? await Task.sleep(nanoseconds: 250_000_000) }
         if wait.isRunning {
            run(["-k"])?.waitUntilExit()
            wait.waitUntilExit()
         }
      }.value
   }
}

// MARK: - Dependencies sheet

/// Which bottle the dependencies sheet shows
struct DepsTarget: Identifiable, Equatable {
   let bottle: UUID?
   /// Only these (a profile's bottle setup); nil: all of them
   var only: [String]?
   /// Start installing as soon as the sheet opens (a new bottle with "Install recommended dependencies")
   var autoStart = false
   var id: String { bottle?.uuidString ?? "default" }
}

struct DependenciesSheet: View {
   let target: DepsTarget
   @ObservedObject var job: DependencyJob
   @ObservedObject var bottles: BottleStore
   @ObservedObject var library: Library
   @ObservedObject var runner: Runner
   @Environment(\.dismiss) private var dismiss
   @State private var confirming = false

   private var shown: [Dependency] { Dependencies.all.filter { target.only?.contains($0.id) ?? true } }
   private var toInstall: [Dependency] { job.missing.filter { dep in shown.contains { $0.id == dep.id } } }
   private var gamesInBottle: Int { library.games.filter { $0.bottle == target.bottle }.count }

   var body: some View {
      VStack(alignment: .leading, spacing: 14) {
         HStack(spacing: 12) {
            Image(systemName: "shippingbox.and.arrow.backward.fill").font(.system(size: 28)).foregroundStyle(Theme.gradient)
            VStack(alignment: .leading, spacing: 2) {
               Text("Dependencies for \(bottles.name(target.bottle))").font(.title2.bold())
               Text("What many Windows programs expect to find. Installed ones are skipped.")
                  .font(.callout).foregroundStyle(.secondary)
            }
         }
         VStack(spacing: 6) {
            ForEach(shown) { dep in row(dep) }
         }
         if let message = job.message {
            Label(message, systemImage: message == "Done" ? "checkmark.circle.fill" : "exclamationmark.triangle.fill")
               .font(.callout).foregroundStyle(message == "Done" ? .green : .yellow)
         }
         LogView(runner: runner)
            .background(.black.opacity(0.35), in: RoundedRectangle(cornerRadius: 10))
            .frame(height: 150)
         HStack {
            if job.running {
               ProgressView().controlSize(.small)
               Button("Stop After This One") { job.cancel() }
            }
            Spacer()
            Button("Close") { dismiss() }.keyboardShortcut(.cancelAction)
            Button(toInstall.isEmpty ? "Nothing to Install" : "Install \(toInstall.count) Missing…") { confirming = true }
               .keyboardShortcut(.defaultAction)
               .buttonStyle(.borderedProminent).tint(Theme.accent)
               .disabled(job.running || runner.isBusy || toInstall.isEmpty)
         }
      }
      .padding(22)
      .frame(width: 640)
      .onAppear {
         if target.autoStart {
            start()
         } else {
            job.check(target.bottle, store: bottles)
         }
      }
      .confirmationDialog("Install \(toInstall.count) dependenc\(toInstall.count == 1 ? "y" : "ies") into \(bottles.name(target.bottle))?",
                          isPresented: $confirming, titleVisibility: .visible) {
         Button("Install") { start() }
         Button("Cancel", role: .cancel) {}
      } message: {
         Text(confirmText)
      }
   }

   private var confirmText: String {
      let size = toInstall.reduce(Int64(0)) { $0 + $1.downloadSize }
      var text = "\(toInstall.map(\.name).joined(separator: ", ")). Up to \(ByteCountFormatter.string(fromByteCount: size, countStyle: .file)) "
         + "to download (once; kept in Crispy's cache). The installers run in this bottle and change it like on Windows"
      if gamesInBottle > 0 {
         text += "; its \(gamesInBottle) game\(gamesInBottle == 1 ? "" : "s") will see them too (DirectX sets its DLLs to native)"
      }
      return text + "."
   }

   private func start() {
      job.install(target.bottle, only: target.only, store: bottles, library: library, runner: runner)
   }

   private func row(_ dep: Dependency) -> some View {
      let state = job.rows[dep.id] ?? .checking
      return HStack(spacing: 10) {
         Group {
            switch state {
            case .installed, .done: Image(systemName: "checkmark.circle.fill").foregroundStyle(.green)
            case .missing: Image(systemName: "circle.dashed").foregroundStyle(.secondary)
            case .failed: Image(systemName: "xmark.octagon.fill").foregroundStyle(.red)
            case .skipped: Image(systemName: "minus.circle").foregroundStyle(.secondary)
            case .queued: Image(systemName: "clock").foregroundStyle(.secondary)
            default: ProgressView().controlSize(.small)
            }
         }
         .frame(width: 18)
         VStack(alignment: .leading, spacing: 1) {
            Text(dep.name).font(.headline)
            Text(dep.detail).font(.caption).foregroundStyle(.secondary).lineLimit(1)
         }
         Spacer()
         if case .downloading(let p) = state {
            ProgressView(value: p).frame(width: 110)
         }
         Text(state.text).font(.caption)
            .foregroundStyle(state.isFailure ? Color.red : state.isPresent ? .green : .secondary)
            .lineLimit(2).multilineTextAlignment(.trailing).frame(maxWidth: 230, alignment: .trailing)
            .help(state.text)
      }
      .padding(.horizontal, 10).padding(.vertical, 6)
      .background(.white.opacity(0.05), in: RoundedRectangle(cornerRadius: 8))
   }
}
