// SPDX-License-Identifier: MIT
#pragma once
// SMCNursery: translations of code that keeps changing under one thread (a block on a validated page that already
// failed validation, a single-instruction block that runs once) go to a small per-thread code ring instead of the
// shared code buffer. They are never published to the shared lookup cache, never linked to or from other blocks and
// never pushed on the call-return stack, so the ring can be reused without telling other threads, and that churn no
// longer fills the shared buffer whose overflow drops every thread's translations at once.

#include "Interface/Core/SharedCodeBufferManager.h"

#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/robin_map.h>

#include <atomic>
#include <cstdint>

namespace FEXCore::Core {
struct NurseryState {
  fextl::unique_ptr<FEXCore::CPU::CodeBuffer> Buffer;
  // Entry RIP -> translation in the ring, valid until the ring wraps or any guest code range is invalidated
  fextl::robin_map<uint64_t, uintptr_t> Map;
  uint64_t EpochSeen {};
  uint64_t Wraps {};

  bool Contains(uintptr_t Address) const {
    const auto Base = reinterpret_cast<uintptr_t>(Buffer->GetBufferBase());
    return Address >= Base && Address < Base + Buffer->TotalAllocationSize();
  }
};

inline NurseryState* GetNursery(const InternalThreadState* Thread) {
  return static_cast<NurseryState*>(Thread->Nursery);
}

inline bool InNursery(const InternalThreadState* Thread, uintptr_t Address) {
  auto* N = GetNursery(Thread);
  return N && N->Contains(Address);
}
} // namespace FEXCore::Core
