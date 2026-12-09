# Hardware rendering

iOS draws with Metal. Here Metal's commands are carried out by the Android device's GPU
through Vulkan, with [reims-vgpu](https://github.com/steelbrain/reims-vgpu) (a
paravirtual Metal device made for macOS guests) doing both ends of it:

```
iOS process                          ikernel                    gpu-host (Android process)
  Metal                                the accelerator's          the device: libreims_vgpu.so
  reims-graphics.bundle  -- IOKit -->  user clients       --->    Metal's commands on Vulkan
  (the Metal driver)                   kernel/gpu.cpp     socket  (metal2vulkan), the display
```

- **The bundle** (`reims-graphics.bundle`) is reims-vgpu's guest Metal driver, built for
  iOS out of its tree and put into the root at `/System/Library/Extensions`. iOS's Metal
  loads it for the accelerator service ikernel's registry shows (`RgfxAccelerator`).
- **ikernel** carries the bundle's calls as they are (`kernel/gpu.cpp`, `gpu_link.h`) to
  the host over a socket (`--gpu SOCKET`), and maps the memory the host grants.
- **gpu-host** (`gpu/host`) holds the library's graphics device and does what the guest's
  kernel extension does on a Mac: the control ring, the region's blocks, contexts, shared
  events. It also shows the frames: each swap's surface is drawn into an AHardwareBuffer
  that goes to the app's layer (`kernel/display_link.h`), no copy on the way.

The app carries all of it and uses it by itself (below); `scripts/boot-gpu.sh` is the
same thing as adb's shell user, for development.

## What is where

| Path | What |
| --- | --- |
| `gpu/patches/` | this tree's changes to the two upstream sources, each against one commit: `reims-vgpu.patch` (the library's Android port, its Android window, the bundle's iOS changes) and `metal2vulkan.patch` (Adreno workarounds). `android-as-linux.py` is the mechanical first step of the port, kept for a move to a newer commit (the patch holds its result) |
| `gpu/host/` | `gpu-host` |
| `gpu/bundle/compat/` | what the iOS SDK lacks for the bundle's build: a few headers, and the link stub of the private IOGPU framework |
| `gpu/record/` | `record-device.c` writes what a driver reads of a device before it opens a context; `adreno840.igdv` is that record of an Adreno 840 (ikernel `--gpu-record FILE` answers the bundle from it with no host: a device object and nothing drawn) |
| `gpu/tests/` | tests run on the device |
| `gpu/perf/` | frame rate measurement |
| `gpu/env.sh` | paths and the NDK's compilers, sourced by all of these |
| `scripts/gpu-sources.sh`, `build-gpu.sh`, `boot-gpu.sh`, `test-gpu.sh`, `panel.sh` | below |

The sources themselves are not in this repository: `scripts/gpu-sources.sh` clones them
into `work/src` (ignored) at the commits the patches are against and applies the patches.
Work on them there; `scripts/gpu-sources.sh save` writes the changes back to
`gpu/patches`, which is what gets committed.

## Requirements

Besides what the top-level README lists:

- a device whose Vulkan driver metal2vulkan's runtime accepts (it checks a floor of
  features as it starts). Tested on one phone: Adreno 840 (Qualcomm's driver, Vulkan
  1.4.295), Android 16;
- [rustup](https://rustup.rs). The reims-vgpu working copy names its toolchain (a dated
  nightly, installed on first use); that toolchain needs the Android target:
  `rustup target add aarch64-linux-android` run inside `work/src/reims-vgpu`.

The build needs no firmware: the private IOGPU framework the bundle links against is
`gpu/bundle/compat/IOGPU.framework/IOGPU.tbd`, a stub naming the one class it takes.

## In the app

`scripts/build-apk.sh` puts what `scripts/build-gpu.sh` built into the package: the host,
its library and the library's compile helper as native libraries (`libgpuhost.so`,
`libreims_vgpu.so`, `libreims_vgpu_compile.so`: programs named as libraries, the one way
an app may run a file, and without their debug information: 11 MB more in the package),
and the Metal bundle among the assets. Opening the app starts the host as a process of
the app, puts the bundle into the root, and boots iOS with the options
`scripts/boot-gpu.sh` gives it (`app/src/.../Gpu.java`). No adb, no other user, nothing
outside the app's sandbox; the frames reach the app's window through the same relay,
which here only connects.

