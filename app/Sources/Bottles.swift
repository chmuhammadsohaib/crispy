// SPDX-License-Identifier: MIT
// Bottles: named Wine prefixes, each its own C: drive, registry and installed programs. Default is crispy.sh's
// prefix (~/Library/Crispy/prefix); bottles Crispy makes live in ~/Library/Crispy/bottles/<name>; other prefixes (prefix-old, a
// game's WINEPREFIX) can be listed as imported bottles, which Crispy uses but never moves or deletes.
import AppKit
import SwiftUI

// MARK: - Prefixes

enum WinePrefix {
   /// Whether a wineserver runs for the prefix, as crispy.sh's prefixRunning finds it: its directory is named after
   /// the prefix's device and inode, it holds the lock there and removes the socket when it exits
   static func isRunning(_ prefix: URL) -> Bool {
      var st = stat()
      guard stat(prefix.path, &st) == 0 else { return false }
      let dir = String(format: "/tmp/.wine-%u/server-%llx-%llx", getuid(), UInt64(UInt32(bitPattern: st.st_dev)),
                       UInt64(st.st_ino))
      var isSocket = stat()
      guard lstat(dir + "/socket", &isSocket) == 0, isSocket.st_mode & S_IFMT == S_IFSOCK else { return false }
      let lsof = Process()
      lsof.executableURL = URL(fileURLWithPath: "/usr/sbin/lsof")
      lsof.arguments = ["-t", dir + "/lock"]
      let pipe = Pipe()
      lsof.standardOutput = pipe
      lsof.standardError = FileHandle.nullDevice
      guard (try? lsof.run()) != nil else { return true }  // can't tell: assume it runs
      let out = pipe.fileHandleForReading.readDataToEndOfFile()
      lsof.waitUntilExit()
      return !out.isEmpty
   }

   /// A set-up prefix has its registry
   static func isPrefix(_ url: URL) -> Bool {
      FileManager.default.fileExists(atPath: url.appendingPathComponent("system.reg").path)
   }

   /// A Unix path as Windows programs reach it: Z: is the Mac's root in every prefix
   static func windowsPath(_ url: URL) -> String { "Z:" + url.path.replacingOccurrences(of: "/", with: "\\") }

   /// A Windows path inside the prefix (C:\Program Files\...) as a Unix URL, through the prefix's drive links
   static func unixURL(_ windows: String, in prefix: URL) -> URL? {
      let path = windows.replacingOccurrences(of: "\\", with: "/")
      guard path.count >= 2, path.dropFirst().first == ":", let letter = path.first?.lowercased() else { return nil }
      let rest = path.dropFirst(2).drop { $0 == "/" }
      let drive = prefix.appendingPathComponent("dosdevices/\(letter):").resolvingSymlinksInPath()
      return rest.isEmpty ? drive : drive.appendingPathComponent(String(rest))
   }

   /// Two paths name the same folder (symlinks and trailing slashes aside)
   static func same(_ a: URL, _ b: URL) -> Bool {
      a.resolvingSymlinksInPath().standardizedFileURL.path == b.resolvingSymlinksInPath().standardizedFileURL.path
   }
}

// MARK: - Bottles

struct Bottle: Codable, Identifiable, Equatable, Hashable {
   var id = UUID()
   var name: String
   var path: String
   /// A prefix Crispy didn't make (a game's WINEPREFIX): used and listed, never moved or deleted
   var imported = false
   var created: Date?
   /// Retina (full resolution) for its runs (KK_RETINA): nil is on
   var retina: Bool?

   var url: URL { URL(fileURLWithPath: path) }
}

struct BottleError: LocalizedError {
   let message: String
   var errorDescription: String? { message }
}

@MainActor
final class BottleStore: ObservableObject {
   /// Bottles other than Default, in the order they were made
   @Published var bottles: [Bottle] = [] { didSet { save() } }
   /// Bottles whose prefix has Wine running (refreshed with refreshRunning)
   @Published private(set) var running: Set<UUID?> = []

   static let defaultName = "Default"

