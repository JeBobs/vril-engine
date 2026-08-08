# Nazi Zombies: Portable — original Xbox

An original Xbox backend for Vril, built with **RXDK**: the retail
Xbox SDK's headers, libraries and image tools driven by a modern MSVC toolset
rather than the 2003-era compiler.

## How it works

The 3DS backend is a plain GL 1.x fixed-function renderer, so rather than
writing a D3D8 renderer from scratch this port keeps that renderer and swaps
picaGL for **fakeglx**, a GL 1.x → D3D8 translation layer
(`source/platform/xbox/fakeglx/`). Of the 51 distinct GL entry points the
renderer uses, fakeglx already implemented 43; the remaining eight
(`glGenTextures`, `glDeleteTextures`, `glFogf/fv/i`, `glClearDepth`,
`glTexCoord2fv`, `glVertex4fv`) were added here.

Platform selection works the same way as every other backend — the build
defines `PLATFORM_DIRECTORY=xbox` and `PLATFORM_RENDERER=gl`, and
`nzportable_def.h` string-pastes those into its `#include` paths.

```
source/platform/xbox/
├── fakeglx/            GL 1.x -> D3D8 shim (vendored)
├── gl/                 renderer, forked from platform/ctr/gl
│   └── gl_vidxbox.c      D3D8 device creation, 480i/480p/720p selection
├── sys_xbox.c          file IO, timing, entry point
├── in_xbox.c           XInput gamepad
├── snd_xbox.c          DirectSound output
├── music.c             stubbed (see Limitations)
├── net_xbox.c          driver tables (loopback + datagram)
├── net_udpxbox.c       UDP LAN driver over XNet's winsock layer
├── net_dgrm.c          datagram driver, verbatim from the 3DS port
├── xbox_compat.h/.c    CRT gap fillers (see below)
└── common.c, sys.h, …  forked platform headers, as every backend does
```

## Building

Requires **RXDK** and Visual Studio 2019/2022/2026. Set `RXDK_LIBS` to the RXDK
xbox directory (with a trailing separator):

```
setx RXDK_LIBS "C:\Program Files (x86)\RXDK\xbox\"
```

### Output layout

Build outputs are kept out of the source tree:

```
build/
├── Game/                             linker output: PE, XBE, .map, .pdb
│   └── nzportable_Xbox_Release.{exe,xbe,map,pdb}
├── Xbox/<Config>/                    deployable staging, and the ISO root
│   ├── default.xbe
│   ├── default.map                   symbols for the deployed image
│   └── nzp/                          game data
├── ISO/
│   └── nzportable_Xbox_Release.iso
└── obj/nzportable/<Config>/          intermediates
```

Every configuration shares `build/Game`, so the **target name** carries the
config rather than the directory doing it. That is what keeps an ISO, a `.map`
and a deployed XBE traceable to one build — which matters here because a retail
console reports raw addresses and nothing else, so a crash is only readable
against the symbols that shipped with that exact image. `default.map` is staged
beside the XBE for precisely that reason, and `nzpremote.py symbolicate` prefers
it over `build/Game` for the same one: if a later build has overwritten
`build/Game` while the console still runs the old image, the staged copy is the
one that matches. Symbolicating against the wrong `.map` gives confident, wrong
answers rather than an obvious failure.

### nzpbuild (primary)

```
python tools/xboxbuild/nzpbuild.py all      # build -> stage -> iso
python tools/xboxbuild/nzpbuild.py build    # compile and stage the XBE
python tools/xboxbuild/nzpbuild.py stage    # mirror the game data in
python tools/xboxbuild/nzpbuild.py iso      # pack build/ISO/<Target>.iso
python tools/xboxbuild/nzpbuild.py paths    # print the resolved layout
python tools/xboxbuild/nzpbuild.py clean --all
```

Add `-c Debug` for the debug configuration. Game data comes from `--data`, then
`NZP_DATA` in the environment, then `NZP_DATA` in `xbox_deploy.env` — the same
file `nzpremote.py` reads.

Game data is deliberately **not** copied by the compile step: it is ~100 MB and
changes far less often than the executable, so `build` only stages the XBE and
its symbols. `stage` is what mirrors `nzp/` in.

### MSBuild / Makefile (equivalent)

```
msbuild nzportable.vcxproj /p:Configuration=Release /p:Platform=Win32
make -f Makefile.xbox                  # from a VS developer prompt
make -f Makefile.xbox iso NZP_DATA=…   # pack an XISO
make -f Makefile.xbox paths            # print the resolved layout
make -f Makefile.xbox checksync        # gate the two source lists
```

