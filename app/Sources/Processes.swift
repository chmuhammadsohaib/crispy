// SPDX-License-Identifier: MIT
// Processes: how Crispy starts crispy.sh so that each run's programs can be told apart, Stop for one app, and Wine
// sessions (which wineserver runs a bottle, Quit All, and what a second app in a running bottle must match).
//
// Wine starts every Windows child process through a double fork, so the unix process tree loses it at once (it's
// re-parented to launchd), and it rewrites each process's arguments with the Windows command line, so the environment
// can't be read back either. macOS keeps one thing through all of that: the process responsible for it (the one
// privacy prompts are attributed to). Each run is started through Crispy's own executable (`Crispy --run-group ...`)
// spawned as responsible for itself, so every process of the run, however Wine started it, has that helper as its
// responsible process, and the helper is still Crispy's own code for macOS's privacy checks.
import Darwin
import Foundation

// MARK: - Responsibility (libsystem, as Terminal and LLDB use it)

enum Responsibility {
   private typealias GetFn = @convention(c) (pid_t) -> pid_t
   private typealias DisclaimFn = @convention(c) (UnsafeMutablePointer<posix_spawnattr_t?>, Int32) -> Int32
   private static let handle = UnsafeMutableRawPointer(bitPattern: -2)  // RTLD_DEFAULT
   private static let getResponsible: GetFn? = dlsym(handle, "responsibility_get_pid_responsible_for_pid")
      .map { unsafeBitCast($0, to: GetFn.self) }
   private static let disclaim: DisclaimFn? = dlsym(handle, "responsibility_spawnattrs_setdisclaim")
      .map { unsafeBitCast($0, to: DisclaimFn.self) }

   static var available: Bool { getResponsible != nil && disclaim != nil }

   /// The process responsible for `pid` (itself when it was spawned as its own), nil if unknown
   static func responsible(for pid: pid_t) -> pid_t? {
      guard let getResponsible else { return nil }
      let r = getResponsible(pid)
      return r > 0 ? r : nil
   }

   static func setDisclaim(_ attr: UnsafeMutablePointer<posix_spawnattr_t?>) {
      _ = disclaim?(attr, 1)
   }
}

// MARK: - The run group helper

/// `Crispy --run-group <program> [args...]`: runs the program as a child and exits with its status, passing on
/// SIGTERM/SIGINT/SIGHUP. Crispy spawns it responsible for itself, so it is the responsible process of the whole run.
enum RunGroup {
   nonisolated(unsafe) static var child: pid_t = 0

   static func main(_ args: [String]) -> Int32 {
      guard let program = args.first else { return 2 }
      for sig in [SIGTERM, SIGINT, SIGHUP] {
         signal(sig) { s in if RunGroup.child > 0 { kill(RunGroup.child, s) } }
      }
      var pid: pid_t = 0
      let cargs = args.map { strdup($0) } + [nil]
      defer { cargs.forEach { free($0) } }
      let rc = posix_spawn(&pid, program, nil, nil, cargs, environ)
      guard rc == 0 else {
         fputs("could not start \(program): \(String(cString: strerror(rc)))\n", stderr)
         return 127
      }
      child = pid
      var status: Int32 = 0
      while waitpid(pid, &status, 0) < 0 && errno == EINTR {}
      return RunProcess.exitCode(status)
   }
}

// MARK: - Starting a run

/// A run's process (the run group helper, or the program itself when the helper can't be used)
final class RunProcess: @unchecked Sendable {
   let pid: pid_t
   /// The pid other processes of the run name as responsible (the helper's), nil when not known
   let group: pid_t?
   private let lock = NSLock()
   private var exited = false

   private init(pid: pid_t, group: pid_t?) {
      self.pid = pid
      self.group = group
   }

   /// Exit status as Foundation's Process reports it: the exit code, or the signal that ended it
   static func exitCode(_ status: Int32) -> Int32 {
      let sig = status & 0x7F
      return sig == 0 ? (status >> 8) & 0xFF : sig
   }

