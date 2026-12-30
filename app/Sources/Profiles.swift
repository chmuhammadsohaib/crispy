// SPDX-License-Identifier: MIT
// Game profiles: data files that say how a game runs best here (its graphics API, environment, DLL overrides, msync,
// notes and the dependencies its bottle wants), matched by the executable's name and optionally its size, version or
// the files next to it. Crispy ships some (Resources/profiles/*.json); files in ~/Library/Application Support/Crispy/
// profiles add more or replace a shipped one with the same id. A game added to the library gets its profile applied;
// games already there only get it when asked (Apply profile).
import AppKit
import Foundation
import SwiftUI

struct GameProfile: Codable, Identifiable, Equatable {
   struct Match: Codable, Equatable {
      /// The executable's file name (any case)
      var exe: String
      /// Its size in bytes
      var size: Int64?
      /// Its file version (the version resource's), or the start of it ("1.0" matches "1.0.1491.0")
      var version: String?
      /// Files that must be next to it (RDR2's Launcher.exe sits next to RDR2.exe)
      var siblings: [String]?

      /// How specific it is: the profile whose match names more wins
      var conditions: Int { 1 + (size == nil ? 0 : 1) + (version == nil ? 0 : 1) + (siblings?.count ?? 0) }
   }

   struct Setup: Codable, Equatable {
      /// Dependencies the game's bottle wants (ids from the bottle dependencies: corefonts, mono, vcrun2022, ...)
      var dependencies: [String]?
   }

   enum Source: String { case bundled = "Crispy", user = "yours" }

   /// The file's name without .json when the file has no id
   var id: String
   var name: String
   var match: [Match]
   var graphics: GraphicsAPI?
   /// NAME=value lines, as the extra environment takes them
   var environment: [String]?
   /// DLL lists and how they load ("concrt140,msvcp140": "n,b"), added to WINEDLLOVERRIDES
   var dllOverrides: [String: String]?
   var msync: Bool?
   var notes: String?
   var setup: Setup?
   var source = Source.bundled

   enum CodingKeys: String, CodingKey {
      case id, name, match, graphics, environment, dllOverrides, msync, notes, setup
   }

   init(from decoder: Decoder) throws {
      let c = try decoder.container(keyedBy: CodingKeys.self)
      id = try c.decodeIfPresent(String.self, forKey: .id) ?? ""
      name = try c.decode(String.self, forKey: .name)
      match = try c.decode([Match].self, forKey: .match)
      graphics = try c.decodeIfPresent(GraphicsAPI.self, forKey: .graphics)
      environment = try c.decodeIfPresent([String].self, forKey: .environment)
      dllOverrides = try c.decodeIfPresent([String: String].self, forKey: .dllOverrides)
      msync = try c.decodeIfPresent(Bool.self, forKey: .msync)
      notes = try c.decodeIfPresent(String.self, forKey: .notes)
      setup = try c.decodeIfPresent(Setup.self, forKey: .setup)
   }

   /// The WINEDLLOVERRIDES entries ("list=mode"), in a stable order
   var overrideEntries: [String] { (dllOverrides ?? [:]).sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" } }

   /// What applying it sets, for the confirmation and the game page
   var summary: String {
      var parts: [String] = []
      if let graphics { parts.append("Graphics \(graphics.rawValue)") }
      if let msync { parts.append("msync \(msync ? "on" : "off")") }
      let env = environment ?? []
      if !env.isEmpty { parts.append(env.map { String($0.prefix { $0 != "=" }) }.joined(separator: ", ")) }
      if !overrideEntries.isEmpty { parts.append("DLL overrides for the game's own \(overrideEntries.count == 1 ? "DLLs" : "DLL sets")") }
      if let deps = setup?.dependencies, !deps.isEmpty { parts.append("bottle setup: \(deps.joined(separator: ", "))") }
      return parts.joined(separator: "; ")
   }
}

enum Profiles {
   /// The app's own profiles (CRISPY_BUNDLED_PROFILES moves them, for tests)
   static var bundledFolder: URL? {
      ProcessInfo.processInfo.environment["CRISPY_BUNDLED_PROFILES"].map { URL(fileURLWithPath: $0) }
         ?? Bundle.main.resourceURL?.appendingPathComponent("profiles")
   }

