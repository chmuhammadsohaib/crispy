// SPDX-License-Identifier: MIT
// Component manager: what crispy.sh runs with (Crispier, vkd3d-proton, DXVK, Wine, FEX, crispier-ngx, crispier-ffx), with
// version, date and hash, the backups in ~/Library/Crispy/backups/<stamp>/ that hold any of them, Restore per component
// (refused while a game runs; the current files are backed up first) and Back Up Now. Files are replaced, never
// overwritten (cp to .new, then mv), and Mach-O files are signed ad hoc again.
import AppKit
import SwiftUI

// MARK: - Where things are

/// Where crispy.sh finds each component (its defaults and the same overrides), and where backups go
struct ComponentLayout {
   let home: URL
   let wineRoot: URL
   let backups: URL
   var driver: URL
   var vkd3d: URL
   var dxvk: URL
   var ngx: URL

   /// The live install: crispy.sh's paths, its KK_* overrides, CRISPY_BACKUPS for the backups
   static var live: ComponentLayout {
      let env = ProcessInfo.processInfo.environment
      var layout = scratch(home: Paths.home, wineRoot: Paths.wineRoot,
                           backups: env["CRISPY_BACKUPS"].map { URL(fileURLWithPath: $0) }
                              ?? Paths.wineRoot.appendingPathComponent("backups"))
      if let v = env["KK_DRIVER"] { layout.driver = URL(fileURLWithPath: v) }
      if let v = env["KK_VKD3D"] { layout.vkd3d = URL(fileURLWithPath: v) }
      if let v = env["KK_DXVK"] { layout.dxvk = URL(fileURLWithPath: v) }
      if let v = env["KK_NGX"] { layout.ngx = URL(fileURLWithPath: v) }
      return layout
   }

   /// The same layout under another home and Wine root (the selftest's scratch copy), no overrides
   static func scratch(home: URL, wineRoot: URL, backups: URL) -> ComponentLayout {
      let lib = wineRoot.appendingPathComponent("lib")
      return ComponentLayout(home: home, wineRoot: wineRoot, backups: backups,
                             driver: wineRoot.appendingPathComponent("driver"),
                             vkd3d: lib.appendingPathComponent("vkd3d-proton"),
                             dxvk: lib.appendingPathComponent("dxvk"),
                             ngx: lib.appendingPathComponent("crispier-ngx/nvngx.dll"))
   }

   var install: URL { wineRoot.appendingPathComponent("install") }
   var windowsDir: URL { install.appendingPathComponent("lib/wine/aarch64-windows") }
   var unixDir: URL { install.appendingPathComponent("lib/wine/aarch64-unix") }
   var fexWindowsDir: URL { wineRoot.appendingPathComponent("install-fex/lib/wine/aarch64-windows") }
}

/// One file of a component: where it is used from, and where it sits in a backup folder (the first path is where
/// Back Up Now puts it; the others are how older backups named it)
struct ComponentFile: Hashable {
   let target: URL
   let backup: [String]
   /// Not every install has it (DXVK's d3d9)
   var optional = false
}

struct Component: Identifiable {
   let id: String
   let name: String
   let files: [ComponentFile]
   /// A pattern for the version string inside the first file (its first match)
   var versionPattern: String?
   /// What restoring changes, when it isn't used at once
   var note: String?

