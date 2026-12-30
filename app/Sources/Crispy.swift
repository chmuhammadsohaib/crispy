// Crispy: a macOS front end for crispy.sh (native arm64 Wine + FEX + Crispier). Everything the script does
// (install, prefix, run, check, hud) plus a game library with each game's icon, per-game settings and a live log,
// bottles (Bottles.swift), installing Windows software into them (Installer.swift), the Auto graphics API
// (Graphics.swift) and the Wine menu, Wine's own programs for a bottle (WineMenu.swift).
import AppKit
import SwiftUI
import UniformTypeIdentifiers

// MARK: - Paths

enum Paths {
   static let home = FileManager.default.homeDirectoryForCurrentUser
   private static let env = ProcessInfo.processInfo.environment
   /// CRISPY_ROOT and WINEPREFIX move everything, as they do for crispy.sh (a scratch root for --selftest, so
   /// it never touches the prefix a game is running in)
   static let wineRoot = env["CRISPY_ROOT"].map { URL(fileURLWithPath: $0) } ?? home.appendingPathComponent("Library/Crispy")
   static let script = wineRoot.appendingPathComponent("crispy.sh")
   static let config = wineRoot.appendingPathComponent("crispy.conf")
   static let support = home.appendingPathComponent("Library/Application Support/Crispy")
   static let library = ProcessInfo.processInfo.environment["CRISPY_LIBRARY"].map { URL(fileURLWithPath: $0) }
      ?? support.appendingPathComponent("library.json")
   /// Every run's output, one file per run (CRISPY_LOGS moves it)
   static let logs = env["CRISPY_LOGS"].map { URL(fileURLWithPath: $0) }
      ?? home.appendingPathComponent("Library/Logs/Crispy")
   static let wineserver = wineRoot.appendingPathComponent("install/bin/wineserver")
   static let prefix = env["WINEPREFIX"].map { URL(fileURLWithPath: $0) } ?? wineRoot.appendingPathComponent("prefix")
   /// Bottles Crispy makes, one prefix each
   static let bottlesRoot = wineRoot.appendingPathComponent("bottles")
   /// The bottle list, next to the library (CRISPY_BOTTLES moves it)
   static let bottles = env["CRISPY_BOTTLES"].map { URL(fileURLWithPath: $0) }
      ?? library.deletingLastPathComponent().appendingPathComponent("bottles.json")
   /// Default's own settings (Retina), next to the bottle list
   static let defaultBottle = bottles.deletingLastPathComponent().appendingPathComponent("default-bottle.json")
   /// Downloaded dependency installers (CRISPY_DEPS_CACHE moves it)
   static let depsCache = env["CRISPY_DEPS_CACHE"].map { URL(fileURLWithPath: $0) }
      ?? home.appendingPathComponent("Library/Caches/Crispy/deps")
   /// The user's game profiles, which win over the app's (CRISPY_PROFILES moves them)
   static let userProfiles = env["CRISPY_PROFILES"].map { URL(fileURLWithPath: $0) }
      ?? support.appendingPathComponent("profiles")
   /// The shortcuts already added as launchers, per bottle (CRISPY_SHORTCUT_RECORD moves it)
   static let shortcutRecord = env["CRISPY_SHORTCUT_RECORD"].map { URL(fileURLWithPath: $0) }
      ?? library.deletingLastPathComponent().appendingPathComponent("shortcuts.json")
}

// MARK: - Icons from Windows executables

/// Reads the first icon group of a PE file's resources and rebuilds it as an .ico, which NSImage understands
/// (including the PNG-compressed images modern icons use).
enum ExeIcon {
   static func image(for url: URL) -> NSImage? { data(for: url).flatMap { NSImage(data: $0) } }

   /// An .ico file as it is, or the icon of an .exe/.dll as .ico data
   static func data(for url: URL) -> Data? {
      guard let data = try? Data(contentsOf: url, options: .mappedIfSafe) else { return nil }
      if url.pathExtension.lowercased() == "ico" { return data.starts(with: [0, 0, 1, 0]) ? data : nil }
      return icoData(from: data)
   }

   private static func u16(_ d: Data, _ o: Int) -> Int? {
      guard o >= 0, o + 2 <= d.count else { return nil }
      return Int(d[d.startIndex + o]) | Int(d[d.startIndex + o + 1]) << 8
   }

   private static func u32(_ d: Data, _ o: Int) -> Int? {
      guard let lo = u16(d, o), let hi = u16(d, o + 2) else { return nil }
      return lo | hi << 16
   }

   private struct Section { let va: Int, size: Int, raw: Int }

   static func icoData(from d: Data) -> Data? {
      guard u16(d, 0) == 0x5A4D, let pe = u32(d, 0x3C), u32(d, pe) == 0x0000_4550,
            let sectionCount = u16(d, pe + 6), let optSize = u16(d, pe + 20), let magic = u16(d, pe + 24) else {
         return nil
      }
      let opt = pe + 24
      let dirs = opt + (magic == 0x20B ? 112 : 96)
      guard let resRVA = u32(d, dirs + 2 * 8), resRVA != 0 else { return nil }
      var sections: [Section] = []
      let table = opt + optSize
      for i in 0 ..< sectionCount {
         let s = table + i * 40
         guard let vsize = u32(d, s + 8), let va = u32(d, s + 12), let rawSize = u32(d, s + 16),
               let raw = u32(d, s + 20) else { return nil }
         sections.append(Section(va: va, size: max(vsize, rawSize), raw: raw))
      }
      func offset(_ rva: Int) -> Int? {
         sections.first { rva >= $0.va && rva < $0.va + $0.size }.map { rva - $0.va + $0.raw }
      }
      guard let root = offset(resRVA) else { return nil }

      // Entries of a resource directory: (id or nil for named, offset to data or subdirectory, is directory)
      func entries(_ dir: Int) -> [(id: Int?, target: Int, isDir: Bool)] {
         guard let named = u16(d, dir + 12), let ids = u16(d, dir + 14) else { return [] }
         return (0 ..< named + ids).compactMap { i in
            let e = dir + 16 + i * 8
            guard let name = u32(d, e), let target = u32(d, e + 4) else { return nil }
            return (name & 0x8000_0000 != 0 ? nil : name, root + (target & 0x7FFF_FFFF), target & 0x8000_0000 != 0)
         }
      }
      // The first data entry under a directory (first name, first language)
      func firstData(_ dir: Int) -> Data? {
         var node = dir
         for _ in 0 ..< 3 {
            guard let first = entries(node).first else { return nil }
            if !first.isDir {
               guard let rva = u32(d, first.target), let size = u32(d, first.target + 4), let o = offset(rva),
                     o + size <= d.count else { return nil }
               return d.subdata(in: d.startIndex + o ..< d.startIndex + o + size)
            }
            node = first.target
         }
         return nil
      }
      let types = entries(root)
      guard let groupDir = types.first(where: { $0.id == 14 && $0.isDir }),
            let iconDir = types.first(where: { $0.id == 3 && $0.isDir }),
            let group = firstData(groupDir.target), let count = u16(group, 4), count > 0 else { return nil }
      var icons: [Int: Data] = [:]
      for icon in entries(iconDir.target) where icon.isDir {
         if let id = icon.id, let data = firstData(icon.target) { icons[id] = data }
      }

      // .ico: header, 16-byte entries (GRPICONDIRENTRY with an offset instead of the id), then the images
      var found: [(entry: Data, image: Data)] = []
      for i in 0 ..< count {
         let e = 6 + i * 14
         guard e + 14 <= group.count, let id = u16(group, e + 12), let image = icons[id], !image.isEmpty else { continue }
         found.append((group.subdata(in: group.startIndex + e ..< group.startIndex + e + 8), image))
      }
      guard !found.isEmpty else { return nil }
      var header = Data([0, 0, 1, 0, UInt8(found.count & 0xFF), UInt8(found.count >> 8)])
      var images = Data()
      var dataOffset = 6 + 16 * found.count
      for (entry, image) in found {
         header.append(entry)
         withUnsafeBytes(of: UInt32(image.count).littleEndian) { header.append(contentsOf: $0) }
         withUnsafeBytes(of: UInt32(dataOffset).littleEndian) { header.append(contentsOf: $0) }
         images.append(image)
         dataOffset += image.count
      }
      return header + images
   }
}

// MARK: - Library

struct GameSettings: Codable, Equatable {
   var hud = HUDMode.global
   var pacePresents = false
   var ffxPacing = false
   var exact = false
   var atomic64 = false
   /// GPU-built counted draws (KK_ICB_DRAWS); Default is crispy.sh's: on for DOOM: The Dark Ages
   var icbDraws = Choice.preference
   var fsr = FSRChoice.preference
   /// Auto reads the game's imports (Graphics.swift); D3D12, DXVK and Vulkan set the mode for this game
   var graphics = GraphicsAPI.auto
   /// In D3D12 and DXVK modes DXGI reports an NVIDIA GPU (KK_D3D12_DLSS), so games offer DLSS (crispier-ngx) and take
   /// their NVIDIA render paths; off reports Apple
   var dlssIdentity = true
   /// HDR in D3D12 and DXVK modes (DXVK_HDR); Default is the wrapper's (on)
   var hdr = Choice.preference
   /// msync for this game (WINEMSYNC); Default is the msync switch in Setup & Tools
   var msync = Choice.preference
   /// Retina (full resolution) for this game (KK_RETINA); Default is its bottle's switch. RetinaMode belongs to the
   /// whole Wine session, so it takes effect when no other program of the bottle is running
   var retina = Choice.preference
   var verboseLog = false
   var extraEnv = ""
   /// Command-line arguments for the game (e.g. -vulkan), split like a shell: quotes keep spaces
   var arguments = ""
   var gameMode = GameModeChoice.preference

   /// macOS Game Mode while the game runs: applied when it starts, the previous policy restored when it ends
   enum GameModeChoice: String, Codable, CaseIterable, Identifiable {
      case preference = "Default", on = "On", off = "Off"
      var id: String { rawValue }
   }

   /// A wrapper switch: Default leaves it to crispy.sh (its saved setting), On/Off set it for this game
   enum Choice: String, Codable, CaseIterable, Identifiable {
      case preference = "Default", on = "On", off = "Off"
      var id: String { rawValue }
   }

   /// FSR 3.1: Default is crispy.sh's `fsr` (Setup & Tools), else MetalFX (crispier-ffx) or the game's own AMD DLL
   enum FSRChoice: String, Codable, CaseIterable, Identifiable {
      case preference = "Default", metalfx = "MetalFX", amd = "AMD"
      var id: String { rawValue }
   }

   init() {}

   /// A key that is missing or unreadable takes its default instead of failing the whole library
   init(from decoder: Decoder) throws {
      let c = try decoder.container(keyedBy: CodingKeys.self)
      let d = GameSettings()
      hud = (try? c.decodeIfPresent(HUDMode.self, forKey: .hud)) ?? d.hud
      pacePresents = try c.decodeIfPresent(Bool.self, forKey: .pacePresents) ?? d.pacePresents
      ffxPacing = try c.decodeIfPresent(Bool.self, forKey: .ffxPacing) ?? d.ffxPacing
      exact = try c.decodeIfPresent(Bool.self, forKey: .exact) ?? d.exact
      atomic64 = try c.decodeIfPresent(Bool.self, forKey: .atomic64) ?? d.atomic64
      icbDraws = (try? c.decodeIfPresent(Choice.self, forKey: .icbDraws)) ?? d.icbDraws
      fsr = (try? c.decodeIfPresent(FSRChoice.self, forKey: .fsr)) ?? d.fsr
      graphics = (try? c.decodeIfPresent(GraphicsAPI.self, forKey: .graphics)) ?? d.graphics
      dlssIdentity = try c.decodeIfPresent(Bool.self, forKey: .dlssIdentity) ?? d.dlssIdentity
      hdr = (try? c.decodeIfPresent(Choice.self, forKey: .hdr)) ?? d.hdr
      msync = (try? c.decodeIfPresent(Choice.self, forKey: .msync)) ?? d.msync
      retina = (try? c.decodeIfPresent(Choice.self, forKey: .retina)) ?? d.retina
      verboseLog = try c.decodeIfPresent(Bool.self, forKey: .verboseLog) ?? d.verboseLog
      extraEnv = try c.decodeIfPresent(String.self, forKey: .extraEnv) ?? d.extraEnv
      arguments = try c.decodeIfPresent(String.self, forKey: .arguments) ?? d.arguments
      gameMode = (try? c.decodeIfPresent(GameModeChoice.self, forKey: .gameMode)) ?? d.gameMode
   }

   enum HUDMode: String, Codable, CaseIterable, Identifiable {
      case global = "Default", on = "On", off = "Off"
      var id: String { rawValue }
   }

