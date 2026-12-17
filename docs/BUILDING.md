# Building cdirecomp

Use CMake 3.24+, C11/C++20 compilers, Ninja, Python 3.11+, zlib and SDL2 development files. Initialize submodules recursively before configuring. On Windows, use an actual MinGW or Visual Studio toolchain; on Linux install the SDL2 development package.

The root CMake project builds the compilers and component tests without private inputs. `BUILD_TESTING=OFF` omits tests. The recompiler also builds independently with `cmake -S recompiler -B build/recompiler`.

## Generate a system ROM

Create the output parent directory, then run:

```sh
build/recompiler/CdiRecompBios /path/to/player.rom --emit --out build/generated/bios --seeds bios/cdrtos_discovered.txt
```

Use `.exe` on Windows. `--out` is required for emission. The output contains `cdrtos_full.c`, `cdrtos_dispatch.c` and `bios_identity.h`. The player rejects BIOS bytes that differ from this identity. The seeds are extra observed entry points, not replacement routines.

## Build the standalone player

```sh
cmake -S . -B build/player -G Ninja -DCMAKE_BUILD_TYPE=Release -DCDI_BUILD_RUNTIME=ON -DCDI_BIOS_GENERATED_DIR=/absolute/path/to/generated/bios
cmake --build build/player --parallel 2
```

This builds `CdiRuntime` (`.exe` on Windows). `CDI_GAME_GENERATED_DIR` optionally supplies native OS-9 modules; an empty value builds a system player with interpreter fallback. It never defaults to a particular game's directory. The original CPU dispatch profile combines native OS-9 execution and clean-room fallback for uncovered code; HLE service backend selection is independent of that profile.

## Generate disc modules

```sh
build/recompiler/CdiRecomp /path/to/game.cue --emit --out /path/to/game-project/generated/modules
```

The disc argument can be any raw Mode-2 image that the pinned recomp-image-core mounts: a `.cue` with one or more BINARY files, a `.chd`, or a bare raw `.bin`. Cooked 2048-byte images are rejected because CD-i needs every sector's Mode-2 subheader. The engine interprets only the CD-i filesystem and OS-9 modules on top of the core's sector reads.

Export-layout options and observed module seeds are game facts. The named-offset32 Subr convention must be selected explicitly by a title that uses it. Do not assume it applies to every OS-9 module.

## Shared host cores

`external/shared-cores/` pins RetroPortingToolKit's recomp-image-core (disc-image containers and raw sectors), recomp-presentation-core (output layout, catch-up pacing deadlines, SDL2 upload/copy and PNG capture) and recomp-audio-core (resampling, ring and clock bridge to the host device). MCD212 rendering, CIAP/XA ADPCM synthesis and CD-i filesystem parsing remain engine code. In-memory disc mod pages stay in `runner/src/cdi_media.c`; the image file is never written.

## Reference and native implementations

Each `CDI_*_BACKEND` selects `LLE` or `HLE` at build time: VIDEO, LOADER, DRAWING, MEMORY, SERVICE, STREAMING, BOARD and GPU. Engine and consumer defaults are HLE. Reference alternatives are retained for explicitly requested accuracy work. `CDI_COSIM_BUILD=OFF` excludes co-simulation instrumentation from release builds.

## Build profiles

`CDIRECOMP_DEVELOPMENT` (default `ON`) is the development profile for quick, review and tooling builds: the always-on diagnostic rings, the TCP debug server (`TCP.md`) and its holds are compiled in. Player/release builds configure `-DCDIRECOMP_DEVELOPMENT=OFF -DCDI_COSIM_BUILD=OFF`: no ring is recorded and no listener exists; the interrupt safepoint, the counted interpreter fallback, the exit execution report, mods and saves are unchanged. The build record (`<runtime>.build.json`, `"development"`) carries the value, and the release packagers refuse any build that is not `OFF`.

Build artifacts and generated data are disposable. Native saves and settings are not: do not delete an old build directory without checking its contents.


## Development field costs

Development `frame_hashes` records retain host work/wait nanoseconds, the actual
field period, and CIAP device/interrupt-handler time from guest reset. Player
builds collect none of these fields. Work excludes the runtime pacer and debugger
holds. `host_present_ns` records `SDL_RenderPresent` separately within work: the
renderer does not request vsync, so that call is not guessed to be pacing wait.

The device span surrounds the complete `cdic_increment_time` call, including
early returns and existing audio/refill work. CIAP handler time opens only on an
accepted external CIAP vector. It closes at the common compiled/interpreted RTE
entry with the saved exception-frame SP; the return instruction itself is
outside the span. Nested returns cannot close a parent handler. Open spans are
split at field boundaries and waits excluded. The combined upper bound is
`ciap_device_ns + ciap_isr_ns - ciap_overlap_ns`; device work nested in a handler
is charged once. Entry/return/depth/error counters expose incomplete spans.
These are host times, not guest cycles or proof of a performance improvement.


`driver_requests` exposes the bounded development census at the original
ciapdriv seven-entry request table: selector/path mode, cumulative calls and
first/last register samples. Completed frame records contain bitsets into that
stable128-row table, allowing any later chosen contiguous window to be queried
without embedding a title or window into collection. Overflow is explicit.
This is a reached-entry census, not an HLE implementation or a cost estimate.
