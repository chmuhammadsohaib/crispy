// SPDX-License-Identifier: MIT
// Selftest checks for bottle dependencies, game profiles and the component manager.
import Foundation

extension SelfTest {
   /// Waits for a dependency job to finish (its rows come back through `done`)
   static func waitForDeps(_ job: DependencyJob, _ timeout: TimeInterval) {
      wait(2) { job.running }
      wait(timeout) { !job.running }
   }

   /// Dependencies: the registry reader, the catalog, the download cache (a bad copy replaced by a verified download),
   /// and installs into a new scratch bottle: a step that hangs is stopped and marked failed while the next one goes
   /// on, core fonts install and are found by their files, and a second install skips them. CRISPY_SELFTEST_DEPS=all
   /// installs every dependency and reports each.
   static func dependencyChecks(_ runner: Runner) {
      let fm = FileManager.default
      // The registry reader: keys, escapes, the Uninstall entries (32- and 64-bit) and DLL overrides
      let regDir = fm.temporaryDirectory.appendingPathComponent("crispy-selftest-reg-\(UUID().uuidString)")
      try? fm.createDirectory(at: regDir, withIntermediateDirectories: true)
      try? #"""
         WINE REGISTRY Version 2
         ;; All keys relative to \\Machine

         [Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{AAA}] 1700000000
         #time=1
         "DisplayName"="Microsoft Visual C++ 2010  x64 Redistributable - 10.0.40219"
         "DisplayVersion"="10.0.40219"

         [Software\\Wow6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{BBB}] 1700000000
         "DisplayName"="Microsoft Visual C++ 2010  x86 Redistributable - 10.0.40219"
         "Path"="C:\\Program Files\\Quote \"here\"\\x\x00e9"
         @="default"
         """#.write(to: regDir.appendingPathComponent("system.reg"), atomically: true, encoding: .utf8)
      try? #"""
         WINE REGISTRY Version 2

         [Software\\Wine\\DllOverrides] 1700000000
         "d3dx9_43"="native,builtin"
         "*xinput1_3"="builtin"
         """#.write(to: regDir.appendingPathComponent("user.reg"), atomically: true, encoding: .utf8)
      let snap = PrefixSnapshot(regDir)
      let bbb = snap.system["software\\wow6432node\\microsoft\\windows\\currentversion\\uninstall\\{bbb}"]
      check(snap.programs.count == 2 && Dependencies.hasVisualCpp(snap, "2010", x64: true) &&
            Dependencies.hasVisualCpp(snap, "2010", x64: false) && !Dependencies.hasVisualCpp(snap, "2012", x64: true) &&
            snap.override("D3DX9_43") == "native,builtin" && bbb?["path"] == "C:\\Program Files\\Quote \"here\"\\x\u{e9}" &&
            bbb?["@"] == "default",
            "the registry reader finds Uninstall entries (32/64-bit), escapes and DLL overrides")
      try? fm.removeItem(at: regDir)

      // The catalog: unique ids, https sources, recorded sizes and SHA-256s
      let all = Dependencies.all
      let files = all.flatMap(\.files)
      check(Set(all.map(\.id)).count == all.count && all.count == 10 &&
            files.allSatisfy { $0.urls.allSatisfy { $0.hasPrefix("https://") } && $0.sha256.count == 64 && $0.size > 0 },
            "10 dependencies, each download from https with its size and SHA-256 recorded (\(files.count) files)")
      // What's already in the cache (and Wine's own) verifies; a bad copy is dropped and downloaded again
      let cached = files.filter { DepCache.cached($0) != nil }
      print("info \(cached.count) of \(files.count) downloads already verified in \(DepCache.folder.path) or ~/.cache/wine")
      let probe = Dependencies.fontPackages.last!.file  // webdin32.exe, 185 KB
      let probeURL = DepCache.folder.appendingPathComponent(probe.name)
      try? fm.createDirectory(at: DepCache.folder, withIntermediateDirectories: true)
      try? Data("not the font installer".utf8).write(to: probeURL)
      let rejected = DepCache.cached(probe) == nil && !fm.fileExists(atPath: probeURL.path)
      final class Progress: @unchecked Sendable { var values: [Double] = [] }
      let seen = Progress()
      var fetched: Result<URL, Error>?
      Task { do { fetched = .success(try await DepCache.fetch(probe) { p in seen.values.append(p) }) } catch { fetched = .failure(error) } }
      wait(120) { fetched != nil }
      if case .success(let url)? = fetched {
         check(rejected && DepCache.sha256(url) == probe.sha256 && seen.values.last == 1,
               "a bad cached copy is dropped and the file downloaded again, verified, with progress")
      } else {
         check(false, "download of \(probe.name): \(String(describing: fetched))")
      }

      guard ProcessInfo.processInfo.environment["CRISPY_LIBRARY"] != nil else {
         print("skip dependency installs (set CRISPY_LIBRARY to a scratch file)")
         return
      }
      // Installs, in a new bottle under the scratch root
      let store = BottleStore()
      let library = Library()
      var made: Bottle?, finished = false
      store.create("Selftest Deps", runner: runner) { made = $0; finished = true }
      wait(300) { finished }
      guard let bottle = made else {
         check(false, "a bottle for the dependency installs is set up")
         return
      }
      let job = DependencyJob()
      job.check(bottle.id, store: store)
      wait(30) { job.rows.values.allSatisfy { $0 != .checking } }
      check(all.allSatisfy { job.rows[$0.id] == .missing }, "a new bottle has none of the dependencies "
            + "(\(job.rows.filter { $0.value != .missing }.map(\.key)))")

      // A step that hangs: stopped at its timeout, marked failed with the reason; the next dependency still installs
      Dependencies.testExtras = [Dependency(
         id: "selftest-hang", name: "Hangs", detail: "a Wine step that never finishes", files: [], timeout: 10,
         isInstalled: { _ in false }, steps: { _, _, _ in [.wine("Waiting forever", ["run", "cmd", "/c", "ping -n 120 127.0.0.1 >nul"])] })]
      let started = Date()
      job.install(bottle.id, only: ["selftest-hang", "corefonts"], store: store, library: library, runner: runner)
      waitForDeps(job, 600)
      let hang = job.rows["selftest-hang"], fonts = job.rows["corefonts"]
      check(hang?.isFailure == true && hang?.text.contains("hung") == true && Date().timeIntervalSince(started) < 400,
            "a dependency whose install hangs is stopped and marked failed (\(hang?.text ?? "nil"))")
      let fontsDir = bottle.url.appendingPathComponent("drive_c/windows/Fonts")
      let system = (try? String(contentsOf: bottle.url.appendingPathComponent("system.reg"), encoding: .utf8)) ?? ""
      check(fonts == .done && fm.fileExists(atPath: fontsDir.appendingPathComponent("webdings.ttf").path) &&
            fm.fileExists(atPath: fontsDir.appendingPathComponent("andalemo.ttf").path) &&
            system.contains("\"Webdings (TrueType)\"=\"webdings.ttf\""),
            "core fonts install after it (copied into C:\\windows\\Fonts and registered): \(fonts?.text ?? "nil")")
      Dependencies.testExtras = []

      // A second install skips what's installed (no Wine run)
      job.install(bottle.id, only: ["corefonts"], store: store, library: library, runner: runner)
      waitForDeps(job, 120)
      check(job.rows["corefonts"] == .installed && !runner.log.contains("Registering the fonts"),
            "installing again skips installed dependencies (core fonts: \(job.rows["corefonts"]?.text ?? "nil"))")

      // The environment a bottle's installs use: the Wine its games name, when they agree
      var rooted = library.add(Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe"), name: "rooted", bottle: bottle.id)
      rooted.settings.extraEnv = "CRISPY_ROOT=/tmp/other-wine"
      library.update(rooted)
      let env = DependencyJob.environment(bottle.id, store: store, library: library)
      check(env["WINEPREFIX"] == bottle.path && env["CRISPY_ROOT"] == "/tmp/other-wine" &&
            DependencyJob.environment(nil, store: store, library: library)["CRISPY_ROOT"] == nil,
            "a bottle's installs use the Wine its games use (CRISPY_ROOT), the bottle's prefix, no menu entries")
      library.remove(rooted)

      if ProcessInfo.processInfo.environment["CRISPY_SELFTEST_DEPS"] == "all" {
         job.install(bottle.id, store: store, library: library, runner: runner)
         waitForDeps(job, 4 * 3600)
         for dep in all { print("info dependency \(dep.id): \(job.rows[dep.id]?.text ?? "nil")") }
         check(all.allSatisfy { job.rows[$0.id].map { $0.isPresent || $0.isFailure } == true },
               "every dependency ends installed or failed with a reason")
         // Detection after the fact agrees, and a second run installs nothing new
         job.check(bottle.id, store: store)
         wait(60) { job.rows.values.allSatisfy { $0 != .checking } }
         let present = all.filter { job.rows[$0.id] == .installed }.map(\.id)
         print("info installed in the test bottle: \(present.joined(separator: ", "))")
         if ProcessInfo.processInfo.environment["CRISPY_SELFTEST_KEEP_DEPS_BOTTLE"] == "1" {
            print("info kept \(bottle.path)")
            return
         }
      }
      Runner.endSession(bottle.url)
      try? store.delete(bottle.id, library: library, permanently: true)
      check(!fm.fileExists(atPath: bottle.path), "the dependency test bottle is gone")
   }

   /// Game profiles: the shipped ones load (and name no local paths), matching by name, siblings, size and version,
   /// a user file replacing a shipped profile, a new game getting its profile, an existing one only when asked, and
   /// applying keeping the entry's other lines (idempotent)
   static func profileChecks() {
      let fm = FileManager.default
      let (profiles, problems) = Profiles.load()
      let fh6 = profiles.first { $0.id == "forza-horizon-6" }, rdr2 = profiles.first { $0.id == "red-dead-redemption-2" }
      check(problems.isEmpty && fh6?.source == .bundled && fh6?.graphics == .d3d12 && rdr2?.graphics == .d3d12 &&
            rdr2?.msync == true, "the shipped profiles load from the app (\(profiles.map(\.name)), problems: \(problems))")
      let local = profiles.flatMap { $0.environment ?? [] }.filter {
         $0.hasPrefix("CRISPY_ROOT=") || $0.hasPrefix("WINEPREFIX=")
      }
      check(local.isEmpty, "no shipped profile sets CRISPY_ROOT or WINEPREFIX (\(local))")
      check(fh6?.environment?.contains("KK_NGX_FG=1") == true, "the Forza Horizon 6 profile offers frame generation")

      // Matching, on copies of a test program named like the games
      let hello = Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe")
      let dir = Paths.wineRoot.appendingPathComponent("crispy-selftest-profiles")
      try? fm.removeItem(at: dir)
      for sub in ["fh6", "rdr2", "launcher-only"] { try? fm.createDirectory(at: dir.appendingPathComponent(sub), withIntermediateDirectories: true) }
      func copy(_ to: String) -> URL {
         let url = dir.appendingPathComponent(to)
         try? fm.copyItem(at: hello, to: url)
         return url
      }
      let fh6Exe = copy("fh6/ForzaHorizon6.exe"), launcher = copy("rdr2/Launcher.exe"), rdr2Exe = copy("rdr2/RDR2.exe")
      let lone = copy("launcher-only/Launcher.exe")
      check(Profiles.match(fh6Exe)?.id == "forza-horizon-6" && Profiles.match(launcher)?.id == "red-dead-redemption-2" &&
            Profiles.match(rdr2Exe)?.id == "red-dead-redemption-2" && Profiles.match(lone) == nil && Profiles.match(hello) == nil,
            "profiles match by executable name (any case) and siblings (RDR2's Launcher.exe only next to RDR2.exe)")

      // The user's folder: size and version rules, and a file replacing a shipped profile by id
      try? fm.createDirectory(at: Paths.userProfiles, withIntermediateDirectories: true)
      let size = (try? fm.attributesOfItem(atPath: hello.path))?[.size] as? Int64 ?? 0
      let userFiles = ["crispy-selftest-size.json": #"{"name": "Sized", "match": [{"exe": "hello-x86_64.exe", "size": \#(size)}], "msync": false}"#,
                       "crispy-selftest-wrongsize.json": #"{"name": "Wrong size", "match": [{"exe": "hello-x86_64.exe", "size": 1, "siblings": ["hello-i686.exe"]}]}"#,
                       "crispy-selftest-fh6.json": #"{"id": "forza-horizon-6", "name": "Forza (mine)", "match": [{"exe": "forzahorizon6.exe"}], "graphics": "Vulkan"}"#,
                       "crispy-selftest-broken.json": "{ not json"]
      for (name, text) in userFiles { try? text.write(to: Paths.userProfiles.appendingPathComponent(name), atomically: true, encoding: .utf8) }
      let user = Profiles.load()
      let sized = Profiles.match(hello)
      check(sized?.name == "Sized" && sized?.id == "crispy-selftest-size" && sized?.source == .user,
            "a user profile matches by size (a wrong-size rule doesn't, however specific): \(sized?.name ?? "none")")
      check(Profiles.match(fh6Exe)?.name == "Forza (mine)" && user.profiles.filter { $0.id == "forza-horizon-6" }.count == 1 &&
            user.problems.contains { $0.hasPrefix("crispy-selftest-broken.json") },
            "a user file replaces the shipped profile with its id; a broken file is reported, not fatal")
      // Versions: the version resource's fixed part, matched whole or by its start
      let versioned = dir.appendingPathComponent("versioned.bin")
      var blob = Data(repeating: 0, count: 64) + Data(Array("VS_VERSION_INFO".utf16).flatMap { [UInt8($0 & 0xFF), UInt8($0 >> 8)] })
      blob += Data([0, 0, 0, 0, 0xBD, 0x04, 0xEF, 0xFE, 0, 0, 1, 0, 2, 0, 1, 0, 4, 0, 3, 0]) + Data(repeating: 0, count: 32)
      try? blob.write(to: versioned)
      var rule = GameProfile.Match(exe: "versioned.bin")
      rule.version = "1.2"
      var wrong = rule
      wrong.version = "1.3"
      check(PEVersion.fileVersion(versioned) == "1.2.3.4" && Profiles.matches(rule, versioned) && !Profiles.matches(wrong, versioned)
            && PEVersion.fileVersion(hello) == nil, "a version rule matches the file version or its start (1.2 of 1.2.3.4)")
      for name in userFiles.keys { try? fm.removeItem(at: Paths.userProfiles.appendingPathComponent(name)) }

      // A new game gets its profile; adding it again changes nothing
      let library = Library()
      let added = library.add(fh6Exe)
      let env = added.settings.environment(mode: .d3d12)
      check(added.profile == "forza-horizon-6" && added.settings.graphics == .d3d12 && added.settings.msync == .on &&
            env["VKD3D_SHADER_MODEL"] == "6_6" && env["NVAPI_STUB_GPU"] == "1" && env["WINEMSYNC"] == "1" &&
            env["DXVK_CONFIG"] == "dxgi.maxDeviceMemory=8192;dxgi.maxSharedMemory=8192" &&
            env["WINEDLLOVERRIDES"]?.hasSuffix("vcruntime140,vcruntime140_1=n,b") == true &&
            added.settings.extraEnv.hasPrefix("# Profile: Forza Horizon 6\n"),
            "a game added to the library gets its profile (graphics, msync, environment, DLL overrides)")
      check(Library().games.first { $0.id == added.id }?.profile == "forza-horizon-6", "the profile is saved with the entry")
      library.remove(added)
      // An entry made before the profile matched keeps its settings when added again
      var plain = library.add(lone)
      plain.settings.extraEnv = "KEEP=1"
      library.update(plain)
      try? fm.copyItem(at: hello, to: dir.appendingPathComponent("launcher-only/RDR2.exe"))
      let again = library.add(lone)
      check(again.profile == nil && again.settings.extraEnv == "KEEP=1" && Profiles.match(lone)?.id == "red-dead-redemption-2",
            "an existing entry isn't changed when its profile appears (Apply profile does it)")
      library.remove(again)

      // Applying to an entry with lines of its own: its other lines stay, the same variables are replaced, msync's
      // line goes (the choice sets it), the overrides aren't doubled, and applying twice is applying once
      var live = GameSettings()
      live.extraEnv = """
         # My own settings
         CRISPY_ROOT=/opt/other-crispy
         WINEPREFIX=/opt/other-crispy/prefix
         WINEMSYNC=1
         KEEP_THIS=1
         VKD3D_SHADER_MODEL=6_5
         VKD3D_SHADER_CACHE_PATH=C:\\ProgramData\\Crispier\\vkd3d\\mine
         WINEDLLOVERRIDES=concrt140,msvcp140,msvcp140_1,msvcp140_2,msvcp140_atomic_wait,msvcp140_codecvt_ids,vccorlib140,vcomp140,vcruntime140,vcruntime140_1=n,b
         """
      if let fh6 {
         let once = live.applying(fh6), twice = once.applying(fh6)
         let lines = once.extraEnv.split(separator: "\n").map(String.init)
         let env = once.environment(mode: .d3d12)
         check(once == twice && env["CRISPY_ROOT"] == "/opt/other-crispy" && env["KEEP_THIS"] == "1" &&
               env["VKD3D_SHADER_MODEL"] == "6_6" && env["VKD3D_SHADER_CACHE_PATH"]?.hasSuffix("mine") == true &&
               lines.filter { $0.hasPrefix("WINEDLLOVERRIDES=") }.count == 1 && !lines.contains("WINEMSYNC=1") &&
               lines.first == "# My own settings" && once.msync == .on,
               "applying a profile keeps the entry's other lines, replaces the same variables, once")
      }
      try? fm.removeItem(at: dir)
   }

   /// The wrapper's D3D12-mode defaults that profiles rely on: vkd3d-proton's cache in a folder per driver, an explicit cache path kept, and NVAPI's GPU for Streamline games only.
   static func d3d12DefaultsChecks(_ runner: Runner) {
      let fm = FileManager.default
      let hello = Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe")
      let cacheRoot = Paths.prefix.appendingPathComponent("drive_c/ProgramData/Crispier/vkd3d")
      let driverName = URL(fileURLWithPath: ProcessInfo.processInfo.environment["KK_DRIVER"]
                              ?? Paths.wineRoot.appendingPathComponent("driver").path).lastPathComponent
      _ = run(runner, ["prefix"], timeout: 300)
      try? fm.removeItem(at: cacheRoot)
      try? fm.createDirectory(at: cacheRoot, withIntermediateDirectories: true)
      var game = Game(path: hello.path, name: "d3d12 defaults")
      game.settings.graphics = .d3d12
      let plain = run(runner, ["run", "cmd", "/c", "echo cache=%VKD3D_SHADER_CACHE_PATH% nvapi=%NVAPI_STUB_GPU%"], game: game, timeout: 120)
      check(plain.log.contains("cache=C:\\ProgramData\\Crispier\\vkd3d\\\(driverName) nvapi=%NVAPI_STUB_GPU%"),
            "D3D12 mode: vkd3d-proton's cache in a folder per driver (\(driverName)), no NVAPI GPU "
            + "for a game without Streamline")
      var explicit = game
      explicit.settings.extraEnv = "VKD3D_SHADER_CACHE_PATH=C:\\mine"
      let kept = run(runner, ["run", "cmd", "/c", "echo cache=%VKD3D_SHADER_CACHE_PATH%"], game: explicit, timeout: 120)
      check(kept.log.contains("cache=C:\\mine"), "an explicit VKD3D_SHADER_CACHE_PATH is kept")
      // A game shipping Streamline (sl.interposer.dll next to it) gets NVAPI's GPU in D3D12 mode with the DLSS identity
      let slDir = Paths.wineRoot.appendingPathComponent("crispy-selftest-streamline")
      try? fm.removeItem(at: slDir)
      try? fm.createDirectory(at: slDir, withIntermediateDirectories: true)
      let slExe = slDir.appendingPathComponent("game.exe")
      try? fm.copyItem(at: hello, to: slExe)
      fm.createFile(atPath: slDir.appendingPathComponent("sl.interposer.dll").path, contents: Data())
      var slGame = Game(path: slExe.path, name: "streamline")
      slGame.settings.graphics = .d3d12
      let sl = run(runner, ["run", slExe.path], game: slGame, timeout: 120)
      slGame.settings.dlssIdentity = false
      let apple = run(runner, ["run", slExe.path], game: slGame, timeout: 120)
      check(sl.log.contains("NVAPI presents the NVIDIA GPU (NVAPI_STUB_GPU=1)") && !apple.log.contains("NVAPI presents"),
            "D3D12 mode: a Streamline game gets NVAPI's GPU with the DLSS identity, not without it")
      try? fm.removeItem(at: slDir)
   }

   /// The component manager against a scratch copy of the live components: versions, dates and hashes, the backups
   /// that hold each, Restore refused while a game runs, Restore (replaced, re-signed, the old files backed up first)
   /// and Back Up Now. The live components are only read.
   static func componentChecks() {
      let fm = FileManager.default
      let live = ComponentLayout.live
      for component in Component.all(live) {
         let info = ComponentManager.info(component, live)
         print("info live \(component.name): \(info.version ?? "-") \(info.date.map { "\($0)" } ?? "-") sha256 \(info.sha ?? "-")"
               + (info.missing.isEmpty ? "" : " missing \(info.missing)"))
      }
      let base = Paths.wineRoot.appendingPathComponent("crispy-selftest-components")
      try? fm.removeItem(at: base)
      let layout = ComponentLayout.scratch(home: base.appendingPathComponent("home"), wineRoot: base.appendingPathComponent("root"),
                                           backups: base.appendingPathComponent("backups"))
      // The scratch copy: every live file there is, and a stand-in wine that prints a version
      let liveFiles = Component.all(live).flatMap(\.files), scratchFiles = Component.all(layout).flatMap(\.files)
      for (from, to) in zip(liveFiles, scratchFiles) where fm.fileExists(atPath: from.target.path) {
         try? fm.createDirectory(at: to.target.deletingLastPathComponent(), withIntermediateDirectories: true)
         try? fm.copyItem(at: from.target, to: to.target)
      }
      let wine = layout.install.appendingPathComponent("bin/wine")
      try? "#!/bin/sh\necho wine-11.21-crispytest\n".write(to: wine, atomically: true, encoding: .utf8)
      try? fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: wine.path)
      let components = Component.all(layout)
      func component(_ id: String) -> Component { components.first { $0.id == id }! }
      let infos = Dictionary(uniqueKeysWithValues: components.map { ($0.id, ComponentManager.info($0, layout)) })
      check(infos["crispier"]?.version?.contains("(git-") == true && infos["dxvk"]?.version?.hasPrefix("v") == true &&
            infos["fex"]?.version?.hasPrefix("FEX-") == true && infos["wine"]?.version == "wine-11.21-crispytest" &&
            components.allSatisfy { infos[$0.id]?.missing.isEmpty == true && infos[$0.id]?.sha?.count == 12 },
            "components listed with version, date and hash (\(components.map { "\($0.id): \(infos[$0.id]?.version ?? "-")" }))")

      // A backup with an older driver and another d3d12.dll; a folder with nothing of ours isn't listed
      let older = [ComponentLayout.live.driver.appendingPathComponent("libvulkan_crispier.dylib"),
                   URL(fileURLWithPath: "/opt/homebrew/lib/libvulkan.1.dylib")].first { fm.fileExists(atPath: $0.path) }
      let set = layout.backups.appendingPathComponent("20990101-000000")
      try? fm.createDirectory(at: set.appendingPathComponent("arm64"), withIntermediateDirectories: true)
      try? fm.createDirectory(at: set.appendingPathComponent("vkd3d-arm64x"), withIntermediateDirectories: true)
      if let older { try? fm.copyItem(at: older.resolvingSymlinksInPath(), to: set.appendingPathComponent("arm64/libvulkan_crispier.dylib")) }
      try? fm.copyItem(at: layout.dxvk.appendingPathComponent("dxgi.dll"), to: set.appendingPathComponent("vkd3d-arm64x/d3d12.dll"))
      try? fm.createDirectory(at: layout.backups.appendingPathComponent("saves-only"), withIntermediateDirectories: true)
      try? "notes".write(to: layout.backups.appendingPathComponent("saves-only/README"), atomically: true, encoding: .utf8)
      let sets = ComponentManager.backups(layout)
      check(sets.map(\.id) == ["20990101-000000"] && sets.first?.parts["crispier"]?.count == 1 &&
            sets.first?.parts["vkd3d"]?.count == 1 && sets.first?.parts["dxvk"] == nil,
            "backups are listed with the components they hold (\(sets.map { "\($0.id): \($0.parts.keys.sorted())" }))")
      guard let backup = sets.first else { return }

      let driver = component("crispier").files[0].target
      let current = DepCache.sha256(driver)
      var refused = false
      do { _ = try ComponentManager.restore(component("crispier"), from: backup, layout) { _ in true } } catch { refused = "\(error)".contains("running") }
      check(refused && DepCache.sha256(driver) == current, "Restore is refused while a game runs, and nothing changes")

      var restoreError: Error?
      var text = ""
      do { text = try ComponentManager.restore(component("crispier"), from: backup, layout) { _ in false } } catch { restoreError = error }
      var signStatus: Int32 = -1
      ComponentManager.output("/usr/bin/codesign", ["-v", driver.path], status: &signStatus)
      let saved = ((try? fm.contentsOfDirectory(atPath: layout.backups.path)) ?? []).first { $0.hasSuffix("-before-restore") }
      let savedDriver = saved.map { layout.backups.appendingPathComponent("\($0)/arm64/libvulkan_crispier.dylib") }
      // Signing again changes the file: compare with the backup's file signed the same way
      let signedCopy = base.appendingPathComponent("signed-copy.dylib")
      try? fm.copyItem(at: set.appendingPathComponent("arm64/libvulkan_crispier.dylib"), to: signedCopy)
      ComponentManager.output("/usr/bin/codesign", ["-f", "-s", "-", "-i", "libvulkan_crispier", signedCopy.path])
      check(restoreError == nil && DepCache.sha256(driver) == DepCache.sha256(signedCopy)
            && signStatus == 0 && !fm.fileExists(atPath: driver.path + ".new") && savedDriver.flatMap { DepCache.sha256($0) } == current,
            "Restore replaces the driver (signed again, no .new left) after backing up the one in use: \(restoreError.map { "\($0)" } ?? text)")
      let core = component("vkd3d").files[1].target, coreBefore = DepCache.sha256(core)
      _ = try? ComponentManager.restore(component("vkd3d"), from: backup, layout) { _ in false }
      check(DepCache.sha256(component("vkd3d").files[0].target) == DepCache.sha256(layout.dxvk.appendingPathComponent("dxgi.dll")) &&
            DepCache.sha256(core) == coreBefore, "Restore puts back only the files the backup holds (d3d12.dll, not d3d12core.dll)")

      // Back Up Now: every component's files, in the older backups' layout, listed as one backup with all of them
      var folder: URL?
      do { folder = try ComponentManager.backUp(components, layout) } catch { print("back up: \(error)") }
      let listed = ComponentManager.backups(layout).first { $0.id == folder?.lastPathComponent }
      check(folder?.lastPathComponent.hasPrefix("components-") == true &&
            fm.fileExists(atPath: folder?.appendingPathComponent("arm64/libvulkan_crispier.dylib").path ?? "/none") &&
            fm.fileExists(atPath: folder?.appendingPathComponent("vkd3d-arm64x/d3d12core.dll").path ?? "/none") &&
            fm.fileExists(atPath: folder?.appendingPathComponent("install/libarm64ecfex.dll").path ?? "/none") &&
            listed?.parts.count == components.count,
            "Back Up Now copies every component into one new backup (\(listed?.parts.keys.sorted() ?? []))")
      try? fm.removeItem(at: base)
   }
}
