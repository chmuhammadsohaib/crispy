// SPDX-License-Identifier: MIT
// Selftest sections for shortcuts as launchers (CRISPY_SELFTEST_ONLY=shortcuts), Quit All (quit), several programs in
// one bottle at once and what they must agree on (multi), and Auto's plain mode for launchers (plain).
import Foundation

/// Writes .lnk files the way Windows, Wine and installers do, for the parser checks
enum ShellLinkWriter {
   struct Spec {
      var idList: String?  // C:\Program Files\Game\Game.exe as ID list items
      var localBase: String?  // LinkInfo local base path
      var unicodeInfo = true  // LinkInfo with the Unicode fields
      var suffix = ""  // LinkInfo common path suffix
      var arguments: String?
      var workingDir: String?
      var iconLocation: String?
      var iconIndex: Int32 = 0
      var relativePath: String?
      var name: String?
      var unicode = true
      var countNul = false  // string counts that include a NUL, as MSI writes them
      var envTarget: String?  // EnvironmentVariableDataBlock
   }

   private static func le16(_ v: Int) -> [UInt8] { [UInt8(v & 0xFF), UInt8(v >> 8 & 0xFF)] }
   private static func le32(_ v: Int) -> [UInt8] { (0 ..< 4).map { UInt8(v >> ($0 * 8) & 0xFF) } }
   private static func ansi(_ s: String) -> [UInt8] { Array(s.data(using: .windowsCP1252) ?? Data()) + [0] }
   private static func wide(_ s: String) -> [UInt8] { Array(s.data(using: .utf16LittleEndian) ?? Data()) + [0, 0] }

   static func data(_ spec: Spec) -> Data {
      var flags = 0
      var body: [UInt8] = []
      if let path = spec.idList {
         flags |= ShellLinkParser.hasLinkTargetIDList
         var items: [UInt8] = []
         // My Computer
         let myComputer: [UInt8] = [0xE0, 0x4F, 0xD0, 0x20, 0xEA, 0x3A, 0x69, 0x10, 0xA2, 0xD8, 0x08, 0x00, 0x2B, 0x30,
                                    0x30, 0x9D]
         items += le16(20) + [0x1F, 0x50] + myComputer
         let parts = path.split(separator: "\\").map(String.init)
         var drive = Array((parts[0] + "\\").utf8)
         drive += [UInt8](repeating: 0, count: 22 - drive.count)
         items += le16(25) + [0x2F] + drive
         for (i, part) in parts.dropFirst().enumerated() {
            let isFile = i == parts.count - 2
            var short = Array(String(part.uppercased().prefix(8)).utf8) + [0]
            if short.count % 2 == 1 { short.append(0) }
            let long = wide(part)
            var ext: [UInt8] = le16(0) + le16(9) + le32(0xBEEF_0004) + le32(0) + le32(0) + le16(0x2E)
            ext += le16(0) + [UInt8](repeating: 0, count: 16) + le16(0) + le32(0) + le32(0) + long + le16(14)
            let extSize = ext.count
            ext.replaceSubrange(0 ..< 2, with: le16(extSize))
            var item: [UInt8] = [isFile ? 0x32 : 0x31, 0] + le32(1234) + le32(0) + le16(isFile ? 0x20 : 0x10) + short + ext
            item = le16(item.count + 2) + item
            items += item
         }
         items += le16(0)
         body += le16(items.count) + items
      }
      if let base = spec.localBase {
         flags |= ShellLinkParser.hasLinkInfo
         let header = spec.unicodeInfo ? 0x24 : 0x1C
         let volume: [UInt8] = le32(0x11) + le32(3) + le32(0x1234) + le32(0x10) + [0]
         let baseA = ansi(base), suffixA = ansi(spec.suffix)
         let volumeOffset = header, baseOffset = volumeOffset + volume.count
         let suffixOffset = baseOffset + baseA.count
         var tail = volume + baseA + suffixA
         var unicodeFields: [UInt8] = []
         if spec.unicodeInfo {
            let baseW = wide(base), suffixW = wide(spec.suffix)
            let baseWOffset = suffixOffset + suffixA.count
            unicodeFields = le32(baseWOffset) + le32(baseWOffset + baseW.count)
            tail += baseW + suffixW
         }
         let headerBytes = le32(header) + le32(1) + le32(volumeOffset) + le32(baseOffset) + le32(0) + le32(suffixOffset)
            + unicodeFields
         let info = headerBytes + tail
         body += le32(info.count + 4) + info
      }
      func str(_ s: String?, _ flag: Int) {
         guard let s else { return }
         flags |= flag
         let text = spec.countNul ? s + "\0" : s
         let bytes = spec.unicode ? Array(text.data(using: .utf16LittleEndian) ?? Data())
            : Array(text.data(using: .windowsCP1252) ?? Data())
         body += le16(spec.unicode ? bytes.count / 2 : bytes.count) + bytes
      }
      if spec.unicode { flags |= ShellLinkParser.isUnicode }
      str(spec.name, ShellLinkParser.hasName)
      str(spec.relativePath, ShellLinkParser.hasRelativePath)
      str(spec.workingDir, ShellLinkParser.hasWorkingDir)
      str(spec.arguments, ShellLinkParser.hasArguments)
      str(spec.iconLocation, ShellLinkParser.hasIconLocation)
      if let env = spec.envTarget {
         flags |= ShellLinkParser.hasExpString
         var a = ansi(env); a += [UInt8](repeating: 0, count: 260 - a.count)
         var w = wide(env); w += [UInt8](repeating: 0, count: 520 - w.count)
         body += le32(0x314) + le32(0xA000_0001) + a + w
      }
      body += le32(0)  // terminal block
      let clsid: [UInt8] = [0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46]
      var header = le32(0x4C) + clsid + le32(flags) + le32(0x20) + [UInt8](repeating: 0, count: 24) + le32(1234)
      header += le32(Int(UInt32(bitPattern: spec.iconIndex))) + le32(1) + le16(0) + [UInt8](repeating: 0, count: 10)
      return Data(header + body)
   }