   /// Retina (full resolution) for Default's runs, kept next to the bottle list (Default isn't in it)
   @Published private(set) var defaultRetina = true

   init() {
      if let data = try? Data(contentsOf: Paths.defaultBottle),
         let saved = try? JSONDecoder().decode([String: Bool].self, from: data), let retina = saved["retina"] {
         defaultRetina = retina
      }
      if let data = try? Data(contentsOf: Paths.bottles), let saved = try? JSONDecoder().decode([Bottle].self, from: data) {
         bottles = saved
      } else {
         // The first time: list the prefixes already next to the default one (prefix-*) as imported
         // bottles. They stay where they are.
         let siblings = (try? FileManager.default.contentsOfDirectory(at: Paths.wineRoot, includingPropertiesForKeys: nil))
            ?? []
         bottles = siblings.filter { $0.lastPathComponent.hasPrefix("prefix-") && WinePrefix.isPrefix($0) }
            .sorted { $0.lastPathComponent < $1.lastPathComponent }
            .map { Bottle(name: $0.lastPathComponent, path: $0.path, imported: true) }
      }
   }

   private func save() {
      try? FileManager.default.createDirectory(at: Paths.bottles.deletingLastPathComponent(),
                                               withIntermediateDirectories: true)
      if let data = try? JSONEncoder().encode(bottles) { try? data.write(to: Paths.bottles, options: .atomic) }
   }

   func bottle(_ id: UUID?) -> Bottle? { id.flatMap { id in bottles.first { $0.id == id } } }

   /// The bottle's prefix; Default (nil, or a bottle that's gone) is crispy.sh's
   func prefix(_ id: UUID?) -> URL { bottle(id)?.url ?? Paths.prefix }

   func name(_ id: UUID?) -> String { bottle(id)?.name ?? Self.defaultName }

   /// The bottle whose prefix this is: .some(nil) for Default, nil when no bottle has it
   func id(for prefix: URL) -> UUID?? {
      if WinePrefix.same(prefix, Paths.prefix) { return .some(nil) }
      return bottles.first { WinePrefix.same($0.url, prefix) }.map { .some($0.id) }
   }

   func named(_ name: String) -> Bottle? {
      bottles.first { $0.name.compare(name, options: .caseInsensitive) == .orderedSame }
   }

   /// What a run in this bottle adds to crispy.sh's environment: WINEPREFIX for any bottle but Default, and its
   /// Retina choice (KK_RETINA: the wrapper sets the prefix's RetinaMode to it before a Wine session starts there)
   func environment(_ id: UUID?) -> [String: String] {
      var env = ["KK_RETINA": retina(id) ? "1" : "0"]
      if let bottle = bottle(id) { env["WINEPREFIX"] = bottle.path }
      return env
   }

   /// Whether the bottle's programs get the display's pixels (RetinaMode on: 3456x2234 on a 16" MacBook Pro) rather
   /// than its points (1728x1117, scaled by macOS); on unless turned off. Default (nil, or a bottle that's gone) has its own
   func retina(_ id: UUID?) -> Bool {
      guard let bottle = bottle(id) else { return defaultRetina }
      return bottle.retina ?? true
   }

   /// Applies from the bottle's next Wine session (a running one keeps what it started with)
   func setRetina(_ id: UUID?, _ on: Bool) {
      if let id, let i = bottles.firstIndex(where: { $0.id == id }) {
         bottles[i].retina = on
         return
      }
      defaultRetina = on
      try? FileManager.default.createDirectory(at: Paths.defaultBottle.deletingLastPathComponent(),
                                               withIntermediateDirectories: true)
      if let data = try? JSONEncoder().encode(["retina": on]) { try? data.write(to: Paths.defaultBottle, options: .atomic) }
   }

   /// Bottles in pickers: Default first
   var choices: [(id: UUID?, name: String)] { [(nil, Self.defaultName)] + bottles.map { ($0.id, $0.name) } }

