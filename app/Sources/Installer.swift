// SPDX-License-Identifier: MIT
// Installing Windows software into a bottle: any .exe or .msi (game launchers included), then offering the programs
// it made to the library.
import AppKit
import SwiftUI
import UniformTypeIdentifiers

// MARK: - Shortcuts

/// Windows shortcuts (.lnk): the program a Start Menu entry starts (ShellLink.swift reads them)
enum Shortcut {
   /// The target's Windows path
   static func target(of url: URL) -> String? { ShellLinkParser.parse(url)?.target }
}

// MARK: - Installing

/// What an install found in the bottle afterwards: programs it made, from its Start Menu shortcuts first
struct FoundProgram: Identifiable, Equatable {
   var id: String { url.path }
   let name: String
   let url: URL
   let fromShortcut: Bool
   var selected: Bool
}

@MainActor
final class InstallJob: ObservableObject {
   enum Phase: Equatable {
      case idle
      case working(String)
      case finished(String)
      case failed(String)
   }

   @Published private(set) var phase = Phase.idle
   @Published var found: [FoundProgram] = []
   /// The bottle the last install went into
   @Published private(set) var bottle: UUID?

   var isWorking: Bool {
      switch phase {
      case .working: return true
      default: return false
      }
   }

   /// Runs an installer (.exe, or .msi through msiexec) in a bottle, a new one when `newBottle` names it, then looks
   /// for the programs it made
   func installFile(_ file: URL, into bottle: UUID?, newBottle: String? = nil, arguments: [String] = [],
                    store: BottleStore, runner: Runner, done: (@MainActor (Bool) -> Void)? = nil) {
      guard !isWorking, !runner.isBusy else { return }
      begin(runner, "Install \(file.lastPathComponent)")
      withBottle(bottle, newBottle: newBottle, store: store, runner: runner) { [self] id in
         guard let id = id else { return fail("the bottle couldn't be set up", done) }
         runInstaller(file, arguments: arguments, bottle: id, store: store, runner: runner) { [self] status in
            let found = scan(store.prefix(id))
            self.found = found
            phase = .finished(status == 0
               ? "Installed. \(found.isEmpty ? "No new programs found" : "Choose what to add to the library")."
               : "The installer exited with status \(status). \(found.isEmpty ? "" : "It made these programs:")")
            done?(status == 0)
         }
      }
   }

   /// The launchers added from the install's shortcuts (Launchers.swift): no longer offered below
   func took(_ added: [Game], library: Library) {
      let inLibrary = Set(library.games.map { ShortcutScan.key($0.path) })
      found.removeAll { inLibrary.contains(ShortcutScan.key($0.url.path)) }
      guard !added.isEmpty else { return }
      let names = added.map(\.name).joined(separator: ", ")
      if case .finished(let text) = phase {
         phase = .finished("\(text.replacingOccurrences(of: " Choose what to add to the library.", with: "")) "
            + "Added \(names) from its shortcuts.\(found.isEmpty ? "" : " More programs it made are below.")")
      }
   }

   /// Adds the programs chosen from `found` to the library, in the install's bottle
   @discardableResult
   func addSelected(to library: Library) -> [Game] {
      let added = found.filter(\.selected).map { library.add($0.url, name: $0.name, bottle: bottle) }
      found = []
      if !added.isEmpty { phase = .finished("Added \(added.map(\.name).joined(separator: ", ")) to the library.") }
      return added
   }

   // MARK: Steps

   private func begin(_ runner: Runner, _ title: String) {
      found = []
      phase = .working(title)
      runner.resetLog("▶︎ \(title)\n")
   }

   private func fail(_ message: String, _ done: (@MainActor (Bool) -> Void)?) {
      phase = .failed(message)
      done?(false)
   }

   /// The bottle to install into: the one given, or a new one set up first
   private func withBottle(_ id: UUID?, newBottle: String?, store: BottleStore, runner: Runner,
                           then: @escaping @MainActor (UUID??) -> Void) {
      guard let name = newBottle else {
         bottle = id
         return then(.some(id))
      }
      phase = .working("Setting up the bottle \(name)")
      store.create(name, runner: runner, continueLog: true) { [self] made in
         bottle = made?.id
         then(made.map { .some($0.id) })
      }
   }

   private var before: Set<String> = []