Where the host does not start (no GPU the library takes, a package built without
`build/gpu`), the app boots iOS on the CPU as before. An empty file `no-gpu` in the
app's `files` directory does the same on purpose. The host's log is `files/gpu-host.log`.

```sh
scripts/gpu-sources.sh && scripts/build-gpu.sh && scripts/build.sh && scripts/build-apk.sh
scripts/demo.sh                 # installs the app and the firmware, and opens it
```

## The development boot

```sh
scripts/gpu-sources.sh          # work/src/reims-vgpu, work/src/metal2vulkan
scripts/build-gpu.sh            # build/gpu: dist (the library), bundle, host
scripts/build.sh                # ikernel
scripts/build-apk.sh            # the app (its package carries the display's relay)

export ANDROID_SERIAL=...       # the phone
adb install -r build/apk/idroid.apk
scripts/boot-gpu.sh             # scripts/boot-gpu.sh stop
adb shell am start -n dev.idroid.panel/.MainActivity
```

`boot-gpu.sh` expects the device as `scripts/boot.sh` leaves it (the root file system in
`/data/local/tmp/idroid/root`, the registry, a Data volume): a second copy of the
firmware beside the app's, 28 GB. The app must not be booting iOS itself: it shows this
system's frames when it is opened after the boot and has no firmware of its own
(`scripts/demo.sh` not run on this device). A device with the app's firmware alone needs
none of this: the tests and the measurements below take the app's (`IDROID_TARGET=app`).

What the boot switches off, and why, is in `scripts/boot-gpu.sh`: Core Animation's
precompiled pipelines, compressed images and compute blurs (it blurs with render passes),
the GPU for `cameracaptured`, SwiftUI's RenderBox on the GPU.

## Tests

```sh
scripts/build-guest.sh                           # tests/guest: metaldev, metaltri, metalsurf, metalblur, metalfetch
scripts/test-gpu.sh /usr/local/bin/metaltri      # a triangle and a compute pass, read back
scripts/test-gpu.sh --record /usr/local/bin/metaldev   # a device object from the record
scripts/test-gpu.sh --script gpu/tests/regress.sh      # ikernel's tests with a host beside them
scripts/test-gpu.sh --script gpu/tests/stress.sh       # several at once, one killed in flight
scripts/test-gpu.sh --script gpu/tests/kill.sh         # killed at points of its run
```

`test-gpu.sh` runs a program with a host of its own (its own socket and directory), this
build's, beside whatever system runs on the device. With `IDROID_TARGET=app` in the
environment it does so on the app's firmware and as the app's user: ikernel, the host and
the library go to the app's `files/dev` and run from there, so the package is not
involved and a change needs no new one. The Metal bundle is the root's, shared with the
system of that root: the script puts the build's there where it differs and refuses while
that system runs. `gpu/tests/lib-tests.sh` runs the library's own tests on the device.

`tests/guest/metalfetch.m` is the attachment-read test: a fragment function that reads
the colour it draws into (`[[color(n)]]`), checked pixel by pixel against what Metal
leaves. Its arguments shape the pass after the one Core Animation composites in:

```sh
# metalfetch [WIDTH HEIGHT [FORMAT [CELLS [ROUNDS [HEAP [THREE [SURFACE [OVERLAP [PLAIN [MIXED]]]]]]]]]]
scripts/test-gpu.sh /usr/local/bin/metalfetch 512 512 115 4 2        # the plain shape
scripts/test-gpu.sh /usr/local/bin/metalfetch 1170 2532 80 10 2 0 1 1  # three attachments, over a surface
```

`THREE` gives the pass three colour attachments as Core Animation's have (the stored one,
then `RGBA16Float` and `R32Float` neither loaded nor stored), `SURFACE` renders into an
IOSurface's texture, `HEAP` puts the target in a heap, `OVERLAP` makes each reading draw
two triangles over each other (Metal orders them in primitive order), `PLAIN` makes the
two scratch attachments Private rather than Memoryless, and `MIXED` puts draws that write
colour 0 alone between the reading ones. Every combination run on the Adreno 840 passed
with 0 wrong pixels, so the test does not yet reproduce the garbage below.

## Measuring frame rates

```sh
gpu/perf/boot-wait.sh           # boots with --log frames, opens the app, unlocks
gpu/perf/cpu.sh                 # until it shows the system quiet (a few minutes)
gpu/perf/drag.sh                # Home Screen pages; `drag.sh settings` scrolls Settings,
                                # `flick` flings the pages, `ends` flings past the last and first
```