   /// Every profile: the app's, then the user's (a user file with a shipped profile's id replaces it). Files that
   /// don't read are reported in `problems`.
   static func load() -> (profiles: [GameProfile], problems: [String]) {
      var byId: [String: GameProfile] = [:], order: [String] = [], problems: [String] = []
      for (folder, source) in [(bundledFolder, GameProfile.Source.bundled), (Paths.userProfiles, .user)] {
         guard let folder else { continue }
         let files = ((try? FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)) ?? [])
            .filter { $0.pathExtension.lowercased() == "json" }.sorted { $0.lastPathComponent < $1.lastPathComponent }
         for file in files {
            do {
               var profile = try JSONDecoder().decode(GameProfile.self, from: Data(contentsOf: file))
               if profile.id.isEmpty { profile.id = file.deletingPathExtension().lastPathComponent }
               profile.source = source
               guard !profile.match.isEmpty else { problems.append("\(file.lastPathComponent): no match"); continue }
               if byId[profile.id] == nil { order.append(profile.id) }
               byId[profile.id] = profile
            } catch {
               problems.append("\(file.lastPathComponent): \(error.localizedDescription)")
            }
         }
      }
      return (order.compactMap { byId[$0] }, problems)
   }

   /// The profiles, read again only when a profile file was added, removed or changed (game pages ask on every
   /// redraw)
   static var all: [GameProfile] {
      let key = fingerprint()
      if let (known, profiles) = cache, known == key { return profiles }
      let profiles = load().profiles
      cache = (key, profiles)
      return profiles
   }

   /// The profile files' names, sizes and dates
   private static func fingerprint() -> [String] {
      [bundledFolder, Paths.userProfiles].compactMap { $0 }.flatMap { folder -> [String] in
         let keys: [URLResourceKey] = [.contentModificationDateKey, .fileSizeKey]
         return ((try? FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: keys)) ?? [])
            .map { url in
               let v = try? url.resourceValues(forKeys: Set(keys))
               return "\(url.path)|\(v?.fileSize ?? -1)|\(v?.contentModificationDate?.timeIntervalSince1970 ?? 0)"
            }.sorted()
      }
   }

   nonisolated(unsafe) private static var cache: ([String], [GameProfile])?

   static func named(_ id: String?) -> GameProfile? { id.flatMap { id in all.first { $0.id == id } } }

   /// The profile for an executable: the one whose matching rule names the most, if any matches
   static func match(_ exe: URL, in profiles: [GameProfile]? = nil) -> GameProfile? {
      var best: (GameProfile, Int)?
      for profile in profiles ?? all {
         for rule in profile.match where matches(rule, exe) && rule.conditions > (best?.1 ?? 0) {
            best = (profile, rule.conditions)
         }
      }
      return best?.0
   }

   static func matches(_ rule: GameProfile.Match, _ exe: URL) -> Bool {
      guard exe.lastPathComponent.caseInsensitiveCompare(rule.exe) == .orderedSame else { return false }
      let fm = FileManager.default
      if let size = rule.size {
         guard (try? fm.attributesOfItem(atPath: exe.path))?[.size] as? Int64 == size else { return false }
      }
      if let siblings = rule.siblings {
         let folder = exe.deletingLastPathComponent()
         let names = Set(((try? fm.contentsOfDirectory(atPath: folder.path)) ?? []).map { $0.lowercased() })
         guard siblings.allSatisfy({ names.contains($0.lowercased()) }) else { return false }
      }
      if let version = rule.version {
         guard let found = PEVersion.fileVersion(exe), found == version || found.hasPrefix(version + ".") else { return false }
      }
      return true
   }
}

/// A PE file's version, from its version resource's fixed part (VS_FIXEDFILEINFO)
enum PEVersion {
   static func fileVersion(_ url: URL) -> String? {
      guard let data = try? Data(contentsOf: url, options: .mappedIfSafe) else { return nil }
      let key = Array("VS_VERSION_INFO".utf16).flatMap { [UInt8($0 & 0xFF), UInt8($0 >> 8)] }
      let signature: [UInt8] = [0xBD, 0x04, 0xEF, 0xFE]
      return data.withUnsafeBytes { (raw: UnsafeRawBufferPointer) -> String? in
         guard let base = raw.baseAddress else { return nil }
         var offset = 0
         while offset < raw.count, let hit = memmem(base + offset, raw.count - offset, key, key.count) {
            let at = base.distance(to: UnsafeRawPointer(hit))
            // The fixed part follows the key within a few bytes of padding
            let window = min(raw.count - at, 64)
            if let sig = memmem(base + at, window, signature, signature.count) {
               let o = base.distance(to: UnsafeRawPointer(sig))
               guard o + 16 <= raw.count else { return nil }
               func u32(_ p: Int) -> UInt32 { raw.loadUnaligned(fromByteOffset: p, as: UInt32.self).littleEndian }
               let ms = u32(o + 8), ls = u32(o + 12)
               return "\(ms >> 16).\(ms & 0xFFFF).\(ls >> 16).\(ls & 0xFFFF)"
            }
            offset = at + key.count
         }
         return nil
      }
   }
}