   /// Whether this game sets msync (its own choice or WINEMSYNC in the extra environment), which decides msync for
   /// the whole Wine session
   var setsMsync: Bool { msync != .preference || extraValue("WINEMSYNC") != nil }

   /// A variable's value in the extra environment (the last line for it, as the run takes it)
   func extraValue(_ key: String) -> String? {
      extraEnv.split(whereSeparator: \.isNewline).compactMap { line -> String? in
         let parts = line.split(separator: "=", maxSplits: 1).map { $0.trimmingCharacters(in: .whitespaces) }
         return parts.count == 2 && parts[0] == key ? parts[1] : nil
      }.last
   }

   /// The extra environment without a variable's lines (a WINEPREFIX the bottle picker replaces)
   func extraEnv(removing key: String) -> String {
      extraEnv.split(separator: "\n", omittingEmptySubsequences: false).filter {
         !$0.trimmingCharacters(in: .whitespaces).hasPrefix("\(key)=")
      }.joined(separator: "\n")
   }

   /// The arguments as a list: split on whitespace outside double or single quotes
   var argumentList: [String] {
      var list: [String] = [], current = "", quote: Character? = nil, started = false
      for ch in arguments {
         if let q = quote {
            if ch == q { quote = nil } else { current.append(ch) }
         } else if ch == "\"" || ch == "'" {
            quote = ch; started = true
         } else if ch.isWhitespace {
            if started || !current.isEmpty { list.append(current); current = ""; started = false }
         } else {
            current.append(ch)
         }
      }
      if started || !current.isEmpty { list.append(current) }
      return list
   }

   /// Environment for crispy.sh with the graphics mode set explicitly (Auto: not resolved, left to the wrapper)
   var environment: [String: String] { environment(mode: graphics == .auto ? nil : graphics) }

   /// Environment for crispy.sh, with `mode` the graphics mode decided (Auto's detection resolved; nil leaves it
   /// to the wrapper's `d3d12 on <exe>` list); unset keys keep the script's defaults
   func environment(mode: GraphicsAPI?) -> [String: String] {
      var env: [String: String] = [
         "KK_PACE_PRESENTS": pacePresents ? "1" : "0",
         "KK_FFX_PACING": ffxPacing ? "1" : "0",
         "KK_EXACT": exact ? "1" : "0",
         "KK_ATOMIC64_EMULATION": atomic64 ? "1" : "0",
      ]
      // Default exports nothing, so crispy.sh's saved `fsr` and `d3d12 on <exe>` apply to Crispy launches too
      switch fsr {
      case .metalfx: env["KK_AMD_FSR"] = "0"
      case .amd: env["KK_AMD_FSR"] = "1"
      case .preference: break
      }
      // D3D12: vkd3d-proton (with DXVK's DXGI and D3D11; Vulkan stays there for games that pick it). DXVK: DXVK's
      // DXGI/D3D11/D3D10. Vulkan: neither. Both D3D modes give Vulkan Crispier's identity and DXGI an NVIDIA GPU
      // (the wrapper's per-mode identity); Vulkan mode reports NVIDIA to Vulkan.
      switch mode {
      case .d3d12?:
         env["KK_D3D12"] = "1"
         env["KK_DXVK_MODE"] = "0"
         env["KK_D3D12_DLSS"] = dlssIdentity ? "1" : "0"
      case .dxvk?:
         env["KK_D3D12"] = "0"
         env["KK_DXVK_MODE"] = "1"
         env["KK_D3D12_DLSS"] = dlssIdentity ? "1" : "0"
      case .vulkan?:
         env["KK_D3D12"] = "0"
         env["KK_DXVK_MODE"] = "0"
      case .plain?:
         // Plain: Wine's built-in D3D for launchers and app windows; the same switches as Vulkan mode. KK_LAUNCHER:
         // the games a launcher starts (GTA V through Epic and Rockstar's launcher) get the wrapper's D3D12
         // environment when the bottle has D3D12 games
         env["KK_D3D12"] = "0"
         env["KK_DXVK_MODE"] = "0"
         env["KK_LAUNCHER"] = "1"
      case .auto?, nil:
         break
      }
      switch icbDraws {
      case .on: env["KK_ICB_DRAWS"] = "1"
      case .off: env["KK_ICB_DRAWS"] = "0"
      case .preference: break
      }
      switch hdr {
      case .on: env["DXVK_HDR"] = "1"
      case .off: env["DXVK_HDR"] = "0"
      case .preference: break
      }
      switch msync {
      case .on: env["WINEMSYNC"] = "1"
      case .off: env["WINEMSYNC"] = "0"
      case .preference: break
      }
      switch retina {
      case .on: env["KK_RETINA"] = "1"
      case .off: env["KK_RETINA"] = "0"
      case .preference: break  // the bottle's Retina switch (Bottles.environment)
      }
      switch gameMode {
      case .on: env["KK_GAME_MODE"] = "on"
      case .off: env["KK_GAME_MODE"] = "off"
      case .preference: break  // crispy.conf's gamemode (Setup & Tools)
      }
      switch hud {
      // A launcher (Plain) with the HUD: in the games it starts only (KK_HUD_EXE "games": the bottle's D3D12 games,
      // winemac.drv turns it on per program), since in the launcher's web view the HUD hangs it (Rockstar Games
      // Launcher). Default leaves it to the wrapper, which does the same for launcher runs with the HUD switched on.
      case .on where mode == .plain:
         env["MTL_HUD_ENABLED"] = "0"
         env["KK_HUD_EXE"] = "games"
      case .on: env["MTL_HUD_ENABLED"] = "1"
      case .off: env["MTL_HUD_ENABLED"] = "0"
      case .global: break
      }
      if verboseLog { env["WINEDEBUG"] = "err+all,fixme-all,+debugstr" }
      for line in extraEnv.split(whereSeparator: \.isNewline) {
         let parts = line.split(separator: "=", maxSplits: 1).map { $0.trimmingCharacters(in: .whitespaces) }
         if parts.count == 2, !parts[0].isEmpty { env[parts[0]] = parts[1] }
      }
      return env
   }
}

struct Game: Codable, Identifiable, Equatable {
   var id = UUID()
   var path: String
   var name: String
   var settings = GameSettings()
   var lastPlayed: Date?
   /// The bottle it runs in (nil: Default, crispy.sh's prefix)
   var bottle: UUID?
   /// The game profile applied to it (Profiles.swift), by id
   var profile: String?
   /// The folder it starts in (a shortcut's working folder); nil: its own folder
   var workingDir: String?
   /// Its icon's file (a shortcut's icon: an .ico, .exe or .dll); nil: the executable's own
   var iconPath: String?
   /// The Windows shortcut it was added from (Launchers.swift)
   var shortcut: String?

   var url: URL { URL(fileURLWithPath: path) }
   /// A game whose executable is gone (uninstalled, or on a disk that isn't there) stays in the library, shown as
   /// missing
   var exists: Bool { FileManager.default.fileExists(atPath: path) }
}

@MainActor
final class Library: ObservableObject {
   @Published var games: [Game] = [] { didSet { save() } }
   @Published private var icons: [String: NSImage] = [:]
   private var loading: Set<String> = []
   /// Auto's detection per executable (nil inside: nothing found), read in the background like the icons
   @Published private var detections: [String: GraphicsDetection?] = [:]
   private var detecting: Set<String> = []

   init() {
      if let data = try? Data(contentsOf: Paths.library),
         let saved = try? JSONDecoder().decode([Game].self, from: data) {
         games = saved
      }
   }

   private func save() {
      try? FileManager.default.createDirectory(at: Paths.support, withIntermediateDirectories: true)
      if let data = try? JSONEncoder().encode(games) { try? data.write(to: Paths.library, options: .atomic) }
   }

   /// The game's icon; read from the .exe in the background the first time (game executables can be large)
   func icon(for game: Game) -> NSImage? {
      let source = game.iconPath.flatMap { FileManager.default.fileExists(atPath: $0) ? $0 : nil } ?? game.path
      if let cached = icons[source] { return cached }
      if !loading.contains(source) {
         loading.insert(source)
         let url = URL(fileURLWithPath: source)
         Task.detached(priority: .utility) {
            let data = ExeIcon.data(for: url)
            await MainActor.run {
               if let data, let image = NSImage(data: data) { self.icons[url.path] = image }
            }
         }
      }
      return nil
   }

   /// What Auto decides for the game, read in the background the first time; nil until known
   func detection(for game: Game) -> GraphicsDetection?? {
      if let known = detections[game.path] { return .some(known) }
      if !detecting.contains(game.path) {
         detecting.insert(game.path)
         let url = game.url
         Task.detached(priority: .utility) {
            let found = PEImports.detect(url)
            await MainActor.run { self.detections[url.path] = .some(found) }
         }
      }
      return nil
   }

   /// Adds a game (the existing entry if it's there), named after its folder or `name`, in a bottle
   @discardableResult
   func add(_ url: URL, name: String? = nil, bottle: UUID? = nil) -> Game {
      if var existing = games.first(where: { $0.path == url.path }) {
         if let name, existing.name != name || existing.bottle != bottle {
            existing.name = name
            existing.bottle = bottle
            update(existing)
         }
         return existing
      }
      let folder = url.deletingLastPathComponent().lastPathComponent
      let exe = url.deletingPathExtension().lastPathComponent
      // Games' folders usually carry the nicer name ("DOOM - The Dark Ages" over "DOOMTheDarkAges"); not a launcher's
      // Binaries folder
      let generic = folder.isEmpty || ["bin", "win64", "win32", "binaries"].contains(folder.lowercased())
         || folder.hasPrefix("x64")
      var game = Game(path: url.path, name: name ?? (generic ? exe : folder))
      game.bottle = bottle
      // A new entry gets the game's profile, if one matches (entries already there only when asked)
      if let profile = Profiles.match(url) {
         game.settings = game.settings.applying(profile)
         game.profile = profile.id
      }
      games.append(game)
      return game
   }

   func remove(_ game: Game) { games.removeAll { $0.id == game.id } }

   func update(_ game: Game) {
      if let i = games.firstIndex(where: { $0.id == game.id }) { games[i] = game }
   }
}

// MARK: - Running crispy.sh

@MainActor
final class Runner: ObservableObject {
   /// Bumped whenever the log changes; LogView appends what's new
   @Published private(set) var logRevision = 0
   @Published var runningGame: UUID?
   @Published var busyAction: String?
   /// The current (or last) run's log file
   @Published private(set) var logFile: URL?
   /// The last game run warned that macOS may refuse Wine's signature, or Wine was killed (exit 137)
   @Published private(set) var signingWarning = false
   /// What crispy.sh prints when SIP is on or the amfi boot-arg is missing
   static let signingMarker = "native arm64 Wine needs SIP off + amfi boot-arg"
   /// The mode crispy.sh named for the current (or last) run: full, noent (runs with SIP on), profile; nil before
   @Published private(set) var wineMode: String?
   /// The last game run was refused: a 32-bit program in noent mode
   @Published private(set) var refused32Bit = false
   static let refused32BitMarker = "is a 32-bit Windows program, and noent mode"
   /// The end of the output seen so far, for messages cut in two by the pipe
   private var scanTail = ""
   /// The log shown, the last maxLogLines lines or so. Bumping logGeneration means it was replaced or cut at the
   /// front, so views reload it instead of appending.
   private(set) var logText = NSMutableString()
   private(set) var logGeneration = 0
   private var logLines = 0
   private var process: RunProcess?
   /// The prefix and wineserver of the current (or last) run (stopSession ends its session)
   private(set) var runPrefix = Paths.prefix
   private var runWineserver = Paths.wineserver
   /// Told when a run starts (true) and when it has finished (false)
   var onRunningChange: (@MainActor (Bool) -> Void)?
   private var pending = ""
   private var flushScheduled = false
   static let maxLogLines = 5_000
   /// Log files kept in Paths.logs
   private static let maxLogFiles = 100

   var isBusy: Bool { process != nil }
   var log: String { logText as String }

   private func baseEnvironment() -> [String: String] {
      var env = ProcessInfo.processInfo.environment
      // Apps started from Finder get a minimal PATH; the script wants brew, codesign and xcrun
      env["PATH"] = "/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
      return env
   }

   /// Replaces the log
   func resetLog(_ text: String) {
      pending = ""
      logText = NSMutableString(string: text)
      logLines = text.utf8.reduce(0) { $1 == 0x0A ? $0 + 1 : $0 }
      logGeneration += 1
      logRevision += 1
   }