   var isRunning: Bool { lock.withLock { !exited } }

   func terminate() { if isRunning { kill(pid, SIGTERM) } }

   /// Starts `arguments` (the program first) with its output into `output`, in `directory`, through the run group
   /// helper when there is one. `onExit` runs on the main queue with the exit status.
   static func spawn(_ arguments: [String], environment: [String: String], directory: URL?, output: FileHandle,
                     onExit: @escaping @Sendable (Int32) -> Void) throws -> RunProcess {
      let helper = Bundle.main.executableURL?.path ?? CommandLine.arguments[0]
      let grouped = Responsibility.available && FileManager.default.isExecutableFile(atPath: helper)
      let argv = grouped ? [helper, "--run-group"] + arguments : arguments
      var attr: posix_spawnattr_t?
      posix_spawnattr_init(&attr)
      defer { posix_spawnattr_destroy(&attr) }
      // Only stdin (/dev/null), stdout and stderr (the log) reach the run
      posix_spawnattr_setflags(&attr, Int16(POSIX_SPAWN_CLOEXEC_DEFAULT))
      if grouped { Responsibility.setDisclaim(&attr) }
      var actions: posix_spawn_file_actions_t?
      posix_spawn_file_actions_init(&actions)
      defer { posix_spawn_file_actions_destroy(&actions) }
      posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0)
      posix_spawn_file_actions_adddup2(&actions, output.fileDescriptor, 1)
      posix_spawn_file_actions_adddup2(&actions, output.fileDescriptor, 2)
      if let directory { posix_spawn_file_actions_addchdir_np(&actions, directory.path) }
      let cargs = argv.map { strdup($0) } + [nil]
      let cenv = environment.map { strdup("\($0.key)=\($0.value)") } + [nil]
      defer { cargs.forEach { free($0) }; cenv.forEach { free($0) } }
      var pid: pid_t = 0
      let rc = posix_spawn(&pid, argv[0], &actions, &attr, cargs, cenv)
      guard rc == 0 else {
         throw NSError(domain: NSPOSIXErrorDomain, code: Int(rc),
                       userInfo: [NSLocalizedDescriptionKey: String(cString: strerror(rc))])
      }
      let process = RunProcess(pid: pid, group: grouped ? pid : nil)
      let waiter = Thread {
         var status: Int32 = 0
         while waitpid(pid, &status, 0) < 0 && errno == EINTR {}
         process.lock.withLock { process.exited = true }
         let code = exitCode(status)
         DispatchQueue.main.async { onExit(code) }
      }
      waiter.stackSize = 128 * 1024
      waiter.start()
      return process
   }
}

// MARK: - Looking at processes

enum ProcessScan {
   static func allPids() -> [pid_t] {
      let count = proc_listpids(UInt32(PROC_ALL_PIDS), 0, nil, 0)
      guard count > 0 else { return [] }
      var pids = [pid_t](repeating: 0, count: Int(count) / MemoryLayout<pid_t>.size + 64)
      let bytes = pids.withUnsafeMutableBufferPointer {
         proc_listpids(UInt32(PROC_ALL_PIDS), 0, $0.baseAddress, Int32($0.count * MemoryLayout<pid_t>.size))
      }
      return Array(pids.prefix(Int(bytes) / MemoryLayout<pid_t>.size)).filter { $0 > 0 }
   }

