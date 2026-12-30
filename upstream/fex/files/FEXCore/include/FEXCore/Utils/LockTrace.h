// SPDX-License-Identifier: MIT
#pragma once
// LockTrace: which thread holds or waits for FEX's global locks (CodeInvalidationMutex, ThreadCreationMutex), where it
// took them, since when and for which address, so a stall report can name the holder a waiting thread is stuck
// behind. Each thread writes only its own record (relaxed atomic stores, no locks); a reporter reads all of them.

#include <FEXCore/Utils/CompilerDefs.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace FEXCore::LockTrace {
enum class LockId : uint8_t {
  CodeInvalidation = 0,
  ThreadCreation = 1,
  Count = 2,
};

// Where a lock is taken
enum class Site : uint8_t {
  None,
  Compile,           // CompileBlock (shared)
  CompileSingleStep, // CompileSingleStep (shared)
  ExitLinkLookup,    // exit linker: cache lookup (shared)
  ExitLinkPatch,     // exit linker: patching the branch (shared)
  RemoveEntry,       // dropping a block from a thread's caches
  WriteFault,        // SMC write fault handler
  ProtectNotify,     // memory protection / allocation notification
  FreeNotify,        // free / unmap notification
  ExecFlags,         // process execute flags change
  Invalidate,        // range invalidation (flush, dirty, read, ...)
  ValidatedBlock,    // a validated block changed
  MonoBackpatch,     // mono backpatcher detection
  ImageMap,          // image map / unmap tracking
  ReadFile,          // file read into code
  ThreadInit,        // thread creation
  ThreadTerm,        // thread termination / suspension bookkeeping
  ThreadContext,     // context / debug register changes
  Other,
  Count,
};

enum Mode : uint8_t {
  ModeNone = 0,
  ModeShared = 1,
  ModeExclusive = 2,
};

struct alignas(64) Slot {
  std::atomic<uint8_t> Held {};    // Mode while held
  std::atomic<uint8_t> Waiting {}; // Mode while waiting
  std::atomic<uint8_t> HeldSite {};
  std::atomic<uint8_t> WaitSite {};
  std::atomic<uint16_t> Depth {};  // recursive holds
  std::atomic<uint64_t> HeldSince {};
  std::atomic<uint64_t> WaitSince {};
  std::atomic<uint64_t> HeldArg {}; // guest RIP being compiled, address being invalidated, ...
  std::atomic<uint64_t> WaitArg {};
};

struct Record {
  std::atomic<uint32_t> Tid {};
  Slot Slots[static_cast<size_t>(LockId::Count)];
};

// This thread's record (registered on first use; a shared dummy once the table is full)
FEX_DEFAULT_VISIBILITY Record* Self();
// Records of all threads that ever used a traced lock
FEX_DEFAULT_VISIBILITY size_t Records(Record** Out, size_t Max);
FEX_DEFAULT_VISIBILITY const char* SiteName(uint8_t S);

static inline uint64_t Now() {
#if defined(_M_ARM64) || defined(_M_ARM64EC) || defined(__aarch64__)
  uint64_t Ticks;
  __asm volatile("mrs %[t], cntvct_el0" : [t] "=r"(Ticks));
  return Ticks;
#else
  return 0;
#endif
}

static inline void BeginWait(LockId L, Site S, uint64_t Arg, Mode M) {
  auto& Sl = Self()->Slots[static_cast<size_t>(L)];
  Sl.WaitSite.store(static_cast<uint8_t>(S), std::memory_order_relaxed);
  Sl.WaitArg.store(Arg, std::memory_order_relaxed);
  Sl.WaitSince.store(Now(), std::memory_order_relaxed);
  Sl.Waiting.store(M, std::memory_order_release);
}

static inline void Acquired(LockId L, Site S, uint64_t Arg, Mode M) {
  auto& Sl = Self()->Slots[static_cast<size_t>(L)];
  Sl.Waiting.store(ModeNone, std::memory_order_relaxed);
  if (Sl.Depth.fetch_add(1, std::memory_order_relaxed) == 0) {
    Sl.HeldSite.store(static_cast<uint8_t>(S), std::memory_order_relaxed);
    Sl.HeldArg.store(Arg, std::memory_order_relaxed);
    Sl.HeldSince.store(Now(), std::memory_order_relaxed);
    Sl.Held.store(M, std::memory_order_release);
  }
}

static inline void Released(LockId L) {
  auto& Sl = Self()->Slots[static_cast<size_t>(L)];
  const auto D = Sl.Depth.load(std::memory_order_relaxed);
  if (D <= 1) {
    Sl.Depth.store(0, std::memory_order_relaxed);
    Sl.Held.store(ModeNone, std::memory_order_release);
  } else {
    Sl.Depth.store(D - 1, std::memory_order_relaxed);
  }
}

// RAII for a scoped acquisition: construct before taking the lock, call Acquired() right after; the destructor (run
// after the lock guard declared later is destroyed) marks it released.
class Scope final {
public:
  Scope(LockId L, Site S, uint64_t Arg, Mode M)
    : L {L}
    , S {S}
    , Arg {Arg}
    , M {M} {
    BeginWait(L, S, Arg, M);
  }
  void Acquired() {
    LockTrace::Acquired(L, S, Arg, M);
    Held = true;
  }
  ~Scope() {
    if (Held) {
      Released(L);
    } else {
      Self()->Slots[static_cast<size_t>(L)].Waiting.store(ModeNone, std::memory_order_relaxed);
    }
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  LockId L;
  Site S;
  uint64_t Arg;
  Mode M;
  bool Held {};
};
} // namespace FEXCore::LockTrace
