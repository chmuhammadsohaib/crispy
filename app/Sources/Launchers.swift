// SPDX-License-Identifier: MIT
// Shortcuts as launchers: whenever software in a bottle makes a Windows shortcut (a .lnk, or a .url naming a local
// program) in the bottle's Start Menu or Desktop, Crispy adds the program to the library (the shortcut's name, its
// arguments, working folder and icon, in that bottle, graphics Auto), instead of Wine putting a shortcut on the Mac.
// Each shortcut is taken once (removing its entry keeps it removed); a shortcut whose program isn't there yet is
// looked at again later. Bottles are read when Crispy starts, after an install, and while a program runs in them.
//
// Wine's own desktop integration stays off in Crispy's bottles: crispy.sh disables winemenubuilder (no menu
// entries or file associations on the Mac), and each bottle's Windows Desktop is a folder of its own instead of a
// link to the Mac's Desktop (ShellFolders), so a shortcut an installer puts on the desktop stays in the bottle.
import AppKit
import CoreServices
import Foundation

// MARK: - Reading a bottle's shortcuts

struct FoundShortcut {
   let file: URL
   let link: ShellLink
   let name: String
   /// The program, as a Unix path in the bottle (nil: the shortcut names none)
   let target: URL?
   let workingDir: URL?
   let icon: URL?
   /// Why it isn't added, nil if it is
   let skip: Skip?

   enum Skip: Equatable {
      /// The program isn't there (yet): looked at again later
      case missing
      /// Never a launcher (an uninstaller, a web page, part of Windows...)
      case ignored(String)
   }
}

enum ShortcutScan {
   /// The bottle's users: real folders under drive_c/users (a user folder that links to another is the same user;
   /// Wine names the user after the Mac's, CrossOver bottles keep "crossover"), Public aside
   static func users(_ prefix: URL) -> [URL] {
      let root = prefix.appendingPathComponent("drive_c/users")
      let entries = (try? FileManager.default.contentsOfDirectory(at: root, includingPropertiesForKeys: nil)) ?? []
      var seen = Set<String>(), out: [URL] = []
      for url in entries.sorted(by: { $0.lastPathComponent < $1.lastPathComponent })
      where url.lastPathComponent != "Public" && !url.lastPathComponent.hasPrefix(".") {
         let real = url.resolvingSymlinksInPath()
         var isDir: ObjCBool = false
         guard FileManager.default.fileExists(atPath: real.path, isDirectory: &isDir), isDir.boolValue,
               real.path.hasPrefix(root.resolvingSymlinksInPath().path + "/"), seen.insert(real.path).inserted else {
            continue
         }
         out.append(real)
      }
      return out
   }

   /// The folder is inside the prefix once links are followed (a Desktop still linked to the Mac's isn't)
   static func inside(_ url: URL, _ prefix: URL) -> Bool {
      url.resolvingSymlinksInPath().path.hasPrefix(prefix.resolvingSymlinksInPath().path + "/")
   }

   /// Where shortcuts are made: the Start Menu (All Users and each user's) and the Desktops (each user's and
   /// Public's), only those inside the bottle
   static func folders(_ prefix: URL) -> [URL] {
      let drive = prefix.appendingPathComponent("drive_c")
      var out = [drive.appendingPathComponent("ProgramData/Microsoft/Windows/Start Menu")]
      let users = self.users(prefix)
      out += users.map { $0.appendingPathComponent("AppData/Roaming/Microsoft/Windows/Start Menu") }
      out += users.map { $0.appendingPathComponent("Desktop") }
      out.append(drive.appendingPathComponent("users/Public/Desktop"))
      return out.filter { FileManager.default.fileExists(atPath: $0.path) && inside($0, prefix) }
   }

   /// Every .lnk and .url in those folders (Start Menu first), a few levels deep
   static func shortcutFiles(_ prefix: URL) -> [URL] {
      var out: [URL] = [], seen = Set<String>()
      for folder in folders(prefix) {
         guard let walk = FileManager.default.enumerator(at: folder.resolvingSymlinksInPath(),
                                                         includingPropertiesForKeys: [.isRegularFileKey],
                                                         options: [.skipsHiddenFiles, .skipsPackageDescendants]) else {
            continue
         }
         for case let url as URL in walk {
            if walk.level > 6 { walk.skipDescendants(); continue }
            let ext = url.pathExtension.lowercased()
            guard ext == "lnk" || ext == "url", seen.insert(url.path).inserted else { continue }
            out.append(url)
         }
      }
      return out
   }