   static func parent(_ pid: pid_t) -> pid_t? {
      var info = proc_bsdinfo()
      let size = Int32(MemoryLayout<proc_bsdinfo>.size)
      guard proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, size) == size else { return nil }
      return pid_t(info.pbi_ppid)
   }

   /// The executable's path
   static func path(_ pid: pid_t) -> String? {
      var buffer = [CChar](repeating: 0, count: 4 * Int(MAXPATHLEN))
      guard proc_pidpath(pid, &buffer, UInt32(buffer.count)) > 0 else { return nil }
      return String(cString: buffer)
   }

   /// The path the program was started from, as given to exec (links not followed)
   static func execPath(_ pid: pid_t) -> String? {
      var mib: [Int32] = [CTL_KERN, KERN_PROCARGS2, pid]
      var size = 0
      guard sysctl(&mib, 3, nil, &size, nil, 0) == 0, size > 4 else { return nil }
      var buffer = [UInt8](repeating: 0, count: size)
      guard sysctl(&mib, 3, &buffer, &size, nil, 0) == 0, size > 4 else { return nil }
      var end = 4
      while end < size && buffer[end] != 0 { end += 1 }
      return end > 4 ? String(decoding: buffer[4 ..< end], as: UTF8.self) : nil
   }

   /// The first argument as the process shows it (Wine processes show their Windows command line:
   /// C:\windows\system32\services.exe)
   static func firstArgument(_ pid: pid_t) -> String? {
      var mib: [Int32] = [CTL_KERN, KERN_PROCARGS2, pid]
      var size = 0
      guard sysctl(&mib, 3, nil, &size, nil, 0) == 0, size > 4 else { return nil }
      var buffer = [UInt8](repeating: 0, count: size)
      guard sysctl(&mib, 3, &buffer, &size, nil, 0) == 0, size > 4 else { return nil }
      var i = 4
      while i < size && buffer[i] != 0 { i += 1 }  // the exec path
      while i < size && buffer[i] == 0 { i += 1 }
      var end = i
      while end < size && buffer[end] != 0 { end += 1 }
      guard end > i else { return nil }
      return String(decoding: buffer[i ..< end], as: UTF8.self)
   }

   /// Wine's own processes for a whole session (and the wineserver): started with its first program, they serve
   /// every program in the prefix, so stopping one app leaves them
   static let sessionPrograms: Set<String> = ["services.exe", "winedevice.exe", "plugplay.exe", "svchost.exe",
                                              "explorer.exe", "rpcss.exe", "lsass.exe", "wineboot.exe",
                                              "winemenubuilder.exe"]

   static func isSessionProcess(_ pid: pid_t) -> Bool {
      if let path = path(pid), (path as NSString).lastPathComponent == "wineserver" { return true }
      guard let arg = firstArgument(pid)?.lowercased() else { return false }
      let exe = arg.split(separator: " ").first.map(String.init) ?? arg
      guard exe.contains("\\windows\\system32\\") || exe.contains("\\windows\\syswow64\\") else { return false }
      let name = String(exe.split(separator: "\\").last ?? "")
      return sessionPrograms.contains(name)
   }

   /// The processes of a run: everything whose responsible process is the run's helper (wherever Wine re-parented
   /// it), plus the helper's descendants by parent (when responsibility isn't available), less Wine's session
   /// processes and the helper itself
   static func runProcesses(group: pid_t?, root: pid_t) -> [pid_t] {
      let pids = allPids()
      var members = Set<pid_t>()
      if let group {
         for pid in pids where pid != group && Responsibility.responsible(for: pid) == group { members.insert(pid) }
      }
      // Descendants by parent
      var parents: [pid_t: [pid_t]] = [:]
      for pid in pids { if let p = parent(pid) { parents[p, default: []].append(pid) } }
      var queue = [root]
      while let next = queue.popLast() {
         for child in parents[next] ?? [] where !members.contains(child) {
            members.insert(child)
            queue.append(child)
         }
      }
      members.remove(root)
      return members.filter { !isSessionProcess($0) }.sorted()
   }

   /// Ends a run's programs: SIGTERM, then SIGKILL for any left after `grace` seconds. Returns how many it ended.
   @discardableResult
   static func stopRun(group: pid_t?, root: pid_t, grace: TimeInterval = 3) -> Int {
      let targets = runProcesses(group: group, root: root)
      // The wrapper's bash is left to exit by itself once Wine has (it restores Game Mode on its way out)
      let wrappers = Set(targets.filter { (path($0) as NSString?)?.lastPathComponent == "bash" })
      let programs = targets.filter { !wrappers.contains($0) }
      for pid in programs { kill(pid, SIGTERM) }
      let deadline = Date().addingTimeInterval(grace)
      while Date() < deadline && programs.contains(where: { kill($0, 0) == 0 && !isZombie($0) }) {
         Thread.sleep(forTimeInterval: 0.2)
      }
      for pid in programs where kill(pid, 0) == 0 { kill(pid, SIGKILL) }
      return programs.count
   }

   static func isZombie(_ pid: pid_t) -> Bool {
      var info = proc_bsdinfo()
      let size = Int32(MemoryLayout<proc_bsdinfo>.size)
      guard proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, size) == size else { return true }
      return info.pbi_status == UInt32(SZOMB)
   }
}