   /// Adds output; it's shown at the next flush, ten times a second while Crispy is in front and once a second
   /// behind a game
   func append(_ text: String) {
      pending += text
      let seen = scanTail + text
      scanTail = String(seen.suffix(200))
      if !signingWarning && seen.contains(Self.signingMarker) { signingWarning = true }
      if !refused32Bit && seen.contains(Self.refused32BitMarker) { refused32Bit = true }
      if let named = seen.firstMatch(of: #/==> mode: (full|noent|profile) \(/#), wineMode != String(named.1) {
         wineMode = String(named.1)
      }
      guard !flushScheduled else { return }
      flushScheduled = true
      let delay = NSApp?.isActive ?? true ? 0.1 : 1.0
      DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
         MainActor.assumeIsolated { self?.flushLog() }
      }
   }

   /// Shows pending output now, keeping about maxLogLines lines (cut 1,000 at a time)
   func flushLog() {
      flushScheduled = false
      guard !pending.isEmpty else { return }
      logText.append(pending)
      logLines += pending.utf8.reduce(0) { $1 == 0x0A ? $0 + 1 : $0 }
      pending = ""
      if logLines > Self.maxLogLines + 1_000 {
         var cut = 0, drop = logLines - Self.maxLogLines
         while drop > 0 {
            let r = logText.range(of: "\n", range: NSRange(location: cut, length: logText.length - cut))
            if r.location == NSNotFound { break }
            cut = r.location + 1
            drop -= 1
         }
         logText.deleteCharacters(in: NSRange(location: 0, length: cut))
         logLines = Self.maxLogLines
         logGeneration += 1
      }
      logRevision += 1
   }

   /// A new file in Paths.logs for this run, the oldest removed beyond maxLogFiles
   private func newLogFile(_ name: String) -> (URL, FileHandle)? {
      let fm = FileManager.default
      try? fm.createDirectory(at: Paths.logs, withIntermediateDirectories: true)
      let stamp = DateFormatter()
      stamp.dateFormat = "yyyyMMdd-HHmmss"
      let safe = name.map { "/:\\".contains($0) ? "-" : $0 }
      var url = Paths.logs.appendingPathComponent("\(String(safe))-\(stamp.string(from: Date())).log")
      var n = 2
      while fm.fileExists(atPath: url.path) {
         url = Paths.logs.appendingPathComponent("\(String(safe))-\(stamp.string(from: Date()))-\(n).log")
         n += 1
      }
      guard fm.createFile(atPath: url.path, contents: nil), let handle = try? FileHandle(forWritingTo: url) else {
         return nil
      }
      let dateKey = URLResourceKey.contentModificationDateKey
      if let files = try? fm.contentsOfDirectory(at: Paths.logs, includingPropertiesForKeys: [dateKey])
            .filter({ $0.pathExtension == "log" }), files.count > Self.maxLogFiles {
         let dated = files.map {
            ($0, (try? $0.resourceValues(forKeys: [dateKey]))?.contentModificationDate ?? .distantPast)
         }
         for (old, _) in dated.sorted(by: { $0.1 < $1.1 }).prefix(files.count - Self.maxLogFiles) {
            try? fm.removeItem(at: old)
         }
      }
      return (url, handle)
   }

   /// What a run is waiting for before it's finished: the end of its output and its exit
   private final class RunState {
      var ended = false
      var status: Int32?
      var finished = false
   }

   /// Runs crispy.sh with the arguments, streaming its output into the log and a log file. The run is finished
   /// once the script has exited and its output has ended (or 2 s after the exit, when a program it started, such as
   /// the wineserver, keeps the output open), so its last lines come before the exit line. A game brings its settings
   /// (Auto's graphics mode decided here); `environment` (a bottle's WINEPREFIX) comes before them, so a game's extra
   /// environment still wins. `continueLog` appends to the log shown instead of replacing it (an install's steps).
   func run(_ arguments: [String], title: String, game: Game? = nil, environment: [String: String] = [:],
            continueLog: Bool = false, onExit: (@MainActor (Int32) -> Void)? = nil) {
      guard process == nil else { return }
      guard FileManager.default.isExecutableFile(atPath: Paths.script.path) ||
            FileManager.default.fileExists(atPath: Paths.script.path) else {
         resetLog("crispy.sh not found at \(Paths.script.path)\n")
         onExit?(-1)
         return
      }
      if let game, !game.exists {
         resetLog("\(game.path) no longer exists; remove it from the library or put it back\n")
         onExit?(-1)
         return
      }
      var env = baseEnvironment()
      var directory: URL?
      env.merge(environment) { _, new in new }
      var graphicsNote = ""
      if let game {
         // The entry's name in the Mac menu bar, app menu and Force Quit (Wine's winemac.drv); the entry's own
         // environment, merged below, can still set another
         env["WINEMAC_APP_NAME"] = game.name
         var mode: GraphicsAPI? = game.settings.graphics
         if mode == .auto {
            let detection = PEImports.detect(game.url)
            mode = detection?.mode
            graphicsNote = "Graphics: \(PEImports.describe(.auto, detection))\n"
         } else {
            graphicsNote = "Graphics: \(PEImports.describe(game.settings.graphics, nil))\n"
         }
         env.merge(game.settings.environment(mode: mode)) { _, new in new }
         directory = game.url.deletingLastPathComponent()
         // A shortcut's working folder: the wrapper starts the program there instead of in its own folder
         if let dir = game.workingDir, FileManager.default.fileExists(atPath: dir) {
            env["KK_WORKDIR"] = dir
            directory = URL(fileURLWithPath: dir)
         }
      }
      runPrefix = env["WINEPREFIX"].map { URL(fileURLWithPath: $0) } ?? Paths.prefix
      let server = env["CRISPY_ROOT"].map { URL(fileURLWithPath: $0).appendingPathComponent("install/bin/wineserver") }
      runWineserver = server.flatMap { FileManager.default.isExecutableFile(atPath: $0.path) ? $0 : nil } ?? Paths.wineserver
      let pipe = Pipe()
      let reader = pipe.fileHandleForReading
      let state = RunState()
      let file = newLogFile(game?.name ?? title)
      let fileQueue = DispatchQueue(label: "crispy.log-file")
      let header = "▶︎ \(title)\n" + graphicsNote
      fileQueue.async { file?.1.write(Data(header.utf8)) }

      func finish() {
         guard !state.finished, let status = state.status else { return }
         state.finished = true
         reader.readabilityHandler = nil
         // noent's loader needs nothing SIP refuses: a kill there has another cause
         if status == 137 && wineMode != "noent" { signingWarning = true }
         let line = "\n— \(title) finished (exit \(status))\n"
         append(line)
         flushLog()
         fileQueue.async { file?.1.write(Data(line.utf8)); try? file?.1.close() }
         process = nil
         runningGame = nil
         busyAction = nil
         onExit?(status)
         onRunningChange?(false)
      }
      reader.readabilityHandler = { [weak self] handle in
         let data = handle.availableData
         guard !data.isEmpty else {
            // End of the output: everything holding the pipe closed it
            handle.readabilityHandler = nil
            DispatchQueue.main.async { MainActor.assumeIsolated { state.ended = true; finish() } }
            return
         }
         fileQueue.async { file?.1.write(data) }
         let text = String(data: data, encoding: .utf8) ?? String(data: data, encoding: .isoLatin1) ?? ""
         DispatchQueue.main.async { MainActor.assumeIsolated { self?.append(text) } }
      }
      // Started through the run group helper (Processes.swift), so Stop finds every process of this run
      let onExitStatus: @Sendable (Int32) -> Void = { status in
         MainActor.assumeIsolated {
            state.status = status
            if state.ended { finish() }
         }
         DispatchQueue.main.asyncAfter(deadline: .now() + 2) { MainActor.assumeIsolated { finish() } }
      }
      if continueLog { append("\n" + header) } else { resetLog(header) }
      logFile = file?.0
      scanTail = ""
      if arguments.first == "run" { signingWarning = false; refused32Bit = false; wineMode = nil }
      do {
         process = try RunProcess.spawn(["/bin/bash", Paths.script.path] + arguments, environment: env,
                                        directory: directory, output: pipe.fileHandleForWriting, onExit: onExitStatus)
         try? pipe.fileHandleForWriting.close()
         runningGame = game?.id
         busyAction = game == nil ? title : nil
         onRunningChange?(true)
      } catch {
         try? pipe.fileHandleForWriting.close()
         append("could not start: \(error.localizedDescription)\n")
      }
   }

   /// Stops this run's programs only (the program and everything it started, wherever Wine re-parented it), not
   /// the bottle's Wine session or other programs in it; off the main thread
   func stop() {
      guard let running = process else { return }
      append("\n— stopping…\n")
      Task.detached {
         let ended = ProcessScan.stopRun(group: running.group, root: running.pid)
         await MainActor.run { [weak self] in
            self?.append("— stopped \(ended) process\(ended == 1 ? "" : "es")\n")
         }
         // The script exits once Wine does; make sure it's gone
         for _ in 0 ..< 25 where running.isRunning { try? await Task.sleep(nanoseconds: 200_000_000) }
         if running.isRunning { running.terminate() }
      }
   }

   /// Ends everything running in the run's prefix (every Wine program in it and its wineserver), off the main thread
   func stopSession() {
      let env = baseEnvironment().merging(["WINEPREFIX": runPrefix.path]) { _, new in new }
      let running = process, wineserver = runWineserver
      append("\n— stopping…\n")
      Task.detached {
         let kill = Process()
         kill.executableURL = wineserver
         kill.arguments = ["-k"]
         kill.environment = env
         try? kill.run()
         kill.waitUntilExit()
         // The script exits once Wine does; make sure it's gone
         try? await Task.sleep(nanoseconds: 3_000_000_000)
         if running?.isRunning == true { running?.terminate() }
      }
   }

   /// Ends a prefix's Wine session now (or, `now` false, waits for its last program to exit) and waits for its
   /// wineserver to exit, which writes the registry files out
   nonisolated static func endSession(_ prefix: URL, now: Bool = true) {
      let env = ProcessInfo.processInfo.environment.merging(["WINEPREFIX": prefix.path]) { _, new in new }
      for args in now ? [["-k"], ["-w"]] : [["-w"]] {
         let server = Process()
         server.executableURL = Paths.wineserver
         server.arguments = args
         server.environment = env
         try? server.run()
         server.waitUntilExit()
      }
   }
}

// MARK: - Games running at once

/// One Runner per game, so games run at the same time (in one bottle or several), each with its own Play/Stop and
/// live log. Setup, installs and dependencies keep their own Runner.
@MainActor
final class GameRuns: ObservableObject {
   @Published private(set) var running: Set<UUID> = []
   private var runners: [UUID: Runner] = [:]
   /// Told when a game starts or has finished: the game, the prefix it runs in, started
   var onChange: (@MainActor (UUID, URL, Bool) -> Void)?

   func runner(for id: UUID) -> Runner {
      if let runner = runners[id] { return runner }
      let runner = Runner()
      runner.onRunningChange = { [weak self, weak runner] started in
         guard let self, let runner else { return }
         if started { self.running.insert(id) } else { self.running.remove(id) }
         self.onChange?(id, runner.runPrefix, started)
      }
      runners[id] = runner
      return runner
   }

   func isRunning(_ id: UUID) -> Bool { running.contains(id) }
   var anyRunning: Bool { !running.isEmpty }

   /// The running games whose prefix is this one
   func running(in prefix: URL) -> [UUID] {
      running.filter { id in runners[id].map { WinePrefix.same($0.runPrefix, prefix) } ?? false }.sorted { $0.uuidString < $1.uuidString }
   }
}

// MARK: - Global settings (crispy.conf)

enum WrapperConfig {
   /// A key's value as the script reads it (the last line for it wins)
   static func value(_ key: String) -> String? {
      guard let text = try? String(contentsOf: Paths.config, encoding: .utf8) else { return nil }
      let line = text.split(whereSeparator: \.isNewline).last { $0.hasPrefix("\(key)=") }
      return line.map { String($0.dropFirst(key.count + 1)) }
   }

   static var hudOn: Bool { value("hud") == "1" }
   static var msyncOn: Bool { value("msync") == "1" }
}

// MARK: - Game Mode

/// crispy.conf's gamemode: what runs apply when they start
enum GameModePreference: String, CaseIterable, Identifiable {
   case system, on, off
   var id: String { rawValue }
   var label: String {
      switch self {
      case .system: return "System"
      case .on: return "On"
      case .off: return "Off"
      }
   }
}

enum GameMode {
   /// If a game run was killed (a crash of the game, Crispy or the script) while it had Game Mode changed, puts back
   /// the policy it recorded; Crispy does this at launch. Nothing happens while that run is still going.
   @discardableResult
   static func recover() -> String { script(["gamemode", "recover"]) }