   /// A free folder for a new bottle under ~/Library/Crispy/bottles, named after it
   func newFolder(for name: String) -> URL {
      let safe = String(name.map { "/:\\".contains($0) ? "-" : $0 }).trimmingCharacters(in: .whitespaces)
      let base = safe.isEmpty || safe.hasPrefix(".") ? "Bottle" : safe
      var url = Paths.bottlesRoot.appendingPathComponent(base), n = 2
      while FileManager.default.fileExists(atPath: url.path) {
         url = Paths.bottlesRoot.appendingPathComponent("\(base) \(n)")
         n += 1
      }
      return url
   }

   /// A name no other bottle has ("Games 2" when "Games" is taken)
   func freeName(_ name: String) -> String {
      let base = name.trimmingCharacters(in: .whitespaces).isEmpty ? "Bottle" : name.trimmingCharacters(in: .whitespaces)
      var candidate = base, n = 2
      while candidate.compare(Self.defaultName, options: .caseInsensitive) == .orderedSame || named(candidate) != nil {
         candidate = "\(base) \(n)"
         n += 1
      }
      return candidate
   }

   /// Lists an existing prefix as an imported bottle (the one already listed, if it is)
   @discardableResult
   func importPrefix(_ url: URL, name: String? = nil) -> Bottle {
      if let existing = bottles.first(where: { WinePrefix.same($0.url, url) }) { return existing }
      let bottle = Bottle(name: freeName(name ?? url.lastPathComponent), path: url.standardizedFileURL.path,
                          imported: true, created: Date())
      bottles.append(bottle)
      return bottle
   }