// MARK: - Wine sessions

enum WineSession {
   /// The prefix's wineserver directory, as Wine names it (device and inode of the prefix)
   static func serverDir(_ prefix: URL) -> String? {
      var st = stat()
      guard stat(prefix.path, &st) == 0 else { return nil }
      return String(format: "/tmp/.wine-%u/server-%llx-%llx", getuid(), UInt64(UInt32(bitPattern: st.st_dev)),
                    UInt64(st.st_ino))
   }

   /// The wineservers holding the prefix's lock (normally one)
   static func servers(_ prefix: URL) -> [pid_t] {
      guard let dir = serverDir(prefix), FileManager.default.fileExists(atPath: dir + "/lock") else { return [] }
      let lsof = Process()
      lsof.executableURL = URL(fileURLWithPath: "/usr/sbin/lsof")
      lsof.arguments = ["-t", dir + "/lock"]
      let pipe = Pipe()
      lsof.standardOutput = pipe
      lsof.standardError = FileHandle.nullDevice
      guard (try? lsof.run()) != nil else { return [] }
      let out = pipe.fileHandleForReading.readDataToEndOfFile()
      lsof.waitUntilExit()
      return String(decoding: out, as: UTF8.self).split(whereSeparator: \.isNewline).compactMap { pid_t($0) }
         .filter { (ProcessScan.path($0) as NSString?)?.lastPathComponent == "wineserver" }
   }

   /// The wineserver running the prefix's session, as the wrapper names it: the folder it was started from
   /// (links resolved) and "wineserver"; nil when none runs
   static func runningServer(_ prefix: URL) -> URL? {
      servers(prefix).compactMap { ProcessScan.execPath($0) ?? ProcessScan.path($0) }.first.map {
         URL(fileURLWithPath: $0).deletingLastPathComponent().standardizedFileURL.resolvingSymlinksInPath()
            .appendingPathComponent("wineserver")
      }
   }

   /// The Wine root a run uses: CRISPY_ROOT in its environment, else Crispy's
   static func root(_ env: [String: String]) -> URL {
      env["CRISPY_ROOT"].map { URL(fileURLWithPath: ($0 as NSString).expandingTildeInPath) } ?? Paths.wineRoot
   }

   static func serverBinary(root: URL) -> URL {
      root.appendingPathComponent("install/bin").standardizedFileURL.resolvingSymlinksInPath()
         .appendingPathComponent("wineserver")
   }

   /// 1/0 as Wine reads WINEMSYNC (a number other than 0 turns it on), as the wrapper's msyncMode
   static func msyncMode(_ value: String?) -> Bool {
      guard let value else { return false }
      let digits = value.prefix { $0.isNumber }
      return !digits.isEmpty && (Int(digits) ?? 1) != 0
   }