Both land in the same tree, so nothing downstream has to care which produced the
XBE. `Makefile.xbox` holds the authoritative source list; `checksync` fails the
build if it and `nzportable.vcxproj` disagree. Run it after adding or removing a
file.

One MSBuild trap worth knowing, since it has bitten this project twice: an XML
comment may not contain `--` anywhere. Both `nzportable.vcxproj` and the comment
you are tempted to write into it are subject to this, and the failure is a flat
refusal to load the project rather than anything that names the real cause.

### Game data

The XBE expects the game directory at `D:\nzp\`. Populate an image directory
with `default.xbe` at the root and `nzp/` beside it, then pack with
`xdvdfs.exe pack`. The 3DS asset set is the right size class for 64 MB; pair it
with `progs.dat` from the *standard* (non-FTE) QuakeC build.

## On-hardware testing (RemoteControl)

A retail Xbox has no console output, no debugger and no keyboard, so the port
ships a control channel on **TCP 1001** (`source/platform/xbox/xbox_remote.c`).
One command per connection, CRLF-terminated ASCII.

```
PING                 -> "OK GAME"
STATUS               -> STATUS INGAME map="..." level="..." 640x480
SCREENSHOT           -> "200 BMP <n>" + a 24bpp BMP of the live frame
CONSOLE [lines]      -> "200 CONSOLE <n>" + the Con_Printf scrollback
CMD <text>           -> queues a Quake console command (map, give, noclip, ...)
LOAD <map>           -> shorthand for CMD map <map>
EXIT / REBOOT
```

One command per connection, CRLF-terminated ASCII, console closes after
replying. Everything is non-blocking and polled from `Sys_SendKeyEvents`, so it
keeps answering through the blocking load path — which is exactly when a wedged
build needs inspecting.

Driver: `tools/xboxremote/nzpremote.py` (stdlib only), configured from
`xbox_deploy.env` at the repo root:

```
FTP_HOST=192.168.1.100
FTP_USER=xbox
FTP_PASS=xbox
REMOTE_DIR=/
REMOTE_PORT=1001
```

```
py tools/xboxremote/nzpremote.py ping
py tools/xboxremote/nzpremote.py console -n 200
py tools/xboxremote/nzpremote.py cmd map nzp_warehouse
py tools/xboxremote/nzpremote.py shot -o frame.png
py tools/xboxremote/nzpremote.py smoke --map nzp_warehouse
```

`smoke` is the whole loop in one command: FTP the XBE up, reboot, wait for the
game to answer, optionally load a map, then save a PNG of the frame and the
console log to `_captures/`. It either produces a picture of the game running on
real hardware, or the log explaining why not.

Two implementation notes worth keeping:

- **`glReadPixels` was a no-op.** fakeglx shipped it `#if 0`'d out ("didn't want
  to port DDSURFACEDESC2 to DX8"), so callers silently got uninitialised memory.
  It is now implemented against D3D8 (`GetRenderTarget` + `LockRect`), which is
  what makes SCREENSHOT and `Sys_CaptureScreenshot` possible at all.
- **One `recv()` will not necessarily return the whole command.** The accepted
  socket inherits non-blocking mode, so a single read races the client's packet
  and, when it loses, closes the connection without replying. Requests are
  accumulated across frames until the CRLF arrives.

Linking XNet requires the **devkit** `xnet.lib`, not `xnets.lib`: the secure
variant silently drops every packet from a non-Xbox host, which looks exactly
like a firewall problem. `XNET_STARTUP_BYPASS_SECURITY` is what admits a dev PC.

## Notes on the toolchain

RXDK gives a modern compiler but the **XDK's 2003-era `libcmt`**, and the gap
between them is real. `xbox_compat.h/.c` covers it:

- **No C99 float math.** `libcmt.lib` exports no `_sqrtf`, `_fabsf`, `_sinf`,
  `_powf` — the XDK's `math.h` declares them only under `_M_MRX000`/`_M_ALPHA`.
  Provided as inline widen-to-double wrappers; on x87 that costs nothing in
  precision.
- **No `__ftol2_sse`.** MSVC emits a call to it for every float→int conversion
  under `/arch:SSE`. Reimplemented in inline asm, switching the x87 rounding
  mode to round-toward-zero as C requires.
