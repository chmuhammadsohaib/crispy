// A release Crispy.app (build.sh release: Crispy.dmg) carries the runtime in Contents/Resources/runtime: crispy.sh,
// Wine with FEX, Crispier, the libraries and the test programs. On launch it goes into CRISPY_ROOT (~/Library/Crispy)
// when that has no runtime yet, or one from another release; then `crispy.sh install` signs Wine's loader copies on
// this Mac and `crispy.sh prefix` sets up the Default bottle, as build.sh does. Bottles, settings and local signing
// keys there are never touched. A runtime built from source (no release stamp) is left alone, and an app built from
// source (no runtime inside) skips all of this.
import AppKit
import SwiftUI

enum RuntimeSetup {
   static let bundled = Bundle.main.resourceURL?.appendingPathComponent("runtime")
   /// The release a runtime came from (its commit), in the bundled runtime and in CRISPY_ROOT
   static let stampName = ".crispy-release"
   /// The stamp while a setup runs: one that was interrupted or failed starts over at the next launch
   static let unfinished = "unfinished"
   /// What a release replaces in CRISPY_ROOT
   static let parts = ["crispy.sh", "install", "install-fex", "driver", "lib", "tests", "licenses"]

   enum Need: Equatable { case install, upgrade(from: String) }

   static func stamp(_ dir: URL?) -> String? {
      guard let dir, let s = try? String(contentsOf: dir.appendingPathComponent(stampName), encoding: .utf8) else { return nil }
      let v = s.trimmingCharacters(in: .whitespacesAndNewlines)
      return v.isEmpty ? nil : v
   }
   static var bundledVersion: String? { stamp(bundled) }

   /// nil: nothing to do (CRISPY_NO_SETUP=1 skips it too)
   static var need: Need? {
      guard let v = bundledVersion, ProcessInfo.processInfo.environment["CRISPY_NO_SETUP"] == nil else { return nil }
      if !FileManager.default.fileExists(atPath: Paths.script.path) { return .install }
      guard let installed = stamp(Paths.wineRoot) else { return nil }
      if installed == unfinished { return .install }
      return installed == v ? nil : .upgrade(from: installed)
   }

   struct Failure: LocalizedError {
      let message: String
      var errorDescription: String? { message }
   }

   /// Runs a program; its output goes to the log. Throws with the log's last lines when it fails.
   @discardableResult
   static func run(_ exe: String, _ args: [String], log: URL) throws -> Int32 {
      let task = Process()
      task.executableURL = URL(fileURLWithPath: exe)
      task.arguments = args
      var env = ProcessInfo.processInfo.environment
      env["CRISPY_ROOT"] = Paths.wineRoot.path
      task.environment = env
      if !FileManager.default.fileExists(atPath: log.path) { FileManager.default.createFile(atPath: log.path, contents: nil) }
      let out = try FileHandle(forWritingTo: log)
      out.seekToEndOfFile()
      out.write("$ \(([exe] + args).joined(separator: " "))\n".data(using: .utf8)!)
      task.standardOutput = out
      task.standardError = out
      task.standardInput = FileHandle.nullDevice
      try task.run()
      task.waitUntilExit()
      try? out.close()
      if task.terminationStatus != 0 {
         let tail = ((try? String(contentsOf: log, encoding: .utf8)) ?? "").split(separator: "\n").suffix(6).joined(separator: "\n")
         throw Failure(message: "\(URL(fileURLWithPath: exe).lastPathComponent) \(args.first ?? "") failed (\(task.terminationStatus)):\n\(tail)")
      }
      return task.terminationStatus
   }