   /// Games whose extra environment sets WINEPREFIX (set by hand) get the bottle for that
   /// prefix, imported if needed. The line stays, so the run is exactly what it was.
   func adoptPrefixes(_ library: Library) {
      for game in library.games where game.bottle == nil {
         guard let value = game.settings.extraValue("WINEPREFIX"), !value.isEmpty else { continue }
         let url = URL(fileURLWithPath: (value as NSString).expandingTildeInPath)
         var isDir: ObjCBool = false
         guard !WinePrefix.same(url, Paths.prefix),
               FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir), isDir.boolValue else { continue }
         var updated = game
         updated.bottle = importPrefix(url).id
         library.update(updated)
      }
   }

   /// Rechecks which bottles have Wine running, in the background
   func refreshRunning() {
      let all: [(UUID?, URL)] = [(nil, Paths.prefix)] + bottles.map { ($0.id, $0.url) }
      Task.detached(priority: .utility) {
         let busy = Set(all.filter { WinePrefix.isRunning($0.1) }.map(\.0))
         await MainActor.run { self.running = busy }
      }
   }

   // MARK: Operations

   /// Makes a bottle: a new prefix set up by `crispy.sh prefix` (emulators, DLL overrides, DLSS runtime), shown in
   /// the runner's log. Listed once it's set up; a failed setup leaves nothing behind.
   func create(_ name: String, runner: Runner, continueLog: Bool = false, done: @escaping @MainActor (Bottle?) -> Void) {
      let name = freeName(name)
      let url = newFolder(for: name)
      do {
         try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
      } catch {
         runner.resetLog("could not make \(url.path): \(error.localizedDescription)\n")
         done(nil)
         return
      }
      runner.run(["prefix"], title: "New bottle \(name)", environment: ["WINEPREFIX": url.path],
                 continueLog: continueLog) { status in
         // A new prefix's registry files are written when its wineserver exits, a few seconds after the setup
         Task.detached {
            Runner.endSession(url, now: status != 0)
            // Its Windows Desktop is a folder of its own, not the Mac's Desktop (Launchers.swift)
            if status == 0 { ShellFolders.makeLocal(url) }
            await MainActor.run { [weak self] in
               guard let self else { return }
               if status == 0 && WinePrefix.isPrefix(url) {
                  let bottle = Bottle(name: name, path: url.path, created: Date())
                  self.bottles.append(bottle)
                  done(bottle)
               } else {
                  try? FileManager.default.removeItem(at: url)
                  runner.append("— the bottle wasn't set up (exit \(status)); nothing was kept\n")
                  done(nil)
               }
            }
         }
      }
   }

   /// Copies a bottle (Default included) as an APFS clone (cp -c: the copy takes no space until either changes), off
   /// the main thread. Refused while Wine runs in it.
   func clone(_ id: UUID?, as name: String) async throws -> Bottle {
      let source = prefix(id)
      guard WinePrefix.isPrefix(source) else { throw BottleError(message: "\(source.path) isn't a set-up prefix") }
      // A wineserver lingers a few seconds after its last program: wait that out before refusing
      let busy = await Task.detached { () -> Bool in
         for _ in 0 ..< 12 where WinePrefix.isRunning(source) { try? await Task.sleep(nanoseconds: 500_000_000) }
         return WinePrefix.isRunning(source)
      }.value
      guard !busy else {
         throw BottleError(message: "Wine is running in \(self.name(id)): quit its programs before cloning it")
      }
      let name = freeName(name)
      let target = newFolder(for: name)
      try FileManager.default.createDirectory(at: Paths.bottlesRoot, withIntermediateDirectories: true)
      let status: Int32 = await Task.detached {
         let cp = Process()
         cp.executableURL = URL(fileURLWithPath: "/bin/cp")
         cp.arguments = ["-c", "-R", source.path, target.path]
         cp.standardOutput = FileHandle.nullDevice
         cp.standardError = FileHandle.nullDevice
         guard (try? cp.run()) != nil else { return -1 }
         cp.waitUntilExit()
         return cp.terminationStatus
      }.value
      guard status == 0, WinePrefix.isPrefix(target) else {
         try? FileManager.default.removeItem(at: target)
         throw BottleError(message: "the copy failed (cp exit \(status))")
      }
      // The copy isn't running anything: drop the source session's msync record
      try? FileManager.default.removeItem(at: target.appendingPathComponent(".kk-session-msync"))
      let bottle = Bottle(name: name, path: target.path, created: Date(), retina: retina(id))
      bottles.append(bottle)
      return bottle
   }

   /// Renames a bottle. A bottle Crispy made moves to a folder with the new name (its games' paths follow); an
   /// imported one only changes its name here.
   func rename(_ id: UUID, to newName: String, library: Library) throws {
      guard let i = bottles.firstIndex(where: { $0.id == id }) else { return }
      let trimmed = newName.trimmingCharacters(in: .whitespaces)
      guard !trimmed.isEmpty, trimmed != bottles[i].name else { return }
      if let other = named(trimmed), other.id != id { throw BottleError(message: "a bottle named \(trimmed) exists") }
      guard trimmed.compare(Self.defaultName, options: .caseInsensitive) != .orderedSame else {
         throw BottleError(message: "\(Self.defaultName) is the wrapper's own prefix")
      }
      var bottle = bottles[i]
      if !bottle.imported {
         let old = bottle.url
         guard !WinePrefix.isRunning(old) else {
            throw BottleError(message: "Wine is running in \(bottle.name): quit its programs before renaming it")
         }
         let new = newFolder(for: trimmed)
         try FileManager.default.moveItem(at: old, to: new)
         bottle.path = new.path
         for game in library.games where game.path.hasPrefix(old.path + "/") {
            var moved = game
            moved.path = new.path + game.path.dropFirst(old.path.count)
            library.update(moved)
         }
      }
      bottle.name = trimmed
      bottles[i] = bottle
   }

   /// Deletes a bottle Crispy made (to the Trash, or for good) or unlists an imported one (its folder stays). Games
   /// installed inside it leave the library; other games that used it go back to Default.
   func delete(_ id: UUID, library: Library, permanently: Bool = false) throws {
      guard let bottle = bottle(id) else { return }
      if !bottle.imported {
         guard !WinePrefix.isRunning(bottle.url) else {
            throw BottleError(message: "Wine is running in \(bottle.name): quit its programs before deleting it")
         }
         if FileManager.default.fileExists(atPath: bottle.path) {
            if permanently {
               try FileManager.default.removeItem(at: bottle.url)
            } else {
               try FileManager.default.trashItem(at: bottle.url, resultingItemURL: nil)
            }
         }
      }
      for game in library.games where game.bottle == id {
         if !bottle.imported && game.path.hasPrefix(bottle.path + "/") {
            library.remove(game)
         } else {
            var updated = game
            updated.bottle = nil
            library.update(updated)
         }
      }
      bottles.removeAll { $0.id == id }
   }
}