extension GameSettings {
   /// The settings with a profile applied: its graphics API and msync, its environment lines (each replacing the extra
   /// environment's line for the same variable, under a "# Profile: <name>" line) and its DLL overrides (added to
   /// WINEDLLOVERRIDES). Everything else, and the extra environment's other lines, stays.
   func applying(_ profile: GameProfile) -> GameSettings {
      var out = self
      if let graphics = profile.graphics { out.graphics = graphics }
      var profileLines = profile.environment ?? []
      var replaced = Set(profileLines.map { String($0.prefix { $0 != "=" }).trimmingCharacters(in: .whitespaces) })
      if let msync = profile.msync {
         out.msync = msync ? .on : .off
         replaced.insert("WINEMSYNC")  // the extra environment would win over the choice
      }
      if !profile.overrideEntries.isEmpty {
         let existing = (profileLines.last { $0.hasPrefix("WINEDLLOVERRIDES=") }.map { String($0.dropFirst(17)) }
            ?? extraValue("WINEDLLOVERRIDES") ?? "")
         var entries = existing.split(separator: ";").map { $0.trimmingCharacters(in: .whitespaces) }.filter { !$0.isEmpty }
         for entry in profile.overrideEntries where !entries.contains(entry) { entries.append(entry) }
         profileLines.removeAll { $0.hasPrefix("WINEDLLOVERRIDES=") }
         profileLines.append("WINEDLLOVERRIDES=" + entries.joined(separator: ";"))
         replaced.insert("WINEDLLOVERRIDES")
      }
      let marker = "# Profile: \(profile.name)"
      var lines = extraEnv.split(separator: "\n", omittingEmptySubsequences: false).map(String.init).filter { line in
         let trimmed = line.trimmingCharacters(in: .whitespaces)
         if trimmed == marker { return false }
         guard !trimmed.hasPrefix("#"), let eq = trimmed.firstIndex(of: "=") else { return true }
         return !replaced.contains(trimmed[..<eq].trimmingCharacters(in: .whitespaces))
      }
      while lines.last?.trimmingCharacters(in: .whitespaces).isEmpty == true { lines.removeLast() }
      if !profileLines.isEmpty { lines += [marker] + profileLines }
      out.extraEnv = lines.joined(separator: "\n")
      return out
   }
}

// MARK: - Game page

/// The profile part of a game's settings: the profile in use with its notes, or the matching one to apply
struct ProfileCard: View {
   let game: Game
   @Binding var settings: GameSettings
   @ObservedObject var library: Library
   /// Opens the dependencies sheet for the profile's bottle setup
   var installDependencies: ([String]) -> Void
   @State private var confirming: GameProfile?
   @State private var profiles: [GameProfile] = []

   private var current: GameProfile? { game.profile.flatMap { id in profiles.first { $0.id == id } } }
   private var matching: GameProfile? { Profiles.match(game.url, in: profiles) }

   var body: some View {
      Group {
         if let id = game.profile {
            Card(title: "Profile: \(current?.name ?? id)", symbol: "doc.text") {
               if let current {
                  if let notes = current.notes { Text(notes).font(.caption).foregroundStyle(.secondary) }
                  Text(current.summary).font(.caption2).foregroundStyle(.tertiary)
                  HStack {
                     if let deps = current.setup?.dependencies, !deps.isEmpty {
                        Button("Bottle Setup…") { installDependencies(deps) }
                           .help("Install what the profile says the bottle needs: \(deps.joined(separator: ", "))")
                     }
                     Spacer()
                     Button("Apply Again…") { confirming = current }
                        .help("Set the profile's settings again (after changing them)")
                  }
                  .controlSize(.small)
               } else {
                  Text("The profile \(id) isn't installed any more; the settings it set stay.").font(.caption)
                     .foregroundStyle(.secondary)
               }
            }
         } else if let matching {
            Card(title: "Profile available", symbol: "doc.badge.plus") {
               Text("\(matching.name) (\(matching.source.rawValue)): \(matching.summary)").font(.caption)
                  .foregroundStyle(.secondary)
               Button("Apply Profile…") { confirming = matching }
                  .buttonStyle(.borderedProminent).tint(Theme.accent).controlSize(.small)
            }
         }
      }
      .onAppear { profiles = Profiles.all }
      .confirmationDialog("Apply the \(confirming?.name ?? "") profile?", isPresented: Binding(
         get: { confirming != nil }, set: { if !$0 { confirming = nil } }), titleVisibility: .visible) {
         if let profile = confirming {
            Button("Apply") { apply(profile) }
         }
         Button("Cancel", role: .cancel) { confirming = nil }
      } message: {
         Text("It sets: \(confirming?.summary ?? ""). Your other settings and environment lines stay; lines for the same "
              + "variables are replaced.")
      }
   }

   private func apply(_ profile: GameProfile) {
      // The entry gets the profile first, so the settings saved next keep it
      var updated = library.games.first { $0.id == game.id } ?? game
      updated.profile = profile.id
      library.update(updated)
      settings = settings.applying(profile)
      confirming = nil
   }
}