   private static func script(_ arguments: [String]) -> String {
      let task = Process()
      task.executableURL = URL(fileURLWithPath: "/bin/bash")
      task.arguments = [Paths.script.path] + arguments
      var env = ProcessInfo.processInfo.environment
      env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
      task.environment = env
      let pipe = Pipe()
      task.standardOutput = pipe
      task.standardError = pipe
      guard (try? task.run()) != nil else { return "" }
      let output = String(data: pipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
      task.waitUntilExit()
      return output
   }

   /// The saved preference, and what macOS does now
   static func status() -> (preference: GameModePreference, text: String) {
      let task = Process()
      task.executableURL = URL(fileURLWithPath: "/bin/bash")
      task.arguments = [Paths.script.path, "gamemode", "status"]
      var env = ProcessInfo.processInfo.environment
      env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
      task.environment = env
      let pipe = Pipe()
      task.standardOutput = pipe
      task.standardError = pipe
      guard (try? task.run()) != nil else { return (.system, "not available") }
      let output = String(data: pipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
      task.waitUntilExit()
      var preference = GameModePreference.system
      if let line = output.split(separator: "\n").first(where: { $0.hasPrefix("preference: ") }) {
         preference = GameModePreference(rawValue: String(line.dropFirst("preference: ".count))) ?? .system
      }
      let state: String
      if output.contains("forced always on") { state = "forced on" }
      else if output.contains("forced always off") { state = "forced off" }
      else if output.contains("automatic") { state = output.contains("Game mode is on") ? "automatic (on)" : "automatic" }
      else { state = "not available (needs Xcode)" }
      return (preference, state)
   }

   /// The policy part of the status, for checking it came back
   static var policy: String { status().text }
}

// MARK: - Look

enum Theme {
   static let accent = Color(red: 0.98, green: 0.45, blue: 0.20)
   static let accent2 = Color(red: 0.95, green: 0.25, blue: 0.45)
   static let gradient = LinearGradient(colors: [accent, accent2], startPoint: .topLeading, endPoint: .bottomTrailing)
   static let background = LinearGradient(
      colors: [Color(red: 0.09, green: 0.08, blue: 0.11), Color(red: 0.14, green: 0.10, blue: 0.13)],
      startPoint: .top, endPoint: .bottom)
}

struct GameIcon: View {
   let image: NSImage?
   var size: CGFloat

   var body: some View {
      Group {
         if let image {
            Image(nsImage: image).resizable().interpolation(.high).aspectRatio(contentMode: .fit)
         } else {
            ZStack {
               RoundedRectangle(cornerRadius: size * 0.22).fill(Theme.gradient)
               Image(systemName: "gamecontroller.fill").font(.system(size: size * 0.45)).foregroundStyle(.white)
            }
         }
      }
      .frame(width: size, height: size)
   }
}

struct Card<Content: View>: View {
   let title: String
   let symbol: String
   @ViewBuilder var content: Content

   var body: some View {
      VStack(alignment: .leading, spacing: 10) {
         Label(title, systemImage: symbol).font(.headline).foregroundStyle(.secondary)
         content
      }
      .padding(16)
      .frame(maxWidth: .infinity, alignment: .topLeading)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
   }
}

// MARK: - Views

enum SidebarItem: Hashable {
   case game(UUID)
   case bottles
   case install
   case components
   case setup
}

struct ContentView: View {
   @StateObject private var library = Library()
   @StateObject private var runner = Runner()
   @StateObject private var bottles = BottleStore()
   @StateObject private var installer = InstallJob()
   @StateObject private var deps = DependencyJob()
   @StateObject private var runs = GameRuns()
   @StateObject private var launchers = ShortcutLaunchers()
   @StateObject private var wineTools = WineTools()
   @State private var selection: SidebarItem? = .setup
   /// Quit All asked for from the Wine menu, confirmed on the Bottles page
   @State private var quitRequest: BottlesView.QuitTarget?
   /// The bottle the install page installs into
   @State private var installTarget: UUID?
   @State private var dropTargeted = false
   /// The game shown last time, shown again at launch
   @AppStorage("lastSelection") private var lastSelection = ""

   var body: some View {
      NavigationSplitView {
         List(selection: $selection) {
            Section("Library") {
               ForEach(library.games) { game in
                  HStack(spacing: 10) {
                     GameIcon(image: library.icon(for: game), size: 30)
                     VStack(alignment: .leading, spacing: 1) {
                        Text(game.name).lineLimit(1)
                        if runs.isRunning(game.id) {
                           Text("Running").font(.caption).foregroundStyle(Theme.accent)
                        } else if !game.exists {
                           Label("Missing", systemImage: "exclamationmark.triangle.fill")
                              .font(.caption).foregroundStyle(.yellow).lineLimit(1)
                        } else if game.bottle != nil {
                           Label(bottles.name(game.bottle), systemImage: "shippingbox")
                              .font(.caption).foregroundStyle(.secondary).lineLimit(1)
                        }
                     }
                  }
                  .tag(SidebarItem.game(game.id))
                  .contextMenu {
                     Button("Show in Finder") { NSWorkspace.shared.activateFileViewerSelecting([game.url]) }
                     Button("Open Bottle's C: Drive") {
                        NSWorkspace.shared.open(bottles.prefix(game.bottle).appendingPathComponent("drive_c"))
                     }
                     Divider()
                     Button("Remove from Library", role: .destructive) { library.remove(game) }
                  }
               }
               if library.games.isEmpty {
                  Text("Add a game, or install software into a bottle").font(.caption).foregroundStyle(.tertiary)
               }
            }
            Section("Manage") {
               Label("Bottles", systemImage: "shippingbox").tag(SidebarItem.bottles)
               Label("Install Software", systemImage: "square.and.arrow.down").tag(SidebarItem.install)
               Label("Components", systemImage: "cpu").tag(SidebarItem.components)
               Label("Setup & Tools", systemImage: "wrench.and.screwdriver").tag(SidebarItem.setup)
            }
         }
         .navigationSplitViewColumnWidth(min: 220, ideal: 250)
         .safeAreaInset(edge: .bottom) {
            HStack(spacing: 8) {
               Button { addGame() } label: {
                  Label("Add Game…", systemImage: "plus.circle.fill").frame(maxWidth: .infinity)
               }
               .buttonStyle(.borderedProminent).tint(Theme.accent)
               Button { selection = .install } label: { Image(systemName: "square.and.arrow.down") }
                  .help("Install software into a bottle")
            }
            .controlSize(.large).padding(12)
         }
      } detail: {
         ZStack {
            Theme.background.ignoresSafeArea()
            switch selection {
            case .game(let id):
               if let game = library.games.first(where: { $0.id == id }) {
                  // A new view per game: its settings state is made from the game it shows, so switching games
                  // never carries one game's settings over to the next
                  GameView(game: game, library: library, runs: runs, bottles: bottles, deps: deps)
                     .id(game.id)
               }
            case .bottles:
               BottlesView(bottles: bottles, library: library, runner: runner, runs: runs, deps: deps,
                           launchers: launchers, quitRequest: $quitRequest) { id in
                  installTarget = id
                  selection = .install
               }
            case .install:
               InstallView(job: installer, bottles: bottles, library: library, runner: runner, launchers: launchers,
                           target: $installTarget, selection: $selection)
            case .components:
               ComponentsView(runner: runner, runs: runs)
            default:
               SetupView(runner: runner, library: library, bottles: bottles, launchers: launchers)
            }
         }
      }
      .onDrop(of: [.fileURL], isTargeted: $dropTargeted) { providers in
         for provider in providers {
            _ = provider.loadObject(ofClass: URL.self) { url, _ in
               guard let url, url.pathExtension.lowercased() == "exe" else { return }
               Task { @MainActor in selection = .game(library.add(url).id) }
            }
         }
         return true
      }
      .preferredColorScheme(.dark)
      .frame(minWidth: 980, minHeight: 640)
      .focusedSceneValue(\.wineMenu, WineMenuContext(tools: wineTools, bottles: bottles, library: library,
                                                     selection: selection) { id in
         selection = .bottles
         quitRequest = .bottle(id)
      })
      .alert(wineTools.failure?.title ?? "",
             isPresented: Binding(get: { wineTools.failure != nil }, set: { if !$0 { wineTools.failure = nil } })) {
         Button("OK", role: .cancel) { wineTools.failure = nil }
      } message: {
         Text(wineTools.failure?.message ?? "")
      }
      .onAppear {
         bottles.adoptPrefixes(library)
         // Bottles already running Wine (the Wine menu's Quit All)
         bottles.refreshRunning()
         // Games started and ended: watch the bottle's Start Menu and Desktops while something runs in it, read
         // them once more when the last program there ends
         runs.onChange = { _, prefix, started in
            if let bottle = bottles.id(for: prefix) {
               if started {
                  launchers.watch(bottle, library: library, bottles: bottles)
               } else {
                  launchers.scan(bottle, library: library, bottles: bottles)
                  if runs.running(in: prefix).isEmpty {
                     launchers.unwatch(bottle)
                     // A bottle that was running at launch gets its own Desktop once its session has ended
                     Task.detached(priority: .utility) {
                        try? await Task.sleep(nanoseconds: 6_000_000_000)
                        ShellFolders.makeLocal(prefix)
                     }
                  }
               }
            }
            bottles.refreshRunning()
         }
         // Bottles' Desktops become folders of their own (not the Mac's Desktop), then their shortcuts are read: the
         // first time, every bottle's existing shortcuts become launchers
         let prefixes = bottles.choices.map { bottles.prefix($0.id) }
         Task.detached(priority: .utility) {
            for prefix in prefixes { ShellFolders.makeLocal(prefix) }
            await MainActor.run { _ = launchers.scanAll(library: library, bottles: bottles) }
         }
         // CRISPY_SHOW=bottles|install|components|setup|<game name> opens a page at launch (screenshots, tests)
         if let show = ProcessInfo.processInfo.environment["CRISPY_SHOW"] {
            switch show {
            case "bottles": selection = .bottles
            case "install": selection = .install
            case "components": selection = .components
            case "setup": selection = .setup
            default: selection = library.games.first { $0.name == show }.map { .game($0.id) } ?? .setup
            }
         } else if let id = UUID(uuidString: lastSelection), library.games.contains(where: { $0.id == id }) {
            selection = .game(id)
         }
         // A game that crashed (or Crispy, last time) may have left Game Mode changed: put it back
         Task.detached(priority: .utility) {
            let note = GameMode.recover()
            if !note.isEmpty { await MainActor.run { runner.resetLog(note) } }
         }
      }
      .onChange(of: selection) { _, new in
         guard ProcessInfo.processInfo.environment["CRISPY_SHOW"] == nil else { return }
         if case .game(let id) = new { lastSelection = id.uuidString } else { lastSelection = "" }
      }
   }

   private func addGame() {
      let panel = NSOpenPanel()
      panel.title = "Choose a game's .exe"
      panel.allowedContentTypes = [UTType(filenameExtension: "exe") ?? .item]
      panel.allowsMultipleSelection = false
      panel.directoryURL = Paths.home.appendingPathComponent("Games")
      if panel.runModal() == .OK, let url = panel.url {
         // A game inside a bottle's C: drive runs in that bottle
         let bottle = bottles.bottles.first { url.path.hasPrefix($0.path + "/") }?.id
         selection = .game(library.add(url, bottle: bottle).id)
      }
   }
}

struct GameView: View {
   let game: Game
   @ObservedObject var library: Library
   /// This game's own runner: games run side by side, each with its Play/Stop and log
   @ObservedObject var runner: Runner
   @ObservedObject var bottles: BottleStore
   @ObservedObject var deps: DependencyJob
   @State private var settings: GameSettings
   @State private var bottle: UUID?
   @State private var advanced = false
   @State private var depsTarget: DepsTarget?
   /// Why the game can't join the Wine session running in its bottle (asked before quitting the bottle)
   @State private var conflict: String?
   @State private var checking = false
   private let runs: GameRuns

   init(game: Game, library: Library, runs: GameRuns, bottles: BottleStore, deps: DependencyJob) {
      self.game = game
      self.library = library
      self.runner = runs.runner(for: game.id)
      self.runs = runs
      self.bottles = bottles
      self.deps = deps
      _settings = State(initialValue: game.settings)
      _bottle = State(initialValue: game.bottle)
   }

   private var running: Bool { runner.runningGame == game.id }

   /// What Auto (or the game's choice) does, as the page says it
   private var graphicsText: String {
      if settings.graphics != .auto { return PEImports.describe(settings.graphics, nil) }
      guard let detection = library.detection(for: game) else { return "Auto: reading the game's imports…" }
      return PEImports.describe(.auto, detection)
   }

   var body: some View {
      // The page itself doesn't scroll: the header stays, the settings scroll only if the window is too short for
      // them, and the log scrolls inside its own panel
      VStack(alignment: .leading, spacing: 18) {
         SigningBanner(runner: runner)
         header
         HStack(alignment: .top, spacing: 18) {
            ScrollView {
               VStack(spacing: 14) {
                  ProfileCard(game: game, settings: $settings, library: library) { ids in
                     depsTarget = DepsTarget(bottle: bottle, only: ids)
                  }
                  settingsCard
                  advancedCard
               }
            }
            .scrollIndicators(.automatic)
            .frame(width: 350)
            logCard
               .frame(maxWidth: .infinity, maxHeight: .infinity)
         }
         .frame(maxHeight: .infinity)
      }
      .padding(26)
      .onChange(of: settings) { _, new in save(settings: new, bottle: bottle) }
      .sheet(item: $depsTarget) { target in
         DependenciesSheet(target: target, job: deps, bottles: bottles, library: library, runner: runner)
      }
      .alert("\(game.name) can't start in \(bottles.name(bottle)) now",
             isPresented: Binding(get: { conflict != nil }, set: { if !$0 { conflict = nil } })) {
         Button("Quit \(bottles.name(bottle))'s Programs and Play", role: .destructive) {
            conflict = nil
            quitBottleAndPlay()
         }
         Button("Cancel", role: .cancel) { conflict = nil }
      } message: {
         Text(conflict ?? "")
      }
      .onChange(of: bottle) { _, new in
         // The picker replaces a WINEPREFIX line in the extra environment
         if settings.extraValue("WINEPREFIX") != nil { settings.extraEnv = settings.extraEnv(removing: "WINEPREFIX") }
         save(settings: settings, bottle: new)
      }
   }

   private func save(settings: GameSettings, bottle: UUID?) {
      var updated = library.games.first { $0.id == game.id } ?? game
      updated.settings = settings
      updated.bottle = bottle
      library.update(updated)
   }

   private func chip(_ text: String, _ symbol: String, _ color: Color = .secondary) -> some View {
      Label(text, systemImage: symbol)
         .font(.caption.weight(.medium)).foregroundStyle(color).lineLimit(1)
         .padding(.horizontal, 8).padding(.vertical, 4)
         .background(.white.opacity(0.07), in: Capsule())
   }

   private var header: some View {
      HStack(spacing: 22) {
         GameIcon(image: library.icon(for: game), size: 112)
            .shadow(color: Theme.accent.opacity(0.35), radius: 24, y: 8)
         VStack(alignment: .leading, spacing: 7) {
            Text(game.name).font(.system(size: 30, weight: .bold, design: .rounded))
            HStack(spacing: 6) {
               chip(bottles.name(bottle), "shippingbox")
               chip(graphicsText, "cpu", Theme.accent)
               if let id = game.profile {
                  chip("Profile: \(Profiles.named(id)?.name ?? id)", "doc.text")
               }
            }
            Text(game.path).font(.caption).foregroundStyle(.tertiary).lineLimit(1).truncationMode(.middle)
            if let last = game.lastPlayed {
               Text("Last played \(last.formatted(date: .abbreviated, time: .shortened))")
                  .font(.caption).foregroundStyle(.tertiary)
            }
         }
         Spacer()
         if running {
            Button { runner.stop() } label: {
               Label("Stop", systemImage: "stop.fill").frame(width: 120)
            }
            .buttonStyle(.borderedProminent).tint(.red).controlSize(.extraLarge)
         } else {
            VStack(spacing: 6) {
               Button { play() } label: {
                  Label("Play", systemImage: "play.fill").frame(width: 120)
               }
               .buttonStyle(.borderedProminent).tint(Theme.accent).controlSize(.extraLarge)
               .disabled(runner.isBusy || checking || !game.exists)
               if !game.exists {
                  Label(game.shortcut != nil ? "Missing: uninstalled?" : "File not found",
                        systemImage: "exclamationmark.triangle.fill")
                     .font(.caption).foregroundStyle(.yellow)
               }
            }
         }
      }
      .padding(22)
      .background(
         RoundedRectangle(cornerRadius: 20)
            .fill(LinearGradient(colors: [Theme.accent.opacity(0.18), Theme.accent2.opacity(0.10)],
                                 startPoint: .topLeading, endPoint: .bottomTrailing)))
      .overlay(RoundedRectangle(cornerRadius: 20).strokeBorder(.white.opacity(0.08)))
   }

   /// A labelled segmented picker, the simple settings' style
   private func segmented<T: Hashable & Identifiable & RawRepresentable>(
      _ title: String, _ value: Binding<T>, _ cases: [T], help: String
   ) -> some View where T.RawValue == String {
      VStack(alignment: .leading, spacing: 5) {
         Text(title).font(.caption).foregroundStyle(.secondary)
         Picker(title, selection: value) { ForEach(cases) { Text($0.rawValue).tag($0) } }
            .labelsHidden().pickerStyle(.segmented)
      }
      .help(help)
   }

   private var settingsCard: some View {
      Card(title: "Settings", symbol: "slider.horizontal.3") {
         if running {
            Label("Changes apply at the next launch", systemImage: "clock.arrow.circlepath")
               .font(.caption).foregroundStyle(Theme.accent)
         }
         VStack(alignment: .leading, spacing: 5) {
            Text("Bottle").font(.caption).foregroundStyle(.secondary)
            Picker("Bottle", selection: $bottle) {
               ForEach(bottles.choices, id: \.id) { Text($0.name).tag($0.id) }
            }
            .labelsHidden()
         }
         .help("The Wine prefix the game runs in. Default is crispy.sh's prefix")
         if let prefix = settings.extraValue("WINEPREFIX"),
            !WinePrefix.same(URL(fileURLWithPath: prefix), bottles.prefix(bottle)) {
            Label("The extra environment's WINEPREFIX (\(prefix)) overrides the bottle",
                  systemImage: "exclamationmark.triangle.fill")
               .font(.caption).foregroundStyle(.yellow)
         }
         segmented("Graphics API", $settings.graphics, GraphicsAPI.allCases,
                   help: "Auto reads the game's imports: D3D12 through vkd3d-proton (Vulkan stays available, so a "
                   + "game with both renderers can still pick Vulkan), D3D11/D3D10/D3D9 through DXVK, Vulkan straight "
                   + "to Crispier. A game's launcher stub is decided by the game executables next to it; launchers "
                   + "and apps with a web-view window (WebView2, CEF, Electron) run Plain: Wine's built-in D3D")
         Text(graphicsText).font(.caption).foregroundStyle(Theme.accent)
         segmented("Upscaling (FSR 3.1)", $settings.fsr, GameSettings.FSRChoice.allCases,
                   help: "KK_AMD_FSR: MetalFX (crispier-ffx, with frame generation) or the game's own AMD FidelityFX DLL. "
                   + "Default uses the choice in Setup & Tools (MetalFX unless changed). DLSS goes through MetalFX "
                   + "whenever the game offers it")
         segmented("HDR", $settings.hdr, GameSettings.Choice.allCases,
                   help: "DXVK_HDR: offers the game's HDR option in D3D12 and DXVK modes (shown as EDR). Default: on")
         segmented("Retina", $settings.retina, GameSettings.Choice.allCases,
                   help: "Full resolution: the game gets the display's pixels (3456x2234 on a 16\" MacBook Pro). Off: "
                   + "it gets points (1728x1117) and macOS scales it up, so a windowed game opens twice as large. "
                   + "Default uses the bottle's Retina switch. Applies when no other program of the bottle is running")
         segmented("Metal HUD", $settings.hud, GameSettings.HUDMode.allCases,
                   help: "Frame rate and frame times. Default uses the switch in Setup & Tools. For a launcher "
                   + "(Plain mode) it shows in the games it starts, not in the launcher")
         segmented("Game Mode", $settings.gameMode, GameSettings.GameModeChoice.allCases,
                   help: "macOS Game Mode while this game runs; the previous state comes back when it closes. "
                   + "Default uses the choice in Setup & Tools.")
      }
   }

   private var advancedCard: some View {
      Card(title: "Advanced", symbol: "gearshape.2") {
         DisclosureGroup(isExpanded: $advanced) {
            VStack(alignment: .leading, spacing: 10) {
               Toggle("DLSS identity (DXGI reports NVIDIA)", isOn: $settings.dlssIdentity)
                  .help("KK_D3D12_DLSS, D3D12 and DXVK modes: DXGI reports an NVIDIA GeForce RTX 4070 so the game "
                        + "offers DLSS (MetalFX through crispier-ngx) and takes its NVIDIA render paths; off reports Apple")
               Toggle("Identical output (no output-changing optimizations)", isOn: $settings.exact)
                  .help("KK_EXACT")
               segmented("GPU-built indirect draws", $settings.icbDraws, GameSettings.Choice.allCases,
                         help: "KK_ICB_DRAWS: counted indirect draws built on the GPU in one pass instead of one Metal "
                         + "draw per possible draw. Default: on for DOOM: The Dark Ages, off for other games")
               Toggle("Pace frame generation (driver)", isOn: $settings.pacePresents)
                  .help("KK_PACE_PRESENTS: spaces generated and real frames evenly (experimental)")
               Toggle("FSR pacing thread", isOn: $settings.ffxPacing)
                  .help("KK_FFX_PACING: crispier-ffx's own presenter thread")
               Toggle("64-bit atomics (emulated)", isOn: $settings.atomic64)
                  .help("KK_ATOMIC64_EMULATION: exposes shaderBufferInt64Atomics, emulated with locks, for games whose "
                        + "ray tracing needs it (DOOM: The Dark Ages). Off by default: they can still time the GPU out")
               segmented("msync", $settings.msync, GameSettings.Choice.allCases,
                         help: "WINEMSYNC for this game. Default uses the msync switch in Setup & Tools")
               Toggle("Verbose log", isOn: $settings.verboseLog)
                  .help("Wine errors and the game's debug output in the log")
               Divider().opacity(0.3)
               Text("Arguments (e.g. -vulkan)").font(.caption).foregroundStyle(.secondary)
               TextField("", text: $settings.arguments)
                  .textFieldStyle(.roundedBorder)
                  .font(.system(.body, design: .monospaced))
               Text("Extra environment (one NAME=value per line)").font(.caption).foregroundStyle(.secondary)
               TextEditor(text: $settings.extraEnv)
                  .font(.system(.caption, design: .monospaced))
                  .frame(height: 90)
                  .scrollContentBackground(.hidden)
                  .background(.black.opacity(0.25), in: RoundedRectangle(cornerRadius: 8))
            }
            .padding(.top, 8)
         } label: {
            Text(advancedSummary).font(.caption).foregroundStyle(.secondary)
         }
         if settings.setsMsync {
            Label("This game sets msync, which applies to the whole Wine session: while it runs, programs with the "
                  + "other mode are refused. The msync switch in Setup & Tools sets it for every game.",
                  systemImage: "exclamationmark.triangle.fill")
               .font(.caption).foregroundStyle(.yellow)
         }
      }
   }

   /// What's changed from the defaults, so a collapsed Advanced section still says it
   private var advancedSummary: String {
      let d = GameSettings()
      var changed: [String] = []
      if settings.dlssIdentity != d.dlssIdentity { changed.append("Apple identity") }
      if settings.exact { changed.append("identical output") }
      if settings.icbDraws != .preference { changed.append("GPU-built draws \(settings.icbDraws.rawValue.lowercased())") }
      if settings.pacePresents || settings.ffxPacing { changed.append("pacing") }
      if settings.atomic64 { changed.append("64-bit atomics") }
      if settings.msync != .preference { changed.append("msync \(settings.msync.rawValue.lowercased())") }
      if settings.verboseLog { changed.append("verbose log") }
      if !settings.arguments.isEmpty { changed.append("arguments") }
      let lines = settings.extraEnv.split(whereSeparator: \.isNewline)
         .filter { !$0.trimmingCharacters(in: .whitespaces).hasPrefix("#") && $0.contains("=") }.count
      if lines > 0 { changed.append("\(lines) environment line\(lines == 1 ? "" : "s")") }
      return changed.isEmpty ? "Driver switches, msync, log, arguments, environment" : changed.joined(separator: ", ")
   }

   private var logCard: some View {
      Card(title: running ? "Live log" : "Log", symbol: "text.alignleft") {
         HStack {
            Text(runner.logFile?.lastPathComponent ?? "").font(.caption).foregroundStyle(.tertiary).lineLimit(1)
            Spacer()
            OpenLogsButton()
         }
         LogView(runner: runner)
            .background(.black.opacity(0.35), in: RoundedRectangle(cornerRadius: 10))
            .frame(maxHeight: .infinity)
      }
      .frame(maxHeight: .infinity, alignment: .top)
   }

   /// The prefix and environment the game runs with (its extra environment can name another WINEPREFIX or Wine)
   private func runEnvironment(_ game: Game) -> (prefix: URL, env: [String: String]) {
      let env = bottles.environment(game.bottle).merging(game.settings.environment(mode: nil)) { _, new in new }
      let prefix = env["WINEPREFIX"].map { URL(fileURLWithPath: ($0 as NSString).expandingTildeInPath) }
         ?? bottles.prefix(game.bottle)
      return (prefix, env)
   }

   /// Plays, unless the bottle runs a Wine session the game can't join (other msync mode, other Wine): then asks
   /// whether to quit the bottle's programs first
   private func play() {
      let (prefix, env) = runEnvironment(library.games.first { $0.id == game.id } ?? game)
      let name = bottles.name(bottle)
      // A wineserver lingers a few seconds after its last program: a conflict with no program of Crispy's running
      // there is waited out first, as the wrapper does
      let lingering = runs.running(in: prefix).isEmpty
      checking = true
      Task.detached {
         var found = WineSession.conflict(prefix: prefix, env: env, bottleName: name)
         if found != nil && lingering {
            for _ in 0 ..< 12 where found != nil {
               try? await Task.sleep(nanoseconds: 500_000_000)
               found = WineSession.conflict(prefix: prefix, env: env, bottleName: name)
            }
         }
         let conflictFound = found
         await MainActor.run {
            checking = false
            if let conflictFound { conflict = conflictFound } else { launch() }
         }
      }
   }

   private func launch() {
      var updated = library.games.first { $0.id == game.id } ?? game
      updated.lastPlayed = Date()
      library.update(updated)
      runner.run(["run", game.path] + updated.settings.argumentList, title: game.name, game: updated,
                 environment: bottles.environment(updated.bottle)) { [runner] status in
         // The wrapper refuses a run that can't join the bottle's session (when Crispy couldn't tell before)
         if status == 1, let line = runner.log.split(separator: "\n").last(where: {
            $0.contains("a Wine session is all msync or none") || $0.contains("must use the same Wine")
         }) {
            conflict = line.replacingOccurrences(of: "error: ", with: "")
         }
      }
   }

   private func quitBottleAndPlay() {
      let (prefix, _) = runEnvironment(library.games.first { $0.id == game.id } ?? game)
      checking = true
      runner.resetLog("— quitting every program in \(bottles.name(bottle))…\n")
      Task.detached {
         let ended = WineSession.quitAll(prefix)
         await MainActor.run {
            checking = false
            bottles.refreshRunning()
            if ended { launch() } else { runner.append("— \(prefix.path) still has Wine running\n") }
         }
      }
   }
}

/// The log as an NSTextView that only appends what's new (a SwiftUI Text laid the whole log out again at every
/// flush); it follows the end unless scrolled up
struct LogView: NSViewRepresentable {
   @ObservedObject var runner: Runner
   /// Shows the placeholder instead (Setup's output while a game runs)
   var hidden = false

   final class Coordinator {
      var generation = -1
      var length = 0
      var placeholder = false
   }

   func makeCoordinator() -> Coordinator { Coordinator() }

   func makeNSView(context: Context) -> NSScrollView {
      let scroll = NSTextView.scrollableTextView()
      scroll.drawsBackground = false
      scroll.autohidesScrollers = true
      if let text = scroll.documentView as? NSTextView {
         text.isEditable = false
         text.isSelectable = true
         text.drawsBackground = false
         text.isRichText = false
         text.textContainerInset = NSSize(width: 6, height: 8)
         text.layoutManager?.allowsNonContiguousLayout = true
      }
      return scroll
   }

   func updateNSView(_ scroll: NSScrollView, context: Context) {
      guard let view = scroll.documentView as? NSTextView, let storage = view.textStorage else { return }
      let c = context.coordinator
      let font = NSFont.monospacedSystemFont(ofSize: 11, weight: .regular)
      let source: NSString = hidden ? "" : runner.logText
      if source.length == 0 {
         if !c.placeholder {
            let dim: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: NSColor.tertiaryLabelColor]
            storage.setAttributedString(NSAttributedString(string: "Output appears here when something runs.",
                                                           attributes: dim))
            c.placeholder = true
         }
         c.generation = -1
         c.length = 0
         return
      }
      let attributes: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: NSColor.labelColor]
      let clip = scroll.contentView
      let atEnd = clip.bounds.maxY >= view.frame.height - 24
      if c.placeholder || c.generation != runner.logGeneration || source.length < c.length {
         storage.setAttributedString(NSAttributedString(string: source as String, attributes: attributes))
      } else if source.length > c.length {
         storage.append(NSAttributedString(string: source.substring(from: c.length), attributes: attributes))
      }
      c.placeholder = false
      c.generation = runner.logGeneration
      c.length = source.length
      if atEnd { view.scrollToEndOfDocument(nil) }
   }
}