// MARK: - Bottles view

struct BottlesView: View {
   @ObservedObject var bottles: BottleStore
   @ObservedObject var library: Library
   @ObservedObject var runner: Runner
   @ObservedObject var runs: GameRuns
   @ObservedObject var deps: DependencyJob
   @ObservedObject var launchers: ShortcutLaunchers
   /// Quit All asked for from the Wine menu: confirmed here like the page's own
   @Binding var quitRequest: QuitTarget?
   /// Opens the install page with this bottle chosen
   var installInto: (UUID?) -> Void
   @State private var sheet: NameSheet.Purpose?
   @State private var depsTarget: DepsTarget?
   /// New bottles get the recommended dependencies unless this is unchecked in the New Bottle sheet
   @AppStorage("newBottleDependencies") private var newBottleDependencies = true
   @State private var deleting: Bottle?
   @State private var error: String?
   @State private var cloning = false
   /// Quit All asked for: one bottle (.some) or every bottle (.none inside)
   @State private var quitting: QuitTarget?
   @State private var quitBusy = false

   enum QuitTarget: Identifiable, Equatable {
      case bottle(UUID?)
      case all
      var id: String {
         switch self {
         case .bottle(let id): return id?.uuidString ?? "default"
         case .all: return "all"
         }
      }
   }

   var body: some View {
      VStack(alignment: .leading, spacing: 18) {
         SigningBanner(runner: runner)
         HStack(spacing: 16) {
            ZStack {
               RoundedRectangle(cornerRadius: 18).fill(Theme.gradient).frame(width: 72, height: 72)
               Image(systemName: "shippingbox.fill").font(.system(size: 32)).foregroundStyle(.white)
            }
            VStack(alignment: .leading, spacing: 4) {
               Text("Bottles").font(.system(size: 30, weight: .bold, design: .rounded))
               Text("Each bottle is its own Wine prefix: a separate C: drive, registry and installed programs")
                  .foregroundStyle(.secondary)
            }
            Spacer()
            Button { sheet = .create } label: { Label("New Bottle…", systemImage: "plus") }
               .buttonStyle(.borderedProminent).tint(Theme.accent)
               .disabled(runner.isBusy)
            Button { importPrefix() } label: { Label("Import Prefix…", systemImage: "square.and.arrow.down.on.square") }
               .help("List an existing Wine prefix as a bottle. Crispy uses it where it is and never moves or deletes it")
            Button(role: .destructive) { quitting = .all } label: {
               Label("Quit All Bottles…", systemImage: "xmark.octagon")
            }
            .help("End every Wine program in every bottle")
            .disabled(bottles.running.isEmpty || quitBusy)
         }
         if let error {
            Label(error, systemImage: "exclamationmark.triangle.fill")
               .font(.callout).foregroundStyle(.yellow)
               .padding(10)
               .frame(maxWidth: .infinity, alignment: .leading)
               .background(.yellow.opacity(0.12), in: RoundedRectangle(cornerRadius: 10))
         }
         ScrollView {
            VStack(spacing: 10) {
               row(nil)
               ForEach(bottles.bottles) { row($0.id) }
            }
         }
         .frame(maxHeight: .infinity)
         Card(title: runner.busyAction.map { "Running: \($0)" } ?? "Output", symbol: "terminal") {
            LogView(runner: runner)
               .background(.black.opacity(0.35), in: RoundedRectangle(cornerRadius: 10))
               .frame(height: 160)
         }
      }
      .padding(26)
      .onAppear {
         bottles.refreshRunning()
         takeQuitRequest()
      }
      .onChange(of: quitRequest) { _, _ in takeQuitRequest() }
      .onChange(of: runner.isBusy) { _, _ in bottles.refreshRunning() }
      .onChange(of: runs.running) { _, _ in bottles.refreshRunning() }
      .confirmationDialog(quitTitle, isPresented: Binding(get: { quitting != nil }, set: { if !$0 { quitting = nil } }),
                          titleVisibility: .visible) {
         if let target = quitting {
            Button(target == .all ? "Quit All Bottles" : "Quit All Apps", role: .destructive) {
               quitting = nil
               quit(target)
            }
         }
         Button("Cancel", role: .cancel) { quitting = nil }
      } message: {
         Text(quitMessage)
      }
      .sheet(item: $sheet) { purpose in
         NameSheet(purpose: purpose, initial: initialName(purpose),
                   dependencies: purpose == .create ? $newBottleDependencies : nil) { name in act(purpose, name) }
      }
      .sheet(item: $depsTarget) { target in
         DependenciesSheet(target: target, job: deps, bottles: bottles, library: library, runner: runner)
      }
      .confirmationDialog(deleteTitle, isPresented: Binding(get: { deleting != nil }, set: { if !$0 { deleting = nil } }),
                          titleVisibility: .visible) {
         if let bottle = deleting {
            Button(bottle.imported ? "Remove from Crispy" : "Move to Trash", role: .destructive) {
               do { try bottles.delete(bottle.id, library: library) } catch { self.error = error.localizedDescription }
               deleting = nil
            }
         }
         Button("Cancel", role: .cancel) { deleting = nil }
      } message: {
         Text(deleteMessage)
      }
   }