   static func write(_ spec: Spec, to url: URL) {
      try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
      try? data(spec).write(to: url)
   }
}

extension SelfTest {
   /// A fake prefix (registry file, C: and Z: links, a user whose Desktop links out of it, as Wine makes them)
   static func fakePrefix(_ root: URL, user: String = "crispy") -> URL {
      let fm = FileManager.default
      try? fm.removeItem(at: root)
      let drive = root.appendingPathComponent("drive_c")
      for dir in ["windows/system32", "Program Files", "ProgramData/Microsoft/Windows/Start Menu/Programs",
                  "users/\(user)/AppData/Roaming/Microsoft/Windows/Start Menu/Programs", "users/Public/Desktop",
                  "users/\(user)/Saved Games"] {
         try? fm.createDirectory(at: drive.appendingPathComponent(dir), withIntermediateDirectories: true)
      }
      fm.createFile(atPath: root.appendingPathComponent("system.reg").path, contents: Data())
      try? fm.createDirectory(at: root.appendingPathComponent("dosdevices"), withIntermediateDirectories: true)
      try? fm.createSymbolicLink(atPath: root.appendingPathComponent("dosdevices/c:").path, withDestinationPath: "../drive_c")
      try? fm.createSymbolicLink(atPath: root.appendingPathComponent("dosdevices/z:").path, withDestinationPath: "/")
      // The Mac's folders, as Wine links them (a stand-in "Mac home" next to it)
      let mac = root.deletingLastPathComponent().appendingPathComponent(root.lastPathComponent + "-mac")
      try? fm.removeItem(at: mac)
      for name in ["Desktop", "Documents"] {
         try? fm.createDirectory(at: mac.appendingPathComponent(name), withIntermediateDirectories: true)
         try? fm.createSymbolicLink(atPath: drive.appendingPathComponent("users/\(user)/\(name)").path,
                                    withDestinationPath: mac.appendingPathComponent(name).path)
      }
      return root
   }