   /// Whether a wineserver started from CRISPY_ROOT's Wine is running
   static func runningServers() -> Bool {
      let p = Process()
      p.executableURL = URL(fileURLWithPath: "/usr/bin/pgrep")
      p.arguments = ["-x", "wineserver"]
      let pipe = Pipe()
      p.standardOutput = pipe
      p.standardError = FileHandle.nullDevice
      guard (try? p.run()) != nil else { return false }
      p.waitUntilExit()
      let pids = String(data: pipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
      let ours = Paths.wineRoot.appendingPathComponent("install/bin").resolvingSymlinksInPath().path
      for pid in pids.split(separator: "\n") {
         let ps = Process()
         ps.executableURL = URL(fileURLWithPath: "/bin/ps")
         ps.arguments = ["-o", "comm=", "-p", String(pid)]
         let o = Pipe()
         ps.standardOutput = o
         guard (try? ps.run()) != nil else { continue }
         ps.waitUntilExit()
         let exe = (String(data: o.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? "")
            .trimmingCharacters(in: .whitespacesAndNewlines)
         if URL(fileURLWithPath: exe).deletingLastPathComponent().resolvingSymlinksInPath().path == ours { return true }
      }
      return false
   }

   /// Copies the bundled runtime into CRISPY_ROOT and sets it up. `step` gets each step's description.
   static func perform(step: (String) -> Void) throws {
      guard let bundled, let version = bundledVersion else { return }
      let fm = FileManager.default
      let root = Paths.wineRoot
      try fm.createDirectory(at: Paths.logs, withIntermediateDirectories: true)
      let log = Paths.logs.appendingPathComponent("setup-\(version).log")
      if runningServers() {
         throw Failure(message: "Windows programs from Crispy are running. Quit them, then try again.")
      }
      try fm.createDirectory(at: root, withIntermediateDirectories: true)
      let stampFile = root.appendingPathComponent(stampName)
      try (unfinished + "\n").write(to: stampFile, atomically: true, encoding: .utf8)

      step("Copying Wine, FEX and Crispier")
      for part in parts {
         let src = bundled.appendingPathComponent(part)
         guard fm.fileExists(atPath: src.path) else { continue }
         let dst = root.appendingPathComponent(part)
         let staged = root.appendingPathComponent(part + ".new")
         try? fm.removeItem(at: staged)
         try run("/usr/bin/ditto", [src.path, staged.path], log: log)
         // Wine and FEX keep the pair before an upgrade, as crispy.sh upgrade does
         if part == "install" || part == "install-fex" {
            let prev = root.appendingPathComponent(part + ".prev")
            if fm.fileExists(atPath: dst.path) {
               try? fm.removeItem(at: prev)
               try fm.moveItem(at: dst, to: prev)
            }
         } else {
            try? fm.removeItem(at: dst)
         }
         try fm.moveItem(at: staged, to: dst)
      }
      // The release's signing root for crispier-ngx: only its certificate (crispy.sh trusts it in each bottle)
      let ngx = root.appendingPathComponent("signing/ngx")
      try fm.createDirectory(at: ngx, withIntermediateDirectories: true)
      let ca = bundled.appendingPathComponent("signing/ngx/release-ca.pem")
      if fm.fileExists(atPath: ca.path) {
         let dst = ngx.appendingPathComponent("release-ca.pem")
         try? fm.removeItem(at: dst)
         try fm.copyItem(at: ca, to: dst)
      }
      // A download's quarantine would follow the copies and stop Wine's programs from starting
      _ = try? run("/usr/bin/xattr", ["-dr", "com.apple.quarantine", root.path], log: log)

      step("Signing Wine for this Mac")
      try run("/bin/bash", [Paths.script.path, "install"], log: log)

      if !fm.fileExists(atPath: Paths.prefix.appendingPathComponent("system.reg").path) {
         step("Setting up the Default bottle (a few minutes)")
         try run("/bin/bash", [Paths.script.path, "prefix"], log: log)
      }
      try (version + "\n").write(to: stampFile, atomically: true, encoding: .utf8)
   }

   /// `Crispy --setup`: the same without the window, for scripts and tests. Exit status 0 when done or not needed.
   static func main() -> Int32 {
      guard let need else { print("setup: nothing to do"); return 0 }
      print("setup: \(need == .install ? "installing" : "upgrading") the runtime \(bundledVersion ?? "") into \(Paths.wineRoot.path)")
      do {
         try perform { print("setup: \($0)") }
         print("setup: done")
         return 0
      } catch {
         print("setup: \(error.localizedDescription)")
         return 1
      }
   }
}

/// The window's content: the setup while the runtime isn't ready, then the library
struct RootView: View {
   @State private var ready = RuntimeSetup.need == nil

   var body: some View {
      if ready { ContentView() } else { RuntimeSetupView(ready: $ready) }
   }
}

struct RuntimeSetupView: View {
   @Binding var ready: Bool
   @State private var step = "Preparing"
   @State private var failure: String?
   @State private var running = false
   /// Decided once: the setup itself changes what RuntimeSetup.need answers
   @State private var installing = RuntimeSetup.need == .install

   var body: some View {
      VStack(spacing: 18) {
         Image(nsImage: NSApp.applicationIconImage).resizable().frame(width: 96, height: 96)
         Text(installing ? "Setting up Crispy" : "Updating Crispy").font(.title2.weight(.semibold))
         if let failure {
            Text(failure).font(.callout).foregroundStyle(.secondary).multilineTextAlignment(.center)
               .textSelection(.enabled).frame(maxWidth: 520)
            HStack {
               Button("Show Log") { NSWorkspace.shared.open(Paths.logs) }
               Button("Try Again") { start() }.keyboardShortcut(.defaultAction)
            }
         } else {
            ProgressView().controlSize(.small)
            Text(step).font(.callout).foregroundStyle(.secondary)
            Text("Wine, FEX and Crispier go into \(Paths.wineRoot.path.replacingOccurrences(of: Paths.home.path, with: "~")). " +
                 "Your bottles and games stay where they are.")
               .font(.caption).foregroundStyle(.tertiary).multilineTextAlignment(.center).frame(maxWidth: 460)
         }
      }
      .padding(40)
      .frame(maxWidth: .infinity, maxHeight: .infinity)
      .onAppear { start() }
   }

   private func start() {
      guard !running else { return }
      running = true
      failure = nil
      Thread.detachNewThread {
         do {
            try RuntimeSetup.perform { s in DispatchQueue.main.async { step = s } }
            DispatchQueue.main.async { running = false; ready = true }
         } catch {
            DispatchQueue.main.async { running = false; failure = error.localizedDescription }
         }
      }
   }
}