   private var quitTitle: String {
      switch quitting {
      case .bottle(let id)?: return "Quit every program in \(bottles.name(id))?"
      case .all?: return "Quit every program in every bottle?"
      case nil: return ""
      }
   }

   /// The bottles a Quit ends: the one asked for, or every bottle with Wine running
   private func quitBottles(_ target: QuitTarget) -> [UUID?] {
      switch target {
      case .bottle(let id): return [id]
      case .all: return bottles.choices.map(\.id).filter { bottles.running.contains($0) }
      }
   }

   private var quitMessage: String {
      guard let target = quitting else { return "" }
      let names = quitBottles(target).flatMap { id in
         runs.running(in: bottles.prefix(id)).compactMap { game in library.games.first { $0.id == game }?.name }
      }
      return "Every Wine program running in \(target == .all ? "them" : "it") ends at once, with its wineserver"
         + (names.isEmpty ? " (programs started outside Crispy too)." : ": \(names.joined(separator: ", ")) and any "
            + "other program there, started from Crispy or not.")
         + " Unsaved progress is lost."
   }

   private func takeQuitRequest() {
      guard let request = quitRequest else { return }
      quitRequest = nil
      quitting = request
   }

   /// Ends every Wine program of the bottles (wineserver -k with the Wine each runs on), off the main thread
   private func quit(_ target: QuitTarget) {
      let prefixes = quitBottles(target).map { bottles.prefix($0) }
      quitBusy = true
      runner.resetLog("▶︎ Quit \(target == .all ? "all bottles" : bottles.name(quitBottles(target).first ?? nil))\n")
      Task.detached {
         var lines: [String] = []
         for prefix in prefixes {
            let ended = WineSession.quitAll(prefix)
            lines.append("\(prefix.lastPathComponent): \(ended ? "every program ended" : "Wine is still running")")
         }
         let report = lines
         await MainActor.run {
            for line in report { runner.append("— \(line)\n") }
            quitBusy = false
            bottles.refreshRunning()
         }
      }
   }

   private var deleteTitle: String {
      guard let bottle = deleting else { return "" }
      return bottle.imported ? "Remove \(bottle.name) from Crispy?" : "Delete the bottle \(bottle.name)?"
   }

   private var deleteMessage: String {
      guard let bottle = deleting else { return "" }
      let games = library.games.filter { $0.bottle == bottle.id }
      let inside = games.filter { $0.path.hasPrefix(bottle.path + "/") }.count
      if bottle.imported {
         return "Its folder (\(bottle.path)) stays as it is. \(games.count) game(s) using it go back to Default."
      }
      return "Everything installed in it goes to the Trash with it. \(inside) game(s) installed in it leave the "
         + "library; \(games.count - inside) other game(s) using it go back to Default."
   }