   /// The user a shortcut belongs to (its folder under C:\users), for %USERPROFILE% and the like
   static func user(of file: URL, _ prefix: URL) -> String? {
      let users = prefix.appendingPathComponent("drive_c/users").resolvingSymlinksInPath().path + "/"
      let path = file.resolvingSymlinksInPath().path
      if path.hasPrefix(users) {
         let name = path.dropFirst(users.count).split(separator: "/").first.map(String.init)
         if let name, name != "Public" { return name }
      }
      return self.users(prefix).first?.lastPathComponent
   }

   /// Shortcut names that are never launchers
   static let ignoredNames = ["uninstall", "uninst", "repair", "readme", "read me", "manual", "website", "web site",
                              "support", "help", "release notes", "changelog", "eula", "license", "licence",
                              "documentation", "faq", "forum", "homepage"]
   /// Program names that are installers, uninstallers and their helpers
   static let ignoredPrograms = ["unins", "uninst", "uninstall", "setup", "installer", "install.exe", "repair",
                                 "vcredist", "vc_redist", "dxsetup", "dxwebsetup", "crashreport", "crashhandler",
                                 "bugreport", "dotnetfx", "ndp4"]

   static func read(_ file: URL, prefix: URL) -> FoundShortcut {
      let name = file.deletingPathExtension().lastPathComponent
      let link = ShellLinkParser.parse(file) ?? ShellLink()
      let user = user(of: file, prefix)
      func unix(_ windows: String?) -> URL? {
         guard let windows, !windows.isEmpty else { return nil }
         return WindowsPath.unixURL(windows, in: prefix, user: user)
      }
      let target = unix(link.target)
      let skip: FoundShortcut.Skip?
      let lowerName = name.lowercased()
      if target == nil {
         if let url = link.url, !url.lowercased().hasPrefix("file:") {
            skip = .ignored("a link to \(url.split(separator: ":").first.map(String.init) ?? "a web page")")
         } else {
            skip = .ignored("names no program")
         }
      } else if let target, target.pathExtension.lowercased() != "exe" {
         skip = .ignored("not a program (\(target.lastPathComponent))")
      } else if let target, target.path.hasPrefix(prefix.appendingPathComponent("drive_c/windows").resolvingSymlinksInPath().path + "/")
                  || target.path.lowercased().contains("/drive_c/windows/") {
         skip = .ignored("part of Windows")
      } else if ignoredNames.contains(where: { lowerName.contains($0) }) {
         skip = .ignored("not a launcher (\(name))")
      } else if let target, ignoredPrograms.contains(where: { target.lastPathComponent.lowercased().hasPrefix($0) }) {
         skip = .ignored("an installer or uninstaller (\(target.lastPathComponent))")
      } else if let target, !FileManager.default.fileExists(atPath: target.path) {
         skip = .missing
      } else {
         skip = nil
      }
      let icon = unix(link.iconLocation).flatMap { FileManager.default.fileExists(atPath: $0.path) ? $0 : nil }
      let workingDir = unix(link.workingDir).flatMap { url -> URL? in
         var isDir: ObjCBool = false
         return FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) && isDir.boolValue ? url : nil
      }
      return FoundShortcut(file: file, link: link, name: name, target: target, workingDir: workingDir, icon: icon,
                           skip: skip)
   }

   /// A path compared the way the library compares programs: links followed, case ignored (Windows paths are)
   static func key(_ path: String) -> String {
      URL(fileURLWithPath: path).resolvingSymlinksInPath().standardizedFileURL.path.lowercased()
   }

   /// Command-line arguments as the library keeps them (split like a shell later): quoted where they'd split
   static func arguments(_ commandLine: String) -> String { commandLine.trimmingCharacters(in: .whitespaces) }
}

// MARK: - The bottle's Windows folders

enum ShellFolders {
   /// The user folders Wine links into the Mac's home when it makes a prefix
   static let linked = ["Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos"]
   /// What Crispy makes local: the Desktop (shortcuts there would be on the Mac's Desktop). Documents, Downloads,
   /// Music, Pictures and Videos stay linked (games keep saves in Documents; installers come from Downloads).
   static let local = ["Desktop"]

