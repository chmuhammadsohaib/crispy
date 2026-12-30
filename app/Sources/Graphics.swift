// SPDX-License-Identifier: MIT
// Graphics API Auto mode (as CrossOver's): the DLLs a game's executable imports decide how it runs. D3D12 goes
// through vkd3d-proton, D3D11/D3D10/D3D9 through DXVK, Vulkan straight to Crispier. A launcher that imports none
// of them (RDR2's Launcher.exe) is decided by the game executables next to it. Launchers and apps whose window is a
// web view (WebView2, CEF, Electron) run plain: Wine's own D3D, as their UI needs nothing more (Epic's launcher imports
// D3D12 but is a WebView2 window).
import Foundation

/// How a game's graphics run; Auto decides per game from its imports
enum GraphicsAPI: String, Codable, CaseIterable, Identifiable {
   case auto = "Auto", d3d12 = "D3D12", dxvk = "DXVK", vulkan = "Vulkan"
   /// Wine's built-in D3D (wined3d), neither vkd3d-proton nor DXVK: launchers and app windows
   case plain = "Plain"
   var id: String { rawValue }
}

/// What Auto found: the mode, the API it saw and the executable it saw it in
struct GraphicsDetection: Equatable {
   let mode: GraphicsAPI
   let found: String
   let exe: String
   /// Found in another executable than the game's own (a launcher's game)
   let sibling: Bool
}

enum PEImports {
   private static func u16(_ d: Data, _ o: Int) -> Int? {
      guard o >= 0, o + 2 <= d.count else { return nil }
      return Int(d[d.startIndex + o]) | Int(d[d.startIndex + o + 1]) << 8
   }

   private static func u32(_ d: Data, _ o: Int) -> Int? {
      guard let lo = u16(d, o), let hi = u16(d, o + 2) else { return nil }
      return lo | hi << 16
   }

   /// The DLLs a PE file imports, lower-cased: its import table and its delay-load table
   static func dlls(_ d: Data) -> Set<String>? {
      guard u16(d, 0) == 0x5A4D, let pe = u32(d, 0x3C), u32(d, pe) == 0x0000_4550, let sectionCount = u16(d, pe + 6),
            let optSize = u16(d, pe + 20), let magic = u16(d, pe + 24) else { return nil }
      let opt = pe + 24, plus = magic == 0x20B
      let dirs = opt + (plus ? 112 : 96)
      let imageBase = plus ? (u32(d, opt + 24) ?? 0) | (u32(d, opt + 28) ?? 0) << 32 : (u32(d, opt + 28) ?? 0)
      var sections: [(va: Int, size: Int, raw: Int)] = []
      for i in 0 ..< sectionCount {
         let s = opt + optSize + i * 40
         guard let vsize = u32(d, s + 8), let va = u32(d, s + 12), let rawSize = u32(d, s + 16),
               let raw = u32(d, s + 20) else { return nil }
         sections.append((va, max(vsize, rawSize), raw))
      }
      func offset(_ rva: Int) -> Int? {
         sections.first { rva >= $0.va && rva < $0.va + $0.size }.map { rva - $0.va + $0.raw }
      }
      func name(_ rva: Int) -> String? {
         guard let o = offset(rva), o < d.count else { return nil }
         var end = o
         while end < d.count && end - o < 256 && d[d.startIndex + end] != 0 { end += 1 }
         return String(data: d.subdata(in: d.startIndex + o ..< d.startIndex + end), encoding: .ascii)?.lowercased()
      }
      var out = Set<String>()
      if let rva = u32(d, dirs + 8), rva != 0, var o = offset(rva) {
         // IMAGE_IMPORT_DESCRIPTOR, 20 bytes each, ending with an empty one
         while let nameRVA = u32(d, o + 12), nameRVA != 0, out.count < 4096 {
            if let n = name(nameRVA) { out.insert(n) }
            o += 20
         }
      }
      if let rva = u32(d, dirs + 13 * 8), rva != 0, var o = offset(rva) {
         // Delay-load descriptors, 32 bytes each; old ones hold virtual addresses instead of RVAs
         while let attributes = u32(d, o), let nameField = u32(d, o + 4), nameField != 0, out.count < 4096 {
            if let n = name(attributes & 1 != 0 ? nameField : nameField - imageBase) { out.insert(n) }
            o += 32
         }
      }
      return out
   }