   private func row(_ id: UUID?) -> some View {
      let bottle = bottles.bottle(id)
      let url = bottles.prefix(id)
      let games = library.games.filter { $0.bottle == id }.count
      return HStack(spacing: 14) {
         ZStack {
            RoundedRectangle(cornerRadius: 10).fill(id == nil ? AnyShapeStyle(Theme.gradient) : AnyShapeStyle(.white.opacity(0.08)))
               .frame(width: 44, height: 44)
            Image(systemName: id == nil ? "star.fill" : bottle?.imported == true ? "externaldrive.fill" : "shippingbox.fill")
               .font(.title3).foregroundStyle(id == nil ? AnyShapeStyle(.white) : AnyShapeStyle(Theme.gradient))
         }
         VStack(alignment: .leading, spacing: 3) {
            HStack(spacing: 6) {
               Text(bottles.name(id)).font(.headline)
               if id == nil { tag("crispy.sh's prefix") }
               if bottle?.imported == true { tag("Imported") }
               if bottles.running.contains(id) { tag("Running", Theme.accent) }
               if !WinePrefix.isPrefix(url) { tag("Not set up", .yellow) }
            }
            Text(url.path).font(.caption).foregroundStyle(.tertiary).lineLimit(1).truncationMode(.middle)
            Text("\(games) game\(games == 1 ? "" : "s") in the library").font(.caption).foregroundStyle(.secondary)
         }
         Spacer()
         Toggle(isOn: Binding(get: { bottles.retina(id) }, set: { bottles.setRetina(id, $0) })) {
            Text("Retina (full resolution)").font(.callout)
         }
         .toggleStyle(.switch).controlSize(.small)
         .help("On: programs in this bottle get the display's pixels (3456x2234 on a 16\" MacBook Pro), so games can "
               + "run at the panel's native resolution. Off: they get its points (1728x1117) and macOS scales them up. "
               + "Applies from the bottle's next Wine session")
         Button { installInto(id) } label: { Label("Install…", systemImage: "square.and.arrow.down") }
            .help("Install software into this bottle")
         Button { NSWorkspace.shared.open(url.appendingPathComponent("drive_c")) } label: {
            Image(systemName: "folder")
         }
         .help("Open its C: drive in Finder")
         if bottles.running.contains(id) {
            Button(role: .destructive) { quitting = .bottle(id) } label: {
               Label("Quit All Apps", systemImage: "xmark.circle")
            }
            .help("End every Wine program in this bottle, and its wineserver")
            .disabled(quitBusy)
         }
         Menu {
            Button("Quit All Apps…") { quitting = .bottle(id) }
               .disabled(!bottles.running.contains(id) || quitBusy)
            Button("Add Shortcuts to Library") {
               let added = launchers.scan(id, library: library, bottles: bottles, force: true)
               runner.resetLog(added.isEmpty ? "No new shortcuts in \(bottles.name(id))\n"
                  : "Added from \(bottles.name(id))'s shortcuts: \(added.map(\.name).joined(separator: ", "))\n")
            }
            .help("Read the bottle's Start Menu and Desktop shortcuts now")
            Divider()
            Button("Install Dependencies…") { depsTarget = DepsTarget(bottle: id) }
               .disabled(runner.isBusy || deps.running)
            Divider()
            Button("Clone…") { sheet = .clone(id) }
               .disabled(cloning)
            if let bottle {
               Button("Rename…") { sheet = .rename(bottle.id) }
               Divider()
               Button(bottle.imported ? "Remove from Crispy…" : "Delete…", role: .destructive) { deleting = bottle }
            }
         } label: {
            Image(systemName: "ellipsis.circle")
         }
         .menuStyle(.borderlessButton)
         .frame(width: 34)
      }
      .padding(12)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
   }

   private func tag(_ text: String, _ color: Color = .secondary) -> some View {
      Text(text).font(.caption2.weight(.semibold)).foregroundStyle(color)
         .padding(.horizontal, 6).padding(.vertical, 2)
         .background(color.opacity(0.15), in: Capsule())
   }