   private func runInstaller(_ file: URL, arguments: [String], bottle: UUID?, store: BottleStore, runner: Runner,
                             then: @escaping @MainActor (Int32) -> Void) {
      let prefix = store.prefix(bottle)
      before = Self.programs(in: prefix)
      phase = .working("Running \(file.lastPathComponent) in \(store.name(bottle))")
      let command = file.pathExtension.lowercased() == "msi"
         ? ["run", "msiexec", "/i", WinePrefix.windowsPath(file)] + arguments
         : ["run", file.path] + arguments
      // No Linux-style menu entries in the home folder (winemenubuilder); the shortcuts in the prefix stay
      runner.run(command, title: "\(file.lastPathComponent) in \(store.name(bottle))",
                 environment: store.environment(bottle).merging(["WINEDLLOVERRIDES": "winemenubuilder.exe=d"]) { $1 },
                 continueLog: true) { status in then(status) }
   }

   // MARK: Scanning

   private static func startMenus(_ prefix: URL) -> [URL] {
      let drive = prefix.appendingPathComponent("drive_c")
      let users = (try? FileManager.default.contentsOfDirectory(at: drive.appendingPathComponent("users"),
                                                                includingPropertiesForKeys: nil)) ?? []
      return [drive.appendingPathComponent("ProgramData/Microsoft/Windows/Start Menu")]
         + users.map { $0.appendingPathComponent("AppData/Roaming/Microsoft/Windows/Start Menu") }
   }

   /// Every .exe and Start Menu shortcut in the prefix's C: drive, Windows itself left out
   static func programs(in prefix: URL) -> Set<String> {
      let drive = prefix.appendingPathComponent("drive_c")
      let windows = drive.appendingPathComponent("windows").path + "/"
      var out = Set<String>()
      guard let walk = FileManager.default.enumerator(at: drive, includingPropertiesForKeys: [.isRegularFileKey],
                                                      options: [.skipsPackageDescendants]) else { return out }
      for case let url as URL in walk {
         if url.path.hasPrefix(windows) { walk.skipDescendants(); continue }
         let ext = url.pathExtension.lowercased()
         if ext == "exe" || ext == "lnk" { out.insert(url.path) }
      }
      return out
   }

   /// What the install added: programs its new shortcuts start (selected, uninstallers aside), then other new .exe
   /// files
   func scan(_ prefix: URL) -> [FoundProgram] {
      let after = Self.programs(in: prefix)
      let new = after.subtracting(before)
      var found: [FoundProgram] = [], seen = Set<String>()
      let menus = Self.startMenus(prefix).map { $0.path + "/" }
      for path in new.sorted() where path.lowercased().hasSuffix(".lnk") && menus.contains(where: path.hasPrefix) {
         let link = URL(fileURLWithPath: path)
         guard let target = Shortcut.target(of: link), let url = WinePrefix.unixURL(target, in: prefix),
               url.pathExtension.lowercased() == "exe", FileManager.default.fileExists(atPath: url.path),
               !seen.contains(url.resolvingSymlinksInPath().path) else { continue }
         seen.insert(url.resolvingSymlinksInPath().path)
         let name = link.deletingPathExtension().lastPathComponent
         let uninstaller = name.lowercased().contains("uninstall")
         found.append(FoundProgram(name: name, url: url, fromShortcut: true, selected: !uninstaller))
      }
      for path in new.sorted() where path.lowercased().hasSuffix(".exe") {
         let url = URL(fileURLWithPath: path)
         guard !seen.contains(url.resolvingSymlinksInPath().path) else { continue }
         found.append(FoundProgram(name: url.deletingPathExtension().lastPathComponent, url: url, fromShortcut: false,
                                   selected: false))
      }
      return found
   }
}

// MARK: - Install view

struct InstallView: View {
   @ObservedObject var job: InstallJob
   @ObservedObject var bottles: BottleStore
   @ObservedObject var library: Library
   @ObservedObject var runner: Runner
   @ObservedObject var launchers: ShortcutLaunchers
   @Binding var target: UUID?
   @Binding var selection: SidebarItem?
   @State private var file: URL?
   @State private var newBottle = false
   @State private var newBottleName = ""

