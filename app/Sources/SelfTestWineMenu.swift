// SPDX-License-Identifier: MIT
// Selftest section for the Wine menu (CRISPY_SELFTEST_ONLY=winemenu): what each Wine program's run is given (the
// wrapper's arguments, the bottle's prefix and environment, Plain graphics, the running session's msync), the bottle
// the menu acts on, drive letters, a missing prefix refused and the error text. Nothing here starts Wine.
import Foundation

extension SelfTest {
   static func wineMenuChecks() {
      guard ProcessInfo.processInfo.environment["CRISPY_LIBRARY"] != nil else {
         print("skip Wine menu checks (set CRISPY_LIBRARY to a scratch file)")
         return
      }
      let fm = FileManager.default
      let expected: [WineTool: [String]] = [
         .configuration: ["run", "winecfg"], .registry: ["run", "regedit"], .controlPanel: ["run", "control"],
         .taskManager: ["run", "taskmgr"], .commandPrompt: ["run", "wineconsole", "cmd"],
         .explorer: ["run", "winefile"], .uninstaller: ["run", "uninstaller"], .restart: ["run", "wineboot", "-r"],
         .update: ["prefix"],
      ]
      check(WineTool.allCases.allSatisfy { expected[$0] == $0.arguments },
            "each Wine program is a crispy.sh run of Wine's own tool (Update: the wrapper's prefix)")
      check(WineTool.allCases.filter { !$0.interactive } == [.restart, .update],
            "restart and update end by themselves; the others are windows")

      let store = BottleStore(), library = Library(), tools = WineTools()
      let root = Paths.wineRoot.appendingPathComponent("crispy-selftest-winemenu")
      try? fm.removeItem(at: root)
      if store.bottles.isEmpty {
         check(WineMenuContext.target(.bottles, library: library, bottles: store) == .some(nil),
               "with Default the only bottle, the menu acts on it")
      }
      let prefix = fakePrefix(root.appendingPathComponent("Menu Bottle"))
      let bottle = store.importPrefix(prefix, name: "Selftest Menu")
      let hello = Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe")
      let inBottle = prefix.appendingPathComponent("drive_c/Program Files/Menu Game.exe")
      let inDefault = root.appendingPathComponent("Default Game.exe")
      try? fm.copyItem(at: hello, to: inBottle)
      try? fm.copyItem(at: hello, to: inDefault)
      var game = library.add(inBottle, bottle: bottle.id)
      let defaultGame = library.add(inDefault)
      check(WineMenuContext.target(.game(game.id), library: library, bottles: store) == .some(bottle.id),
            "with a game selected, the menu acts on its bottle")
      check(WineMenuContext.target(.game(defaultGame.id), library: library, bottles: store) == .some(nil),
            "a game in Default: the menu acts on Default")
      check(WineMenuContext.target(.bottles, library: library, bottles: store) == nil,
            "nothing selected and several bottles: a submenu per bottle")

      // A bottle's run: its prefix, Plain graphics, Game Mode left alone, no menu entries
      let base = DependencyJob.environment(bottle.id, store: store, library: library)
      let cfg = WineTools.command(.configuration, bottleName: bottle.name, prefix: prefix, base: base)
      check(cfg.arguments == ["run", "winecfg"] && cfg.title == "Wine Configuration (Selftest Menu)",
            "winecfg runs through the wrapper, titled with its bottle (\(cfg.title))")
      check(cfg.environment["WINEPREFIX"] == prefix.path, "a bottle's program gets its WINEPREFIX")
      check(cfg.environment["KK_D3D12"] == "0" && cfg.environment["KK_DXVK_MODE"] == "0"
               && cfg.environment["KK_D3D12_DLSS"] == nil,
            "Wine's programs run in Plain mode (Wine's built-in D3D)")
      check(cfg.environment["KK_GAME_MODE"] == "system", "Wine's programs leave Game Mode as it is")
      check(cfg.environment["KK_WORKDIR"] == prefix.appendingPathComponent("drive_c").path, "Wine's programs start in C:\\")
      check(cfg.environment["WINEDLLOVERRIDES"]?.contains("winemenubuilder.exe=d") == true,
            "no Mac menu entries from Wine's programs")
      check(cfg.environment["WINEMSYNC"] == nil, "with nothing running in the bottle, msync is the wrapper's setting")
      let defaultCommand = WineTools.command(.registry, bottleName: BottleStore.defaultName, prefix: Paths.prefix,
                                             base: DependencyJob.environment(nil, store: store, library: library))
      check(defaultCommand.environment["WINEPREFIX"] == nil && defaultCommand.arguments == ["run", "regedit"],
            "Default's regedit gets no WINEPREFIX (the wrapper's own prefix, as Default's games)")
      // A running session's msync is joined, whichever the wrapper's setting
      let joinOn = WineTool.taskManager.command(bottleName: bottle.name, prefix: prefix, base: base, sessionMsync: true)
      let joinOff = WineTool.taskManager.command(bottleName: bottle.name, prefix: prefix,
                                                 base: base.merging(["WINEMSYNC": "1"]) { $1 }, sessionMsync: false)
      check(joinOn.environment["WINEMSYNC"] == "1" && joinOff.environment["WINEMSYNC"] == "0",
            "a program joins the msync mode of the session running in its bottle")
      // The Wine the bottle's games use
      game.settings.extraEnv = "CRISPY_ROOT=/opt/selftest-wine"
      library.update(game)
      let other = WineTools.command(.update, bottleName: bottle.name, prefix: prefix,
                                    base: DependencyJob.environment(bottle.id, store: store, library: library))
      check(other.environment["CRISPY_ROOT"] == "/opt/selftest-wine" && other.arguments == ["prefix"],
            "a bottle whose games name another Wine updates with that Wine")

      // Drive letters: dosdevices' x: links only (not com1 or the raw device x::), relative links resolved
      try? fm.createSymbolicLink(atPath: prefix.appendingPathComponent("dosdevices/com1").path, withDestinationPath: "/dev/null")
      try? fm.createSymbolicLink(atPath: prefix.appendingPathComponent("dosdevices/d::").path, withDestinationPath: "/dev/null")
      try? fm.createSymbolicLink(atPath: prefix.appendingPathComponent("dosdevices/e:").path, withDestinationPath: root.path)
      let drives = WineTools.drives(prefix)
      check(drives.map(\.letter) == ["C:", "E:", "Z:"] &&
               drives.first?.target.path == prefix.appendingPathComponent("drive_c").path &&
               drives.last?.target.path == "/",
            "drive letters and their folders (\(drives.map { "\($0.letter) \($0.target.path)" }.joined(separator: ", ")))")

      // A bottle that isn't set up is refused before anything starts
      let empty = root.appendingPathComponent("Not Set Up")
      try? fm.createDirectory(at: empty, withIntermediateDirectories: true)
      let unset = store.importPrefix(empty, name: "Selftest Unset")
      tools.launch(.registry, in: unset.id, bottles: store, library: library)
      check(tools.failure?.message.contains("isn't a set-up Wine prefix") == true,
            "a Wine program in a bottle with no prefix is refused with a message")

      // The error shown: the wrapper's error line, else the last lines, and the log's name
      let log = URL(fileURLWithPath: "/tmp/Registry Editor (Default)-20270102-010203.log")
      let refused = WineTools.reason("▶︎ Registry Editor (Default)\n==> driver: x\nerror: Wine is running in this "
                                        + "prefix with msync on\n\n— Registry Editor (Default) finished (exit 1)\n", logFile: log)
      let quiet = WineTools.reason("▶︎ x\none\ntwo\nthree\nfour\n— x finished (exit 5)\n", logFile: nil)
      check(refused.hasPrefix("error: Wine is running in this prefix with msync on") && refused.contains(log.lastPathComponent)
               && quiet == "two\nthree\nfour",
            "a failed start shows the wrapper's error (or the last lines) and the log file")

      library.remove(game)
      library.remove(defaultGame)
      store.bottles.removeAll { $0.id == bottle.id || $0.id == unset.id }
      try? fm.removeItem(at: root)
   }
}