   private func initialName(_ purpose: NameSheet.Purpose) -> String {
      switch purpose {
      case .create: return bottles.freeName("New Bottle")
      case .clone(let id): return bottles.freeName("\(bottles.name(id)) copy")
      case .rename(let id): return bottles.name(id)
      }
   }

   private func act(_ purpose: NameSheet.Purpose, _ name: String) {
      error = nil
      switch purpose {
      case .create:
         let withDependencies = newBottleDependencies
         bottles.create(name, runner: runner) { bottle in
            if let bottle {
               if withDependencies { depsTarget = DepsTarget(bottle: bottle.id, autoStart: true) }
            } else {
               error = "The bottle couldn't be set up: see the output below"
            }
            bottles.refreshRunning()
         }
      case .clone(let id):
         cloning = true
         Task {
            do { _ = try await bottles.clone(id, as: name) } catch { self.error = error.localizedDescription }
            cloning = false
         }
      case .rename(let id):
         do { try bottles.rename(id, to: name, library: library) } catch { self.error = error.localizedDescription }
      }
   }

   private func importPrefix() {
      let panel = NSOpenPanel()
      panel.title = "Choose a Wine prefix (the folder with system.reg and drive_c)"
      panel.canChooseDirectories = true
      panel.canChooseFiles = false
      panel.directoryURL = Paths.wineRoot
      guard panel.runModal() == .OK, let url = panel.url else { return }
      if WinePrefix.isPrefix(url) {
         error = nil
         let bottle = bottles.importPrefix(url)
         Task.detached(priority: .utility) {
            ShellFolders.makeLocal(url)
            await MainActor.run { _ = launchers.scan(bottle.id, library: library, bottles: bottles) }
         }
      } else {
         error = "\(url.path) isn't a Wine prefix (no system.reg)"
      }
   }
}

/// Asks for a bottle's name: for a new bottle, a clone or a rename
struct NameSheet: View {
   enum Purpose: Identifiable, Hashable {
      case create, clone(UUID?), rename(UUID)
      var id: Self { self }
   }

   let purpose: Purpose
   @State var name: String
   /// A new bottle's "Install recommended dependencies" checkbox
   var dependencies: Binding<Bool>?
   let action: (String) -> Void
   @Environment(\.dismiss) private var dismiss

   init(purpose: Purpose, initial: String, dependencies: Binding<Bool>? = nil, action: @escaping (String) -> Void) {
      self.purpose = purpose
      _name = State(initialValue: initial)
      self.dependencies = dependencies
      self.action = action
   }

   private var title: String {
      switch purpose {
      case .create: return "New bottle"
      case .clone: return "Clone bottle"
      case .rename: return "Rename bottle"
      }
   }

   private var button: String {
      switch purpose {
      case .create: return "Create"
      case .clone: return "Clone"
      case .rename: return "Rename"
      }
   }

   private var detail: String {
      switch purpose {
      case .create: return "A new Wine prefix, set up like Default (FEX, DLL overrides, DLSS runtime). It takes about "
         + "half a minute."
      case .clone: return "An APFS clone: it takes no extra space until the copies differ."
      case .rename: return "A bottle Crispy made moves to a folder with the new name; its games follow."
      }
   }

   var body: some View {
      VStack(alignment: .leading, spacing: 14) {
         Text(title).font(.title2.bold())
         Text(detail).font(.callout).foregroundStyle(.secondary)
         TextField("Name", text: $name).textFieldStyle(.roundedBorder).frame(width: 340)
            .onSubmit(submit)
         if let dependencies {
            Toggle("Install recommended dependencies", isOn: dependencies)
               .help("Core fonts, Wine Mono, Wine Gecko, the Visual C++ runtimes and the DirectX extras, right after the "
                     + "bottle is set up (about 330 MB to download once)")
         }
         HStack {
            Spacer()
            Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
            Button(button, action: submit)
               .keyboardShortcut(.defaultAction)
               .disabled(name.trimmingCharacters(in: .whitespaces).isEmpty)
         }
      }
      .padding(22)
   }

   private func submit() {
      guard !name.trimmingCharacters(in: .whitespaces).isEmpty else { return }
      action(name)
      dismiss()
   }
}
