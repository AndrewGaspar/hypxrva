# hypxrva

**Dynamic VA-API decode gating for [HypXRland](https://github.com/AndrewGaspar/Hyprland).**

While you are wearing the headset, hypxrva refuses new hardware video *decode*
contexts, so browsers and players quietly fall back to software decode and leave
the machine's single video engine to the thing that actually needs it: WiVRn's
latency-critical *encode*. Take the headset off and hardware decode comes back.

No per-application configuration, no user interaction, nothing to remember. The
whole mechanism is one file that either exists or does not.

## The problem

Strix Point has **one VCN 4.x video engine with a unified queue**. Decode jobs
and encode jobs do not run on separate hardware; they serialize against each
other on the same engine.

In an XR session that engine is already fully spoken for. WiVRn encodes a stereo
frame every single vsync, and that encode sits on the critical path between your
head moving and the display updating. Anything else that touches VCN inserts
itself into that path.

A 1080p60 YouTube video is enough. Measured live on this machine: with Chrome's
hardware decode enabled, head motion visibly judders; the frame that should have
been encoded at once waits behind a decode job. Force that same video to software
decode — a handful of CPU cores on a chip that has plenty — and the judder is
gone. The CPU cost is real but it is paid in a place with slack, instead of on
the one engine with none.

Doing this by hand means restarting the browser with `--disable-features=…`
before every session, and remembering to undo it afterwards. hypxrva does it
automatically, per-decoder, and reverses it the moment you take the headset off.

## How it works

Three pieces, connected by one file:

```
  HypXRland ──monitoradded/removed──▶ hypxrva-watcher ──▶ $XDG_RUNTIME_DIR/hypxr/va-decode-block
  (XR monitors plug on don,                                          │
   unplug on doff)                                                   │ exists?
                                                                     ▼
  Chrome / Firefox / mpv ──vaCreateConfig(VLD)──▶ hypxr_drv_video.so ──▶ radeonsi_drv_video.so
                                                  (refuses decode,        (real driver, untouched)
                                                   forwards everything
                                                   else)
```

**`hypxr_drv_video.so`** — a libva driver that is not a driver. It dlopens the
real one, lets it initialize the driver context exactly as it normally would,
and then replaces four entries of the vtable the real driver just filled in.
Selected process-wide with `LIBVA_DRIVER_NAME=hypxr`.

**`hypxrva-watcher`** — a small event-driven daemon that maintains the flag file
from Hyprland's monitor events. HypXRland plugs its `XR-*` monitors when the
headset is donned and the session is visible, and unplugs them on doff, so
"is an XR session live?" is answerable from the ordinary hotplug event stream.

**The flag file** — `$XDG_RUNTIME_DIR/hypxr/va-decode-block`. Its existence is
the entire protocol (see [The flag file](#the-flag-file) below).

## Requirements

- libva 1.x (built and tested against 1.24) and a real VA driver — `radeonsi`
  for AMD; `iHD`/`i965`, `nouveau`, `nvidia` and `virtio_gpu` are recognized too.
- Hyprland with HypXRland's XR support, for the watcher.
- CMake ≥ 3.20, a C11 compiler. No other dependencies: the shim links nothing
  but libc, pthreads and libdl, on purpose — it is loaded into other people's
  processes.

## Build

```sh
cmake -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## Install

```sh
./install.sh                 # ~/.local, no sudo
```

This puts `hypxr_drv_video.so` in `~/.local/lib/hypxrva/`, and
`hypxrva-watcher` + `hypxrva-vaprobe` in `~/.local/bin/`.

`~/.local/lib/hypxrva/` must contain **only** the shim: `LIBVA_DRIVERS_PATH`
replaces libva's search path outright rather than extending it, so anything else
living there would shadow a real driver.

## Integration

Four steps. Nothing here happens automatically — installing hypxrva has no
effect until the environment selects the shim.

### 1. Select the shim for the session

In `~/.config/uwsm/env` (or whatever seeds your graphical session's
environment):

```sh
export LIBVA_DRIVER_NAME=hypxr
export LIBVA_DRIVERS_PATH=$HOME/.local/lib/hypxrva
```

Takes effect at the next login. `LIBVA_DRIVERS_PATH` does **not** need to
include `/usr/lib/dri`: the shim finds the real driver itself, from the DRM fd
libva hands it (`/sys/dev/char/<maj>:<min>/device/uevent` → `amdgpu` →
`radeonsi_drv_video.so`), and `HYPXRVA_REAL_DRIVER` overrides that if it ever
guesses wrong.

### 2. Exempt WiVRn

The shim never blocks encode — that is a structural property, verified by the
test matrix, not a promise. But WiVRn is the one process on the machine that
must not be affected by any of this, so give it a second, independent reason to
be safe:

```sh
systemctl --user edit wivrn.service
```

```ini
[Service]
Environment=LIBVA_DRIVER_NAME=radeonsi
```

Now WiVRn talks to Mesa directly and never loads the shim at all.

### 3. Start the watcher

In the Hyprland config (`~/.config/hypr/hyprland.conf` or an included file):

```
exec-once = ~/.local/bin/hypxrva-watcher
```

It takes a `flock` on the flag file, so a duplicate `exec-once` after a config
reload is a no-op rather than a second watcher. If the compositor exits, the
watcher clears the flag and — after ten minutes with nothing to connect to —
exits, leaving the next session's `exec-once` to start a fresh one.

### 4. Validate, A/B

With the headset **off**:

```sh
hypxrva-vaprobe | tail -1
#   summary: 9 decode (VLD) entrypoint(s), 6 encode entrypoint(s)
```

Start a 1080p60 video in Chrome and confirm hardware decode is in use
(`chrome://media-internals` → the player's `kVideoDecoderName` is
`VaapiVideoDecoder`). Then:

1. **Put the headset on.** The XR monitors plug; the flag appears:
   ```sh
   ls -l $XDG_RUNTIME_DIR/hypxr/va-decode-block
   hypxrva-vaprobe | tail -1
   #   summary: 0 decode (VLD) entrypoint(s), 6 encode entrypoint(s)
   ```
2. **Seek once** in the video (or switch quality). That forces the player to
   build a new decoder.
3. **Check what it built.** `chrome://media-internals` should now show a
   software decoder for that player. Alternatively, run the browser with
   `HYPXRVA_LOG=1` and watch for
   `BLOCK vaCreateConfig(profile=…, entrypoint=VLD)`.
4. **Judder is gone**, while the video keeps playing.
5. **Take the headset off**, seek again: hardware decode is back.

## Known limitations

- **A stream that is already decoding keeps its hardware context.** The gate
  refuses *new* contexts; it does not tear down live ones, because a VA driver
  cannot yank a context out from under a client without crashing it. In
  practice, a seek, a quality switch, a new tab or a new video re-creates the
  decoder and picks up the new state. This is why the validation recipe says
  "seek once".
- **Chrome caches its capability list at GPU-process start.** Hiding
  `VAEntrypointVLD` only affects a GPU process that starts *after* the flag
  appears; for one that is already running, what actually stops it is the
  `vaCreateConfig` refusal. Both interception points exist for exactly this
  reason.
- **The environment is per-process, and inherited at launch.** Anything started
  before the `uwsm/env` change, or from a context that does not inherit it
  (a systemd user service with its own environment, a Flatpak), keeps its old
  driver selection.
- **It is decode-vs-encode, not decode-vs-XR-in-general.** hypxrva knows nothing
  about which application is decoding or how important it is; while the headset
  is on, every new hardware decode is refused.

## The flag file

```
$XDG_RUNTIME_DIR/hypxr/va-decode-block
```

**Existence is the entire interface.** Present ⇒ refuse new hardware decode
contexts. Absent ⇒ normal operation. The file's contents (the current XR monitor
names and the watcher's pid) are informational only and no consumer parses them;
it is written to a temporary name and renamed into place, so a reader never sees
it half written.

Deliberately, this is a *file* and not a D-Bus service or a socket: the shim
lives inside other people's processes and must answer "is the gate closed?" on
the hot path of `vaCreateConfig` with one `access(2)` and no connection state,
no dependencies and nothing to reconnect to. The answer is cached for 20 ms
(`HYPXRVA_CACHE_MS`), which bounds the syscall rate for clients that probe in a
loop while keeping the reaction to a don or doff imperceptible.

Because the path is a stable interface, the watcher is replaceable. **The
compositor could maintain this file directly**, from inside the same code that
already knows about donned/visible/plugged transitions, and the shim would not
need to change or even know. `hypxrva-watcher` exists because that keeps
hypxrva out of the compositor's tree, not because the compositor could not do
it.

## Design notes

### Why vtable patching, not a forwarding table

`struct VADriverVTable` is allocated by libva and filled in by the driver's
`__vaDriverInit_<major>_<minor>`, and every VA operation is dispatched through
`ctx->vtable->fn`. A shim therefore does not need to forward anything: it calls
the real driver's init on the very same context, then overwrites the four
pointers it cares about. Everything else — the other 56 vtable entries, the
VPP/Wayland/GLX/protected sub-vtables, `pDriverData`, the version fields, the
vendor string — remains the real driver's, with zero indirection cost and no
behavioural difference at all.

This is also what makes the shim ABI-durable. A libva that grows a 63rd vtable
slot, or a driver that implements one hypxrva has never heard of, needs no
change here. The test matrix asserts the strong form of this: with the gate
open, the entrypoint list through the shim is *byte-identical* to the stock
driver's.

### The `__vaDriverInit` ladder

libva picks the driver's init symbol by starting at its own minor version and
walking down:

```c
for (i = 0; i <= VA_MINOR_VERSION; i++)
    dlsym(handle, "__vaDriverInit_<major>_<VA_MINOR_VERSION - i>");
```

A shim that exported only the minor it was built against would be invisible to
any libva older than its build host. hypxrva exports the whole ladder
(`__vaDriverInit_1_0` … `__vaDriverInit_1_26`) and each rung remembers which
minor was asked for, so the real driver's symbol search starts exactly where
libva's would have. (It then also searches *upward*, for the rarer case of a
driver newer than the app's libva.) Verified in practice against two very
different backends: Mesa's `radeonsi_drv_video.so` (exports `__vaDriverInit_1_24`)
and `nvidia_drv_video.so` (exports `__vaDriverInit_1_0`).

A linker version script exports the init ladder and nothing else — the shim is
dlopen'd into Chrome's GPU process, and nothing else it links has any business
being visible there.

### Finding the real driver

Selecting the shim with `LIBVA_DRIVER_NAME=hypxr` destroys libva's own driver
auto-detection for the process, so the shim has to reproduce it. Directories are
searched in this order, de-duplicated, first hit wins:

1. `$HYPXRVA_REAL_DRIVERS_PATH` — ours, for tests and for rescue
2. `$LIBVA_DRIVERS_PATH` — libva's own override, which normally names the shim's
   own directory and is skipped by the recursion guard
3. the libva `driverdir` this was built against, from `libva.pc`
4. the usual locations

Every one of those is a colon-separated *list*, and is split as one. Then **every
plain directory in the result is preceded by its `-nonfree` and `-freeworld`
siblings**, in that order.

That second rule is the one with a story. Distributions that cannot ship
patent-encumbered codecs — Fedora, and everyone downstream of it — install a
codec-stripped driver in `dri/` and let third-party repositories drop the
complete build of the *same driver at the same version with the same vendor
string* into `dri-nonfree/` and `dri-freeworld/`. Fedora's `libva.spec` builds
libva with

```
-Ddriverdir="%{_libdir}/dri-nonfree:%{_libdir}/dri-freeworld:%{_libdir}/dri"
```

and then, twelve lines later:

```
# Don't break assumption, set driverdir as one single dir
sed -i -e 's|driverdir=.*|driverdir=%{_libdir}/dri|' .../libva.pc
```

So `pkg-config --variable=driverdir libva` answers `/usr/lib64/dri`, while libva
at runtime searches three directories with that one **last**. The build-time
answer to "where are the VA drivers" is, on such a system, precisely the
directory that must not win — and taking it at face value costs H.264, HEVC and
VVC, decode *and* encode. There is no error to find: the driver initializes,
forwards, and reports the same vendor string. The profiles are simply absent.

`HYPXRVA_LOG=1` prints the search path and the resolved `.so` before anything
else, and the end-to-end matrix asserts, by inode, that the shim forwards to the
same file libva itself opens.

### Which calls are intercepted, and why each one

| call | with the gate closed |
| --- | --- |
| `vaQueryConfigEntrypoints` | `VAEntrypointVLD` filtered out of the results |
| `vaCreateConfig` | `VAEntrypointVLD` refused, `VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT` |
| `vaCreateContext` | refused if the config's entrypoint is `VAEntrypointVLD` |
| `vaTerminate` | bookkeeping only (unregister, `dlclose`) — never blocks |

Three interception points because clients fail at three different places:

- **Enumeration** is what a *fresh* process consults. Chrome's `VaapiWrapper`
  builds its supported-profile list once, at GPU-process start, and a browser
  launched inside a live XR session simply never learns it has a decoder.
  `vainfo`-style tools also report the truth this way.
- **`vaCreateConfig`** is the authoritative gate, and the one that matters for a
  process that is *already running* with a cached capability list — the common
  case, since you start the browser and then put the headset on. This is where
  ffmpeg and Chrome's decoder both actually get refused.
- **`vaCreateContext`** closes the last gap: a config created before the don,
  used after it. The entrypoint is recovered by asking the real driver
  (`vaQueryConfigAttributes`) rather than by tracking config ids ourselves.

`VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT` is chosen over a generic failure
because it is the status clients already handle as "this hardware cannot do
that", which routes them into their existing software-decode fallback instead of
their error path. ffmpeg's response is `Failed setup for format vaapi: hwaccel
initialisation returned error`, followed by a successful software decode and
exit status 0 — a fallback, not a failure.

### What is never blocked

`VAEntrypointEncSlice`, `VAEntrypointEncSliceLP`, `VAEntrypointEncPicture`,
`VAEntrypointEncPictureLP`, `VAEntrypointVideoProc`, `VAEntrypointFEI`,
`VAEntrypointStats` and the protected-content entrypoints are never touched, in
any code path, at any time. The only entrypoint hypxrva can block is
`VAEntrypointVLD`, matched by exact value.

(`VAEntrypointIDCT`/`MoComp`/`Deblocking` are decode-side too, but they are dead
partial-acceleration entrypoints no modern driver exposes. Blocking exactly one
thing, named exactly, is worth more than that completeness.)

Everything else fails **open**: an unresolvable real driver, a failed
`vaQueryConfigAttributes`, an allocation failure, an unknown context — all of
them forward to the real driver rather than deny. Blocking decode is a
performance optimization; breaking video is not an acceptable failure mode for
one. `HYPXRVA_DISABLE=1` turns the shim into a pure passthrough with no
interception at all, as an instant escape hatch.

### The watcher

- **Membership, not edges.** A two-monitor XR desktop emits two
  `monitorremoved`s on doff and only the last one means "the session is off your
  face". Tracking the set makes every event idempotent, which also handles
  Hyprland emitting both `monitoradded` and `monitoraddedv2` for the same plug.
- **`XR-` prefix, and never `FALLBACK`.** Hyprland's headless stand-in output
  appears and disappears around the very same transitions; mistaking it for an
  XR monitor would pin the gate closed for the whole desktop session.
- **Instance resolution on every reconnect.** `$HYPRLAND_INSTANCE_SIGNATURE` is
  deliberately unused: after a compositor relog it points at a dead instance
  directory that still contains socket files. Instead the watcher ranks the
  directories under `$XDG_RUNTIME_DIR/hypr` by the timestamp in their names and
  connect-tests each in turn — a stale socket refuses connections, so the
  connect *is* the liveness check.
- **Initial sync from `hyprctl monitors`** (over the IPC socket directly, no
  subprocess). That request lists *enabled* monitors, which is exactly the
  plugged set — `monitors all` would wrongly include the XR monitors that exist
  but are unplugged while the headset is off. This is what makes a watcher
  started mid-session, or restarted after a crash that left a stale flag behind,
  converge immediately.
- **Fail-safe on every path.** Lost socket, dead compositor, failed sync,
  `SIGTERM`: all of them clear the flag. The gate can only be closed by a
  watcher that is actively certain an XR session is live.

## Testing

```sh
ctest --test-dir build --output-on-failure
```

- `hypxrva_tests` — the watcher's state machine against synthetic socket2
  streams (v1/v2 events, commas in descriptions, `FALLBACK`, full don/doff
  cycles, initial sync, stale-flag recovery), the flag file contract and its
  cache TTL, and driver resolution — the recursion guard, that every source of
  search directories is split as the colon-separated path list it is, and that
  every plain directory in the result is preceded by its codec-split siblings.
- `hypxrva_watcher_e2e` (`tests/watcher-e2e.sh`) — the real watcher binary
  against a fake compositor that owns both sockets and plays a scripted event
  timeline: stale-flag recovery on startup, gate open/close on both event
  spellings, the flag clearing when the event socket dies, reconnection to a
  *newer* instance directory across a simulated relog (the old one's socket
  files are left behind, exactly as a relog leaves them), and `SIGTERM`
  cleanup. `XDG_RUNTIME_DIR` is redirected into a scratch tree, so it cannot
  see a live session.
- `hypxrva_gpu_matrix` (`scripts/validate.sh`) — the end-to-end matrix against a
  real GPU: the shim proven by inode to forward to the same `.so` libva itself
  opens, entrypoint lists A/B'd against the stock driver, decode refused at
  each of the three interception points, **encode created successfully with the
  gate closed**, ffmpeg hardware decode falling back cleanly, ffmpeg VAAPI
  encode succeeding with the gate closed, and the kill switch. Every command
  runs with the shim and flag path set *only in that command's environment*; a
  live session's real flag is never touched.

`hypxrva-vaprobe` is a `vainfo` that also pulls the trigger — it enumerates
profiles and entrypoints, and with `--try decode|encode|decode-direct` actually
creates the config and context and reports what happened. It exists so the test
matrix needs nothing installed beyond libva itself.

To watch a live session without affecting it:

```sh
hypxrva-watcher --dry-run --flag-path /tmp/hypxrva-observe
```

## Environment

| variable | used by | meaning |
| --- | --- | --- |
| `LIBVA_DRIVER_NAME=hypxr` | libva | selects the shim |
| `LIBVA_DRIVERS_PATH` | libva, shim | directory containing `hypxr_drv_video.so`; also searched for the real driver, minus the shim itself |
| `HYPXRVA_FLAG_PATH` | both | override the flag file path (tests, dry runs) |
| `HYPXRVA_CACHE_MS` | shim | flag-existence cache TTL, default 20, max 1000 |
| `HYPXRVA_REAL_DRIVER` | shim | real driver, by name (`radeonsi`) or by path |
| `HYPXRVA_REAL_DRIVERS_PATH` | shim | colon-separated dirs to search for it |
| `HYPXRVA_DISABLE=1` | shim | pure passthrough, no interception |
| `HYPXRVA_LOG=1` | both | log allowed/blocked creations to stderr |
| `HYPXRVA_GIVEUP_SEC` | watcher | exit after this long with no compositor |
| `HYPXRVA_GPU_TESTS=0` | tests | skip the end-to-end GPU matrix |

## Future work

### Redirect blocked decodes to a dGPU instead of the CPU

On a machine with an NVIDIA dGPU, "not on VCN" does not have to mean "on the
CPU". The shim already dlopens a driver chosen at runtime, so in principle,
when the gate is closed *and* a dGPU is present, it could hand decode to
`nvidia-vaapi-driver` (NVDEC) rather than refusing it — the iGPU's video engine
stays free for WiVRn, and the decode still happens in hardware.

The idea is sound; the hard part is not the driver selection:

- **Surface sharing across devices.** The client decodes to get frames it then
  composites with GL on the *AMD* side. NVDEC surfaces would have to be exported
  as dmabufs and imported by the iGPU, which is a real cross-device path with
  real format/modifier constraints, not a detail. Consumers that treat decode
  output as opaque and hand it straight back to VA-API (mpv, ffmpeg pipelines)
  are the plausible first target; **Chrome's VA path assumes the decode device
  and the render device are the same**, so browsers are the last, not the first.
- **The power trade is not obviously favourable.** Waking the dGPU costs roughly
  5–13 W; software decode of the same stream costs roughly 2–4 W of CPU. For
  1080p the CPU probably wins outright. NVDEC only clearly wins where software
  decode gets expensive — 4K, or AV1-heavy content — which is exactly where you
  would want it.
- **It helps nobody without a dGPU.** On a single-GPU laptop the software
  fallback remains the only option, so this can never replace v1's behaviour,
  only sit in front of it as an optional path.

v1 is deliberately the simple thing: refuse, and let the client fall back to
software. That is one decision, testable end to end, with a failure mode
(software decode) that is merely slower rather than broken. Any dGPU redirect
should be built on top of it as an opt-in, not instead of it.

### Smaller things

- Have the compositor maintain the flag file directly and retire the watcher
  (the flag path is already a stable interface, so this is a drop-in).
- A per-application allowlist, so a specific player can keep hardware decode
  while everything else is gated.
- Ask the driver whether decode and encode really do share an engine, instead of
  assuming the unified-VCN topology that makes this project necessary.

## License

BSD-3-Clause. See [LICENSE](LICENSE).