   static func all(_ l: ComponentLayout) -> [Component] {
      [
         Component(id: "crispier", name: "Crispier driver",
                   files: [ComponentFile(target: l.driver.appendingPathComponent("libvulkan_crispier.dylib"),
                                         backup: ["arm64/libvulkan_crispier.dylib"])],
                   versionPattern: "Mesa [0-9][0-9A-Za-z.-]* \\(git-[0-9a-f]+\\)"),
         Component(id: "vkd3d", name: "vkd3d-proton (D3D12)",
                   files: ["d3d12.dll", "d3d12core.dll"].map {
                      ComponentFile(target: l.vkd3d.appendingPathComponent($0), backup: ["vkd3d-arm64x/\($0)"])
                   },
                   note: "Bottles get it at their next D3D12 launch"),
         Component(id: "dxvk", name: "DXVK (D3D11/10/9)",
                   files: ["d3d11.dll", "dxgi.dll", "d3d10core.dll", "d3d9.dll"].map {
                      ComponentFile(target: l.dxvk.appendingPathComponent($0), backup: ["dist/arm64ec/\($0)"],
                                    optional: $0 == "d3d9.dll")
                   },
                   versionPattern: "v[0-9]+\\.[0-9]+(\\.[0-9]+)?(-[0-9]+-g[0-9a-f]+)?\\+?",
                   note: "Bottles get it at their next D3D12 or DXVK launch"),
         Component(id: "wine", name: "Wine",
                   files: [ComponentFile(target: l.install.appendingPathComponent("bin/wineserver"), backup: ["wineserver"]),
                           ComponentFile(target: l.unixDir.appendingPathComponent("win32u.so"), backup: ["win32u.so"]),
                           ComponentFile(target: l.unixDir.appendingPathComponent("winemac.so"), backup: ["winemac.so"]),
                           ComponentFile(target: l.unixDir.appendingPathComponent("ntdll.so"), backup: ["ntdll.so"])]),
         Component(id: "fex", name: "FEX (x86 emulation)",
                   files: ["libarm64ecfex.dll", "libwow64fex.dll"].map {
                      ComponentFile(target: l.windowsDir.appendingPathComponent($0), backup: ["install/\($0)"])
                   } + ["libarm64ecfex.dll", "libwow64fex.dll"].map {
                      ComponentFile(target: l.fexWindowsDir.appendingPathComponent($0), backup: ["install-fex/\($0)"],
                                    optional: true)
                   },
                   versionPattern: "FEX-[0-9a-f]+"),
         Component(id: "crispier-ngx", name: "crispier-ngx (DLSS through MetalFX)",
                   files: [ComponentFile(target: l.ngx, backup: ["nvngx-arm64ec.dll", "nvngx.dll"])],
                   note: "Bottles get it at their next Set up prefix"),
         Component(id: "crispier-ffx", name: "crispier-ffx (FSR 3.1 through MetalFX)",
                   files: ["amd_fidelityfx_vk.dll", "amd_fidelityfx_dx12.dll"].map {
                      ComponentFile(target: l.windowsDir.appendingPathComponent($0), backup: [$0])
                   }),
      ]
   }
}

/// What a component is now
struct ComponentInfo: Equatable {
   var version: String?
   var date: Date?
   var sha: String?
   var missing: [String] = []
}

/// A backup folder and the components it holds (component id → the files it has for it)
struct BackupSet: Identifiable {
   let id: String
   let url: URL
   let date: Date
   let parts: [String: [(source: URL, file: ComponentFile)]]
}

// MARK: - Managing

enum ComponentManager {
   /// Whether a game (or any Wine program of this install) runs: a `crispy.sh run`, or a wineserver started from
   /// the install
   static func liveGameRunning(_ layout: ComponentLayout) -> Bool {
      if !output("/usr/bin/pgrep", ["-f", "[w]inearm64.sh run"]).isEmpty { return true }
      let bin = layout.install.appendingPathComponent("bin").resolvingSymlinksInPath().path
      for pid in output("/usr/bin/pgrep", ["-x", "wineserver"]).split(whereSeparator: \.isNewline) {
         let exe = output("/bin/ps", ["-o", "comm=", "-p", String(pid)]).trimmingCharacters(in: .whitespacesAndNewlines)
         let dir = URL(fileURLWithPath: exe).deletingLastPathComponent().resolvingSymlinksInPath().path
         if dir == bin { return true }
      }
      return false
   }

   @discardableResult
   static func output(_ tool: String, _ args: [String], status: UnsafeMutablePointer<Int32>? = nil) -> String {
      let task = Process()
      task.executableURL = URL(fileURLWithPath: tool)
      task.arguments = args
      let pipe = Pipe()
      task.standardOutput = pipe
      task.standardError = pipe
      guard (try? task.run()) != nil else { status?.pointee = -1; return "" }
      let data = pipe.fileHandleForReading.readDataToEndOfFile()
      task.waitUntilExit()
      status?.pointee = task.terminationStatus
      return String(data: data, encoding: .utf8) ?? ""
   }