/// The line that says how Wine ran last: with SIP on (64-bit programs only) or in full
struct ModeLine: View {
   @ObservedObject var runner: Runner

   var body: some View {
      if let mode = runner.wineMode {
         Label(mode == "noent" ? "Wine ran in the SIP-on mode: 64-bit programs only" : "Wine ran in \(mode) mode: 32-bit and 64-bit programs",
               systemImage: mode == "noent" ? "lock.shield" : "checkmark.shield")
            .font(.caption)
            .foregroundStyle(.secondary)
      }
   }
}

/// Shown when crispy.sh refused a 32-bit program, warned about SIP/AMFI, or Wine was killed (macOS doesn't accept
/// the ad-hoc signed loader)
struct SigningBanner: View {
   @ObservedObject var runner: Runner

   var body: some View {
      if runner.refused32Bit {
         Label("This is a 32-bit program. With SIP on, Crispy runs 64-bit programs only: 32-bit ones need SIP off and the "
               + "amfi_get_out_of_my_way=1 boot-arg.", systemImage: "exclamationmark.triangle.fill")
            .font(.callout)
            .foregroundStyle(.yellow)
            .padding(12)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(.yellow.opacity(0.12), in: RoundedRectangle(cornerRadius: 12))
      } else if runner.signingWarning {
         Label("Native arm64 Wine needs SIP off and the amfi_get_out_of_my_way=1 boot-arg until it is signed by a paid "
               + "developer team. If Wine was killed (exit 137), this is likely why: see the log and Requirements in docs/modes.md.",
               systemImage: "exclamationmark.octagon.fill")
            .font(.callout)
            .foregroundStyle(.yellow)
            .padding(12)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(.yellow.opacity(0.12), in: RoundedRectangle(cornerRadius: 12))
      }
   }
}