- **`vsnprintf`/`strdup`/`strcasecmp`** exist only in underscore-prefixed form.
- **No `strlcpy`/`strlcat`.** newlib supplies these to the other backends;
  routed here at the OpenBSD copies in `bsp_strlcpy.c` (`q_strlcat` had been
  declared in `strl_fn.h` for years without a definition anywhere).
- **No POSIX.** `open`/`write`/`close`/`unlink` (used only by `Con_DebugLog`)
  are backed by stdio; directory enumeration uses `FindFirstFile`.
- **No C++ EH or sized `operator delete`**, so fakeglx compiles with
  `/EHs-c- /Zc:sizedDealloc-`.

`_WIN32` is defined by MSVC even when targeting Xbox, so every `_WIN32` block in
the renderer had to be qualified with `!_XBOX`.

Contrary to expectation, the `#include CONCAT(...)` computed-include scheme in
`nzportable_def.h` works under **both** MSVC preprocessors — `/Zc:preprocessor`
is not required.

## Audio: the XPhysicalAlloc constraint

`snd_xbox.c` hands DirectSound a buffer via `IDirectSoundBuffer_SetBufferData`
and the MCPX APU then DMA-reads it directly. That buffer **must** come from
`XPhysicalAlloc`, not `malloc`: the APU needs physically contiguous memory, and
a malloc'd ring makes the DMA engine walk the wrong physical pages and corrupt
unrelated memory. The symptom is not a clean crash.

## Limitations / not yet done

- **Music is stubbed.** The other backends stream MP3 via libmpg123 or hardware;
  neither exists here. The Xbox route is `XWmaFileMediaObject`, which needs an
  asset-side conversion step too. Sound effects are unaffected.
- **Cooperative play is LAN-only.** Xbox Live (the `XNetCreateKey` /
  `XNetRegisterKey` system-link handshake) is not implemented and is not needed:
  the build starts XNet with `XNET_STARTUP_BYPASS_SECURITY`, which is what lets
  two consoles — or a console and a PC — exchange plain UDP.

  An earlier revision of this file claimed networking could not be done at all
  because "real Xbox networking is XNet, not BSD sockets". That was wrong. XNet
  *is* BSD sockets: `<winsockx.h>` provides `socket`/`bind`/`recvfrom`/`sendto`/
  `setsockopt`/`ioctlsocket`, so `net_udpctr.c` ported over almost line for line
  as `net_udpxbox.c`. Two genuine gaps had to be worked around — there is no
  `MSG_PEEK` (use `FIONREAD`) and no name resolver or `inet_ntoa` (numeric
  addresses only, formatted by hand).
- **Immediate mode is the renderer's bottleneck.** fakeglx funnels
  `glBegin`/`glEnd` through `DrawPrimitiveUP`. Batching into persistent D3D8
  vertex buffers is the obvious next optimisation.
- **Runtime is unverified.** The build compiles, links against the real XDK
  libraries, and produces a valid XBE and XISO, and the guest executes under
  xemu — but it has not been confirmed to render. See below.

## Verification status

| Step | Status |
| --- | --- |
| 85 translation units compile | ✅ clean |
| Link against XDK libs (incl. xnet) | ✅ zero unresolved symbols |
| `imagebld` → XBE | ✅ valid (`XBEH` magic) |
| `xdvdfs pack` → XISO | ✅ 102 MB image |
| Guest executes under xemu | ✅ CPU active, no crash |
| RemoteControl client (`nzpremote.py`) | ✅ all verbs verified against a protocol stand-in |
| Screenshot pipeline (BMP→PNG) | ✅ orientation and channel order verified |
| Renders / playable | ❓ **not yet confirmed** |
| Real hardware | ❓ untested — console was offline |

Two things blocked runtime confirmation, and neither is a defect in the port:

- The xemu install used for testing shows a black screen **even with no disc
  inserted**, so it cannot serve as a reference.
- The console configured in `xbox_deploy.env` (192.168.68.231) did not answer;
  a sweep of the whole /24 found nothing on port 1001 or 21, so it was powered
  off.

The remote suite exists precisely to make the hardware path the fast one. With
the console on, `nzpremote.py smoke --map nzp_warehouse` should answer the
rendering question in one command.

## Licensing

`fakeglx` is vendored from a third-party Xbox homebrew GL shim. Its provenance
and licence should be confirmed as GPL-2.0-compatible before this branch is
published or upstreamed.