All three take `IDROID_TARGET`: with `app`, `boot-wait.sh` has the app boot its own
system anew (the frame log through `files/ikernel.args`, for that boot), and the other
two read the app's log and processes.

`drag.sh` prints ikernel's swaps a second and the frames on the glass. It needs root on
the phone, and its coordinates are one phone's. On that phone (120 Hz) a page drag shows
100 to 108 frames a second and a scroll in Settings 111.

Things that make the numbers lie: a system just booted (busy for minutes); a warm phone
(it holds its processors' clocks down); a vendor that caps the refresh rate (MIUI: 60 Hz
at night, and 60 Hz whenever the screen is not being touched through Android's input).

`gpu-host -v` (the default) logs once a second per client its calls and the GPU's time (the
sum of its command buffers' spans, and `busy`: their union, overlaps counted once), a line
`the GPU in all: busy … (N%)` over every client (at 100% the GPU limits the frame rate; well
below it, a CPU or a wait does), and every 10 s (`--counts S`) the library's pacing line
(`reims-vgpu: pacing over …`: presents a second, the GPU's time a frame, the library's threads'
CPU). `REIMS_VGPU_LOG=warn,reims_vgpu::summary=debug` (`--env`) adds the library's summary every
10 s: rt's barriers, rendering interrupts, attachment-shadow copies and their bytes, pipelines made
at encode and the window's own times, which say where a frame's GPU time goes.
`--refresh HZ` gives the device's display the screen's rate (the app passes the fastest mode's;
the library's Android window names 60 otherwise);
`HOST_FLAGS=--trace` a line per command buffer; `kill -USR1` of the host dumps its rings
and queues to its log.

`--trace-draws` is `--trace` with each render pass opened up: the fragment function of
every pipeline the pass sets, with `*N` for the draws made with it, the scissors, the
fragment textures and every colour attachment. A pass reads

```
#68/f80i+1#69/f115p/--+2#6a/f55p/-- R1170x2532/LS {fixed_frag_lph_cph} s0,0+1170x2532*4 …
```

— colour 0 is object `#68`, pixel format 80, made from an IOSurface (`i`), loaded and
stored; colours 1 and 2 are Private textures (`p`) of formats 115 and 55 that the pass
neither loads nor stores. The letter after a texture's format says how it was made: `p`
on its own, `h` in a heap, `b` over a buffer, `l` linear over one, `i` an IOSurface's,
`m` managed, `s` shared, `x` a shared one opened, `v` a view; upper case for Memoryless.

`--env NAME=VALUE` sets an environment variable before the library is loaded, for the
library's own diagnostics in a working copy. In the app both go in `files/gpu-host.args`,
one per line, which replaces the host's `-v` for that boot.

## Finding out what happens

- `adb shell kill -USR1 $(adb shell cat /data/local/tmp/idroid-gpu/host.pid)`: the host's
  rings, queues, each buffer's operations, the display's events and the surfaces, into
  `host.log`. `-USR2`: every thread's frames; one at a time (sampled every 130 ms, it
  ended the host once). The app's host: `adb shell run-as dev.idroid.panel sh -c 'kill
  -USR1 $(pidof libgpuhost.so)'`, into `files/gpu-host.log`.
- `adb shell kill -30 PID`: a guest process's threads, into `boot.log` (the top-level
  README); the app's, as the app's user, into `files/ikernel.log`.
- `HOST_ENV='REIMS_VGPU_LOG=warn,reims_vgpu::trip=debug'`: the library's own times for
  each stage of a command buffer (it costs frame rate).
- `ikernel --log frames`: besides the swaps, the calls made to the host a second, with
  their time.
- `tests/guest/metaltri.m` also builds and runs on a Mac against the Mac's Metal: what a
  test expects is worth checking there before the transport is blamed.

## Things to know

- The frames go to the app's layer only while the app is in front; otherwise they fall
  back to the panel link (copied). `adb install` ends the app and moves the
  package, and with it the relay; the host starts the relay anew from where the package
  is then, so opening the app again is enough.
- With frames on the display link, a panel link client's `shot` gets a picture only once
  the screen stands still.
- Some phones refuse `adb shell input` (no INJECT_EVENTS for the shell): drive iOS with
  `scripts/panel.sh`, look at the screen with `adb exec-out screencap -p`.
