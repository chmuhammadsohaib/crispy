// SPDX-License-Identifier: MIT
// The Wine menu in the menu bar: Wine's own programs (winecfg, regedit, Control Panel, ...) in a bottle, started
// through crispy.sh as Crispy starts any program; the bottle's C: drive, folder and drive letters in Finder; a
// simulated restart, an update and Quit All. It acts on the selected game's bottle (Default when it is the only
// bottle); otherwise each bottle is a submenu.
import AppKit
import SwiftUI

// MARK: - Wine's programs

/// One of Wine's own programs, or a bottle-wide operation run through crispy.sh
enum WineTool: String, CaseIterable, Identifiable {
   case configuration, registry, controlPanel, taskManager, commandPrompt, explorer, uninstaller, restart, update

   var id: String { rawValue }

   var title: String {
      switch self {
      case .configuration: return "Wine Configuration"
      case .registry: return "Registry Editor"
      case .controlPanel: return "Control Panel"
      case .taskManager: return "Task Manager"
      case .commandPrompt: return "Command Prompt"
      case .explorer: return "File Explorer"
      case .uninstaller: return "Uninstall or Change Programs"
      case .restart: return "Simulate Restart"
      case .update: return "Update Bottle"
      }
   }

   /// What crispy.sh is given. A console program needs wineconsole for a window of its own (the run's output is
   /// the log). Update is the wrapper's `prefix`: wineboot -u with Mono and Gecko kept from asking to be downloaded,
   /// then Crispy's own setup (FEX, DLL overrides, the DLSS runtime), as New Bottle does.
   var arguments: [String] {
      switch self {
      case .configuration: return ["run", "winecfg"]
      case .registry: return ["run", "regedit"]
      case .controlPanel: return ["run", "control"]
      case .taskManager: return ["run", "taskmgr"]
      case .commandPrompt: return ["run", "wineconsole", "cmd"]
      case .explorer: return ["run", "winefile"]
      case .uninstaller: return ["run", "uninstaller"]
      case .restart: return ["run", "wineboot", "-r"]
      case .update: return ["prefix"]
      }
   }

   var help: String {
      switch self {
      case .configuration: return "winecfg: Windows version, libraries (DLL overrides), graphics, drives and audio"
      case .registry: return "regedit"
      case .controlPanel: return "control"
      case .taskManager: return "taskmgr: the bottle's Windows processes"
      case .commandPrompt: return "cmd in a console window"
      case .explorer: return "winefile: the bottle's drives as Windows sees them"
      case .uninstaller: return "uninstaller: the bottle's installed programs"
      case .restart: return "wineboot -r: what Windows does at a restart (pending renames, RunOnce); programs keep running"
      case .update: return "wineboot -u and Crispy's setup (FEX, DLL overrides, DLSS runtime), as Set up prefix does"
      }
   }

   /// A window the user closes (an error after it opened is the program's own, in its log); restart and update end
   /// by themselves
   var interactive: Bool { self != .restart && self != .update }

   /// The menu's title while it runs in a bottle (restart and update, which run once at a time)
   var runningTitle: String { self == .update ? "Updating Bottle…" : "Restarting…" }
}

/// A Wine program's run in a bottle: what Runner.run is given
struct WineToolCommand {
   let arguments: [String]
   let environment: [String: String]
   let title: String
}

extension WineTool {
   /// The run in a bottle: the environment its installs run with (WINEPREFIX, the Wine its games use), Plain graphics
   /// (Wine's built-in D3D), Game Mode left as it is, started in C:\ (a console's prompt, the file manager's folder),
   /// and the msync mode of a Wine session already running there (`sessionMsync`), so the program joins it instead of
   /// being refused
   func command(bottleName: String, prefix: URL, base: [String: String], sessionMsync: Bool?) -> WineToolCommand {
      var env = base.merging(GameSettings().environment(mode: .plain)) { _, new in new }
      env["KK_GAME_MODE"] = "system"
      env["KK_WORKDIR"] = prefix.appendingPathComponent("drive_c").path
      if let sessionMsync { env["WINEMSYNC"] = sessionMsync ? "1" : "0" }
      return WineToolCommand(arguments: arguments, environment: env, title: "\(title) (\(bottleName))")
   }
}

// MARK: - Running them

/// Why a Wine program didn't start, shown as an alert
struct WineToolFailure {
   let title: String
   let message: String
}

@MainActor
final class WineTools: ObservableObject {
   @Published var failure: WineToolFailure?
   /// Restarts and updates running, per bottle
   @Published private(set) var running: Set<String> = []
   /// One Runner per program started, so several run at once; each run keeps its own log file
   private var runners: [UUID: Runner] = [:]
   /// An interactive program that exits with an error this soon never opened its window
   static let startupWindow: TimeInterval = 10

