# Options Crispy's FEX adds

Options added to FEX's configuration (`FEXCore/Source/Interface/Config/Config.json.in`) for Windows
programs on arm64 macOS under Wine (ARM64EC for x86_64, WOW64 for 32-bit), mostly for programs that rewrite their own
code and trap on purpose (code protectors). Each option is read like any FEX option; under Wine the simplest way is
the environment: `FEX_<NAME IN CAPITALS>=<value>` (`FEX_SMCHOTPAGES=1`). Options marked "on" below are on by
default; everything else is off unless set.

## Defaults

These (SMCHotPages, DirectExceptionDispatch, SMCReinstate, SMCNursery,
JITCodeBufferMaxMB=512) are on for every program: without them, code that patches its own block can run stale, and data next to
code is far slower.

## Code buffers and exceptions

| Option | Default | Use |
|---|---|---|
| `JITDualMapping` | off (`crispy.sh` turns it on: always with SIP off, after a test otherwise) | Windows: map the JIT code buffer twice, executed through a read+execute view and written through a read+write view, instead of one read+write+execute mapping (macOS refuses writable and executable pages under Wine; one mapping flips pages between the two on faults). Falls back to one mapping if the views can't be mapped |
| `JITCodeBufferMaxMB` | `512` | Largest JIT code buffer in MB. When it fills, every translation is dropped and rebuilt (a stall); programs that keep generating code stall less often with a bigger one. Blocks more than 128 MB apart link through a literal |
| `DirectExceptionDispatch` | on | ARM64EC: raise first-chance guest exceptions (ud2, invalid instructions, int3, access violations in translated code) by building the dispatcher frame on the guest stack and entering `KiUserExceptionDispatcher` directly instead of an `NtRaiseException` system call. Second-chance exceptions and debugged processes still use the system call |
| `LoopSuspendChecks` | on | Windows: check the suspend doorbell at every decoded block of a compiled unit, not only at its entry, so a thread looping inside one unit suspends at once |
| `MXCSRFlags` | on | Report the SSE exception flags (MXCSR bits 5:0) the guest's operations raised, from the host FPSR, in `stmxcsr`/`fxsave`/`xsave` (and set them from `ldmxcsr`/`fxrstor`/`xrstor`). Off: the flags always read 0 |

## Self-modifying code

| Option | Default | Use |
|---|---|---|
| `SMCHotPages` | on | Windows `SMCChecks=mtrack`: a code page that keeps taking write faults stops being write-trapped; blocks translated from it validate their instruction bytes before each instruction (as `SMCChecks=full` for that page only). Trapped again once freed or no longer executable |
| `SMCHotPageFaults` | `8` | Write faults on one page within `SMCHotPageWindow` that make it a hot page |
| `SMCHotPageWindow` | `1000` | That window in milliseconds |
| `SMCLightValidationInvalidate` | on | Windows: when a validating block (full checks, hot pages) finds an instruction changed, drop only that block instead of invalidating its whole page in every thread |
| `SMCTrapBeforeDecode` | on | `mtrack`: write-protect a code page before its instructions are read for translation, not after the block is compiled, so a write in between is seen |
| `SMCReinstate` | on | Keep translations that invalidation drops, with a CRC of their guest bytes, and reuse one when its entry runs again with the same bytes (code that is decrypted and re-encrypted over and over) |
| `SMCNursery` | on | Translations of code that keeps changing under one thread go to a per-thread code ring that is reused without telling other threads, instead of the shared code buffer (whose overflow drops every translation). Not shared, linked or put on the call-return stack |
| `SMCNurseryMB` | `8` | Size of each thread's nursery ring in MB |

## Experimental (off; not part of the recommended set)

| Option | Default | Use |
|---|---|---|
| `CallRetEpoch` | off | Invalidation makes call-return stack entries miss by advancing a per-thread tag folded into return addresses, instead of decommitting the stack (constant cost). Turns `SMCWriteGrant` on |
| `DirectUD` | off | 64-bit guests: opcodes that are always invalid in 64-bit mode raise #UD straight from the dispatcher without translating anything (the bytes are decoded again each time). Not used under the trap flag or instruction breakpoints |
| `SMCCodePageFilter` | off | Windows: remember (hashed bitmap) which pages code was translated from and skip the walk over code buffers and thread caches for protection changes, frees and flushes that touch none of them |
| `SMCKeepCodeOnProtect` | off | Windows `mtrack`: keep translated code when a range only toggles between executable protections (RX <-> RWX), trapping its code pages again at once |
| `SMCWriteGrant` | off | Windows `mtrack`: after a store faults on a trapped code page, other threads translating from it wait a short grant (20 us, doubling up to 500 us) before trapping it again, so the store is retried |

## Diagnostics

| Option | Default | Use |
|---|---|---|
| `SMCStats` | off | Windows: SMC and guest exception counters every 2 s through Wine's debug output (lines start with `FEX SMC`), a stall reporter, the first 64 non-#UD guest exceptions, reinstate miss reasons, compile counts and the longest lock waits |
| `SMCStatsInterval` | `2000` | With `SMCStats`: below 2000, also a short timestamped counter line every this many milliseconds |

Lock tracing is always on (not an option): each thread records, without locks, where it holds or waits for
`CodeInvalidationMutex` and `ThreadCreationMutex`, since when and for which address. The `SMCStats` stall reporter prints
them as `FEX SMC lock:` lines naming the holder a waiting thread is stuck behind.

## Build option

| CMake option | Default | Use |
|---|---|---|
| `KEEP_FRAME_POINTERS` | `OFF` | Keep frame pointers (including leaf frames) in Release builds, so profilers and samplers can walk through FEX frames |