- Where a boot ends at a lock screen: `scripts/panel.sh wake sleep 1.5 swipe 0.5 0.995
  0.5 0.35 0.2` unlocks.

## What does not work yet

- In the app: tried on one phone, with a Data volume that had booted before. The first
  boot of a new Data volume with the GPU, and a device whose GPU the library refuses,
  have not been run.
- `cameracaptured` gets no GPU, Core Animation's precompiled pipelines and compressed
  images are off, SwiftUI's RenderBox draws on the CPU (`scripts/boot-gpu.sh` says why:
  an Adreno shader compiler crash, and reads of the attachment being drawn into, whose
  form on this phone is the one the garbage above comes from).
- Core Animation's compute kernels are slow on Adreno (an imageblock is emulated with
  threadgroup memory and barriers). Its blurs are switched to render passes for that; the
  backdrop's capture and the variable blur still run as kernels.
  `tests/guest/metalblur.m` times one of the kernels by itself.
- **Garbage where a shader reads the attachment it draws into.** The Today View's widget
  corners show coloured speckle and the App Library's folders noise behind them; software
  rendering has neither. Both come from one path, found by turning parts of it off one at
  a time and comparing the App Library against a known-clean picture of the same scene
  (pixels that differ over the pods' area; the scene repeats exactly, so two clean boots
  differ in 0 pixels):

  | What was changed | Pixels differing |
  | --- | --- |
  | nothing (as it ships) | 73662 |
  | heap textures zeroed as they are made | 73790 |
  | `VK_EXT_rasterization_order_attachment_access` enabled (the device has it) | 73403 |
  | every unwritten input-attachment binding filled | 84351 |
  | IOSurfaces copied rather than used in place (`--surface-ram 0`) | 19899 |
  | attachments a draw may read loaded rather than left alone | 18030 |
  | Memoryless attachments cleared to zero on load | 9924 |
  | attachments the pass does not load cleared | 5911, 9846 (two boots) |
  | **`[[color(n)]]` reads taken through the copy form** | **0** |
  | every attachment read taken through the copy form | 0 |

  So the garbage is in the `[[color(n)]]` read through Vulkan's input attachment, not in
  the texture-slot read beside it (turning *that* off leaves 223825, since more reads then
  go through copies), and not in what the attachments hold before the pass: clearing them
  removes most of the garbage but what is left still differs from boot to boot.
  `metal2vulkan` takes this path on a device without
  `VK_EXT_attachment_feedback_loop_layout`, which this phone lacks.

  Reading every `[[color(n)]]` through the copy form instead costs no frame rate that the
  measurements separate: flinging the Home Screen gave 57 and 79 frames a second with the
  path on and 68 and 43 with it off, four boots interleaved, while taking *every*
  attachment read through the copy form gave 42 to 49 against 60 to 66. What is left is to
  find why the read itself is wrong — both paths end in the same `OpImageRead` of the
  input attachment, so the fault is likely in how the draws are ordered or in the
  descriptor, not in the read — and to fix it in a form that can ship: the switches used
  here are `M2V_DIAG_*` environment variables in a working copy, which metal2vulkan's
  rules do not allow on a product path.
- Video: a YCbCr `444f` plane texture samples a wrong green on Adreno, and render targets
  of the `RGB84442P` plane format are refused.
- In `gpu-host`: surface seeds and refills, dormant blocks and the copying form of the
  surface block call are not offered.
- The library's own tests on the Adreno 840: 2850 of 2871 passed when the port was made
  (`gpu/tests/lib-tests.sh`).

## The library on a Mac

Not needed for the phone. The library and the bundle also build for the Mac itself
(`cargo xtask dist`, and `make peer-test-build` in `guest/bundle`, whose `peer_tests`
runs the bundle against the library in one process: the model `kernel/gpu.cpp` and
`gpu-host` were written from is its `class Kext`). The library refuses MoltenVK there and
wants Mesa's KosmicKrisp driver beside the executable (`libvulkan_kosmickrisp.dylib`,
`libvulkan.1.dylib`), and its build wants `ld.lld` and `lld-link` on the path (the NDK
has them).

## Licenses

reims-vgpu and metal2vulkan are their authors', each under the GNU GPL version 2 or later
or the GNU LGPL version 3 or later, at the user's choice. The patches here are changes to
them and carry their licenses. `gpu-host` includes reims-vgpu's wire and kext headers and
links its library.
