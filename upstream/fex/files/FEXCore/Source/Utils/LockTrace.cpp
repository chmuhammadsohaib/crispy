// SPDX-License-Identifier: MIT
#include <FEXCore/Utils/LockTrace.h>

#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <sys/syscall.h>
#endif

namespace FEXCore::LockTrace {
namespace {
  constexpr size_t MaxRecords = 4096; // power of two
  Record Table[MaxRecords];
  Record Overflow;
  std::atomic<size_t> Used {};

#ifdef _WIN32
  // No thread_local: FEX's DLL runs before its implicit TLS is set up (process and thread init). Records are found by
  // thread id in an open-addressed table instead (ids of exited threads come back with new threads: same record).
  std::atomic<uint32_t> Keys[MaxRecords];
#else
  thread_local Record* Mine {};
#endif
} // namespace

Record* Self() {
#ifdef _WIN32
  const uint32_t Tid = GetCurrentThreadId();
  size_t Slot = (static_cast<size_t>(Tid) * 0x9E3779B1u) & (MaxRecords - 1);
  for (size_t Probe = 0; Probe < MaxRecords; ++Probe, Slot = (Slot + 1) & (MaxRecords - 1)) {
    uint32_t Key = Keys[Slot].load(std::memory_order_acquire);
    if (Key == Tid) [[likely]] {
      return &Table[Slot];
    }
    if (Key == 0) {
      if (Keys[Slot].compare_exchange_strong(Key, Tid, std::memory_order_acq_rel) || Key == Tid) {
        Table[Slot].Tid.store(Tid, std::memory_order_release);
        Used.fetch_add(1, std::memory_order_relaxed);
        return &Table[Slot];
      }
    }
  }
  return &Overflow;
#else
  if (Mine) [[likely]] {
    return Mine;
  }
  const size_t Index = Used.fetch_add(1, std::memory_order_relaxed);
  Record* R = Index < MaxRecords ? &Table[Index] : &Overflow;
  R->Tid.store(static_cast<uint32_t>(::syscall(SYS_gettid)), std::memory_order_release);
  Mine = R;
  return R;
#endif
}

size_t Records(Record** Out, size_t Max) {
  size_t N = 0;
#ifdef _WIN32
  for (size_t i = 0; i < MaxRecords && N < Max; ++i) {
    if (Keys[i].load(std::memory_order_acquire)) {
      Out[N++] = &Table[i];
    }
  }
#else
  N = std::min(Used.load(std::memory_order_acquire), std::min(Max, MaxRecords));
  for (size_t i = 0; i < N; ++i) {
    Out[i] = &Table[i];
  }
#endif
  return N;
}

const char* SiteName(uint8_t S) {
  static const char* const Names[] = {
    "none",          "compile",       "compile-single-step", "exit-link-lookup", "exit-link-patch", "remove-entry", "write-fault",
    "protect-notify", "free-notify",  "exec-flags",          "invalidate",       "validated-block", "mono-backpatch", "image-map",
    "read-file",     "thread-init",   "thread-term",         "thread-context",   "other",
  };
  static_assert(sizeof(Names) / sizeof(Names[0]) == static_cast<size_t>(Site::Count));
  return S < static_cast<uint8_t>(Site::Count) ? Names[S] : "?";
}
} // namespace FEXCore::LockTrace