   /// The graphics mode the imports call for, and the API seen. Static imports first: D3D12 (a D3D12 game may also
   /// import DXGI or D3D11), then D3D11/D3D10, then Vulkan. Games that load their renderer at run time import little
   /// (RDR2.exe imports only d3d9.dll and loads D3D12 or Vulkan by name), so then the DLL names in the file decide:
   /// D3D12 mode if it names d3d12.dll (it keeps Vulkan and DXVK's D3D11 too, so the game's own choice still works),
   /// else Vulkan, else D3D11, and only then the D3D9 or DXGI import.
   static func mode(_ imports: Set<String>, file: Data? = nil) -> (GraphicsAPI, String)? {
      if imports.contains("d3d12.dll") { return (.d3d12, "D3D12") }
      if !imports.isDisjoint(with: ["d3d11.dll", "d3d10.dll", "d3d10_1.dll", "d3d10core.dll"]) { return (.dxvk, "D3D11") }
      if imports.contains("vulkan-1.dll") { return (.vulkan, "Vulkan") }
      if let file {
         if names(file, "d3d12.dll") { return (.d3d12, "D3D12 (loaded at run time)") }
         if names(file, "vulkan-1.dll") { return (.vulkan, "Vulkan (loaded at run time)") }
         if names(file, "d3d11.dll") { return (.dxvk, "D3D11 (loaded at run time)") }
      }
      if imports.contains("d3d9.dll") { return (.dxvk, "D3D9") }
      if imports.contains("dxgi.dll") { return (.dxvk, "DXGI") }
      return nil
   }

   /// Whether the file names a DLL (lower, upper or capitalised; ASCII or UTF-16), as code that loads it by name does
   static func names(_ file: Data, _ dll: String) -> Bool {
      let stem = dll.dropLast(4)
      let spellings = Set([dll, dll.uppercased(), stem.uppercased() + ".dll", stem + ".DLL"])
      let needles: [[UInt8]] = spellings.flatMap { s in [Array(s.utf8), Array(s.utf8).flatMap { [$0, 0] }] }
      return file.withUnsafeBytes { (hay: UnsafeRawBufferPointer) -> Bool in
         guard let base = hay.baseAddress else { return false }
         return needles.contains { needle in memmem(base, hay.count, needle, needle.count) != nil }
      }
   }

   /// Executables next to a game that aren't it: installers, crash reporters, redistributables and the like
   private static let notGames = ["unins", "setup", "crash", "report", "redist", "dxsetup", "launcher", "helper",
                                  "update", "install", "uninstall", "cleanup", "eac", "battleye", "socialclub"]

   /// Launchers known by name: their windows are web views (or plain Win32), never a game's renderer
   static let launcherNames: Set<String> = [
      "epicgameslauncher.exe", "epicwebhelper.exe", "steam.exe", "steamwebhelper.exe", "battle.net.exe",
      "battle.net launcher.exe", "eadesktop.exe", "ealauncher.exe", "eabackgroundservice.exe", "origin.exe",
      "ubisoftconnect.exe", "upc.exe", "uplay.exe", "ubisoftgamelauncher.exe", "galaxyclient.exe",
      "amazongames.exe", "amazon games ui.exe", "itch.exe", "heroic.exe", "playnite.desktopapp.exe",
      "playnite.fullscreenapp.exe", "launcherpatcher.exe", "rockstarservice.exe", "socialclubhelper.exe",
      "bethesdanetlauncher.exe", "riotclientservices.exe", "riotclientux.exe", "minecraftlauncher.exe",
      "discord.exe", "msedgewebview2.exe", "msedge.exe", "chrome.exe", "firefox.exe", "xboxpcapp.exe",
      "legacygames.exe", "paradox launcher.exe", "wargaming.net game center.exe", "wgc.exe",
   ]
   /// Files next to an executable that make its window a web view
   static let webViewFiles = ["libcef.dll", "cef.pak", "msedgewebview2.exe", "webview2loader.dll",
                              "microsoft.web.webview2.core.dll", "ebwebview", "resources/app.asar"]