   static func info(_ component: Component, _ layout: ComponentLayout) -> ComponentInfo {
      let fm = FileManager.default
      var info = ComponentInfo()
      let present = component.files.filter { fm.fileExists(atPath: $0.target.path) }
      info.missing = component.files.filter { !$0.optional && !fm.fileExists(atPath: $0.target.path) }
         .map(\.target.lastPathComponent)
      info.date = present.compactMap { (try? fm.attributesOfItem(atPath: $0.target.path))?[.modificationDate] as? Date }.max()
      if let first = present.first {
         info.sha = DepCache.sha256(first.target).map { String($0.prefix(12)) }
         if let pattern = component.versionPattern { info.version = version(first.target, pattern) }
      }
      if component.id == "wine" {
         let wine = layout.install.appendingPathComponent("bin/wine")
         if fm.isExecutableFile(atPath: wine.path) {
            info.version = output(wine.path, ["--version"]).trimmingCharacters(in: .whitespacesAndNewlines)
         }
      }
      return info
   }

   /// The first match of a pattern among the file's printable strings
   static func version(_ url: URL, _ pattern: String) -> String? {
      guard let data = try? Data(contentsOf: url, options: .mappedIfSafe),
            let regex = try? NSRegularExpression(pattern: pattern) else { return nil }
      var run = [UInt8]()
      for byte in data {
         if byte >= 0x20 && byte < 0x7F { run.append(byte); continue }
         if run.count >= 6, let text = String(bytes: run, encoding: .ascii),
            let m = regex.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
            let r = Range(m.range, in: text) { return String(text[r]) }
         run.removeAll(keepingCapacity: true)
      }
      return nil
   }

   /// Backup folders holding any component, newest first
   static func backups(_ layout: ComponentLayout) -> [BackupSet] {
      let fm = FileManager.default
      let components = Component.all(layout)
      let folders = (try? fm.contentsOfDirectory(at: layout.backups, includingPropertiesForKeys: [.contentModificationDateKey, .isDirectoryKey]))
         ?? []
      var sets: [BackupSet] = []
      for folder in folders where (try? folder.resourceValues(forKeys: [.isDirectoryKey]))?.isDirectory == true {
         var parts: [String: [(URL, ComponentFile)]] = [:]
         for component in components {
            for file in component.files {
               if let rel = file.backup.first(where: { fm.fileExists(atPath: folder.appendingPathComponent($0).path) }) {
                  parts[component.id, default: []].append((folder.appendingPathComponent(rel), file))
               }
            }
         }
         guard !parts.isEmpty else { continue }
         let date = (try? folder.resourceValues(forKeys: [.contentModificationDateKey]))?.contentModificationDate ?? .distantPast
         sets.append(BackupSet(id: folder.lastPathComponent, url: folder, date: date,
                               parts: parts.mapValues { $0.map { (source: $0.0, file: $0.1) } }))
      }
      return sets.sorted { $0.date > $1.date }
   }

   static func stamp() -> String {
      let f = DateFormatter()
      f.dateFormat = "yyyyMMdd-HHmmss"
      return f.string(from: Date())
   }

   /// Copies the components' current files into a new backup folder, laid out as the older backups are
   @discardableResult
   static func backUp(_ components: [Component], _ layout: ComponentLayout, name: String? = nil) throws -> URL {
      let fm = FileManager.default
      var folder = layout.backups.appendingPathComponent(name ?? "components-\(stamp())")
      var n = 2
      while fm.fileExists(atPath: folder.path) {
         folder = layout.backups.appendingPathComponent((name ?? "components-\(stamp())") + "-\(n)")
         n += 1
      }
      var copied = 0
      for component in components {
         for file in component.files where fm.fileExists(atPath: file.target.path) {
            let to = folder.appendingPathComponent(file.backup[0])
            try fm.createDirectory(at: to.deletingLastPathComponent(), withIntermediateDirectories: true)
            try fm.copyItem(at: file.target, to: to)
            copied += 1
         }
      }
      guard copied > 0 else {
         try? fm.removeItem(at: folder)
         throw BottleError(message: "nothing to back up: none of the files are there")
      }
      return folder
   }

   static func isMachO(_ url: URL) -> Bool {
      guard let handle = try? FileHandle(forReadingFrom: url), let head = try? handle.read(upToCount: 4) else { return false }
      try? handle.close()
      return [Data([0xCF, 0xFA, 0xED, 0xFE]), Data([0xCA, 0xFE, 0xBA, 0xBE])].contains(head)
   }