/// Opens the folder with every run's log file
struct OpenLogsButton: View {
   var body: some View {
      Button {
         try? FileManager.default.createDirectory(at: Paths.logs, withIntermediateDirectories: true)
         NSWorkspace.shared.open(Paths.logs)
      } label: {
         Label("Open logs", systemImage: "folder")
      }
      .controlSize(.small)
      .help("Every run's output is kept in \(Paths.logs.path)")
   }
}

struct SetupView: View {
   @ObservedObject var runner: Runner
   @ObservedObject var library: Library
   @ObservedObject var bottles: BottleStore
   @ObservedObject var launchers: ShortcutLaunchers
   @AppStorage(ShortcutLaunchers.settingKey) private var shortcutLaunchers = true
   @State private var hudOn = WrapperConfig.hudOn
   @State private var msyncOn = WrapperConfig.msyncOn
   @State private var fsrAmd = WrapperConfig.value("fsr") == "amd"
   @State private var gameModePreference = GameModePreference.system
   @State private var gameModeStatus = "checking…"

   var body: some View {
      VStack(alignment: .leading, spacing: 18) {
            SigningBanner(runner: runner)
            HStack(spacing: 16) {
               Image(nsImage: NSApp.applicationIconImage).resizable().frame(width: 84, height: 84)
               VStack(alignment: .leading, spacing: 4) {
                  Text("Crispy").font(.system(size: 30, weight: .bold, design: .rounded))
                  Text("Native arm64 Wine · FEX · Crispier (ray tracing, MetalFX FSR/DLSS)")
                     .foregroundStyle(.secondary)
                  ModeLine(runner: runner)
               }
            }
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 230), spacing: 14)], spacing: 14) {
               action("Install", "square.and.arrow.down",
                      "Copy FEX and the MetalFX DLLs into Wine and sign the loader", ["install"])
               action("Set up prefix", "folder.badge.gearshape",
                      "Create or update the Wine prefix: emulators, DLL overrides, DLSS runtime", ["prefix"])
               action("System check", "checkmark.shield",
                      "What macOS grants this Wine (x18, TSO, 4K pages, low memory) and how it's signed", ["check"])
               hudTile
               gameModeTile
               msyncTile
               fsrTile
               shortcutsTile
            }
            Card(title: runner.busyAction.map { "Running: \($0)" } ?? "Output", symbol: "terminal") {
               HStack {
                  Spacer()
                  OpenLogsButton()
               }
               LogView(runner: runner)
                  .background(.black.opacity(0.35), in: RoundedRectangle(cornerRadius: 10))
                  .frame(minHeight: 120, maxHeight: .infinity)
            }
            .frame(maxHeight: .infinity, alignment: .top)
      }
      .padding(26)
   }

   private func action(_ title: String, _ symbol: String, _ detail: String, _ args: [String]) -> some View {
      Button {
         runner.run(args, title: title)
      } label: {
         VStack(alignment: .leading, spacing: 8) {
            Image(systemName: symbol).font(.title2).foregroundStyle(Theme.gradient)
            Text(title).font(.headline)
            Text(detail).font(.caption).foregroundStyle(.secondary).multilineTextAlignment(.leading)
            Spacer(minLength: 0)
         }
         .padding(16)
         .frame(maxWidth: .infinity, minHeight: 120, alignment: .topLeading)
         .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
         .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
         .contentShape(RoundedRectangle(cornerRadius: 14))
      }
      .buttonStyle(.plain)
      .disabled(runner.isBusy)
      .opacity(runner.isBusy ? 0.5 : 1)
   }

   private var gameModeTile: some View {
      VStack(alignment: .leading, spacing: 8) {
         Image(systemName: "gamecontroller.fill").font(.title2).foregroundStyle(Theme.gradient)
         Text("Game Mode while playing").font(.headline)
         Picker("", selection: Binding(get: { gameModePreference }, set: { choice in
            gameModePreference = choice
            // Only the preference is saved; games apply it when they start
            runner.run(["gamemode", choice.rawValue], title: "Game Mode preference: \(choice.label)") { _ in
               refreshGameMode()
            }
         })) {
            ForEach(GameModePreference.allCases) { Text($0.label).tag($0) }
         }
         .labelsHidden()
         .pickerStyle(.segmented)
         .disabled(runner.isBusy)
         Text("Applied when a game starts, the previous state restored when it closes. Now: \(gameModeStatus)")
            .font(.caption).foregroundStyle(.secondary)
      }
      .padding(16)
      .frame(maxWidth: .infinity, minHeight: 120, alignment: .topLeading)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
      .onAppear { refreshGameMode() }
   }

   /// Reads the preference and macOS's state in the background
   private func refreshGameMode() {
      Task.detached {
         let status = GameMode.status()
         await MainActor.run {
            gameModePreference = status.preference
            gameModeStatus = status.text
         }
      }
   }

   private var fsrTile: some View {
      VStack(alignment: .leading, spacing: 8) {
         Image(systemName: "sparkles.rectangle.stack").font(.title2).foregroundStyle(Theme.gradient)
         Text("FSR 3.1").font(.headline)
         Picker("", selection: Binding(get: { fsrAmd }, set: { amd in
            fsrAmd = amd
            runner.run(["fsr", amd ? "amd" : "metalfx"], title: "FSR 3.1: \(amd ? "AMD" : "MetalFX")")
         })) {
            Text("MetalFX").tag(false)
            Text("AMD").tag(true)
         }
         .labelsHidden()
         .pickerStyle(.segmented)
         .disabled(runner.isBusy)
         Text("For games set to Default: MetalFX (crispier-ffx, with frame generation) or the game's own AMD FidelityFX")
            .font(.caption).foregroundStyle(.secondary)
      }
      .padding(16)
      .frame(maxWidth: .infinity, minHeight: 120, alignment: .topLeading)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
   }

   private var msyncTile: some View {
      VStack(alignment: .leading, spacing: 8) {
         Image(systemName: "arrow.triangle.2.circlepath").font(.title2).foregroundStyle(Theme.gradient)
         Toggle(isOn: $msyncOn) { Text("msync").font(.headline) }
            .toggleStyle(.switch)
            .onChange(of: msyncOn) { _, on in
               runner.run(["msync", on ? "on" : "off"], title: "msync \(on ? "on" : "off")")
            }
            .disabled(runner.isBusy)
         Text("Wine's waits and events in the process instead of through wineserver. Off until tested per game; "
              + "applies from the next Wine session (quit running games first)")
            .font(.caption).foregroundStyle(.secondary)
      }
      .padding(16)
      .frame(maxWidth: .infinity, minHeight: 120, alignment: .topLeading)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
   }

   private var shortcutsTile: some View {
      VStack(alignment: .leading, spacing: 8) {
         Image(systemName: "arrow.up.forward.app").font(.title2).foregroundStyle(Theme.gradient)
         Toggle(isOn: $shortcutLaunchers) { Text("Add shortcuts as launchers").font(.headline) }
            .toggleStyle(.switch)
            .onChange(of: shortcutLaunchers) { _, on in
               guard on else { return }
               let added = launchers.scanAll(library: library, bottles: bottles)
               if !added.isEmpty {
                  runner.resetLog("Added from bottles' shortcuts: \(added.map(\.name).joined(separator: ", "))\n")
               }
            }
         Text("Shortcuts that Windows programs put in a bottle's Start Menu or Desktop become library entries; "
              + "nothing is put on the Mac's Desktop")
            .font(.caption).foregroundStyle(.secondary)
      }
      .padding(16)
      .frame(maxWidth: .infinity, minHeight: 120, alignment: .topLeading)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
   }

   private var hudTile: some View {
      VStack(alignment: .leading, spacing: 8) {
         Image(systemName: "gauge.with.dots.needle.67percent").font(.title2).foregroundStyle(Theme.gradient)
         Toggle(isOn: $hudOn) { Text("Metal HUD").font(.headline) }
            .toggleStyle(.switch)
            .onChange(of: hudOn) { _, on in
               runner.run(["hud", on ? "on" : "off"], title: "Metal HUD \(on ? "on" : "off")")
            }
            .disabled(runner.isBusy)
         Text("Frame rate and frame times in every game; games can override it")
            .font(.caption).foregroundStyle(.secondary)
      }
      .padding(16)
      .frame(maxWidth: .infinity, minHeight: 120, alignment: .topLeading)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
   }
}