   /// The msync mode a run would use: its WINEMSYNC, else the wrapper's saved msync for its root
   static func wantedMsync(_ env: [String: String]) -> Bool {
      if let value = env["WINEMSYNC"] { return msyncMode(value) }
      let config = root(env).appendingPathComponent("crispy.conf")
      let text = (try? String(contentsOf: config, encoding: .utf8)) ?? ""
      let line = text.split(whereSeparator: \.isNewline).last { $0.hasPrefix("msync=") }
      return msyncMode(line.map { String($0.dropFirst(6)) })
   }

   /// The running session's msync mode, as the wrapper records it (.kk-session-msync written just before the
   /// session's wineserver started); nil when nothing runs or it isn't known
   static func sessionMsync(_ prefix: URL) -> Bool? {
      guard let dir = serverDir(prefix), !servers(prefix).isEmpty else { return nil }
      let record = prefix.appendingPathComponent(".kk-session-msync")
      let fm = FileManager.default
      guard let recorded = (try? fm.attributesOfItem(atPath: record.path))?[.modificationDate] as? Date,
            let started = (try? fm.attributesOfItem(atPath: dir + "/socket"))?[.modificationDate] as? Date,
            started.timeIntervalSince(recorded) >= -1, started.timeIntervalSince(recorded) <= 31,
            let text = try? String(contentsOf: record, encoding: .utf8) else { return nil }
      return text.trimmingCharacters(in: .whitespacesAndNewlines) == "1"
   }

   /// Why a run with this environment can't join the Wine session running in the prefix (nil: it can, or none runs):
   /// a session is all msync or none, and every program in it must use the same Wine (CRISPY_ROOT)
   static func conflict(prefix: URL, env: [String: String], bottleName: String) -> String? {
      guard let server = runningServer(prefix) else { return nil }
      let wanted = serverBinary(root: root(env))
      if server.path != wanted.path {
         let running = server.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
         return "\(bottleName) is running programs on another Wine (\(running.path)) than this one uses "
            + "(\(root(env).path)). Every program in a bottle must use the same Wine: quit the bottle's programs "
            + "first."
      }
      let msync = wantedMsync(env)
      if let session = sessionMsync(prefix), session != msync {
         return "\(bottleName) is running programs with msync \(session ? "on" : "off"), and this one uses msync "
            + "\(msync ? "on" : "off"). A Wine session is all msync or none: quit the bottle's programs first, or "
            + "set this game's msync to \(session ? "On" : "Off")."
      }
      return nil
   }

   /// Ends every Wine program of the prefix and its wineserver: `wineserver -k` with the running wineserver's own
   /// binary (a bottle may run on another Wine root), then waits up to `timeout` for the session to end; a
   /// wineserver still there after that is killed. Returns whether the session ended.
   @discardableResult
   static func quitAll(_ prefix: URL, timeout: TimeInterval = 15) -> Bool {
      let pids = servers(prefix)
      guard !pids.isEmpty else { return true }
      var binaries = Set(pids.compactMap { ProcessScan.path($0) }.map { URL(fileURLWithPath: $0).standardizedFileURL })
      if binaries.isEmpty { binaries = [Paths.wineserver] }
      var env = ProcessInfo.processInfo.environment
      env["WINEPREFIX"] = prefix.path
      for binary in binaries {
         let kill = Process()
         kill.executableURL = binary
         kill.arguments = ["-k"]
         kill.environment = env
         kill.standardOutput = FileHandle.nullDevice
         kill.standardError = FileHandle.nullDevice
         try? kill.run()
         kill.waitUntilExit()
      }
      let deadline = Date().addingTimeInterval(timeout)
      while Date() < deadline && pids.contains(where: { Darwin.kill($0, 0) == 0 && !ProcessScan.isZombie($0) }) {
         Thread.sleep(forTimeInterval: 0.25)
      }
      for pid in pids where Darwin.kill(pid, 0) == 0 { Darwin.kill(pid, SIGKILL) }
      return servers(prefix).isEmpty
   }
}
