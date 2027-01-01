# Modes: System Integrity Protection, signing, upgrades

Windows programs expect three things macOS gives an arm64 process only with Apple's
`com.apple.developer.cross-architecture-support` entitlement: 4 KB memory pages, x86 memory ordering in hardware (TSO),
and the lowest 4 GB of addresses, which 32-bit programs need. With System Integrity Protection (SIP) on, macOS stops a
program that claims the entitlement without a certificate that allows it.

Crispy's Wine and FEX run with or without it and find out at start. One install serves every mode, with one signed copy
of the loader for each:

| Mode | Runs when | What you get |
|---|---|---|
| **noent** | Always | 64-bit programs. 16 KB pages, with 4 KB protections and x86 memory ordering kept in software |
| **full** | SIP off and the boot argument `amfi_get_out_of_my_way=1` | 64-bit and 32-bit programs, 4 KB pages, memory ordering in hardware |
| **profile** | SIP on, and the loader signed by a paid Apple developer team with the entitlement | As full |

`auto`, the default, takes the first that this Mac can run: profile, full, noent. All modes share the same bottles.

```sh
crispy.sh check          # what this Mac can run and which mode is active
crispy.sh mode           # the setting and each mode's state
crispy.sh mode noent     # always use one mode (auto, full, noent, profile)
CRISPY_MODE=full crispy.sh run game.exe    # for one run
```

The app has the same choice in Setup & Tools and shows the active mode in its header.

## What noent mode can't do

- **32-bit programs.** Crispy refuses to start one and says so. Many older games and some launchers are 32-bit.
- **Programs that protect their own code in 4 KB pieces** can become unusably slow, because every write next to that
  code is emulated. Forza Horizon 6 is one: it doesn't get past its first picture.
- **Speed:** code heavy on memory ordering is slower (18% in a synthetic test of nothing else). Games limited by the GPU
  showed no loss ([benchmarks](benchmarks.md#sip-on-and-off)). A process uses 1 to 8 MB more memory.

Tested with SIP on: GTA V Enhanced, Spider-Man Remastered and DOOM Eternal, with ray tracing off. Not tested with SIP on:
ray tracing, frame generation, Red Dead Redemption 2, DOOM: The Dark Ages, DOOM (2016), sessions of several hours.

<details>
<summary>How noent mode keeps 4 KB protections on 16 KB pages</summary>

A read-only 4 KB page inside a writable 16 KB page makes the whole 16 KB page read-only to the hardware. A write to one of
its writable neighbours faults and Wine performs it through a second, writable mapping (about 5 µs). A page that faults
more than 256 times in 10 ms is opened for 50 ms, unless it holds code.

| Variable | Default | Use |
|---|---|---|
| `WINE_EXACT_WP` | `1` | `0`: no exact 4 KB protection. `2`: writes to no-access 4 KB pages fault too (slow with Wine Mono) |
| `WINE_EXACT_WP_RATE` | `256` | Emulated writes in 10 ms before a page is opened; `<n>,<ms>` also sets for how long; `0`: never |
| `FEX_JITDUALMAPPING` | on with SIP off, tested at the first run otherwise | `1`: FEX writes its translated code through one mapping and runs it from another. Without it games that keep rewriting their code stutter, and large programs start more slowly |

Reads of no-access 4 KB pages never fault, and emulated exclusive stores compare values, so they don't notice a value that
changed and changed back.
</details>

## Full mode: SIP off

This lowers the Mac's security for every program. Use it only if you need 32-bit programs or Forza Horizon 6.

1. Shut down, hold the power button until the startup options appear, choose Options, open Terminal from the Utilities
   menu and run `csrutil disable`. Restart.
2. In macOS: `sudo nvram boot-args="amfi_get_out_of_my_way=1"`. Restart again.
3. `crispy.sh check` should say `active: full`.

To go back: `sudo nvram -d boot-args`, then `csrutil enable` in Recovery. Crispy changes to noent mode by itself.

A bottle set up in noent mode has no 32-bit part. The first full-mode run in it adds one.

## Profile mode: a paid developer team

A paid Apple Developer Program team can give the loader the entitlement properly, which brings full mode with SIP on.
Crispy has the path ready; it needs your team's certificate and profile:

1. In the developer portal, make an App ID with the Cross-Architecture Support capability and a provisioning profile for
   it: development (which lists this Mac) or Developer ID.
2. Put the profile into `~/Library/Crispy/signing/` as `<any name>.provisionprofile`.
3. Choose the certificate from your keychain and sign:

```sh
crispy.sh identity                                   # lists the certificates
crispy.sh identity "Apple Development: <name> (<id>)"
crispy.sh install                                    # signs the loader's app bundle with it
crispy.sh check                                      # active: profile
```

`check` says what is missing if the profile isn't valid for this Mac, the team or the entitlement. A free team's profile
doesn't carry the entitlement.

## Upgrades and rollback

`build.sh install` uses these commands. They never write into the Wine that is in use:

```sh
crispy.sh upgrade --stage-only <wine build> <fex>    # put a new pair in install.next and test it there
crispy.sh --stage run <game.exe>                     # try it, in a copy of the Default bottle (prefix-stage)
crispy.sh upgrade --swap                             # make it the one in use
crispy.sh rollback-install                           # back to the previous pair; again to redo
```

- The test runs each loader copy macOS allows, then small arm64, x86_64 and (in full mode) 32-bit programs and a Vulkan
  program in a throwaway bottle. A pair that fails can't be swapped in.
- `--swap` and `rollback-install` are refused while a Windows program runs.
- `--stage` uses its own bottle, an APFS clone, with its own copy of the Windows user folders, so a test can't change
  your saves. Delete `prefix-stage` when you no longer need it.
- After a swap or a rollback, the first run in each bottle updates it for that Wine (about 12 seconds).