struct CrispyApp: App {
   var body: some Scene {
      WindowGroup("Crispy") {
         RootView()
      }
      .windowStyle(.hiddenTitleBar)
      .windowToolbarStyle(.unified)
      .defaultSize(width: 1240, height: 800)
      .commands { WineCommands() }
   }
}

// MARK: - Self test

/// `Crispy --selftest [exe...]`: the app's code paths without the window, for automated checks. Icons from the given
/// executables, the library on disk, runs through crispy.sh (x86_64, 32-bit and arm64 test programs, per-game
/// settings reaching the Windows environment, a missing file refused) and stopping a running program. Runs only
/// against a scratch CRISPY_ROOT/WINEPREFIX (CRISPY_SELFTEST_LIVE=1 allows ~/Library/Crispy) with no Wine program running
/// in the prefix, and puts the wrapper's fsr, msync and d3d12 back as it found them.
@MainActor
enum SelfTest {
   static var failures = 0

   static func check(_ ok: Bool, _ what: String) {
      print("\(ok ? "ok  " : "FAIL") \(what)")
      if !ok { failures += 1 }
   }

   /// Runs crispy.sh through the Runner and waits for it, like the Play button does
   static func run(_ runner: Runner, _ args: [String], game: Game? = nil, environment: [String: String] = [:],
                   timeout: TimeInterval = 180, while action: (() -> Void)? = nil) -> (status: Int32, log: String) {
      var status: Int32?
      runner.run(args, title: args.joined(separator: " "), game: game, environment: environment) { status = $0 }
      let deadline = Date().addingTimeInterval(timeout)
      var acted = false
      while status == nil && Date() < deadline {
         RunLoop.main.run(until: Date().addingTimeInterval(0.2))
         if !acted, let action, Date() > deadline.addingTimeInterval(-timeout + 8) {
            acted = true
            action()
         }
      }
      RunLoop.main.run(until: Date().addingTimeInterval(0.3))
      return (status ?? -999, runner.log)
   }

   /// Whether a wineserver runs for the selftest's prefix
   static func prefixRunning() -> Bool { WinePrefix.isRunning(Paths.prefix) }

   /// The wrapper settings the selftest changes, saved next to crispy.conf while it runs
   static let configKeys = ["fsr", "msync", "d3d12"]
   static var configRecord: URL { Paths.wineRoot.appendingPathComponent("crispy-selftest-config") }

   /// Records fsr, msync and d3d12 as they are ("key" alone for one that isn't set)
   static func saveConfig() {
      let lines = configKeys.map { key in WrapperConfig.value(key).map { "\(key)=\($0)" } ?? key }
      try? (lines.joined(separator: "\n") + "\n").write(to: configRecord, atomically: true, encoding: .utf8)
   }

   /// Puts the recorded values back exactly (a key that wasn't set is removed again) and drops the record. Also run
   /// at the start, for a selftest that was killed before it could.
   static func restoreConfig() {
      guard let record = try? String(contentsOf: configRecord, encoding: .utf8) else { return }
      let text = (try? String(contentsOf: Paths.config, encoding: .utf8)) ?? ""
      var lines = text.split(whereSeparator: \.isNewline).map(String.init)
      for entry in record.split(whereSeparator: \.isNewline) {
         let key = String(entry.prefix { $0 != "=" })
         guard configKeys.contains(key) else { continue }
         let saved = entry.contains("=") ? String(entry) : nil
         if let first = lines.firstIndex(where: { $0.hasPrefix("\(key)=") }) {
            lines = lines.enumerated().compactMap { i, line in
               !line.hasPrefix("\(key)=") ? line : i == first ? saved : nil
            }
         } else if let saved {
            lines.append(saved)
         }
      }
      let restored = lines.isEmpty ? "" : lines.joined(separator: "\n") + "\n"
      if (try? restored.write(to: Paths.config, atomically: true, encoding: .utf8)) != nil {
         try? FileManager.default.removeItem(at: configRecord)
      }
   }

   /// Ends the prefix's Wine session (the wineserver lingers a few seconds after the last program) and waits for it
   static func endSession() { Runner.endSession(Paths.prefix) }

   /// Game Mode on while a game runs and back afterwards; a crashed run's change undone at Crispy's launch
   static func gameModeChecks(_ runner: Runner, _ hello: URL) {
      let before = GameMode.policy
      var gameModeGame = Game(path: hello.path, name: "game mode")
      gameModeGame.settings.gameMode = .on
      let gm = run(runner, ["run", hello.path], game: gameModeGame)
      let after = GameMode.policy
      check(gm.log.contains("Game Mode on while it runs") &&
            before.hasPrefix(after.hasPrefix("automatic") ? "automatic" : after),
            "Game Mode on while a game runs, then back to how it was (\(before) -> \(after))")
      // A run that died with Game Mode changed (record left, process gone) is undone at Crispy's launch
      let restoreFile = Paths.wineRoot.appendingPathComponent("gamemode-restore")
      let original = GameMode.policy
      let force = Process()
      force.executableURL = URL(fileURLWithPath: "/usr/bin/xcrun")
      force.arguments = ["gamepolicyctl", "game-mode", "set", original.hasPrefix("forced on") ? "off" : "on"]
      force.standardOutput = FileHandle.nullDevice
      try? force.run()
      force.waitUntilExit()
      let recordedPolicy = original.hasPrefix("forced on") ? "on" : original.hasPrefix("forced off") ? "off" : "auto"
      try? "\(recordedPolicy) 999999\n".write(to: restoreFile, atomically: true, encoding: .utf8)
      let leftPolicy = GameMode.policy
      let recovered = GameMode.recover()
      let restored = GameMode.policy
      check(leftPolicy != original && recovered.contains("restored") && restored.hasPrefix(original.hasPrefix("automatic")
            ? "automatic" : original) && !FileManager.default.fileExists(atPath: restoreFile.path),
            "Game Mode left changed by a crashed run is restored at launch (\(leftPolicy) -> \(restored))")
   }

