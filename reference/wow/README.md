# World of Warcraft (reference)

World of Warcraft's macOS client was the program the Darwin layer was built
against: a large, real AppKit and Metal application with networking,
audio, input and a few hundred shaders. Nothing in Eclipse FreeBSD depends
on it, and this repository does not fetch or install it. These files record
what it took, for anyone using it as a test case the same way.

## Where it stands

WoW: Forever 1.60.1 (the universal x86_64 and arm64 client) starts, compiles
its pipelines (about 600 on five threads; Indium caches them on disk, so
later starts take seconds), opens its window, plays the intro cinematic with
sound and subtitles, and shows its login screen (2026-12-27). Next is logging
in; the open Metal items are
in [docs/future.md](../../docs/future.md#darwin-layer).

## Files

| File | What |
|---|---|
| `wow-macos.sh`, `wow-macos.desktop` | Launcher and menu entry: checks the `darwin` service, then starts the client from its install directory, logging to `/tmp/wow-macos.log` |
| `imports.txt`, `selectors.txt` | The client's imported symbols and Objective-C selectors (from `nm` and `otool`): the checklist the Darwin layer was built from (30 dylibs, 1,111 symbols, 1,452 selectors) |
| `casc_shaders.py` | Finds the game's Metal shader files in its root manifest and fetches a few |
| `tally_metal.py` | Fetches every Metal shader file of a build and counts compiled (AIR) against source permutations: 94% AIR, 6% Metal source |
| `metal/air-corpus.sh`, `metal/agx-corpus.sh`, `metal/msl-corpus.sh` | Run every one of the game's shaders through `air2nir` and `air_agx` offline (and the source ones through Apple's compiler first), reporting what compiles |
| `tact_install_tags.py` | Prints the install-manifest tags and executables of a Blizzard product |

The game was installed and updated with
[wowupd](https://github.com/bjthompson805/wowupd), a separate program that
installs WoW clients from Blizzard's CDN without the Battle.net launcher.

## Notes

- Running it needs the `darwin` service started (`service darwin status`)
  and the client's directory; `ulimit -c 0` keeps a crash from writing a
  large core file. If the client shows a "3D acceleration" dialog, it waits
  there until killed.
- Its logs are in the install's `Logs/` directory (`gx.log` for graphics)
  and crash reports in `Errors/`.
- `INDIUM_AGX_TRACE=1` makes Indium log passes, draws, bindings and each
  pipeline's AIR under `/compat/darling/private/tmp/indium-trace`.
- The client's `__TEXT` is encrypted on disk; symbolizing a crash needs the
  decrypted text from memory.