   /// A bottle's drive letters as winecfg's Drives tab sets them: dosdevices' `x:` links and the macOS folders they
   /// name (relative links resolved), in letter order
   nonisolated static func drives(_ prefix: URL) -> [(letter: String, target: URL)] {
      let dir = prefix.appendingPathComponent("dosdevices")
      let fm = FileManager.default
      let names = (try? fm.contentsOfDirectory(atPath: dir.path)) ?? []
      return names.filter { $0.count == 2 && $0.hasSuffix(":") && $0.first?.isLetter == true }.sorted().compactMap { name in
         guard let link = try? fm.destinationOfSymbolicLink(atPath: dir.appendingPathComponent(name).path) else { return nil }
         let target = link.hasPrefix("/") ? URL(fileURLWithPath: link) : dir.appendingPathComponent(link)
         return (name.uppercased(), target.standardizedFileURL)
      }
   }

   /// The command for a tool in a bottle (the running session's msync read here: call it off the main thread)
   nonisolated static func command(_ tool: WineTool, bottleName: String, prefix: URL,
                                   base: [String: String]) -> WineToolCommand {
      tool.command(bottleName: bottleName, prefix: prefix, base: base, sessionMsync: WineSession.sessionMsync(prefix))
   }

   private static func key(_ tool: WineTool, _ id: UUID?) -> String { "\(tool.rawValue) \(id?.uuidString ?? "default")" }

   /// Whether a restart or update runs in the bottle
   func isRunning(_ tool: WineTool, in id: UUID?) -> Bool { running.contains(Self.key(tool, id)) }

   /// Starts a Wine program in the bottle, in a Runner of its own
   func launch(_ tool: WineTool, in id: UUID?, bottles: BottleStore, library: Library) {
      let prefix = bottles.prefix(id), name = bottles.name(id)
      guard !isRunning(tool, in: id) else { return }
      guard WinePrefix.isPrefix(prefix) else {
         failure = WineToolFailure(title: "\(tool.title) can't start in \(name)",
                                   message: "\(prefix.path) isn't a set-up Wine prefix (no system.reg).")
         return
      }
      let base = DependencyJob.environment(id, store: bottles, library: library)
      let busy = Self.key(tool, id)
      if !tool.interactive { running.insert(busy) }
      Task.detached {
         let command = Self.command(tool, bottleName: name, prefix: prefix, base: base)
         await MainActor.run { self.start(tool, command, busy: busy, bottles: bottles) }
      }
   }

   private func start(_ tool: WineTool, _ command: WineToolCommand, busy: String, bottles: BottleStore) {
      let key = UUID(), runner = Runner()
      runners[key] = runner
      let started = Date()
      runner.run(command.arguments, title: command.title, environment: command.environment) { [weak self] status in
         guard let self else { return }
         self.runners[key] = nil
         self.running.remove(busy)
         bottles.refreshRunning()
         if status != 0 && (!tool.interactive || Date().timeIntervalSince(started) < Self.startupWindow) {
            self.failure = WineToolFailure(title: "\(command.title) ended with an error (exit \(status))",
                                           message: Self.reason(runner.log, logFile: runner.logFile))
         }
      }
      // The session's wineserver is up a moment after the program starts
      Task {
         try? await Task.sleep(nanoseconds: 3_000_000_000)
         bottles.refreshRunning()
      }
   }

   /// What the log says went wrong: the wrapper's error lines, else its last lines, and where the full log is
   nonisolated static func reason(_ log: String, logFile: URL?) -> String {
      let lines = log.split(whereSeparator: \.isNewline).map(String.init)
         .filter { !$0.hasPrefix("▶︎") && !$0.hasPrefix("—") && !$0.trimmingCharacters(in: .whitespaces).isEmpty }
      let errors = lines.filter { $0.hasPrefix("error:") || $0.hasPrefix("could not start") || $0.contains("not found at") }
      let shown = (errors.isEmpty ? Array(lines.suffix(3)) : errors).joined(separator: "\n")
      let file = logFile.map { "\n\nLog: \($0.lastPathComponent) (Open Logs Folder in the Wine menu)" } ?? ""
      return (shown.isEmpty ? "It printed nothing." : shown) + file
   }
}

// MARK: - The menu

/// What the Wine menu acts on, published by Crispy's window (focusedSceneValue)
struct WineMenuContext {
   let tools: WineTools
   let bottles: BottleStore
   let library: Library
   let selection: SidebarItem?
   /// Shows the Bottles page, asking there to quit every program in the bottle (its own confirmation and output)
   let quitAll: (UUID?) -> Void