   /// Replaces the bottle's links for `folders` that lead out of it (into the Mac's home) with empty folders of its
   /// own. Wine only makes those links for folders that don't exist, so this lasts. Returns what it changed
   /// ("user/Desktop"). Not while Wine runs in the bottle.
   @discardableResult
   static func makeLocal(_ prefix: URL, folders: [String] = local) -> [String] {
      guard WinePrefix.isPrefix(prefix), !WinePrefix.isRunning(prefix) else { return [] }
      let fm = FileManager.default
      var changed: [String] = []
      for user in ShortcutScan.users(prefix) {
         for folder in folders {
            let url = user.appendingPathComponent(folder)
            guard let attributes = try? fm.attributesOfItem(atPath: url.path),
                  attributes[.type] as? FileAttributeType == .typeSymbolicLink,
                  !ShortcutScan.inside(url, prefix) else { continue }
            do {
               try fm.removeItem(at: url)  // the link only
               try fm.createDirectory(at: url, withIntermediateDirectories: false)
               changed.append("\(user.lastPathComponent)/\(folder)")
            } catch {
               continue
            }
         }
      }
      return changed
   }

   /// Whether the bottle's folder still links to the Mac
   static func isLinked(_ prefix: URL, _ folder: String) -> Bool {
      ShortcutScan.users(prefix).contains { user in
         let url = user.appendingPathComponent(folder)
         return (try? FileManager.default.attributesOfItem(atPath: url.path))?[.type] as? FileAttributeType
            == .typeSymbolicLink && !ShortcutScan.inside(url, prefix)
      }
   }
}

// MARK: - Watching folders

/// FSEvents on folders (recursively): calls `onChange` (on the main queue) when a .lnk or .url in them changes
final class FolderWatcher {
   private final class Box {
      let onChange: () -> Void
      init(_ onChange: @escaping () -> Void) { self.onChange = onChange }
   }

   private var stream: FSEventStreamRef?

   init?(_ folders: [URL], latency: TimeInterval = 0.5, onChange: @escaping () -> Void) {
      let paths = folders.map { $0.resolvingSymlinksInPath().path }.filter { FileManager.default.fileExists(atPath: $0) }
      guard !paths.isEmpty else { return nil }
      let box = Unmanaged.passRetained(Box(onChange))
      var context = FSEventStreamContext(version: 0, info: box.toOpaque(), retain: nil, release: { info in
         if let info { Unmanaged<Box>.fromOpaque(info).release() }
      }, copyDescription: nil)
      let callback: FSEventStreamCallback = { _, info, count, paths, _, _ in
         guard let info else { return }
         let list = unsafeBitCast(paths, to: NSArray.self)
         let relevant = (0 ..< count).contains { i in
            guard let path = list[i] as? String else { return false }
            let lower = path.lowercased()
            return lower.hasSuffix(".lnk") || lower.hasSuffix(".url")
         }
         if relevant { Unmanaged<Box>.fromOpaque(info).takeUnretainedValue().onChange() }
      }
      let flags = UInt32(kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagUseCFTypes
         | kFSEventStreamCreateFlagNoDefer)
      guard let stream = FSEventStreamCreate(nil, callback, &context, paths as CFArray,
                                             FSEventStreamEventId(kFSEventStreamEventIdSinceNow), latency, flags) else {
         box.release()
         return nil
      }
      self.stream = stream
      FSEventStreamSetDispatchQueue(stream, DispatchQueue.main)
      FSEventStreamStart(stream)
   }

   func stop() {
      guard let stream else { return }
      FSEventStreamStop(stream)
      FSEventStreamInvalidate(stream)
      FSEventStreamRelease(stream)
      self.stream = nil
   }

   deinit { stop() }
}

// MARK: - Adding them to the library

@MainActor
final class ShortcutLaunchers: ObservableObject {
   /// The Setup switch "Add shortcuts as launchers" (on unless turned off; CRISPY_SHORTCUT_LAUNCHERS=0/1 overrides it)
   static let settingKey = "shortcutLaunchers"
   static var enabled: Bool {
      if let forced = ProcessInfo.processInfo.environment["CRISPY_SHORTCUT_LAUNCHERS"] { return forced != "0" }
      return UserDefaults.standard.object(forKey: settingKey) as? Bool ?? true
   }

   /// What the last scans added, for the library's note
   @Published private(set) var lastAdded: [String] = []
   /// Shortcuts already taken, per bottle ("default" or the bottle's id): paths inside the prefix
   private var handled: [String: Set<String>] = [:]
   private var watchers: [String: FolderWatcher] = [:]
   private var scheduled: Set<String> = []
   private let record: URL

   init(record: URL = Paths.shortcutRecord) {
      self.record = record
      if let data = try? Data(contentsOf: record),
         let saved = try? JSONDecoder().decode([String: [String]].self, from: data) {
         handled = saved.mapValues(Set.init)
      }
   }

   /// Whether bottles were ever read (the first scan backs the library up first)
   var hasRecord: Bool { FileManager.default.fileExists(atPath: record.path) }