   static func shortcutChecks() {
      let fm = FileManager.default
      let scratch = Paths.wineRoot.appendingPathComponent("crispy-selftest-shortcuts")
      try? fm.removeItem(at: scratch)
      try? fm.createDirectory(at: scratch, withIntermediateDirectories: true)

      // Real shortcuts: Wine/CrossOver-made ones (CRISPY_SELFTEST_LNK_DIR: copies kept with the test)
      let real = ProcessInfo.processInfo.environment["CRISPY_SELFTEST_LNK_DIR"].map { URL(fileURLWithPath: $0) }
      let expected: [(String, String)] = [
         ("Epic Games Launcher.lnk", #"C:\Program Files\Epic Games\Launcher\Portal\Binaries\Win64\EpicGamesLauncher.exe"#),
         ("Steam.lnk", #"C:\Program Files (x86)\Steam\steam.exe"#),
         ("Rockstar Games Launcher.lnk", #"C:\Program Files\Rockstar Games\Launcher\LauncherPatcher.exe"#),
         ("Launcher.lnk", #"Z:\Volumes\External\Red Dead Redemption 2\Launcher.exe"#),
      ]
      if let real {
         for (file, target) in expected {
            let url = real.appendingPathComponent(file)
            guard fm.fileExists(atPath: url.path) else { print("skip real shortcut \(file) (not in \(real.path))"); continue }
            let link = ShellLinkParser.parse(url)
            check(link?.target == target && !(link?.workingDir ?? "").contains("\0"),
                  "real shortcut \(file) -> \(link?.target ?? "nil") (working folder \(link?.workingDir ?? "none"))")
         }
         let epic = ShellLinkParser.parse(real.appendingPathComponent("Epic Games Launcher.lnk"))
         check(epic?.description == "Launch the Epic Games Launcher" && epic?.workingDir == #"C:\Program Files\Epic Games\"#,
               "the Epic shortcut's description and working folder are read without their NULs")
         let rockstar = ShellLinkParser.parse(real.appendingPathComponent("Rockstar Games Launcher.lnk"))
         check(WindowsPath.normalize(rockstar?.iconLocation ?? "", user: nil)
               == #"C:\Program Files\Rockstar Games\Launcher\LauncherPatcher.exe"#,
               "a doubled backslash in an icon path counts as one")
         let stray = ShellLinkParser.parse(real.appendingPathComponent("Mac Desktop Epic Games Launcher.lnk"))
         check(stray?.target == expected[0].1, "the stray shortcut Wine left on the Mac's Desktop is a Wine .lnk to Epic's launcher")
         let web = ShellLinkParser.parse(real.appendingPathComponent("Steam Support Center.url"))
         check(web?.target == nil && web?.url == "http://support.steampowered.com/", "a .url to a web page names no program")
      } else {
         print("skip real shortcuts (CRISPY_SELFTEST_LNK_DIR unset)")
      }

      // Generated shortcuts: every way the format can name the target
      let target = #"C:\Program Files\Crispy Game\Game.exe"#
      typealias Spec = ShellLinkWriter.Spec
      let cases: [(String, Spec, String?)] = [
         ("LinkInfo with Unicode paths", Spec(localBase: target), target),
         ("LinkInfo ANSI only", Spec(localBase: target, unicodeInfo: false), target),
         ("LinkInfo base and suffix", Spec(localBase: #"C:\Program Files\"#, suffix: #"Crispy Game\Game.exe"#), target),
         ("ID list only (long names)", Spec(idList: target), target),
         ("environment-variable target", Spec(envTarget: #"%ProgramFiles%\Crispy Game\Game.exe"#), #"%ProgramFiles%\Crispy Game\Game.exe"#),
         ("ANSI strings", Spec(localBase: target, unicodeInfo: false, arguments: "-a", unicode: false), target),
      ]
      for (what, spec, want) in cases {
         check(ShellLinkParser.parse(ShellLinkWriter.data(spec))?.target == want, "generated .lnk: \(what)")
      }
      var full = Spec(localBase: target)
      full.arguments = #"-vulkan "-path=C:\My Games""#
      full.workingDir = #"C:\Program Files\Crispy Game"#
      full.iconLocation = #"%ProgramFiles%\Crispy Game\game.ico"#
      full.iconIndex = -101
      full.name = "A comment"
      full.countNul = true
      let parsed = ShellLinkParser.parse(ShellLinkWriter.data(full))
      check(parsed?.arguments == full.arguments && parsed?.workingDir == full.workingDir &&
            parsed?.iconLocation == full.iconLocation && parsed?.iconIndex == -101 && parsed?.description == "A comment",
            "arguments, working folder, icon (and index) and comment, NUL-counted strings too")
      check(ShellLinkParser.parse(Data("not a shortcut".utf8)) == nil &&
            ShellLinkParser.parse(Data([0x4C, 0, 0, 0] + [UInt8](repeating: 0, count: 80))) == nil,
            "a file that isn't a shortcut is refused")
      let whole = ShellLinkWriter.data(full)
      for cut in stride(from: 0, to: whole.count, by: 7) { _ = ShellLinkParser.parse(whole.prefix(cut)) }
      check(true, "truncated shortcuts (every 7 bytes) don't crash the parser")
      let fileURL = ShellLinkParser.parseURL(Data("[InternetShortcut]\r\nURL=file:///C:/Games/My%20Game/Game.exe\r\nIconFile=C:\\Games\\g.ico\r\n".utf8))
      check(fileURL?.target == #"C:\Games\My Game\Game.exe"# && fileURL?.iconLocation == #"C:\Games\g.ico"#,
            "a .url naming a local program (file:///) gives its path")
      let steamURL = ShellLinkParser.parseURL(Data("[InternetShortcut]\nURL=steam://rungameid/123\n".utf8))
      check(steamURL?.target == nil && steamURL?.url == "steam://rungameid/123", "a steam:// .url names no program")

      // Paths: drive links, case, environment variables, Z:
      let prefix = fakePrefix(scratch.appendingPathComponent("bottle"))
      let gameDir = prefix.appendingPathComponent("drive_c/Program Files/Crispy Game")
      try? fm.createDirectory(at: gameDir, withIntermediateDirectories: true)
      let hello = Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe")
      try? fm.copyItem(at: hello, to: gameDir.appendingPathComponent("Game.exe"))
      let exe = gameDir.appendingPathComponent("Game.exe").resolvingSymlinksInPath()
      func unix(_ w: String, user: String? = "crispy") -> String? { WindowsPath.unixURL(w, in: prefix, user: user)?.resolvingSymlinksInPath().path }
      check(unix(target) == exe.path, "C:\\ path -> the bottle's drive_c")
      check(unix(#"c:\PROGRAM FILES\crispy game\GAME.EXE"#) == exe.path, "Windows paths are found without regard to case")
      check(unix(#""C:\Program Files\Crispy Game\Game.exe""#) == exe.path && unix(#"\\?\C:\Program Files\Crispy Game\Game.exe"#) == exe.path,
            "quotes and the \\\\?\\ prefix are dropped")
      check(unix(#"%ProgramFiles%\Crispy Game\Game.exe"#) == exe.path, "%ProgramFiles% is expanded")
      check(unix(#"%USERPROFILE%\Saved Games"#) == prefix.appendingPathComponent("drive_c/users/crispy/Saved Games").resolvingSymlinksInPath().path,
            "%USERPROFILE% is the shortcut's user")
      check(unix("Z:" + exe.path.replacingOccurrences(of: "/", with: "\\")) == exe.path, "Z: is the Mac's root")
      check(unix(#"Q:\nowhere.exe"#) == nil || !fm.fileExists(atPath: unix(#"Q:\nowhere.exe"#) ?? "/nonexistent"),
            "an unmapped drive names nothing that exists")

      // The bottle's Desktop: a folder of its own; Documents stays linked; the Mac's folder is left alone
      let macDesktop = scratch.appendingPathComponent("bottle-mac/Desktop")
      fm.createFile(atPath: macDesktop.appendingPathComponent("mac-file.txt").path, contents: Data("x".utf8))
      check(ShellFolders.isLinked(prefix, "Desktop"), "a new prefix's Desktop links to the Mac's (as Wine makes it)")
      let changed = ShellFolders.makeLocal(prefix)
      let desktop = prefix.appendingPathComponent("drive_c/users/crispy/Desktop")
      let desktopType = (try? fm.attributesOfItem(atPath: desktop.path))?[.type] as? FileAttributeType
      check(changed == ["crispy/Desktop"] && desktopType == .typeDirectory && !ShellFolders.isLinked(prefix, "Desktop") &&
            ShellFolders.isLinked(prefix, "Documents") && fm.fileExists(atPath: macDesktop.appendingPathComponent("mac-file.txt").path),
            "the bottle's Desktop becomes its own folder; Documents stays linked; the Mac's Desktop is untouched")
      check(ShellFolders.makeLocal(prefix).isEmpty, "making the Desktop local again changes nothing")

      // Import: shortcuts become entries, deduplicated, uninstallers/web links/Windows' own skipped
      let record = scratch.appendingPathComponent("shortcuts.json")
      let launchers = ShortcutLaunchers(record: record)
      let store = BottleStore()
      let bottle = store.importPrefix(prefix, name: "Selftest Shortcuts")
      let library = Library()
      let existingExe = gameDir.appendingPathComponent("Existing.exe")
      try? fm.copyItem(at: hello, to: existingExe)
      var existing = library.add(existingExe, name: "Existing entry", bottle: nil)
      existing.settings.extraEnv = "KEEP=1"
      library.update(existing)
      let startMenu = prefix.appendingPathComponent("drive_c/ProgramData/Microsoft/Windows/Start Menu/Programs")
      let userMenu = prefix.appendingPathComponent("drive_c/users/crispy/AppData/Roaming/Microsoft/Windows/Start Menu/Programs")
      var gameSpec = Spec(localBase: target)
      gameSpec.arguments = "-windowed"
      gameSpec.workingDir = #"C:\Program Files\Crispy Game"#
      ShellLinkWriter.write(gameSpec, to: startMenu.appendingPathComponent("Crispy Game/Crispy Game.lnk"))
      ShellLinkWriter.write(gameSpec, to: desktop.appendingPathComponent("Crispy Game.lnk"))
      ShellLinkWriter.write(Spec(localBase: #"C:\Program Files\Crispy Game\unins000.exe"#),
                            to: startMenu.appendingPathComponent("Crispy Game/Uninstall Crispy Game.lnk"))
      try? fm.copyItem(at: hello, to: gameDir.appendingPathComponent("unins000.exe"))
      try? Data("[InternetShortcut]\nURL=https://example.com/\n".utf8).write(to: startMenu.appendingPathComponent("Crispy Game/Website.url"))
      ShellLinkWriter.write(Spec(localBase: #"C:\windows\system32\notepad.exe"#), to: userMenu.appendingPathComponent("Notepad.lnk"))
      try? fm.copyItem(at: hello, to: prefix.appendingPathComponent("drive_c/windows/system32/notepad.exe"))
      ShellLinkWriter.write(Spec(localBase: #"C:\Program Files\Crispy Game\Existing.exe"#),
                            to: prefix.appendingPathComponent("drive_c/users/Public/Desktop/Existing.lnk"))
      ShellLinkWriter.write(Spec(localBase: #"C:\Program Files\Later\Later.exe"#), to: userMenu.appendingPathComponent("Later.lnk"))
      try? Data("[InternetShortcut]\nURL=file:///C:/Program%20Files/Crispy%20Game/Tool.exe\n".utf8)
         .write(to: userMenu.appendingPathComponent("Crispy Tool.url"))
      try? fm.copyItem(at: hello, to: gameDir.appendingPathComponent("Tool.exe"))
      // Software in the bottle linked to the Mac's Desktop before: never read from there
      ShellLinkWriter.write(Spec(localBase: target), to: macDesktop.appendingPathComponent("Mac Side.lnk"))
      let added = launchers.scan(bottle.id, library: library, bottles: store, force: true)
      let names = Set(added.map(\.name))
      let game = added.first { $0.name == "Crispy Game" }
      check(names == ["Crispy Game", "Crispy Tool"], "shortcuts become library entries, one per program (\(names.sorted()))")
      check(game?.bottle == bottle.id && game?.settings.arguments == "-windowed" && game?.settings.graphics == .auto &&
            game?.shortcut != nil && WinePrefix.same(URL(fileURLWithPath: game?.path ?? "/"), exe),
            "an entry has the shortcut's name, bottle, arguments, its program and graphics Auto")
      check(library.games.first { $0.id == existing.id }?.settings.extraEnv == "KEEP=1" &&
            library.games.filter { ShortcutScan.key($0.path) == ShortcutScan.key(existingExe.path) }.count == 1,
            "a shortcut to a program already in the library leaves that entry as it is")
      check(!library.games.contains { $0.name.contains("Uninstall") || $0.name == "Website" || $0.name == "Notepad" ||
                                      $0.name == "Mac Side" },
            "uninstallers, web links, Windows' own programs and the Mac's Desktop are skipped")
      let again = launchers.scan(bottle.id, library: library, bottles: store, force: true)
      check(again.isEmpty, "a second scan adds nothing")
      if let game { library.remove(game) }
      check(launchers.scan(bottle.id, library: library, bottles: store, force: true).isEmpty &&
            !library.games.contains { $0.name == "Crispy Game" }, "an entry removed by the user isn't added back")
      // A shortcut whose program isn't there yet is added once it is (installed later, or its disk mounted)
      let laterDir = prefix.appendingPathComponent("drive_c/Program Files/Later")
      try? fm.createDirectory(at: laterDir, withIntermediateDirectories: true)
      try? fm.copyItem(at: hello, to: laterDir.appendingPathComponent("Later.exe"))
      let later = launchers.scan(bottle.id, library: library, bottles: store, force: true)
      check(later.map(\.name) == ["Later"], "a shortcut to a program installed later is added then")
      // Uninstalled: the entry stays, shown as missing
      try? fm.removeItem(at: laterDir)
      _ = launchers.scan(bottle.id, library: library, bottles: store, force: true)
      let laterEntry = library.games.first { $0.name == "Later" }
      check(laterEntry != nil && laterEntry?.exists == false, "an uninstalled program's entry stays, marked missing")
      check(ShortcutLaunchers(record: record).scan(bottle.id, library: library, bottles: store, force: true).isEmpty,
            "the record of taken shortcuts is saved")

      // Watching: a shortcut written while the bottle is watched is added a moment later
      launchers.watch(bottle.id, library: library, bottles: store)
      RunLoop.main.run(until: Date().addingTimeInterval(1))
      try? fm.copyItem(at: hello, to: gameDir.appendingPathComponent("Watched.exe"))
      ShellLinkWriter.write(Spec(localBase: #"C:\Program Files\Crispy Game\Watched.exe"#),
                            to: startMenu.appendingPathComponent("Watched Game.lnk"))
      wait(15) { library.games.contains { $0.name == "Watched Game" } }
      check(library.games.contains { $0.name == "Watched Game" && $0.bottle == bottle.id },
            "a shortcut made while the bottle is watched becomes an entry")
      launchers.unwatch(bottle.id)
      // Turned off: nothing is added
      ShellLinkWriter.write(Spec(localBase: #"C:\Program Files\Crispy Game\Watched.exe"#), to: desktop.appendingPathComponent("Off.lnk"))
      check(ShortcutLaunchers.enabled || launchers.scan(bottle.id, library: library, bottles: store).isEmpty,
            "with the switch off, scans add nothing")
      for game in library.games where game.bottle == bottle.id || game.id == existing.id { library.remove(game) }
      try? store.delete(bottle.id, library: library)
      try? fm.removeItem(at: scratch)
   }

   /// Auto's plain mode: launchers and web-view apps; games keep theirs
   static func plainChecks() {
      let fm = FileManager.default
      let dir = Paths.wineRoot.appendingPathComponent("crispy-selftest-plainmode")
      try? fm.removeItem(at: dir)
      let tests = Paths.wineRoot.appendingPathComponent("tests")
      func place(_ source: String, _ relative: String) -> URL {
         let url = dir.appendingPathComponent(relative)
         try? fm.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
         try? fm.copyItem(at: tests.appendingPathComponent(source), to: url)
         return url
      }
      let epic = place("vkprobe-x86_64.exe", "Epic/EpicGamesLauncher.exe")
      check(PEImports.detect(epic)?.mode == .plain, "a known launcher (EpicGamesLauncher.exe) runs plain even with a graphics import")
      let app = place("hello-x86_64.exe", "App/App.exe")
      fm.createFile(atPath: dir.appendingPathComponent("App/libcef.dll").path, contents: Data())
      check(PEImports.detect(app)?.mode == .plain, "an app with CEF beside it runs plain (\(PEImports.detect(app)?.found ?? "nil"))")
      let webview = place("hello-x86_64.exe", "WV/Tool.exe")
      try? fm.createDirectory(at: dir.appendingPathComponent("WV/Tool.exe.WebView2/EBWebView"), withIntermediateDirectories: true)
      fm.createFile(atPath: dir.appendingPathComponent("WV/WebView2Loader.dll").path, contents: Data())
      check(PEImports.detect(webview)?.mode == .plain, "an app with WebView2Loader.dll beside it runs plain")
      let game = place("vkprobe-x86_64.exe", "Game/Game.exe")
      fm.createFile(atPath: dir.appendingPathComponent("Game/libcef.dll").path, contents: Data())
      check(PEImports.detect(game)?.mode == .vulkan, "a Vulkan game with CEF beside it stays Vulkan")
      let stub = place("hello-x86_64.exe", "Stub/Launcher.exe")
      _ = place("vkprobe-x86_64.exe", "Stub/TheGame.exe")
      let big = dir.appendingPathComponent("Stub/TheGame.exe")
      if let handle = try? FileHandle(forWritingTo: big) { handle.seekToEndOfFile(); handle.write(Data(count: 2_000_000)); try? handle.close() }
      fm.createFile(atPath: dir.appendingPathComponent("Stub/libcef.dll").path, contents: Data())
      check(PEImports.detect(stub)?.mode == .vulkan, "a game's launcher stub beside a bigger game stays the game's mode")
      var settings = GameSettings()
      settings.graphics = .plain
      check(settings.environment["KK_D3D12"] == "0" && settings.environment["KK_DXVK_MODE"] == "0",
            "Plain chosen for a game runs Wine's built-in D3D")
      let saved = try? JSONDecoder().decode(GameSettings.self, from: JSONEncoder().encode(settings))
      check(saved?.graphics == .plain, "Plain survives saving")
      try? fm.removeItem(at: dir)
   }

   /// Two programs in one bottle at once: separate logs, Stop ends only its own program (and what it started); and
   /// what a second program must share with the bottle's session (msync, Wine)
   static func multiChecks() {
      let a = Runner(), b = Runner()
      var aStatus: Int32?, bStatus: Int32?
      let gameA = Game(path: Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe").path, name: "app A")
      var gameB = Game(path: Paths.wineRoot.appendingPathComponent("tests/hello-i686.exe").path, name: "app B")
      gameB.settings.extraEnv = "CRISPY_APP=B"
      endSession()
      a.run(["run", "cmd", "/c", "echo A-START & ping -n 60 127.0.0.1 >nul & echo A-END"], title: "app A", game: gameA) {
         aStatus = $0
      }
      wait(60) { a.log.contains("A-START") }
      b.run(["run", "cmd", "/c", "echo B-START %CRISPY_APP% & ping -n 60 127.0.0.1 >nul & echo B-END"], title: "app B",
            game: gameB) { bStatus = $0 }
      wait(60) { b.log.contains("B-START") }
      check(a.isBusy && b.isBusy && a.log.contains("A-START") && b.log.contains("B-START B"),
            "two programs run in one bottle at once (a second run into a running prefix works)")
      check(!a.log.contains("B-START") && !b.log.contains("A-START"), "each program has its own live log")
      // The processes of each run, found through the run group
      let pingsBefore = runPings()
      check(Responsibility.available && pingsBefore.count >= 2,
            "each run's programs are found, re-parented ones too (\(pingsBefore.count) ping processes)")
      a.stop()
      wait(30) { aStatus != nil }
      RunLoop.main.run(until: Date().addingTimeInterval(1))
      check(aStatus != nil && bStatus == nil && b.isBusy && WinePrefix.isRunning(Paths.prefix),
            "Stop ends that program only: the other keeps running, and the bottle's Wine session stays")
      check(runPings().count == pingsBefore.count - 1, "what the stopped program started (ping.exe) ended with it")
      // A run that can't join the session: msync differs, or another Wine
      var other = Game(path: gameA.path, name: "msync on")
      other.settings.extraEnv = "WINEMSYNC=1"
      let conflict = WineSession.conflict(prefix: Paths.prefix, env: other.settings.environment, bottleName: "Default")
      check(conflict?.contains("all msync or none") == true, "Crispy tells a second program with the other msync mode why it can't start")
      let refused = run(Runner(), ["run", gameA.path], game: other, timeout: 60)
      check(refused.status == 1 && refused.log.contains("a Wine session is all msync or none"),
            "the wrapper refuses it too, with the message (exit \(refused.status))")
      let root2 = Paths.wineRoot.appendingPathComponent("crispy-selftest-root2")
      let fm = FileManager.default
      try? fm.removeItem(at: root2)
      try? fm.createDirectory(at: root2.appendingPathComponent("install/bin"), withIntermediateDirectories: true)
      let realBin = Paths.wineRoot.appendingPathComponent("install/bin").resolvingSymlinksInPath()
      for name in (try? fm.contentsOfDirectory(atPath: realBin.path)) ?? [] {
         try? fm.createSymbolicLink(atPath: root2.appendingPathComponent("install/bin/\(name)").path,
                                    withDestinationPath: realBin.appendingPathComponent(name).path)
      }
      try? fm.createSymbolicLink(atPath: root2.appendingPathComponent("install/lib").path,
                                 withDestinationPath: Paths.wineRoot.appendingPathComponent("install/lib").resolvingSymlinksInPath().path)
      var otherWine = Game(path: gameA.path, name: "other Wine")
      otherWine.settings.extraEnv = "CRISPY_ROOT=\(root2.path)\nWINEPREFIX=\(Paths.prefix.path)"
      let wineConflict = WineSession.conflict(prefix: Paths.prefix, env: otherWine.settings.environment, bottleName: "Default")
      check(wineConflict?.contains("must use the same Wine") == true, "Crispy tells a program on another Wine why it can't start")
      let refusedWine = run(Runner(), ["run", gameA.path], game: otherWine, timeout: 60)
      check(refusedWine.status == 1 && refusedWine.log.contains("must use the same Wine"),
            "the wrapper refuses a program on another Wine (exit \(refusedWine.status))")
      check(WineSession.conflict(prefix: Paths.prefix, env: [:], bottleName: "Default") == nil,
            "a program that matches the session can join it")
      try? fm.removeItem(at: root2)
      b.stop()
      wait(30) { bStatus != nil }
      check(bStatus != nil, "the second program stops too")
      endSession()
   }

   /// ping.exe processes of Crispy runs (each found through its run group: responsible is a Crispy helper)
   static func runPings() -> [pid_t] {
      let me = Bundle.main.executableURL?.resolvingSymlinksInPath().path
      return ProcessScan.allPids().filter { pid in
         guard ProcessScan.firstArgument(pid)?.lowercased().contains("ping") == true,
               let group = Responsibility.responsible(for: pid), group != pid else { return false }
         return ProcessScan.path(group).map { URL(fileURLWithPath: $0).resolvingSymlinksInPath().path } == me
      }
   }

   /// Quit All Apps for one bottle, then Quit All Bottles, on scratch bottles (never the user's)
   static func quitChecks(_ runner: Runner) {
      let fm = FileManager.default
      let second = Paths.wineRoot.appendingPathComponent("crispy-selftest-quit")
      if !WinePrefix.isPrefix(second) {
         try? fm.createDirectory(at: second, withIntermediateDirectories: true)
         let setup = run(runner, ["prefix"], environment: ["WINEPREFIX": second.path], timeout: 400)
         Runner.endSession(second, now: false)
         check(setup.status == 0 && WinePrefix.isPrefix(second), "a second scratch bottle is set up")
      }
      endSession()
      let one = Runner(), two = Runner(), three = Runner()
      var s1: Int32?, s2: Int32?, s3: Int32?
      let game = Game(path: Paths.wineRoot.appendingPathComponent("tests/hello-x86_64.exe").path, name: "quit")
      one.run(["run", "cmd", "/c", "ping -n 90 127.0.0.1 >nul"], title: "quit 1", game: game) { s1 = $0 }
      wait(60) { WinePrefix.isRunning(Paths.prefix) }
      RunLoop.main.run(until: Date().addingTimeInterval(3))
      two.run(["run", "cmd", "/c", "ping -n 90 127.0.0.1 >nul"], title: "quit 2", game: game) { s2 = $0 }
      three.run(["run", "cmd", "/c", "ping -n 90 127.0.0.1 >nul"], title: "quit 3", game: game,
                environment: ["WINEPREFIX": second.path]) { s3 = $0 }
      wait(60) { WinePrefix.isRunning(second) }
      RunLoop.main.run(until: Date().addingTimeInterval(4))
      check(one.isBusy && two.isBusy && three.isBusy, "three programs run in two scratch bottles")
      var quit: Bool?
      Task.detached { let r = WineSession.quitAll(Paths.prefix); await MainActor.run { quit = r } }
      wait(40) { s1 != nil && s2 != nil && quit != nil }
      let ended = quit ?? false
      check(ended && s1 != nil && s2 != nil && !WinePrefix.isRunning(Paths.prefix) && s3 == nil && three.isBusy &&
            WinePrefix.isRunning(second), "Quit All Apps ends every program of that bottle and its wineserver, no other "
            + "(ended \(ended), exits \(s1 ?? -999)/\(s2 ?? -999)/\(s3 ?? -999), running \(WinePrefix.isRunning(Paths.prefix))"
            + "/\(WinePrefix.isRunning(second)))")
      // Quit All Bottles: every bottle with Wine running
      let running = [Paths.prefix, second].filter { WinePrefix.isRunning($0) }
      var allQuit: Bool?
      Task.detached {
         var ok = true
         for prefix in running { ok = WineSession.quitAll(prefix) && ok }
         let result = ok
         await MainActor.run { allQuit = result }
      }
      wait(40) { s3 != nil && allQuit != nil }
      let allEnded = allQuit ?? false
      check(allEnded && s3 != nil && !WinePrefix.isRunning(second),
            "Quit All Bottles ends the rest (ended \(allEnded), exit \(s3 ?? -999), \(running.count) running)")
      check(WineSession.quitAll(second), "Quit All on a bottle with nothing running does nothing")
      try? fm.removeItem(at: second)
   }

   /// After the test installer ran in a new bottle: its shortcuts, Desktop one included, are in the bottle (not on
   /// the Mac's Desktop) and become one launcher; run again while Crispy watches the bottle (as a launcher installing
   /// a game while it's open), the shortcut it makes is added while it still runs
   static func installedShortcutChecks(_ prefix: URL, bottle: UUID, store: BottleStore, runner: Runner) {
      let fm = FileManager.default
      let users = ShortcutScan.users(prefix)
      let desktops = users.map { $0.appendingPathComponent("Desktop") }
      let macDesktop = Paths.home.appendingPathComponent("Desktop/Crispy Test App (Desktop).lnk")
      check(!desktops.isEmpty && desktops.allSatisfy { !ShellFolders.isLinked(prefix, "Desktop") && fm.fileExists(atPath: $0.path) }
            && desktops.contains { fm.fileExists(atPath: $0.appendingPathComponent("Crispy Test App (Desktop).lnk").path) }
            && !fm.fileExists(atPath: macDesktop.path),
            "a new bottle's Desktop is its own folder: the installer's Desktop shortcut is in the bottle, not on the Mac")
      let wineMade = desktops.map { $0.appendingPathComponent("Crispy Test App (Desktop).lnk") }.first { fm.fileExists(atPath: $0.path) }
      let link = wineMade.flatMap { ShellLinkParser.parse($0) }
      check(link?.target?.hasSuffix(#"\Crispy Test App\CrispyTestApp.exe"#) == true && link?.arguments == #"--from-shortcut "two words""#
            && link?.workingDir?.hasSuffix(#"\Crispy Test App"#) == true && link?.iconLocation?.hasSuffix("CrispyTestApp.exe") == true,
            "a Wine-made shortcut's target, arguments, working folder and icon are read (\(link?.target ?? "nil"))")
      let scratchLibrary = Library()
      let before = scratchLibrary.games.map(\.id)
      let record = Paths.wineRoot.appendingPathComponent("crispy-selftest-installed-shortcuts.json")
      try? fm.removeItem(at: record)
      let launchers = ShortcutLaunchers(record: record)
      let added = launchers.scan(bottle, library: scratchLibrary, bottles: store, force: true)
      check(added.map(\.name) == ["Crispy Test App"] && added.first?.bottle == bottle,
            "the install's shortcuts become one launcher in its bottle, the uninstaller skipped (\(added.map(\.name)))")
      if let app = added.first {
         let appRun = run(runner, ["run", app.path] + app.settings.argumentList, game: app,
                          environment: store.environment(app.bottle), timeout: 120)
         check(appRun.log.contains("hello from crispy test app"), "the launcher made from the shortcut runs")
      }
      for game in scratchLibrary.games where !before.contains(game.id) { scratchLibrary.remove(game) }
      // Watched while it runs: shortcuts removed, then made again by the installer, which stays open a while
      for menu in ShortcutScan.folders(prefix) {
         for file in (try? fm.contentsOfDirectory(at: menu.appendingPathComponent("Programs"), includingPropertiesForKeys: nil)) ?? []
         where file.lastPathComponent.hasPrefix("Crispy Test") || file.lastPathComponent.hasPrefix("Uninstall Crispy") {
            try? fm.removeItem(at: file)
         }
         for file in (try? fm.contentsOfDirectory(at: menu, includingPropertiesForKeys: nil)) ?? []
         where file.lastPathComponent.hasPrefix("Crispy Test") { try? fm.removeItem(at: file) }
      }
      try? fm.removeItem(at: record)
      let watched = ShortcutLaunchers(record: record)
      let runs = GameRuns()
      runs.onChange = { _, runPrefix, started in
         if let id = store.id(for: runPrefix) {
            if started { watched.watch(id, library: scratchLibrary, bottles: store) } else { watched.unwatch(id) }
         }
      }
      let installer = Paths.wineRoot.appendingPathComponent("tests/crispy-test-installer.exe")
      let launcherGame = Game(path: installer.path, name: "test launcher", bottle: bottle)
      let launcherRunner = runs.runner(for: launcherGame.id)
      var status: Int32?
      launcherRunner.run(["run", installer.path, "/wait", "20"], title: "test launcher", game: launcherGame,
                         environment: store.environment(bottle)) { status = $0 }
      wait(60) { scratchLibrary.games.contains { $0.name == "Crispy Test App" } }
      check(scratchLibrary.games.contains { $0.name == "Crispy Test App" && $0.bottle == bottle } && status == nil
            && runs.isRunning(launcherGame.id),
            "a shortcut made while a program runs in the bottle is added while it still runs")
      wait(60) { status != nil }
      check(watched.watching.isEmpty, "the bottle isn't watched once nothing runs in it")
      for game in scratchLibrary.games where !before.contains(game.id) { scratchLibrary.remove(game) }
      try? fm.removeItem(at: record)
   }

   /// The run group without Wine: a program that starts a child and lets it be re-parented (as Wine does) is found
   /// whole, and Stop ends all of it
   final class StatusBox: @unchecked Sendable { var value: Int32? }

   static func groupChecks() {
      let box = StatusBox()
      var status: Int32? { box.value }
      let pipe = Pipe()
      let script = "(sleep 301 &); echo started; sleep 302"
      guard let process = try? RunProcess.spawn(["/bin/bash", "-c", script], environment: ProcessInfo.processInfo.environment,
                                                directory: nil, output: pipe.fileHandleForWriting, onExit: { box.value = $0 }) else {
         check(false, "a run starts through the run group helper")
         return
      }
      try? pipe.fileHandleForWriting.close()
      wait(10) { ProcessScan.runProcesses(group: process.group, root: process.pid).count >= 3 }
      let members = ProcessScan.runProcesses(group: process.group, root: process.pid)
      let names = members.compactMap { ProcessScan.firstArgument($0) }.joined(separator: " ")
      let orphan = members.first { ProcessScan.firstArgument($0) == "sleep" && ProcessScan.parent($0) == 1 }
      check(process.group != nil && names.contains("bash") && orphan != nil,
            "a run's processes are found through the run group, re-parented ones too (\(names))")
      let ended = ProcessScan.stopRun(group: process.group, root: process.pid)
      wait(10) { status != nil }
      check(ended >= 2 && status != nil && ProcessScan.runProcesses(group: process.group, root: process.pid).isEmpty,
            "Stop ends all of a run's processes, the re-parented one too (status \(status ?? -1))")
      let codeBox = StatusBox()
      var code: Int32? { codeBox.value }
      let quick = Pipe()
      _ = try? RunProcess.spawn(["/bin/bash", "-c", "exit 7"], environment: [:], directory: nil,
                                output: quick.fileHandleForWriting) { codeBox.value = $0 }
      try? quick.fileHandleForWriting.close()
      wait(10) { code != nil }
      check(code == 7, "the run group passes the exit status on (\(code ?? -1))")
   }
}