   /// Why an executable is a launcher or web-view app (plain mode), nil if it doesn't look like one. Known launcher
   /// names first; then a web view the executable loads itself (WebView2Loader, libcef, Tauri's static loader)
   /// unless it imports D3D12 or Vulkan; then web-view files beside it, only for an executable that imports no
   /// graphics API and has no larger game executable next to it (RDR2's Launcher.exe stays a D3D12 game).
   static func appUI(_ url: URL, data: Data?, imports: Set<String>?) -> String? {
      let name = url.lastPathComponent.lowercased()
      if launcherNames.contains(name) { return "launcher (\(url.lastPathComponent))" }
      if url.path.lowercased().contains("/rockstar games/launcher/") { return "launcher (Rockstar Games)" }
      let imports = imports ?? []
      let gameRenderer = !imports.isDisjoint(with: ["d3d12.dll", "vulkan-1.dll"])
      if !gameRenderer {
         if imports.contains("webview2loader.dll") || imports.contains("embeddedbrowserwebview.dll") {
            return "WebView2 app"
         }
         if imports.contains("libcef.dll") { return "CEF app" }
         // Named in the file (loaded at run time): WebView2's loader or browser, CEF, Tauri's static loader
         let named = ["CreateCoreWebView2Environment", "EmbeddedBrowserWebView.dll", "WebView2Loader.dll",
                      "msedgewebview2.exe", "libcef.dll"]
         if let data, let hit = named.first(where: { name in
            let variants = Set([name, name.lowercased()])
            return variants.contains { v in
               let ascii: [UInt8] = Array(v.utf8), wide: [UInt8] = ascii.flatMap { [$0, 0] as [UInt8] }
               return data.withUnsafeBytes { raw -> Bool in
                  guard let base = raw.baseAddress else { return false }
                  return memmem(base, raw.count, ascii, ascii.count) != nil || memmem(base, raw.count, wide, wide.count) != nil
               }
            }
         }) {
            return hit == "libcef.dll" ? "CEF app" : "WebView2 app"
         }
      }
      // Web-view files beside it only count for an executable with no graphics API of its own, imported or named
      // for loading at run time
      let anyGraphics = imports.contains("opengl32.dll") || mode(imports, file: data) != nil
      guard !anyGraphics else { return nil }
      let folder = url.deletingLastPathComponent()
      let fm = FileManager.default
      let entries = Set(((try? fm.contentsOfDirectory(atPath: folder.path)) ?? []).map { $0.lowercased() })
      guard let file = webViewFiles.first(where: { f in
         f.contains("/") ? fm.fileExists(atPath: folder.appendingPathComponent(f).path) : entries.contains(f)
      }) else { return nil }
      // A bigger game executable beside it (a game's launcher stub next to the game) keeps the game's mode
      let size = (try? url.resourceValues(forKeys: [.fileSizeKey]))?.fileSize ?? 0
      let bigger = ((try? fm.contentsOfDirectory(at: folder, includingPropertiesForKeys: [.fileSizeKey])) ?? [])
         .filter { $0.pathExtension.lowercased() == "exe" && $0.lastPathComponent != url.lastPathComponent }
         .filter { ((try? $0.resourceValues(forKeys: [.fileSizeKey]))?.fileSize ?? 0) > size }
      for exe in bigger where !notGames.contains(where: { exe.lastPathComponent.lowercased().contains($0) }) {
         if let d = try? Data(contentsOf: exe, options: .mappedIfSafe), let i = dlls(d), mode(i, file: d) != nil {
            return nil
         }
      }
      let kind = file.contains("webview") ? "WebView2" : file.hasSuffix("asar") ? "Electron" : "CEF"
      return "\(kind) app (\(file) beside it)"
   }

   /// Auto's decision for a game: plain for launchers and web-view apps, else its executable's imports, else those
   /// of the likely game executables in its folder (Unity's UnityPlayer.dll, an Unreal Engine game's
   /// Binaries/Win64; the largest first)
   static func detect(_ url: URL) -> GraphicsDetection? {
      let data = try? Data(contentsOf: url, options: .mappedIfSafe)
      let imports = data.flatMap { dlls($0) }
      if let reason = appUI(url, data: data, imports: imports) {
         return GraphicsDetection(mode: .plain, found: reason, exe: url.lastPathComponent, sibling: false)
      }
      if let data, let imports, let (mode, found) = mode(imports, file: data) {
         return GraphicsDetection(mode: mode, found: found, exe: url.lastPathComponent, sibling: false)
      }
      let fm = FileManager.default
      let folder = url.deletingLastPathComponent()
      func exes(_ dir: URL) -> [URL] {
         ((try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.fileSizeKey])) ?? [])
      }
      // Unreal Engine games start from a small stub next to <Project>/Binaries/Win64/<Project>-Win64-Shipping.exe
      let unreal = ((try? fm.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)) ?? [])
         .flatMap { exes($0.appendingPathComponent("Binaries/Win64")) }
      // Unity games' executable is a stub too: UnityPlayer.dll next to it holds the renderer
      let unity = [folder.appendingPathComponent("UnityPlayer.dll")].filter { fm.fileExists(atPath: $0.path) }
      let siblings = (exes(folder) + unreal)
         .filter { $0.pathExtension.lowercased() == "exe" && $0.lastPathComponent != url.lastPathComponent }
         .filter { exe in !notGames.contains { exe.lastPathComponent.lowercased().contains($0) } }
         .map { ($0, (try? $0.resourceValues(forKeys: [.fileSizeKey]))?.fileSize ?? 0) }
         .sorted { $0.1 > $1.1 }
      for (exe, _) in unity.map({ ($0, 0) }) + siblings.prefix(8) {
         if let data = try? Data(contentsOf: exe, options: .mappedIfSafe), let imports = dlls(data),
            let (mode, found) = mode(imports, file: data) {
            return GraphicsDetection(mode: mode, found: found, exe: exe.lastPathComponent, sibling: true)
         }
      }
      return nil
   }

   /// The decision as the game page shows it
   static func describe(_ choice: GraphicsAPI, _ detection: GraphicsDetection?) -> String {
      guard choice == .auto else { return "\(choice.rawValue) (set for this game)" }
      guard let d = detection else { return "Auto: no graphics API found, the wrapper decides" }
      let route: String
      switch d.mode {
      case .d3d12: route = "vkd3d-proton"
      case .dxvk: route = "DXVK"
      case .plain: return "Auto: \(d.found) → plain (Wine's built-in D3D)"
      default: route = "Vulkan"
      }
      return "Auto: \(d.found) detected\(d.sibling ? " in \(d.exe)" : "") → \(route)"
   }
}
