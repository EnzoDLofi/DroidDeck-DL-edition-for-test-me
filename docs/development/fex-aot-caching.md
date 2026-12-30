# FEX offline code-cache generation

DroidDeck can opt an individual FEX-launched game into FEX's existing code-cache generation path.

## Scope and behavior

This uses FEX's `EnableCodeCachingWIP` option. It is separate from FEX's normal disk cache and is still marked WIP upstream. With it enabled, FEX records code maps while a program runs; `FEXServer` processes those maps with the packaged `FEXOfflineCompiler` and writes cache artifacts to the existing `FEX_APP_CACHE_LOCATION`.

This is not a static whole-game precompile before first launch. The first run still performs normal JIT work while collecting code, and may incur extra work. A later run may benefit from cached translations. Cache hits and performance depend on the workload and FEX version.

The feature remains off by default. The pinned FEX-2612.1 sources still contain TODOs for a unique code-cache configuration ID in `FEXServer/ProcessPipe.cpp`, `FEXOfflineCompiler/Main.cpp`, and `LinuxSyscalls/Syscalls.h`. DroidDeck's FEX patch replaces the fixed ID with `TSOEnabled() ? 1 : 2` in the server's cache lookup/freshness checks, offline compiler output naming, and runtime loader: TSO-enabled caches use ID 1 and TSO-disabled caches use ID 2. This makes mismatched server/game TSO settings use different cache filenames. The non-zero IDs also ensure legacy caches written with the old fixed ID 0 miss in both modes and are regenerated.

This key intentionally distinguishes TSO modes for code caches regardless of whether `EnableCodeCachingWIP` is enabled; existing cache files using the old fixed ID may be missed and regenerated. TSO is the only configuration dimension included by this patch, not a complete FEX configuration fingerprint. Lazy code-cache loading and code-cache validation are not enabled by this change.

## Enable for one game

In that game's DroidDeck environment settings, add:

```text
DD_FEX_AOT=1
```

Set `DD_FEX_AOT=0` to explicitly disable it for that game. The private `DD_FEX_AOT` switch is consumed by the launcher and is not passed to the emulated program. If the switch is omitted, this change does not override other explicitly configured FEX environment variables.

Use a FEX build that includes patch `0068-offline-code-cache-tso-key`. The launcher does not check for this patch. Run `grep -x offline-code-cache-tso-key /usr/local/share/fex-emu/.droiddeck-patches`; it prints the patch name when the installed build includes it.

Try it on one game first and compare cold and subsequent launches. Keep the option off for titles that regress or fail.

## Packaging and validation

The FEX build verifies that `FEX`, `FEXServer`, and `FEXOfflineCompiler` are all present after installation, and the updater checks that their required dynamic libraries resolve. Unit tests cover default-off behavior, opt-in, explicit opt-out, and removal of the launcher-only variable.