   static func main(_ exes: [String]) -> Int32 {
      // The selftest ends its prefix's Wine session (wineserver -k) and changes crispy.conf: not against the live
      // install unless asked for (CRISPY_SELFTEST_LIVE=1), and never while a Wine program runs in the prefix
      let live = Paths.home.appendingPathComponent("Library/Crispy").resolvingSymlinksInPath().path
      let root = Paths.wineRoot.resolvingSymlinksInPath().path, prefix = Paths.prefix.resolvingSymlinksInPath().path
      if ProcessInfo.processInfo.environment["CRISPY_SELFTEST_LIVE"] != "1" && (root == live || prefix.hasPrefix(live + "/")) {
         print("FAIL refusing to test the live install \(live): set CRISPY_ROOT and WINEPREFIX to a scratch root " +
               "(or CRISPY_SELFTEST_LIVE=1)")
         return 2
      }
      let idle = Date().addingTimeInterval(6)  // a wineserver lingers a few seconds after its last program
      while prefixRunning() && Date() < idle { Thread.sleep(forTimeInterval: 0.5) }
      if prefixRunning() {
         print("FAIL Wine is running in \(Paths.prefix.path), and the selftest would end it: quit it first")
         return 2
      }
      restoreConfig()
      saveConfig()
      defer { restoreConfig() }

      // CRISPY_SELFTEST_ONLY=deps,profiles,components runs only those sections
      if let only = ProcessInfo.processInfo.environment["CRISPY_SELFTEST_ONLY"]?.split(separator: ",").map(String.init) {
         let runner = Runner()
         if only.contains("deps") { dependencyChecks(runner) }
         if only.contains("profiles") { profileChecks(); d3d12DefaultsChecks(runner) }
         if only.contains("components") { componentChecks() }
         if only.contains("groups") { groupChecks() }
         if only.contains("shortcuts") { shortcutChecks() }
         if only.contains("plain") { plainChecks() }
         if only.contains("winemenu") { wineMenuChecks() }
         if only.contains("multi") { multiChecks() }
         if only.contains("quit") { quitChecks(runner) }
         if only.contains("bottles") { bottleChecks(runner) }
         print(failures == 0 ? "PASS" : "FAIL: \(failures) failures")
         return failures == 0 ? 0 : 1
      }

      // Icons
      for path in exes {
         let image = ExeIcon.image(for: URL(fileURLWithPath: path))
         let sizes = image?.representations.map { "\($0.pixelsWide)" }.joined(separator: ",") ?? "none"
         check(image != nil, "icon of \(URL(fileURLWithPath: path).lastPathComponent): sizes \(sizes)")
      }
      check(ExeIcon.image(for: Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe")) == nil,
            "an exe without icon resources gives none (the placeholder is shown)")
      check(ExeIcon.icoData(from: Data("not a PE file".utf8)) == nil, "non-PE data gives no icon")
      check(ExeIcon.icoData(from: Data([0x4D, 0x5A] + [UInt8](repeating: 0xFF, count: 64))) == nil,
            "truncated PE gives no icon")

      // Metal HUD on a launcher entry goes to its games (KK_HUD_EXE), not to the launcher
      var hudSettings = GameSettings()
      hudSettings.hud = .on
      let plainEnv = hudSettings.environment(mode: .plain), d3d12Env = hudSettings.environment(mode: .d3d12)
      check(plainEnv["KK_HUD_EXE"] == "games" && plainEnv["MTL_HUD_ENABLED"] == "0"
            && d3d12Env["MTL_HUD_ENABLED"] == "1" && d3d12Env["KK_HUD_EXE"] == nil,
            "HUD on: a launcher's games get it (KK_HUD_EXE), a game gets MTL_HUD_ENABLED")

      // Retina per game: On/Off set KK_RETINA over the bottle's choice, Default leaves the bottle's
      var retinaSettings = GameSettings()
      check(retinaSettings.environment(mode: .d3d12)["KK_RETINA"] == nil, "Retina Default: the bottle's switch")
      retinaSettings.retina = .off
      let retinaEnv = ["KK_RETINA": "1"].merging(retinaSettings.environment(mode: .d3d12)) { _, new in new }
      check(retinaEnv["KK_RETINA"] == "0", "Retina Off for a game overrides its bottle's switch")

      // Library: add, save, load, remove
      let library = Library()
      let hello = Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe")
      let added = library.add(hello)
      check(library.add(hello).id == added.id, "adding the same exe twice keeps one entry")
      var changed = added
      changed.settings.exact = true
      library.update(changed)
      let reloaded = Library()
      check(reloaded.games.first { $0.id == added.id }?.settings.exact == true, "library saved and loaded")
      library.remove(added)
      check(Library().games.allSatisfy { $0.id != added.id }, "game removed")

      // Runs
      let runner = Runner()
      for (exe, expect) in [("hello-x86_64.exe", "hello from 64-bit"), ("hello-i686.exe", "hello from 32-bit"),
                            ("hello-aarch64.exe", "hello from 64-bit")] {
         let game = Game(path: Paths.wineRoot.appendingPathComponent("tests/\(exe)").path, name: exe)
         let result = run(runner, ["run", game.path], game: game)
         if exe == "hello-i686.exe" && runner.wineMode == "noent" {
            // The SIP-on mode has no 32-bit programs: it must say so
            check(result.status != 0 && result.log.contains(Runner.refused32BitMarker),
                  "\(exe) is refused, with the reason, in the SIP-on mode (exit \(result.status))")
            continue
         }
         check(result.status == 0 && result.log.contains(expect), "\(exe) runs (exit \(result.status))")
      }
      var settingsGame = Game(path: hello.path, name: "settings")
      settingsGame.settings.exact = true
      settingsGame.settings.extraEnv = "CRISPY_TEST=works"
      let env = run(runner, ["run", "cmd", "/c", "echo", "exact=%KK_EXACT% extra=%CRISPY_TEST%"], game: settingsGame)
      check(env.log.contains("exact=1 extra=works"), "per-game settings reach the Windows environment")
      // Game Mode is system-wide: CRISPY_SELFTEST_GAMEMODE=0 leaves it alone while something else is being measured
      if ProcessInfo.processInfo.environment["CRISPY_SELFTEST_GAMEMODE"] == "0" {
         print("skip Game Mode checks (CRISPY_SELFTEST_GAMEMODE=0)")
      } else {
         gameModeChecks(runner, hello)
      }
      let sparse = try? JSONDecoder().decode(GameSettings.self, from: Data(#"{"gameMode": true, "unknown": 1}"#.utf8))
      check(sparse == GameSettings(), "missing, unknown and unreadable settings take their defaults")
      var atomics = GameSettings()
      check(atomics.environment["KK_ATOMIC64_EMULATION"] == "0", "64-bit atomics are off by default (stable)")
      atomics.atomic64 = true
      check(atomics.environment["KK_ATOMIC64_EMULATION"] == "1", "the 64-bit atomics switch reaches the driver")
      var icb = GameSettings()
      check(icb.environment["KK_ICB_DRAWS"] == nil, "GPU-built draws are left to the wrapper by default")
      icb.icbDraws = .on
      check(icb.environment["KK_ICB_DRAWS"] == "1", "the GPU-built draws switch reaches the driver")
      var fsr = GameSettings()
      check(fsr.environment["KK_AMD_FSR"] == nil,
            "FSR is left to the wrapper's setting by default (nothing exported)")
      fsr.fsr = .amd
      check(fsr.environment["KK_AMD_FSR"] == "1", "FSR AMD reaches the wrapper")
      fsr.fsr = .metalfx
      check(fsr.environment["KK_AMD_FSR"] == "0", "FSR MetalFX reaches the wrapper")
      var args = GameSettings()
      check(args.argumentList.isEmpty, "no arguments by default")
      args.arguments = #"-vulkan  "-path=C:\My Games" 'x y' -a"#
      check(args.argumentList == ["-vulkan", "-path=C:\\My Games", "x y", "-a"], "arguments split like a shell (\(args.argumentList))")
      var argSettings = GameSettings()
      argSettings.arguments = #"/c echo "arg one" two"#
      let echoed = run(runner, ["run", "cmd"] + argSettings.argumentList, game: settingsGame)
      check(echoed.log.contains("arg one") && echoed.log.contains("two"), "arguments reach the program (cmd echoes them quoted)")
      var graphics = GameSettings()
      check(graphics.graphics == .auto && graphics.environment["KK_D3D12"] == nil,
            "graphics are Auto by default (nothing exported until a mode is decided)")
      graphics.graphics = .d3d12
      check(graphics.environment["KK_D3D12"] == "1" && graphics.environment["KK_DXVK_MODE"] == "0" &&
            graphics.environment["KK_D3D12_DLSS"] == "1", "D3D12 with the DLSS identity (the default) reaches the wrapper")
      graphics.dlssIdentity = false
      check(graphics.environment["KK_D3D12_DLSS"] == "0", "the DLSS identity switched off reports Apple")
      graphics.graphics = .dxvk
      check(graphics.environment["KK_D3D12"] == "0" && graphics.environment["KK_DXVK_MODE"] == "1", "DXVK reaches the wrapper")
      graphics.graphics = .vulkan
      check(graphics.environment["KK_D3D12"] == "0" && graphics.environment["KK_DXVK_MODE"] == "0" &&
            graphics.environment["KK_D3D12_DLSS"] == nil, "Vulkan reaches the wrapper, without the DXGI identity")
      var saved = GameSettings()
      saved.fsr = .metalfx
      saved.graphics = .d3d12
      saved.hdr = .off
      let savedData = (try? JSONEncoder().encode(saved)) ?? Data()
      check((try? JSONDecoder().decode(GameSettings.self, from: savedData)) == saved, "the choices survive saving")
      autoChecks(runner)
      // Auto with nothing detected defers to the wrapper: its saved `d3d12 on <exe>` applies, a game set to Vulkan
      // overrides it. The exe sits alone in a folder (next to the test programs Auto would find Vulkan in one).
      let plainDir = Paths.wineRoot.appendingPathComponent("crispy-selftest-plain")
      try? FileManager.default.createDirectory(at: plainDir, withIntermediateDirectories: true)
      let plain = plainDir.appendingPathComponent("plain.exe")
      try? FileManager.default.removeItem(at: plain)
      try? FileManager.default.copyItem(at: hello, to: plain)
      check(PEImports.detect(plain) == nil, "Auto finds no graphics API in a program without one")
      let helloGame = Game(path: plain.path, name: "defaults")
      _ = run(runner, ["d3d12", "on", plain.lastPathComponent], timeout: 10)
      let viaList = run(runner, ["run", plain.path], game: helloGame, timeout: 120)
      var forcedOff = helloGame
      forcedOff.settings.graphics = .vulkan
      let offRun = run(runner, ["run", plain.path], game: forcedOff, timeout: 120)
      _ = run(runner, ["d3d12", "off", plain.lastPathComponent], timeout: 10)
      check(viaList.status == 0 && viaList.log.contains("D3D12 through vkd3d-proton") &&
            offRun.status == 0 && !offRun.log.contains("D3D12 through vkd3d-proton"),
            "`d3d12 on <exe>` applies to an Auto launch that found nothing, and a game set to Vulkan overrides it")
      _ = run(runner, ["fsr", "amd"], timeout: 10)
      let fsrGlobal = WrapperConfig.value("fsr")
      let viaFsr = run(runner, ["run", plain.path], game: helloGame, timeout: 120)
      _ = run(runner, ["fsr", "metalfx"], timeout: 10)
      check(fsrGlobal == "amd" && viaFsr.log.contains("the game's own AMD FidelityFX"),
            "`fsr amd` (Setup's FSR tile) applies to a Default launch")
      // msync: the Setup switch saves it; a session is all msync or none, and a run with the other mode is refused
      // with a message 
      _ = run(runner, ["msync", "on"], timeout: 10)
      let msyncSaved = WrapperConfig.msyncOn
      _ = run(runner, ["msync", "off"], timeout: 10)
      check(msyncSaved && !WrapperConfig.msyncOn, "the msync switch is saved for the wrapper")
      check(GameSettings().setsMsync == false, "no WINEMSYNC in a new game's environment")
      var msyncChoice = GameSettings()
      msyncChoice.msync = .on
      check(msyncChoice.setsMsync && msyncChoice.environment["WINEMSYNC"] == "1", "the per-game msync choice reaches the run")
      let sessionRunner = Runner()
      var msyncGame = Game(path: hello.path, name: "msync session")
      msyncGame.settings.extraEnv = "WINEMSYNC=1"
      check(msyncGame.settings.setsMsync, "a per-game WINEMSYNC is noticed (warning shown)")
      endSession()
      var sessionStatus: Int32?
      sessionRunner.run(["run", "cmd", "/c", "ping -n 40 127.0.0.1 >nul"], title: "msync session", game: msyncGame) {
         sessionStatus = $0
      }
      RunLoop.main.run(until: Date().addingTimeInterval(8))
      var other = Game(path: hello.path, name: "no msync")
      other.settings.extraEnv = "WINEMSYNC=0"
      let refusedMsync = run(runner, ["run", hello.path], game: other, timeout: 60)
      check(sessionStatus == nil && refusedMsync.status == 1 &&
            refusedMsync.log.contains("a Wine session is all msync or none"),
            "a run with the other msync mode is refused with a message (exit \(refusedMsync.status))")
      sessionRunner.stop()
      let sessionDeadline = Date().addingTimeInterval(40)
      while sessionStatus == nil && Date() < sessionDeadline { RunLoop.main.run(until: Date().addingTimeInterval(0.2)) }
      RunLoop.main.run(until: Date().addingTimeInterval(2))  // the wineserver exits after -k
      check(sessionStatus != nil, "the msync session stops")
      let missing = Game(path: "/nonexistent/game.exe", name: "missing")
      let refused = run(runner, ["run", missing.path], game: missing, timeout: 5)
      check(refused.status == -1 && refused.log.contains("no longer exists"), "a missing exe is refused")

      bottleChecks(runner)
      groupChecks()
      shortcutChecks()
      plainChecks()
      wineMenuChecks()
      multiChecks()
      quitChecks(runner)
      dependencyChecks(runner)
      profileChecks()
      d3d12DefaultsChecks(runner)
      componentChecks()

      // The log: a program's last line comes before the exit line, and every run is kept in a file
      let tail = run(runner, ["run", "cmd", "/c", "echo LAST-LINE & exit /b 3"], game: settingsGame, timeout: 60)
      let lastLine = tail.log.range(of: "LAST-LINE"), exitLine = tail.log.range(of: "finished (exit 3)")
      check(tail.status == 3 && lastLine != nil && exitLine != nil && lastLine!.upperBound <= exitLine!.lowerBound,
            "a program's last line, then its exit status (exit \(tail.status))")
      let fileText = runner.logFile.flatMap { try? String(contentsOf: $0, encoding: .utf8) } ?? ""
      check(fileText.contains("LAST-LINE") && fileText.contains("finished (exit 3)"),
            "the run is kept in a log file (\(runner.logFile?.path ?? "none"))")
      runner.resetLog("")
      for i in 0 ..< 12_000 { runner.append("line \(i)\n") }
      runner.flushLog()
      let kept = runner.log.split(separator: "\n").count
      check(kept == Runner.maxLogLines && runner.log.hasPrefix("line 7000\n") && runner.log.hasSuffix("line 11999\n"),
            "the log keeps the last \(Runner.maxLogLines) lines (\(kept))")

      // SIP/AMFI: the wrapper's warning (or exit 137) raises the banner; the next game run that doesn't warn clears it
      runner.append("warning: \(Runner.signingMarker) until it is signed by a paid team (SIP is on)\n")
      let raised = runner.signingWarning
      _ = run(runner, ["run", hello.path], game: settingsGame, timeout: 60)
      check(raised && !runner.signingWarning, "the SIP/AMFI warning raises the banner, a clean run clears it")
      runner.append("==> mode: noe")
      runner.append("nt (auto: SIP is on); loader: x\nerror: old.exe is a 32-bit Windows program, and noent ")
      runner.append("mode runs 64-bit programs only.\n")
      let refusedOnce = runner.wineMode == "noent" && runner.refused32Bit && !runner.signingWarning
      _ = run(runner, ["run", hello.path], game: settingsGame, timeout: 60)
      check(refusedOnce && !runner.refused32Bit, "a 32-bit refusal in the SIP-on mode has its own banner, the next run clears it")

      // Stop: a program that would run for a minute ends within seconds of Stop
      let start = Date()
      let stopped = run(runner, ["run", "cmd", "/c", "ping -n 60 127.0.0.1 >nul"], game: settingsGame, timeout: 50,
                        while: { runner.stop() })
      let took = Date().timeIntervalSince(start)
      check(stopped.status != -999 && took < 40, String(format: "Stop ends a running program (%.0f s)", took))

      print(failures == 0 ? "PASS" : "FAIL: \(failures) failures")
      return failures == 0 ? 0 : 1
   }
}

@main
enum CrispyMain {
   static func main() {
      let args = CommandLine.arguments
      // The helper every run starts through (Processes.swift): runs the wrapper and exits with its status
      if args.count > 2 && args[1] == "--run-group" { exit(RunGroup.main(Array(args[2...]))) }
      // `Crispy --setup`: a release's runtime into CRISPY_ROOT without the window (RuntimeSetup.swift)
      if args.count > 1 && args[1] == "--setup" { exit(RuntimeSetup.main()) }
      // `Crispy --detect <exe...>`: what Auto decides for each executable
      if args.count > 2 && args[1] == "--detect" {
         for path in args[2...] { print("\(path): \(PEImports.describe(.auto, PEImports.detect(URL(fileURLWithPath: path))))") }
         exit(0)
      }
      if let i = args.firstIndex(of: "--selftest") {
         let exes = Array(args[(i + 1)...])
         exit(MainActor.assumeIsolated { SelfTest.main(exes) })
      }
      CrispyApp.main()
   }
}