   var body: some View {
      VStack(alignment: .leading, spacing: 18) {
         SigningBanner(runner: runner)
         HStack(spacing: 16) {
            ZStack {
               RoundedRectangle(cornerRadius: 18).fill(Theme.gradient).frame(width: 72, height: 72)
               Image(systemName: "square.and.arrow.down.fill").font(.system(size: 32)).foregroundStyle(.white)
            }
            VStack(alignment: .leading, spacing: 4) {
               Text("Install Software").font(.system(size: 30, weight: .bold, design: .rounded))
               Text("Any Windows installer (.exe or .msi) into the bottle you choose, launchers included")
                  .foregroundStyle(.secondary)
            }
         }
         HStack(alignment: .top, spacing: 18) {
            VStack(spacing: 14) {
               fileCard
               if !job.found.isEmpty { foundCard }
            }
            .frame(width: 380)
            Card(title: runner.busyAction.map { "Running: \($0)" } ?? "Log", symbol: "text.alignleft") {
               status
               HStack {
                  Text(runner.logFile?.lastPathComponent ?? "").font(.caption).foregroundStyle(.tertiary).lineLimit(1)
                  Spacer()
                  OpenLogsButton()
               }
               LogView(runner: runner)
                  .background(.black.opacity(0.35), in: RoundedRectangle(cornerRadius: 10))
                  .frame(maxHeight: .infinity)
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
         }
         .frame(maxHeight: .infinity)
      }
      .padding(26)
   }

   private var busy: Bool { job.isWorking || runner.isBusy }

   @ViewBuilder private var status: some View {
      switch job.phase {
      case .idle:
         EmptyView()
      case .working(let text):
         HStack(spacing: 8) { ProgressView().controlSize(.small); Text(text).font(.callout) }
      case .finished(let text):
         Label(text, systemImage: "checkmark.circle.fill").font(.callout).foregroundStyle(.green)
      case .failed(let text):
         Label(text, systemImage: "xmark.octagon.fill").font(.callout).foregroundStyle(.red)
      }
   }

   private var fileCard: some View {
      Card(title: "Install from a file", symbol: "doc.badge.plus") {
         HStack {
            Button { chooseFile() } label: { Label("Choose Installer…", systemImage: "folder") }
            Text(file?.lastPathComponent ?? "an .exe or .msi").font(.caption)
               .foregroundStyle(file == nil ? .tertiary : .secondary).lineLimit(1).truncationMode(.middle)
         }
         Picker("Bottle", selection: Binding(get: { newBottle ? UUID?.some(Self.newBottleTag) : target },
                                             set: { choice in
                                                newBottle = choice == Self.newBottleTag
                                                if !newBottle { target = choice }
                                             })) {
            ForEach(bottles.choices, id: \.id) { Text($0.name).tag($0.id) }
            Divider()
            Text("New bottle…").tag(UUID?.some(Self.newBottleTag))
         }
         if newBottle {
            TextField("New bottle's name", text: $newBottleName).textFieldStyle(.roundedBorder)
         }
         Button {
            guard let file else { return }
            job.installFile(file, into: target, newBottle: newBottle ? bottles.freeName(newBottleName) : nil,
                            store: bottles, runner: runner) { _ in
               // The shortcuts it made become launchers (Setup's "Add shortcuts as launchers")
               job.took(launchers.scan(job.bottle, library: library, bottles: bottles), library: library)
            }
            newBottle = false
         } label: {
            Label("Install", systemImage: "square.and.arrow.down").frame(maxWidth: .infinity)
         }
         .buttonStyle(.borderedProminent).tint(Theme.accent)
         .disabled(busy || file == nil || (newBottle && newBottleName.trimmingCharacters(in: .whitespaces).isEmpty))
      }
   }

   private var foundCard: some View {
      Card(title: "Add to the library", symbol: "plus.rectangle.on.rectangle") {
         ScrollView {
            VStack(alignment: .leading, spacing: 8) {
               ForEach($job.found) { $program in
                  Toggle(isOn: $program.selected) {
                     VStack(alignment: .leading, spacing: 1) {
                        HStack(spacing: 4) {
                           Text(program.name)
                           if program.fromShortcut {
                              Image(systemName: "arrow.up.forward.app").font(.caption2).foregroundStyle(.secondary)
                                 .help("From a Start Menu shortcut")
                           }
                        }
                        Text(program.url.path).font(.caption2).foregroundStyle(.tertiary).lineLimit(1)
                           .truncationMode(.head)
                     }
                  }
               }
            }
         }
         .frame(maxHeight: 200)
         Button {
            if let first = job.addSelected(to: library).first { selection = .game(first.id) }
         } label: {
            Label("Add Selected to Library", systemImage: "plus").frame(maxWidth: .infinity)
         }
         .buttonStyle(.borderedProminent).tint(Theme.accent)
         .disabled(!job.found.contains(where: \.selected))
      }
   }

   private static let newBottleTag = UUID(uuidString: "00000000-0000-0000-0000-00000000B077")!

   private func chooseFile() {
      let panel = NSOpenPanel()
      panel.title = "Choose a Windows installer"
      panel.allowedContentTypes = ["exe", "msi"].compactMap { UTType(filenameExtension: $0) }
      panel.allowsMultipleSelection = false
      panel.directoryURL = Paths.home.appendingPathComponent("Downloads")
      if panel.runModal() == .OK, let url = panel.url {
         file = url
         if newBottleName.isEmpty { newBottleName = url.deletingPathExtension().lastPathComponent }
      }
   }
}
