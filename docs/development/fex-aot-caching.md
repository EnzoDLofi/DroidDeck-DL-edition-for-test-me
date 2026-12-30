# FEX offline code-cache generation

DroidDeck can opt an individual FEX-launched game into FEX's existing code-cache generation path.

## Scope and behavior

This uses FEX's `EnableCodeCachingWIP` option. It is separate from FEX's normal disk cache and is still marked WIP upstream. With it enabled, FEX records code maps while a program runs; `FEXServer` processes those maps with the packaged `FEXOfflineCompiler` and writes cache artifacts to the existing `FEX_APP_CACHE_LOCATION`.

This is not a static whole-game precompile before first launch. The first run still performs normal JIT work while collecting code, and may incur extra work. A later run may benefit from cached translations. Cache hits and performance depend on the workload and FEX version.

The feature remains off by default. Cache filenames distinguish TSO enabled from TSO disabled, preventing a cache compiled in one mode from being loaded in the other. If the shared FEXServer was started with a different TSO setting, this can cause a cache miss rather than loading incompatible code. Lazy code-cache loading and code-cache validation are not enabled by this change.

## Enable for one game

In that game's DroidDeck environment settings, add:

```text
DD_FEX_AOT=1
```

Set `DD_FEX_AOT=0` to explicitly disable it for that game. The private `DD_FEX_AOT` switch is consumed by the launcher and is not passed to the emulated program. If the switch is omitted, this change does not override other explicitly configured FEX environment variables.

Try it on one game first and compare cold and subsequent launches. Keep the option off for titles that regress or fail.

## Packaging and validation

The FEX build now verifies that `FEX`, `FEXServer`, and `FEXOfflineCompiler` are all present after installation, so an artifact cannot silently omit the offline compiler. Unit tests cover default-off behavior, opt-in, explicit opt-out, and removal of the launcher-only variable.