   /// Puts a component back from a backup: refused while a game runs; the current files are backed up first; each
   /// file replaced (cp .new + mv) and Mach-O files signed ad hoc. Returns what it did.
   static func restore(_ component: Component, from set: BackupSet, _ layout: ComponentLayout,
                       gameRunning: (ComponentLayout) -> Bool = liveGameRunning) throws -> String {
      guard let parts = set.parts[component.id], !parts.isEmpty else {
         throw BottleError(message: "\(set.id) has no \(component.name)")
      }
      guard !gameRunning(layout) else {
         throw BottleError(message: "a game (or another Wine program of this install) is running: quit it before restoring")
      }
      let fm = FileManager.default
      let before = try backUp([component], layout, name: "components-\(stamp())-before-restore")
      for (source, file) in parts {
         let temp = file.target.appendingPathExtension("new")
         try? fm.removeItem(at: temp)
         try fm.createDirectory(at: file.target.deletingLastPathComponent(), withIntermediateDirectories: true)
         try fm.copyItem(at: source, to: temp)
         if isMachO(temp) {
            var status: Int32 = 0
            // Signed under the final name's identifier (as `codesign -f -s -` of the installed file gives), not .new's
            let out = output("/usr/bin/codesign", ["-f", "-s", "-", "-i", file.target.deletingPathExtension().lastPathComponent,
                                                   temp.path], status: &status)
            guard status == 0 else {
               try? fm.removeItem(at: temp)
               throw BottleError(message: "codesign failed for \(file.target.lastPathComponent): \(out)")
            }
         }
         // rename(2) over the old file: programs that have it mapped keep the old one
         guard rename(temp.path, file.target.path) == 0 else {
            try? fm.removeItem(at: temp)
            throw BottleError(message: "couldn't replace \(file.target.path): \(String(cString: strerror(errno)))")
         }
      }
      return "Restored \(component.name) from \(set.id) (\(parts.count) file\(parts.count == 1 ? "" : "s")); "
         + "what was there is in \(before.lastPathComponent)" + (component.note.map { ". \($0)" } ?? "")
   }
}

// MARK: - View

struct ComponentsView: View {
   @ObservedObject var runner: Runner
   @ObservedObject var runs: GameRuns
   private let layout = ComponentLayout.live
   @State private var infos: [String: ComponentInfo] = [:]
   @State private var backups: [BackupSet] = []
   @State private var gameRunning = false
   @State private var message: (text: String, ok: Bool)?
   @State private var restoring: (component: Component, set: BackupSet)?
   @State private var working = false

   private var components: [Component] { Component.all(layout) }

   var body: some View {
      VStack(alignment: .leading, spacing: 18) {
         HStack(spacing: 16) {
            ZStack {
               RoundedRectangle(cornerRadius: 18).fill(Theme.gradient).frame(width: 72, height: 72)
               Image(systemName: "cpu.fill").font(.system(size: 32)).foregroundStyle(.white)
            }
            VStack(alignment: .leading, spacing: 4) {
               Text("Components").font(.system(size: 30, weight: .bold, design: .rounded))
               Text("What crispy.sh runs with, and the backups to go back to").foregroundStyle(.secondary)
            }
            Spacer()
            Button { backUpNow() } label: { Label("Back Up Now", systemImage: "externaldrive.badge.plus") }
               .buttonStyle(.borderedProminent).tint(Theme.accent)
               .disabled(working)
            Button { NSWorkspace.shared.open(layout.backups) } label: { Image(systemName: "folder") }
               .help("Open \(layout.backups.path)")
         }
         if gameRunning {
            Label("A game is running: restoring is off until it closes", systemImage: "gamecontroller.fill")
               .font(.callout).foregroundStyle(.yellow)
         }
         if let message {
            Label(message.text, systemImage: message.ok ? "checkmark.circle.fill" : "exclamationmark.triangle.fill")
               .font(.callout).foregroundStyle(message.ok ? .green : .yellow)
               .padding(10).frame(maxWidth: .infinity, alignment: .leading)
               .background((message.ok ? Color.green : .yellow).opacity(0.12), in: RoundedRectangle(cornerRadius: 10))
         }
         ScrollView {
            VStack(spacing: 10) {
               ForEach(components) { row($0) }
            }
         }
      }
      .padding(26)
      .onAppear { refresh() }
      .onChange(of: runner.isBusy) { _, _ in refresh() }
      .onChange(of: runs.running) { _, _ in refresh() }
      .confirmationDialog("Restore \(restoring?.component.name ?? "")?", isPresented: Binding(
         get: { restoring != nil }, set: { if !$0 { restoring = nil } }), titleVisibility: .visible) {
         if let r = restoring {
            Button("Restore from \(r.set.id)", role: .destructive) { restore(r.component, r.set) }
         }
         Button("Cancel", role: .cancel) { restoring = nil }
      } message: {
         if let r = restoring {
            Text("\(r.set.parts[r.component.id]?.map(\.file.target.lastPathComponent).joined(separator: ", ") ?? "") from "
                 + "\(r.set.url.path) replace the ones in use. The current ones are backed up first."
                 + (r.component.note.map { " \($0)." } ?? ""))
         }
      }
   }