   /// The bottle the menu acts on: the selected game's, or Default when it is the only bottle; nil when the menu
   /// lists every bottle instead
   @MainActor
   static func target(_ selection: SidebarItem?, library: Library, bottles: BottleStore) -> UUID?? {
      if case .game(let id)? = selection, let game = library.games.first(where: { $0.id == id }) {
         return .some(bottles.bottle(game.bottle)?.id)
      }
      return bottles.bottles.isEmpty ? .some(nil) : nil
   }
}

struct WineMenuKey: FocusedValueKey {
   typealias Value = WineMenuContext
}

extension FocusedValues {
   var wineMenu: WineMenuContext? {
      get { self[WineMenuKey.self] }
      set { self[WineMenuKey.self] = newValue }
   }
}

struct WineCommands: Commands {
   @FocusedValue(\.wineMenu) private var context

   var body: some Commands {
      CommandMenu("Wine") {
         if let context {
            WineMenu(context: context, tools: context.tools, bottles: context.bottles, library: context.library)
         } else {
            Text("Open Crispy's window to use Wine's programs")
         }
      }
   }
}

struct WineMenu: View {
   let context: WineMenuContext
   @ObservedObject var tools: WineTools
   @ObservedObject var bottles: BottleStore
   @ObservedObject var library: Library

   var body: some View {
      if let target = WineMenuContext.target(context.selection, library: library, bottles: bottles) {
         Text("Bottle: \(bottles.name(target))")
         items(target, shortcuts: true)
      } else {
         ForEach(bottles.choices, id: \.id) { choice in
            Menu(WinePrefix.isPrefix(bottles.prefix(choice.id)) ? choice.name : "\(choice.name) (not set up)") {
               items(choice.id, shortcuts: false)
            }
         }
      }
      Divider()
      Button("Open Logs Folder") {
         try? FileManager.default.createDirectory(at: Paths.logs, withIntermediateDirectories: true)
         NSWorkspace.shared.open(Paths.logs)
      }
      .help("Every run's log, the Wine programs' too (\((Paths.logs.path as NSString).abbreviatingWithTildeInPath))")
   }

   /// Everything for one bottle. Shortcuts only where the menu acts on one bottle (in per-bottle submenus they would
   /// repeat); none of them is taken by macOS or Crispy's other menus.
   @ViewBuilder
   private func items(_ id: UUID?, shortcuts: Bool) -> some View {
      let prefix = bottles.prefix(id)
      let ready = WinePrefix.isPrefix(prefix)
      let drive = prefix.appendingPathComponent("drive_c")
      ForEach([WineTool.configuration, .registry, .controlPanel, .taskManager, .commandPrompt, .explorer, .uninstaller]) {
         tool in
         toolButton(tool, id, ready: ready)
            .keyboardShortcut(shortcuts ? shortcut(tool) : nil)
      }
      Divider()
      Button("Open C: Drive in Finder") { NSWorkspace.shared.open(drive) }
         .disabled(!FileManager.default.fileExists(atPath: drive.path))
         .keyboardShortcut(shortcuts ? KeyboardShortcut("c", modifiers: [.command, .shift]) : nil)
      Button("Show Bottle Folder in Finder") { NSWorkspace.shared.activateFileViewerSelecting([prefix]) }
         .disabled(!FileManager.default.fileExists(atPath: prefix.path))
      Menu("Drives") {
         let drives = WineTools.drives(prefix)
         ForEach(drives, id: \.letter) { drive in
            Button("\(drive.letter)  \((drive.target.path as NSString).abbreviatingWithTildeInPath)") {
               NSWorkspace.shared.open(drive.target)
            }
            .disabled(!FileManager.default.fileExists(atPath: drive.target.path))
            .help("Open in Finder")
         }
         if drives.isEmpty { Text("No drive letters") }
         Divider()
         Button("Change in Wine Configuration…") { launch(.configuration, id) }
            .help("winecfg's Drives tab")
      }
      .disabled(!ready)
      Divider()
      toolButton(.restart, id, ready: ready)
      toolButton(.update, id, ready: ready)
      Button("Quit All Apps…") { context.quitAll(id) }
         .disabled(!bottles.running.contains(id))
         .help("End every Wine program in this bottle, and its wineserver")
   }

   private func toolButton(_ tool: WineTool, _ id: UUID?, ready: Bool) -> some View {
      let running = tools.isRunning(tool, in: id)
      return Button(running ? tool.runningTitle : tool.title) { launch(tool, id) }
         .disabled(!ready || running)
         .help(tool.help)
   }

   private func shortcut(_ tool: WineTool) -> KeyboardShortcut? {
      switch tool {
      case .configuration: return KeyboardShortcut(",", modifiers: [.command, .shift])
      case .registry: return KeyboardShortcut("r", modifiers: [.command, .shift])
      default: return nil
      }
   }

   private func launch(_ tool: WineTool, _ id: UUID?) {
      tools.launch(tool, in: id, bottles: bottles, library: library)
   }
}
