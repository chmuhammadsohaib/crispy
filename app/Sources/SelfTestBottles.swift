// SPDX-License-Identifier: MIT
// Selftest checks for Auto graphics, bottles and installs.
import Foundation

extension SelfTest {
   /// Runs the main run loop (runs report there) until `done` or the timeout
   static func wait(_ timeout: TimeInterval, until done: () -> Bool) {
      let deadline = Date().addingTimeInterval(timeout)
      while !done() && Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.2)) }
   }

   /// Auto: the test programs' imports, the decision rules, a launcher decided by the game next to it, and a run
   /// getting the mode Auto picked
   static func autoChecks(_ runner: Runner) {
      let tests = Paths.wineRoot.appendingPathComponent("tests")
      let hello = tests.appendingPathComponent("hello-x86_64.exe"), vkprobe = tests.appendingPathComponent("vkprobe-x86_64.exe")
      let helloImports = (try? Data(contentsOf: hello)).flatMap { PEImports.dlls($0) } ?? []
      check(helloImports.contains("kernel32.dll") && PEImports.mode(helloImports) == nil,
            "the import table is read (hello-x86_64.exe imports kernel32.dll, no graphics DLL)")
      let probe = PEImports.detect(vkprobe)
      check(probe?.mode == .vulkan && probe?.sibling == false,
            "Auto: vkprobe-x86_64.exe loads vulkan-1.dll by name: Vulkan (\(PEImports.describe(.auto, probe)))")
      check(PEImports.mode(["d3d12.dll", "dxgi.dll", "d3d11.dll"])?.0 == .d3d12 &&
            PEImports.mode(["d3d11.dll", "dxgi.dll"])?.0 == .dxvk && PEImports.mode(["d3d9.dll"])?.0 == .dxvk &&
            PEImports.mode(["vulkan-1.dll", "dxgi.dll"])?.0 == .vulkan && PEImports.mode(["dxgi.dll"])?.0 == .dxvk,
            "Auto's rules: D3D12 over D3D11 and DXGI, D3D11/D3D9/DXGI to DXVK, Vulkan (with DXGI) to Vulkan")
      check(PEImports.mode(["d3d9.dll"], file: Data("LoadLibrary d3d12.dll, VULKAN-1.DLL".utf8))?.0 == .d3d12,
            "a game importing only d3d9.dll that loads d3d12.dll by name (RDR2.exe) gets D3D12 mode")
      // A launcher with no graphics imports is decided by the game executable next to it
      let launcherDir = Paths.wineRoot.appendingPathComponent("crispy-selftest-launcher")
      try? FileManager.default.removeItem(at: launcherDir)
      try? FileManager.default.createDirectory(at: launcherDir, withIntermediateDirectories: true)
      try? FileManager.default.copyItem(at: hello, to: launcherDir.appendingPathComponent("Launcher.exe"))
      try? FileManager.default.copyItem(at: vkprobe, to: launcherDir.appendingPathComponent("Game.exe"))
      try? FileManager.default.copyItem(at: hello, to: launcherDir.appendingPathComponent("unins000.exe"))
      let viaSibling = PEImports.detect(launcherDir.appendingPathComponent("Launcher.exe"))
      check(viaSibling?.mode == .vulkan && viaSibling?.exe == "Game.exe" && viaSibling?.sibling == true,
            "Auto: a launcher is decided by the game next to it (\(PEImports.describe(.auto, viaSibling)))")
      // A run: Auto resolved before launch, the mode reaching the Windows environment, the decision in the log
      let autoGame = Game(path: vkprobe.path, name: "auto")
      let autoRun = run(runner, ["run", "cmd", "/c", "echo d3d12=%KK_D3D12% dxvk=%KK_DXVK_MODE%"], game: autoGame, timeout: 120)
      check(autoRun.log.contains("d3d12=0 dxvk=0") && autoRun.log.contains("Graphics: Auto: Vulkan"),
            "an Auto launch gets the mode it detected (Vulkan) and says so in the log")
      var dxvkGame = Game(path: hello.path, name: "dxvk")
      dxvkGame.settings.graphics = .dxvk
      let dxvkRun = run(runner, ["run", hello.path], game: dxvkGame, timeout: 120)
      check(dxvkRun.status == 0 && dxvkRun.log.contains("through DXVK"), "DXVK mode reaches the wrapper (KK_DXVK_MODE; "
            + "exit \(dxvkRun.status))")
   }

   /// RetinaMode in a prefix's HKCU\Software\Wine\Mac Driver ("y"/"n", lower-cased first letter), nil without one
   static func retinaMode(_ prefix: URL) -> String? {
      guard let reg = try? String(contentsOf: prefix.appendingPathComponent("user.reg"), encoding: .utf8) else { return nil }
      var inSection = false, value: String?
      for line in reg.split(separator: "\n", omittingEmptySubsequences: false) {
         if line.hasPrefix("[") { inSection = line.hasPrefix(#"[Software\\Wine\\Mac Driver]"#); continue }
         if inSection, line.hasPrefix(#""RetinaMode"=""#) {
            value = line.dropFirst(#""RetinaMode"=""#.count).prefix(1).lowercased()
         }
      }
      return value
   }

   /// Retina per bottle: on by default (KK_RETINA=1 in a run's environment), kept in the bottle list, Default's own
   /// choice in default-bottle.json, and a run setting the prefix's RetinaMode before its Wine session starts
   static func retinaChecks(_ store: BottleStore, bottle: Bottle, firstRun: String, runner: Runner) {
      check(store.retina(bottle.id) && store.environment(bottle.id)["KK_RETINA"] == "1" &&
            store.environment(nil)["KK_RETINA"] == "1" && store.environment(nil)["WINEPREFIX"] == nil,
            "Retina is on by default: a bottle's and Default's runs get KK_RETINA=1 (Default no WINEPREFIX)")
      check(retinaMode(bottle.url) == "y" && firstRun.contains("Retina on in this prefix"),
            "a run with Retina on sets RetinaMode=y in the bottle's user.reg before its session (\(retinaMode(bottle.url) ?? "none"))")
      Runner.endSession(bottle.url)
      wait(20) { !WinePrefix.isRunning(bottle.url) }
      store.setRetina(bottle.id, false)
      check(!store.retina(bottle.id) && store.environment(bottle.id)["KK_RETINA"] == "0" &&
            BottleStore().bottles.first { $0.id == bottle.id }?.retina == false,
            "turning Retina off is saved in the bottle list (KK_RETINA=0)")
      let off = run(runner, ["run", "cmd", "/c", "echo retina off"], environment: store.environment(bottle.id), timeout: 120)
      check(off.status == 0 && retinaMode(bottle.url) == "n" && off.log.contains("Retina off in this prefix"),
            "a run with Retina off sets RetinaMode=n (\(retinaMode(bottle.url) ?? "none"))")
      Runner.endSession(bottle.url)
      wait(20) { !WinePrefix.isRunning(bottle.url) }
      // Default's choice lives next to the bottle list
      let defaultFile = Paths.defaultBottle
      let hadDefault = try? Data(contentsOf: defaultFile)
      store.setRetina(nil, false)
      check(!BottleStore().retina(nil) && store.environment(nil)["KK_RETINA"] == "0" &&
            FileManager.default.fileExists(atPath: defaultFile.path),
            "Default's Retina choice is saved next to the bottle list (default-bottle.json)")
      store.setRetina(nil, true)
      if let hadDefault { try? hadDefault.write(to: defaultFile) } else { try? FileManager.default.removeItem(at: defaultFile) }
   }

   /// Bottles (made, used, cloned, renamed, deleted, imported) and an install through the installer flow.
   /// Bottles go in the scratch root's bottles/ and the list next to the scratch library.
   static func bottleChecks(_ runner: Runner) {
      guard ProcessInfo.processInfo.environment["CRISPY_LIBRARY"] != nil else {
         print("skip bottle checks (set CRISPY_LIBRARY to a scratch file)")
         return
      }
      let fm = FileManager.default
      let hello = Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe")
      // Bottles an interrupted selftest left
      for left in (try? fm.contentsOfDirectory(at: Paths.bottlesRoot, includingPropertiesForKeys: nil)) ?? []
      where left.lastPathComponent.hasPrefix("Selftest ") {
         Runner.endSession(left)
         try? fm.removeItem(at: left)
      }
      // The first bottle list imports the prefixes next to Default (prefix-*), without moving them
      let sibling = Paths.wineRoot.appendingPathComponent("prefix-crispytest")
      try? fm.createDirectory(at: sibling, withIntermediateDirectories: true)
      fm.createFile(atPath: sibling.appendingPathComponent("system.reg").path, contents: Data())
      try? fm.removeItem(at: Paths.bottles)
      let store = BottleStore()
      let library = Library()
      let imported = store.bottles.first { WinePrefix.same($0.url, sibling) }
      check(imported?.imported == true && imported?.name == "prefix-crispytest",
            "the first bottle list imports the prefixes next to Default (prefix-crispytest)")

      // Made by `crispy.sh prefix`
      var made: Bottle?, finished = false
      store.create("Selftest Bottle", runner: runner) { made = $0; finished = true }
      wait(300) { finished }
      guard let bottle = made else {
         check(false, "a new bottle is set up by crispy.sh prefix")
         return
      }
      let syswow = (try? fm.contentsOfDirectory(atPath: bottle.url.appendingPathComponent("drive_c/windows/syswow64").path)) ?? []
      // A bottle set up in the SIP-on mode has no 32-bit part until a full-mode run adds one
      let setUpBy = (try? String(contentsOf: bottle.url.appendingPathComponent(".kk-prefix-mode"), encoding: .utf8)) ?? ""
      check(WinePrefix.isPrefix(bottle.url) && syswow.isEmpty == setUpBy.hasPrefix("noent")
            && bottle.url.deletingLastPathComponent().standardizedFileURL.path == Paths.bottlesRoot.standardizedFileURL.path,
            "a new bottle is set up by crispy.sh prefix in bottles/ (\(bottle.path))")
      check(BottleStore().bottles.contains { $0.id == bottle.id }, "the bottle list is saved and loads")

      // A game in the bottle runs in its prefix
      let inBottle = library.add(hello, name: "in bottle", bottle: bottle.id)
      let marker = bottle.url.appendingPathComponent("drive_c/crispy-bottle-marker.txt")
      let markerRun = run(runner, ["run", "cmd", "/c", "echo marker>C:\\crispy-bottle-marker.txt"], game: inBottle,
                          environment: store.environment(inBottle.bottle), timeout: 120)
      check(markerRun.status == 0 && fm.fileExists(atPath: marker.path) &&
            !fm.fileExists(atPath: Paths.prefix.appendingPathComponent("drive_c/crispy-bottle-marker.txt").path),
            "a game in a bottle runs in that bottle's prefix (C: is its drive_c)")
      library.remove(inBottle)
      retinaChecks(store, bottle: bottle, firstRun: markerRun.log, runner: runner)

      // Clone (APFS), refused while Wine runs in the source
      var cloned: Result<Bottle, Error>?
      Task { do { cloned = .success(try await store.clone(bottle.id, as: "Selftest Clone")) } catch { cloned = .failure(error) } }
      wait(300) { cloned != nil }
      guard case .success(let copy)? = cloned else {
         check(false, "a bottle is cloned (\(String(describing: cloned)))")
         return
      }
      check(WinePrefix.isPrefix(copy.url) && fm.fileExists(atPath: copy.url.appendingPathComponent("drive_c/crispy-bottle-marker.txt").path)
            && copy.path != bottle.path && copy.name == "Selftest Clone", "a bottle is cloned with what's in it (\(copy.path))")
      check(copy.retina == false && store.environment(copy.id)["KK_RETINA"] == "0" && retinaMode(copy.url) == "n",
            "a clone keeps its source's Retina choice (off) and RetinaMode")

      // Rename: the folder moves and games installed in it follow
      let appDir = copy.url.appendingPathComponent("drive_c/Program Files/Crispy Hello")
      try? fm.createDirectory(at: appDir, withIntermediateDirectories: true)
      try? fm.copyItem(at: hello, to: appDir.appendingPathComponent("hello.exe"))
      let installed = library.add(appDir.appendingPathComponent("hello.exe"), name: "installed in clone", bottle: copy.id)
      var renameError: Error?
      do { try store.rename(copy.id, to: "Selftest Renamed", library: library) } catch { renameError = error }
      let renamed = store.bottle(copy.id)
      let moved = library.games.first { $0.id == installed.id }
      check(renameError == nil && renamed?.name == "Selftest Renamed" && renamed?.url.lastPathComponent == "Selftest Renamed"
            && !fm.fileExists(atPath: copy.path) && moved?.exists == true && moved?.path.hasPrefix(renamed?.path ?? "?") == true,
            "renaming a bottle moves its folder and its games follow")

      // Busy bottles refuse clone and delete
      var sessionStatus: Int32?
      let sessionRunner = Runner()
      sessionRunner.run(["run", "cmd", "/c", "ping -n 30 127.0.0.1 >nul"], title: "busy bottle",
                        environment: store.environment(copy.id)) { sessionStatus = $0 }
      wait(20) { WinePrefix.isRunning(renamed?.url ?? copy.url) }
      // A session already running keeps its RetinaMode: the key is left alone and the run says so
      let joined = run(runner, ["run", "cmd", "/c", "echo joined"],
                       environment: store.environment(copy.id).merging(["KK_RETINA": "1"]) { $1 }, timeout: 120)
      check(joined.log.contains("keeps RetinaMode=n") && retinaMode(renamed?.url ?? copy.url) == "n",
            "a run joining a running session leaves RetinaMode as that session started (and says so)")
      var refusedDelete = false
      do { try store.delete(copy.id, library: library, permanently: true) } catch { refusedDelete = "\(error)".contains("running") }
      check(refusedDelete && store.bottle(copy.id) != nil, "a bottle with Wine running isn't deleted")
      sessionRunner.stop()
      wait(40) { sessionStatus != nil }
      wait(10) { !WinePrefix.isRunning(renamed?.url ?? copy.url) }

      // Delete for good: the folder goes, games installed in it leave the library
      let copyPath = renamed?.path ?? copy.path
      var deleteError: Error?
      do { try store.delete(copy.id, library: library, permanently: true) } catch { deleteError = error }
      check(deleteError == nil && !fm.fileExists(atPath: copyPath) && store.bottle(copy.id) == nil &&
            !library.games.contains { $0.id == installed.id }, "deleting a bottle removes it and the games installed in it")

      // A game whose extra environment sets WINEPREFIX gets that bottle; the line (and so the run) stays
      let other = Paths.wineRoot.appendingPathComponent("crispy-selftest-other-prefix")
      try? fm.createDirectory(at: other, withIntermediateDirectories: true)
      fm.createFile(atPath: other.appendingPathComponent("system.reg").path, contents: Data())
      var namesOther = library.add(hello, name: "own prefix")
      namesOther.settings.extraEnv = "# a comment\nWINEPREFIX=\(other.path)\nWINEMSYNC=1"
      library.update(namesOther)
      var namesDefault = library.add(Paths.wineRoot.appendingPathComponent("tests/hello-i686.exe"), name: "default prefix")
      namesDefault.settings.extraEnv = "WINEPREFIX=\(Paths.prefix.path)"
      library.update(namesDefault)
      store.adoptPrefixes(library)
      let adopted = library.games.first { $0.id == namesOther.id }
      let otherBottle = store.bottle(adopted?.bottle)
      var env = store.environment(adopted?.bottle)
      env.merge(adopted?.settings.environment ?? [:]) { $1 }
      check(otherBottle?.imported == true && WinePrefix.same(otherBottle?.url ?? sibling, other) &&
            adopted?.settings.extraEnv == namesOther.settings.extraEnv && env["WINEPREFIX"] == other.path,
            "a game with WINEPREFIX in its environment gets that prefix as an imported bottle, run unchanged")
      check(library.games.first { $0.id == namesDefault.id }?.bottle == nil, "WINEPREFIX naming Default's prefix stays Default")
      // Unlisting an imported bottle keeps its folder
      try? store.delete(otherBottle?.id ?? UUID(), library: library)
      check(fm.fileExists(atPath: other.appendingPathComponent("system.reg").path) && store.bottle(otherBottle?.id) == nil,
            "removing an imported bottle unlists it and keeps its folder")
      library.remove(namesOther)
      library.remove(namesDefault)

      // The installer flow: a new bottle, the installer run, its shortcut found and added to the library
      let installer = Paths.wineRoot.appendingPathComponent("tests/crispy-test-installer.exe")
      if fm.fileExists(atPath: installer.path) {
         let job = InstallJob()
         var ok: Bool?
         job.installFile(installer, into: nil, newBottle: "Selftest Install", store: store, runner: runner) { ok = $0 }
         wait(400) { ok != nil }
         let found = job.found.first { $0.name == "Crispy Test App" }
         check(ok == true && found?.fromShortcut == true && found?.selected == true &&
               found?.url.lastPathComponent == "CrispyTestApp.exe" && job.bottle != nil &&
               store.bottle(job.bottle)?.name == "Selftest Install",
               "an installer runs in a new bottle and its Start Menu shortcut is found (\(job.found.map(\.name)))")
         // Its Desktop is the bottle's own folder: the Desktop shortcut stays in the bottle, none on the Mac
         if let id = job.bottle { installedShortcutChecks(store.prefix(id), bottle: id, store: store, runner: runner) }
         let added = job.addSelected(to: library)
         if let app = added.first(where: { $0.name == "Crispy Test App" }) {
            let appRun = run(runner, ["run", app.path], game: app, environment: store.environment(app.bottle), timeout: 120)
            check(app.bottle == job.bottle && appRun.log.contains("hello from crispy test app"),
                  "the installed program is added to the library in its bottle and runs")
            library.remove(app)
         } else {
            check(false, "the installed program is added to the library")
         }
         if let id = job.bottle {
            Runner.endSession(store.prefix(id))
            try? store.delete(id, library: library, permanently: true)
            check(store.bottle(id) == nil, "the install's bottle is deleted")
         }
      } else {
         print("skip installer flow (build Tests/test-installer.c into \(installer.path))")
      }
      Runner.endSession(bottle.url)
      try? store.delete(bottle.id, library: library, permanently: true)
      check(!fm.fileExists(atPath: bottle.path), "the test bottles are gone")
      try? fm.removeItem(at: sibling)
      try? fm.removeItem(at: other)
      if let id = imported?.id { try? store.delete(id, library: library) }
   }
}