   private func row(_ component: Component) -> some View {
      let info = infos[component.id]
      let sets = backups.filter { $0.parts[component.id] != nil }
      return HStack(alignment: .top, spacing: 14) {
         VStack(alignment: .leading, spacing: 4) {
            HStack(spacing: 8) {
               Text(component.name).font(.headline)
               if let missing = info?.missing, !missing.isEmpty {
                  Text("Missing: \(missing.joined(separator: ", "))").font(.caption2.weight(.semibold)).foregroundStyle(.yellow)
               }
            }
            HStack(spacing: 12) {
               Text(info?.version ?? (info == nil ? "Reading…" : "no version string")).font(.caption.monospaced())
                  .foregroundStyle(Theme.accent)
               if let date = info?.date {
                  Text(date.formatted(date: .abbreviated, time: .shortened)).font(.caption).foregroundStyle(.secondary)
               }
               if let sha = info?.sha { Text("sha256 \(sha)").font(.caption.monospaced()).foregroundStyle(.tertiary) }
            }
            Text(component.files.first?.target.deletingLastPathComponent().path ?? "").font(.caption2)
               .foregroundStyle(.tertiary).lineLimit(1).truncationMode(.middle)
         }
         Spacer()
         Menu {
            if sets.isEmpty { Text("No backups of it") }
            ForEach(sets) { set in
               Button("\(set.id) (\(set.date.formatted(date: .abbreviated, time: .shortened)))") {
                  restoring = (component, set)
               }
            }
         } label: {
            Label("Restore", systemImage: "clock.arrow.circlepath")
         }
         .menuStyle(.borderlessButton)
         .frame(width: 110)
         .disabled(gameRunning || working || runner.isBusy || runs.anyRunning || sets.isEmpty)
         .help(sets.isEmpty ? "No backup holds it" : "\(sets.count) backup\(sets.count == 1 ? "" : "s") hold it")
      }
      .padding(12)
      .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
      .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.white.opacity(0.06)))
   }

   private func refresh() {
      let layout = self.layout, components = self.components
      Task.detached(priority: .userInitiated) {
         let running = ComponentManager.liveGameRunning(layout)
         let sets = ComponentManager.backups(layout)
         await MainActor.run {
            gameRunning = running
            backups = sets
         }
         for component in components {
            let info = ComponentManager.info(component, layout)
            await MainActor.run { infos[component.id] = info }
         }
      }
   }

   private func backUpNow() {
      working = true
      let layout = self.layout, components = self.components
      Task.detached {
         let result = Result { try ComponentManager.backUp(components, layout) }
         await MainActor.run {
            working = false
            switch result {
            case .success(let folder): message = ("Backed up to \(folder.path)", true)
            case .failure(let error): message = ("Back up failed: \(error.localizedDescription)", false)
            }
            refresh()
         }
      }
   }

   private func restore(_ component: Component, _ set: BackupSet) {
      restoring = nil
      guard !runner.isBusy && !runs.anyRunning else { message = ("Something is running in Crispy: try again when it's finished", false); return }
      working = true
      let layout = self.layout
      Task.detached {
         let result = Result { try ComponentManager.restore(component, from: set, layout) }
         await MainActor.run {
            working = false
            switch result {
            case .success(let text): message = (text, true)
            case .failure(let error): message = ("Not restored: \(error.localizedDescription)", false)
            }
            refresh()
         }
      }
   }
}