   private func save() {
      try? FileManager.default.createDirectory(at: record.deletingLastPathComponent(), withIntermediateDirectories: true)
      if let data = try? JSONEncoder().encode(handled.mapValues { $0.sorted() }) {
         try? data.write(to: record, options: .atomic)
      }
   }

   static func key(_ bottle: UUID?) -> String { bottle?.uuidString ?? "default" }

   /// Reads a bottle's shortcuts and adds a library entry for each new program. Programs already in the library
   /// (in any bottle) keep their entry as it is; shortcuts to programs that aren't there yet wait for a later scan.
   @discardableResult
   func scan(_ bottle: UUID?, library: Library, bottles: BottleStore, force: Bool = false) -> [Game] {
      guard force || Self.enabled else { return [] }
      let prefix = bottles.prefix(bottle)
      guard WinePrefix.isPrefix(prefix) else { return [] }
      let key = Self.key(bottle)
      var done = handled[key] ?? []
      let base = prefix.resolvingSymlinksInPath().path + "/"
      var known = Set(library.games.map { ShortcutScan.key($0.path) })
      var added: [Game] = []
      for file in ShortcutScan.shortcutFiles(prefix) {
         let real = file.resolvingSymlinksInPath().path
         let relative = real.hasPrefix(base) ? String(real.dropFirst(base.count)) : real
         if done.contains(relative) { continue }
         let found = ShortcutScan.read(file, prefix: prefix)
         if found.skip == .missing { continue }
         done.insert(relative)
         guard found.skip == nil, let target = found.target else { continue }
         guard known.insert(ShortcutScan.key(target.path)).inserted else { continue }
         var game = library.add(target, name: found.name, bottle: bottle)
         game.settings.arguments = ShortcutScan.arguments(found.link.arguments)
         if let dir = found.workingDir, !WinePrefix.same(dir, target.deletingLastPathComponent()) {
            game.workingDir = dir.path
         }
         if let icon = found.icon, !WinePrefix.same(icon, target) { game.iconPath = icon.path }
         game.shortcut = file.path
         library.update(game)
         added.append(game)
      }
      if done != handled[key] ?? [] || handled[key] == nil {
         handled[key] = done
         save()
      }
      if !added.isEmpty { lastAdded = added.map(\.name) }
      return added
   }

   /// Every bottle (Default included); the first time ever, the library is backed up first
   @discardableResult
   func scanAll(library: Library, bottles: BottleStore) -> [Game] {
      guard Self.enabled else { return [] }
      if !hasRecord { Self.backUpLibrary(tag: "shortcuts") }
      var added: [Game] = []
      for (id, _) in bottles.choices { added += scan(id, library: library, bottles: bottles) }
      if handled.isEmpty { save() }  // the record exists from now on
      return added
   }

   /// A copy of library.json and bottles.json next to them (library.json.bak-<stamp>-<tag>)
   static func backUpLibrary(tag: String) {
      let stamp = DateFormatter()
      stamp.dateFormat = "yyyyMMdd-HHmmss"
      let suffix = ".bak-\(stamp.string(from: Date()))-\(tag)"
      for file in [Paths.library, Paths.bottles] where FileManager.default.fileExists(atPath: file.path) {
         try? FileManager.default.copyItem(at: file, to: URL(fileURLWithPath: file.path + suffix))
      }
   }

   /// Watches the bottle's Start Menu and Desktops (while a program runs in it): a new shortcut is added a moment
   /// after it's written
   func watch(_ bottle: UUID?, library: Library, bottles: BottleStore) {
      let key = Self.key(bottle)
      guard watchers[key] == nil, Self.enabled else { return }
      let prefix = bottles.prefix(bottle)
      let drive = prefix.appendingPathComponent("drive_c")
      let folders = [drive.appendingPathComponent("users"),
                     drive.appendingPathComponent("ProgramData/Microsoft/Windows/Start Menu")]
      watchers[key] = FolderWatcher(folders) { [weak self, weak library, weak bottles] in
         MainActor.assumeIsolated {
            guard let self, let library, let bottles, self.scheduled.insert(key).inserted else { return }
            // Installers write several shortcuts in a row: one scan a moment after the first
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) {
               MainActor.assumeIsolated {
                  self.scheduled.remove(key)
                  self.scan(bottle, library: library, bottles: bottles)
               }
            }
         }
      }
   }

   func unwatch(_ bottle: UUID?) {
      watchers.removeValue(forKey: Self.key(bottle))?.stop()
   }

   var watching: Set<String> { Set(watchers.keys) }
}
