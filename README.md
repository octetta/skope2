# skope2 — Tektronix-inspired audio oscilloscope

Version: `0.5.0` (vendoring `sk_scope_ipc` `v0.1.0`, `sk_dsp` `v1.6.0`)

## What This Is

`skope2` is a standalone, cross-platform C11/raylib real-time audio oscilloscope that attaches read-only to the [`sk_scope_ipc`](https://github.com/octetta/sk_scope_ipc) shared-memory audio + event ring buffer. It supports Stacked, Overlay, and Lissajous X-Y phase views across 5 stereo pairs (10 channels) plus live event-marker overlays.

## Why I'd Use It

- **Zero-impact DSP monitoring**: reads shared memory with lock-free seqlock snapshots, so the audio engine never blocks or allocates.
- **Idle-friendly**: polls `write_frame` and skips redraws when audio is silent, keeping CPU near 0%.
- **Portable**: single CMake/Makefile build on Linux, macOS, and Windows using raylib 5.5.

## Where octetta Uses It

- **sk3** (`skred`): pairs with `sk3`'s `scope-ipc` publisher to inspect live master + 4 track stereo buses and sequence/note events in real time.
- **Standalone DSP tools**: works with any producer using [`sk_scope_ipc`](https://github.com/octetta/sk_scope_ipc).

## Quick Example

```sh
make build
make run                           # connects to default shm name "skred-scope"
./build/skope my-scope             # connect to a custom shm name
./build/skope skred-scope voder2k  # multi-source in one window
./build/skope skred-scope:0 voder2k:0  # focus on pair 0 from each source
./build/skope --audio              # live microphone / line-in capture
./build/skope --stdin --rate 48000 --ch 2  # raw float32 PCM from stdin
./build/skope --udp 9000 --rate 48000 --ch 1  # raw float32 UDP packets
```

Defaults: `shm-name = skred-scope`. The app reconnects automatically while it
waits for a producer to publish the shared-memory scope buffer. On Windows the
name is mapped into the current user's `Local\\` object namespace; pass the same
plain name to both programs.

---

## Channel layout (`sk_scope_ipc`)

```
SKRED_SCOPE_CHANNELS = SKRED_SCOPE_TRACK_COUNT * 2 = 5 * 2 = 10
```

| CH | Description            |
|----|------------------------|
|  0 | Main bus — Left        |
|  1 | Main bus — Right       |
|  2 | Track 1 — Left         |
|  3 | Track 1 — Right        |
|  4 | Track 2 — Left         |
|  5 | Track 2 — Right        |
|  6 | Track 3 — Left         |
|  7 | Track 3 — Right        |
|  8 | Track 4 — Left         |
|  9 | Track 4 — Right        |

---

## Building

### Prerequisites

| Platform | Required packages |
|----------|-------------------|
| Linux    | `libasound2-dev libx11-dev libxrandr-dev libxi-dev libgl1-mesa-dev libxcursor-dev libxinerama-dev` |
| macOS    | Xcode command line tools |
| Windows  | Visual Studio 2022, or MinGW/MSYS2 |

raylib is fetched automatically from GitHub by CMake (tag 5.5) unless you
have a system installation.

### Quick build (Linux / Makefile)

```sh
make help
make build
make run
```

Or directly with CMake:

```sh
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . -j$(nproc)
./skope
```

### macOS application bundle

```sh
cmake -S . -B build-macos -DCMAKE_BUILD_TYPE=Release
cmake --build build-macos --config Release
open build-macos/skope.app
```

To install into a staging prefix or create a drag-and-drop DMG:

```sh
cmake --install build-macos --prefix stage
cmake --build build-macos --target package
```

The bundle identifier is `org.skred.skope`. The generated app is unsigned;
release distribution can apply the project owner's Developer ID signature and
notarization after packaging.

### Windows (MSVC)

```bat
mkdir build && cd build
cmake .. -G "Visual Studio 17 2022" -A x64
cmake --build . --config Release
Release\skope.exe
```

### Windows (MinGW / MSYS2)

```sh
pacman -S mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja
mkdir build && cd build
cmake .. -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja
./skope.exe
```

### Using a pre-installed raylib

```sh
cmake .. -DSKOPE_DOWNLOAD_RAYLIB=OFF
```

CMake will use `find_package(raylib)` and fail with a helpful message if
it is not found.

### Integrating scope-ipc.c from your skred tree

If you want to keep a single canonical copy of `scope-ipc.c`/`.h`, point
CMake at them:

```sh
cmake .. \
  -DSKOPE_SCOPE_IPC_DIR=/path/to/skred/src
```

---

## Keyboard shortcuts

### Stereo pairs

| Key         | Action                                      |
|-------------|---------------------------------------------|
| `0` – `4`  | Toggle stereo pair / track on or off        |
| `[` / `]`  | Select previous / next pair for scaling     |
| `+` / `-`  | Vertical scale ÷2 / ×2 (selected pair)      |
| `,` / `.`  | Vertical position down / up (hold to sweep) |

### Trigger

| Key            | Action                                        |
|----------------|-----------------------------------------------|
| `T`            | Cycle trigger mode: AUTO → NORMAL → SINGLE    |
| `E`            | Toggle edge: RISING ↔ FALLING                 |
| `F1`–`F5`      | Set trigger source pair                       |
| `↑` / `↓`    | Adjust trigger level (hold Shift = ×5 step)   |
| `A`            | Re-arm single-shot trigger                    |
| `H` / `⇧H`   | Increase / decrease holdoff (1 ms steps)      |
| `I`          | Toggle Independent (`IND`) / Linked (`LNK`) trigger |

### Time / View / Bench Tools

| Key          | Action                                   |
|--------------|------------------------------------------|
| `←` / `→`  | Time/div ×0.5 / ×2 (50 µs – 1 s range) |
| `⇧←` / `⇧→` | Scroll older / newer within the IPC buffer |
| `V` / `⇧V`   | Cycle pair viz (`TIME`/`X-Y`/`X-Y*`/`FFT`) / layout (`STACKED`/`OVERLAY`/`GRID`) |
| `U`          | Toggle AC / DC coupling on selected pair |
| `M`          | Toggle live `Vpp / RMS / DC / f0` readout |
| `C`          | Toggle interactive cursors (`dt`, `1/dt`, `dV`; drag on CRT) |
| `S`          | Save PNG screenshot (`skope-0001.png`)   |
| `W`          | Export visible trace to CSV + 16-bit WAV |
| `X`          | Toggle Math band (`A-B`, `A+B`, `(L-R)/2`) |
| `P`          | Toggle phosphor persistence              |
| `Space`      | Pause / freeze acquisition               |
| `G`          | Toggle grid                              |
| `L`          | Toggle dark phosphor / light paper theme |
| `K`          | Cycle LCD → Atari-vector-style text      |
| `D`          | Toggle HUD / status bar                  |
| `R`          | Reset all scales and positions           |
| `/`          | Toggle keyboard help overlay             |
| `Q`          | Quit                                     |

---

## Input Source Examples

### 1. Live Audio Capture (Mic / Line-In)
```sh
./build/skope --audio --rate 48000 --ch 2
```

### 2. Raw Float32 Stdin Pipe (`ffmpeg` / `python3` / CLI DSP)
```sh
# Decode any audio file to 48 kHz stereo float32 and pipe into skope2
ffmpeg -re -i song.wav -f f32le -ac 2 -ar 48000 - | ./build/skope --stdin --rate 48000 --ch 2

# Generate a quick 440 Hz sine test tone from Python
python3 -c 'import math, struct, sys, time
sr = 48000; ph = 0.0; inc = 2*math.pi*440.0/sr
while True:
    buf = bytearray()
    for _ in range(512):
        buf += struct.pack("<f", 0.5 * math.sin(ph))
        ph += inc
    sys.stdout.buffer.write(buf); sys.stdout.buffer.flush()
    time.sleep(512/sr)
' | ./build/skope --stdin --rate 48000 --ch 1
```

### 3. Raw Float32 UDP Stream (Embedded / Remote Telemetry)
```sh
./build/skope --udp 9000 --rate 48000 --ch 1
```
Send little-endian interleaved `float32` packets to UDP port `9000`:
```sh
python3 -c 'import math, socket, struct, time
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sr = 48000; ph = 0.0; inc = 2*math.pi*220.0/sr
while True:
    pkt = b"".join(struct.pack("<f", 0.6*math.sin(ph + i*inc)) for i in range(256))
    ph += 256 * inc
    sock.sendto(pkt, ("127.0.0.1", 9000))
    time.sleep(256/sr)
'
```

### 4. Multi-Source Shared Memory (`sk3` + `voder2k` Side-by-Side)
```sh
./build/skope skred-scope:0 voder2k-scope
```

---

## Trigger modes

| Mode   | Behaviour                                                        |
|--------|------------------------------------------------------------------|
| AUTO   | Free-run: display refreshes whenever new data arrives            |
| NORMAL | Only draw when a valid edge crossing is detected                 |
| SINGLE | Capture once on the next trigger, then freeze (press A to re-arm)|
| EVENT  | Lock window to incoming `sk_scope_ipc` events (`NOTE`, `GO`, etc.) |

---

## Display modes

The thin bar in the top bezel is the buffer overview. Its end ticks mark the
oldest and newest samples currently present in the shared-memory ring buffer;
the highlighted segment marks the window being displayed. Use `Shift+Left`
and `Shift+Right` to scroll that window through the buffered audio.

When the connected IPC header provides track metadata, skope uses the published
track names in labels and HUD chips and shows each track's synth dB setting next
to the per-division scope scale.

**STACKED** — the plot is divided into equal horizontal bands, one per
enabled stereo pair. Left and right are drawn together in each band, with a
translucent fill between them and a correlation meter on the right edge.
Good for seeing the full bus and track set without overlap.

**OVERLAY** — all enabled pairs share one plot area. Each pair has its own
color, vertical scale (`volts/div`), and vertical offset (in divisions).
Left is drawn solid, right is dimmer, and the fill shows stereo spread.

**LISSAJOUS** — X/Y phase scope where left is X and right is Y. Enabled
pairs are shown as cells, which is useful for checking mono compatibility,
stereo imaging, and mid/side balance.

**FFT** — 1024-pt Hann-windowed radix-2 spectrum plotted on a log-frequency
axis (`20 Hz`–Nyquist, with `100 Hz / 1 kHz / 10 kHz` markers) in P31 phosphor.
Press `V` on any selected pair to switch that band between `TIME`, `X-Y`,
`X-Y*`, and `FFT`.

---

## Persistence (phosphor)

When persistence is enabled, each new capture is drawn at full brightness
and up to 3 older traces are overlaid with exponentially decaying alpha
(default 0.6 s half-life). This mimics the phosphor burn of an analog
scope and is useful for revealing transient irregularities or jitter.

---

## CPU / refresh strategy

`skope` is designed not to compete with real-time audio playback elsewhere:
- **30 Hz render cap + idle sleep**: the main loop polls `write_frame` every `5 ms` and only redraws when new samples arrive (capped at `30 Hz`). When audio is silent or paused, CPU drops near `0%`.
- **`--stdin`**: blocks in kernel `fread()` on a reader thread (`0%` CPU when no pipe data arrives).
- **`--udp`**: non-blocking `recvfrom()` capped at 32 datagrams per poll tick.
- **`--audio`**: capture callback copies frames and bumps `write_frame` lock-free with zero allocations or mutexes.

---

## HiDPI / Retina

`FLAG_WINDOW_HIGHDPI` is set at startup; raylib 5.5 scales the
framebuffer accordingly on macOS Retina and Windows high-DPI displays.
`GetWindowScaleDPI()` is queried once after window creation and stored in
`dpi_scale_x/y`; all font sizes and line widths are multiplied through it.

On Linux with Wayland, set `RAYLIB_PLATFORM=PLATFORM_DESKTOP_SDL2` (or
pass `-DPLATFORM=PLATFORM_DESKTOP_SDL2` to cmake) and install
`libsdl2-dev` for automatic Wayland fractional-scale support.

---

## File layout

```
skope2/
├── CMakeLists.txt
├── LICENSE
├── LICENSE.txt
├── Makefile
├── README.md
├── VERSION
├── cmake/
│   ├── dpi.manifest           ← Windows Per-Monitor DPI awareness v2 manifest
│   └── dpi.rc.in              ← MinGW resource file to embed the manifest
└── src/
    ├── skope.c                ← oscilloscope application
    ├── scope-ipc.h            ← thin wrapper + RECORD_CHANNELS alias
    └── vendor/
        └── sk_scope_ipc/      ← vendored octetta/sk_scope_ipc (v0.1.0)
```

---

## Updating `sk_scope_ipc`

`src/vendor/sk_scope_ipc/` is vendored from [`octetta/sk_scope_ipc`](https://github.com/octetta/sk_scope_ipc).
To update, copy `sk_scope_ipc.h`, `VERSION`, and `LICENSE` into `src/vendor/sk_scope_ipc/` and rebuild (`make build`).
The `_Static_assert` checks in `sk_scope_ipc.h` catch header layout mismatches at compile time before any misreads occur at runtime.

## License

MIT — see [LICENSE](LICENSE).
