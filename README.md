# StarFrameTrace (StarRupture)

A [StarRupture ModLoader](https://github.com/StarRupture-ModLoader/StarRupture-ModLoader) client
plugin for finding out **why the frame rate drops**: sudden dips like 60 fps to 20 for a few
seconds, when nothing much seems to be happening. The game's own log says nothing about frame
times; this plugin records them, and what the game was doing at the time.

It also has a **live overlay** and a **Settings A/B** test, for seeing what a graphics setting does
to VRAM, frame rate and CPU load while you change it.

It is a diagnostic tool. It changes nothing in the game.

| | |
|---|---|
| Game | StarRupture (Steam), any build: the plugin reads no game code or data |
| Requires | StarRupture ModLoader with plugin interface 75 or newer |
| Platforms | Windows client, native or on Linux through Proton |
| Install on | The machine whose frame rate drops. Works on a host too. |
| Save-safe | Yes. Nothing is stored in saves; add or remove it any time. |

---

## What it records

**In the logs** (the mod loader's `modloader.log` and, through its bridge, `StarRupture.log`,
next to the game's own messages):
- **A summary every 10 s**: average fps, 99th-percentile and worst frame time, slow frames, the
  game thread's CPU use, the busiest threads, memory and VRAM.
  ```
  10 s: 58.9 fps avg, frame times p99 19.8 ms / worst 31 ms, 0 slow (>=40 ms) | game thread CPU 46% | busiest: GameThread 47%, RenderThread 1 33%, RHIThread 12% | memory 10.4 GB, VRAM 6.9 / 7.4 GB | sampler pause avg 38 us
  ```
- **Drops**: a line when the last second averages under 35 fps, and one when it recovers, with
  what was busy during it.
  ```
  Drop #3 started around 07:20:15 UTC: the last second averaged 27.4 fps
  Drop #3 ended: 6.2 s at 21.3 fps avg from 07:20:15 UTC, worst frame 88 ms | game thread CPU 94% | busiest: GameThread 94%, RenderThread 1 31%, Foreground Worker #2 12% | memory 11.2 GB, VRAM 7.5 / 7.6 GB (VRAM 6.9 GB at start)
  ```
- **Slow frames** (40 ms or longer, the first 5 per summary period), each saying whether the game
  thread was busy or waiting.
- **Markers** you set with a key (Ctrl+F9 by default) or the console, so the stutter you saw can
  be found later.

**In a session file** (`ModLoader\Logs\FrameTrace-<UTC time>.txt`, plain text): every frame's
time, every thread's CPU time 10 times a second, memory and VRAM every second, markers, drops, and
**game-thread stack samples**: a few hundred times a second the plugin notes where the game
thread is in its code. Samples from slow frames are kept, plus a share of normal play to compare
with. Times in all of it are UTC, like the brackets in `StarRupture.log`.

**The report** (`tools/frametrace_report.py`, run on your own machine afterwards) turns a session
file into a Markdown report: the drops, which threads were busy, VRAM against its budget, GPU and
VM numbers, A/B results, and which game functions took the game thread's time in slow frames,
grouped by cause (shader compiles, garbage collection, asset loading, texture streaming, waiting
on the render thread or GPU, networking, Mass entities, physics, animation, UI, audio), with the
functions far more common in slow frames than in normal play singled out. Function names come
from the game's own PDB, read by the script, never by the game.

Given the game's `StarRupture.log` too (`--game-log`), it also names the functions in the log's
ensure stack traces (which show `UnknownFunction` while a freeze fix keeps the PDB out of the
game), writes a copy of the log with those names filled in, lists what the game logged around
each drop, and finds the busiest seconds of logging. The session file is optional for that part.

**The live overlay** (Ctrl+F10, hidden at start) shows, updated several times a second: fps and
frame times, VRAM against its budget (and the change since the A/B baseline), memory, CPU use of
the game, render and RHI threads, GPU load, clocks, temperature, power and throttling (with the
sidecar), VM steal time, and a best guess at what limits the frame rate. It stays on screen over
the game's own settings menu, so you can watch VRAM move when you apply a setting.

**Settings A/B**: press **Ctrl+F11** while playing to record a 15 s baseline. Change a setting,
close the menu, and press **Ctrl+F12**: it records the next 15 s and shows the difference in the
overlay and the log (fps, 99th-percentile frame time, VRAM, CPU per thread, GPU). Each result is
labelled with what changed in the game's `GameUserSettings.ini` (or a label you give with
`frametrace label <text>`), and every run is a row in `ModLoader\Logs\SettingsLab-<UTC time>.md`.
The baseline stays until you set a new one, so several changes can be compared with it. Stand in
the same spot with the same view for both recordings, or the difference is mostly the scene.

**The sidecar** (`tools/frametrace_sidecar.py`, run on the Linux side while playing) adds what
the game can't see itself under Proton: GPU load, clocks, temperature, power and throttle reasons
from `nvidia-smi`, and, in a virtual machine, steal time (the host running something else) and
I/O wait. It writes them to a small file in `ModLoader\Logs` that the plugin reads once a second
for the overlay, the session file and the A/B results. Without it, those fields show "no data".

### Reading it
- **Game thread CPU near 100% during a drop**: the game's own code was the limit. The report's
  function tables say which code.
- **Game thread CPU low, render thread or RHI thread high**: rendering on the CPU side is the limit.
- **Everything low, VRAM near its budget**: the driver is moving textures in and out of video
  memory. Lower texture quality and see whether the drops stop.
- **Everything low, VRAM fine**: likely the GPU itself, or waiting on disk. An overlay like
  MangoHud shows GPU load alongside.

---

## Install
1. Install the [StarRupture ModLoader](https://github.com/StarRupture-ModLoader/StarRupture-ModLoader)
   (`dwmapi.dll` and the `ModLoader\` folder into `StarRupture\Binaries\Win64\`).
   On Linux, set the Steam launch option `WINEDLLOVERRIDES="dwmapi=n,b" %command%` (keep any
   other options you use on the same line, before `%command%`).
2. From this repository's [Releases](../../releases/latest), download
   `StarFrameTrace-Client-<version>.zip` and extract it into `StarRupture\Binaries\Win64\ModLoader\`.
   It contains `Plugins\StarFrameTrace.dll`, `.json` (the update pointer) and `.pdb`.
   Also download `frametrace_report.py` (the report) and `frametrace_sidecar.py` (GPU and VM numbers).
3. Start the game once and close it. Plugins are off by default: in
   `Binaries\Win64\ModLoader\Plugins\config\StarFrameTrace.ini` set `Enabled=1` under `[General]`,
   or switch it on in the mod loader window.

## Use
1. Optional, on Linux: start the sidecar in a terminal before or while playing:
   ```
   python3 frametrace_sidecar.py --logs-dir "<StarRupture>/Binaries/Win64/ModLoader/Logs"
   ```
   Ctrl+C stops it. It needs `nvidia-smi` for the GPU numbers (part of NVIDIA's driver).
2. Play as usual. When the game stutters, press **Ctrl+F9**.
3. **Ctrl+F10** shows the overlay. For a settings test: **Ctrl+F11** (baseline, 15 s), change a
   setting and close the menu, **Ctrl+F12** (measure, 15 s).
4. The mod loader console (Tilde) has:
   - `frametrace status` (or `ft`): fps over the last second, drops so far, the sampler's cost, VRAM.
   - `frametrace mark <text>`: a marker with a note.
   - `frametrace overlay`, `frametrace baseline`, `frametrace measure`.
   - `frametrace label <text>`: names the next Measure result.
5. Afterwards, make the report (Python 3.8+, and `llvm-symbolizer` from your distribution's
   `llvm` package for game function names):
   ```
   python3 frametrace_report.py "<StarRupture>/Binaries/Win64/ModLoader/Logs/FrameTrace-<time>.txt" \
       --game-dir "<StarRupture>/Binaries/Win64" \
       --game-log "<StarRupture.log from the same session>" \
       -o report.md
   ```
   - `--game-dir` is the folder with the game exe and its `.pdb`; that's where the names come from.
   - `--game-log` is optional; with it, ensure traces get names and `report.named.log` is written.
     The game renames its log to `StarRupture-backup-<time>.log` at the next start, so pick the one
     from the same session.
   - On Linux, add `--extra-dir "<Steam library>/steamapps/common/<Proton version>/files/lib/wine/x86_64-windows"`
     for names in Wine's own DLLs.
   - The PDB must be from the same game build as the session. After a game update, old sessions
     lose their game function names (the report says so).
   - Only ensure names, no session: `python3 frametrace_report.py --game-dir ... --game-log ... -o ensures.md`.

## Settings
In the mod loader's config page, or `Plugins\config\StarFrameTrace.ini` under `[Settings]`.
The keys apply at once; everything else at the next game start.

| Setting | Default | Effect |
|---|---|---|
| `SlowFrameMs` | 40 | A frame at least this long is slow (40 ms = under 25 fps). |
| `DropFps` | 35 | A drop starts when the last second averages under this; ends at 5 fps above, held for a second. |
| `SummarySeconds` | 10 | Summary line interval; 0 = off. |
| `SlowFrameLogLimit` | 5 | Slow-frame lines per summary period in the log (the session file has every frame). |
| `SampleGameThread` | On | The game-thread stack samples. |
| `SampleRateHz` | 250 | Samples per second. |
| `StackDepth` | 32 | Call-stack depth per sample. |
| `BaselineEvery` | 25 | Also keep every Nth sample outside slow frames, for comparison; 0 = none. |
| `TrackThreads` | On | CPU time per thread. |
| `TrackMemory` | On | Memory, page faults, VRAM. |
| `KeepSessions` | 10 | Session files kept; older ones are deleted at startup. 0 = keep all. |
| `MarkerKey` | Ctrl+F9 | The marker key. Applies at once. |
| `OverlayKey` | Ctrl+F10 | Shows or hides the overlay (hidden at start). Applies at once. |
| `BaselineKey` | Ctrl+F11 | Settings A/B: record a baseline. Applies at once. |
| `MeasureKey` | Ctrl+F12 | Settings A/B: record and compare with the baseline. Applies at once. |
| `ABSeconds` | 15 | Length of a Baseline or Measure recording. |

## Cost and safety
- **On the game thread**, the plugin only reads the clock once per frame. Everything else runs on
  its own background thread.
- **The sampler** pauses the game thread for a few tens of microseconds per sample to copy its
  registers and the top of its stack. At 250 samples a second that is around 1% of the game
  thread's time; the summary line reports the actual average pause. While the game thread is
  paused, the plugin does nothing that could wait on it (no memory allocation, no logging, no
  locks), and it walks the copied stack with its own unwinder rather than the system's, which can
  take locks. If the game ever hangs or crashes with it on, set `SampleGameThread=false`: the rest
  keeps working.
- **Disk**: a session file is roughly 10-30 MB per hour of play.
- **The overlay** costs a little drawing time while it is visible, and nothing while hidden. Its
  buttons respond when the mouse is free (in menus, or with the mod loader window open); the keys
  always work.
- **The sidecar** runs outside the game: one `nvidia-smi` process and a read of `/proc/stat`
  twice a second.
- **Privacy**: the session file holds frame times, thread names, module (DLL) file names and code
  addresses; the A/B file holds setting names and values from `GameUserSettings.ini`. No paths,
  account names or network data. Nothing is sent anywhere.

## Updates
The `.json` file next to the DLL points the mod loader's auto-updater at this repository's latest
release. With `[AutoUpdate] Enabled=1` in `Binaries\Win64\ModLoader\modloader.ini` (one switch for
the whole auto-updater, the mod loader included), new releases install at game start.

## Building
Every push to `main` that changes more than documentation builds on GitHub's Windows machines and
publishes a release (**Actions** > **Build and Release**). The version comes from the `version`
file: the first build of `1.0.0` is released as `v1.0.0`, later builds without a bump as
`v1.0.0.1`, `v1.0.0.2`, and so on. A manual run with `dry_run` ticked builds without publishing.

Locally on Windows: Visual Studio 2022 (MSVC v143). Clone the Plugin SDK next to this repository,
then build `Client Release`:
```
git clone --recursive https://github.com/StarRupture-ModLoader/StarRupture-Plugin-SDK.git
msbuild StarFrameTrace.sln /p:Configuration="Client Release" /p:Platform=x64
```

Built against Plugin SDK v1.28.0 (plugin interface 75).

## License
MIT. See [LICENSE](LICENSE).
