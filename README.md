# LEFreecam

WASD freecam for **Lone Echo** (Ready at Dawn, 2017). Live speed control, hand/body
follow, and a teleport hammer for crossing area gates.

Download the latest prebuilt binaries from [Releases](../../releases/latest), unzip, and run
`LEFreecamGUI.exe`.

---

## Why this is not an Unreal mod

Lone Echo runs on **RAD Engine**, Ready at Dawn's in-house engine — the same codebase
that shipped *The Order: 1886* and *Deformers*, adapted for VR. It is Maya-based, closed,
and has no mod SDK, no scripting layer, no UE4SS-shaped hole, and no Unity assembly to
patch. There is nothing to hook at the engine boundary that is stable across builds.

So the hijack point is one layer down: **the Oculus runtime**.

Every Oculus-native engine, RAD included, has to ask the runtime where the player's head
is. It does that through exactly one function:

```c
OVR_PUBLIC_FUNCTION(ovrTrackingState)
ovr_GetTrackingState(ovrSession session, double absTime, ovrBool latencyMarker);
```

That call returns `ovrTrackingState` **by value** (312 bytes). On x64 that means the
caller hands the callee a hidden return buffer in `RCX` and the callee hands the same
pointer back in `RAX`. The engine then reads the head pose straight out of that buffer
and builds its camera from it.

`LEFreecam` detours that export inside `LibOVRRT64_1.dll` and rewrites the buffer before
returning. The engine never learns it is being lied to. No engine offset, no pointer
chain, no per-patch signature — the same reason it keeps working when the game updates.

Two details the real runtime forced:

- `LibOVRRT64_1.dll` exports `ovr_GetTrackingState` as a **forwarder** to
  `LibOVRRTImpl64_1.dll`. `GetProcAddress` follows that for us, but it means the patched
  bytes live in the Impl module, not the one the game loads. The log names the module that
  actually took the patch, because "hooked the forwarder" and "hooked the implementation"
  look identical in a crash dump and only one of them works.
- The runtime also exports `ovr_GetTrackingStateWithSensorData`, which returns the same
  struct with one extra argument. `loneecho.exe` names both, so both get hooked. The
  runtime is free to implement the sensor variant on top of the plain one, so a
  thread-local depth counter makes sure the offset is written once per frame no matter
  how deep the nesting goes.

Because Lone Echo's locomotion is zero-G and HMD-driven, the body follows the head: move
the pose and the avatar moves with it, which is what makes trigger volumes and streaming
fire where you actually are rather than where you left your capsule.

`loneecho.exe` never calls `ovr_GetEyePoses` or `ovr_CalcEyePoses` — it reads the head pose
and does its own projection. That is the detail that makes this hook viable: there is one
source of truth for where the player is.

---

## Controls

| Key | Action |
|---|---|
| `W` `A` `S` `D` | Fly along the view axis and its right vector |
| `Space` / `C` | Up / down in world space |
| `Q` / `E` | Roll the view |
| `LeftShift` | Boost (`boost_multiplier`) |
| `LeftAlt` | Precision (`slow_multiplier`) |
| `[` / `]` | Step the base speed down / up |
| Right mouse (held) | Mouse look |
| `Insert` | Arm / disarm the freecam |
| `Delete` | Snap back to the body |
| `Home` | Toggle whether the hands follow the camera |
| `End` | Teleport forward `teleport_distance` metres |

`Insert` disarms without losing your position — press it again and you are back where you
were. `Delete` is the hard reset.

---

## Speed

Three independent knobs, all live:

- `speed` in `freecam.ini` — the neutral rate in m/s (default 3.0)
- `[` / `]` — nudge it by `speed_step` at runtime
- `LeftShift` / `LeftAlt` — multiply it by `boost_multiplier` / `slow_multiplier`

Edit the ini while the game is running and it reloads about a second later. Everything
under `[motion]` is live; `enabled` and `hand_follow` are starting state only, because the
hotkeys own them once you are flying.

---

## Getting through any area

The camera itself has no collision — it is a pose override, so geometry is irrelevant.

For crossing a specific gate, `End` shoves the pose forward by `teleport_distance`. Hold
it to walk the body through a wall until the next trigger volume fires.

`Home` turns hand-follow off if you want the visual body to stay put while the camera
roams — useful for wide shots where the floating hands give the trick away.

Known limitation: Lone Echo has a game-side out-of-bounds blackout tied to the body
leaving the playable volume. That is a screen effect owned by the engine, not the runtime,
and this mod does not touch it.

---

## Build

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
dotnet build tools/gui/LEFreecamGUI.csproj -c Release -p:Platform=x64 -o build/bin/Release
```

Artefacts land in `build/bin/Release`:

```
LEFreecam.dll              the mod (real Oculus runtime / VR path)
LEFreecamGUI.exe           one-window launcher + injector (WinUI 3)
LEFreecamInject.exe        CLI injector
LENullOvr.dll              no-headset Oculus runtime with the freecam built in
LEOvrRedirect.dll          early runtime-load redirect to LENullOvr.dll
LEEarlyLaunch.exe          suspended-start launcher for the null HMD path
LEFreecamSelftest.exe      detour engine test
LEFreecamRealRuntime.exe   detour test against the installed Oculus runtime
FakeGame.exe               end-to-end test against a stand-in runtime
LibOVRRT64_1.dll           test-only stand-in -- never ship this
```

`/W4 /permissive-` clean for the DLL and native tools. The GUI is a .NET 10 WinUI 3
project (`tools/gui/`) targeting `net10.0-windows10.0.19041.0` with Windows App SDK 2.7.
The release build is framework-dependent: it needs the **Windows App Runtime 2.7**
installed (it ships with the Windows App SDK installer / winget
`Microsoft.WindowsAppRuntime.2.7`).

---

## Run it

Double-click `LEFreecamGUI.exe` and press **Launch + Inject**. Pick `loneecho.exe`
with the **...** browse button if it is not at the default path.

**No headset needed.** The default **Runtime** is `No headset (null HMD mirror)`.
`LEEarlyLaunch.exe` starts the game suspended, `LEOvrRedirect.dll` swaps the Oculus
runtime load for `LENullOvr.dll` -- a full Oculus runtime that reports a headset, hands
out swap chains on the game's own D3D11 device, and blits the left eye into a desktop
window titled **Lone Echo - null HMD**. The freecam is built into `LENullOvr.dll`
(same input, same `freecam.ini`, same Insert toggle), so nothing else gets injected.
The game runs flat on the monitor with no VR hardware, no Meta client, no Virtual
Desktop. Close the game before pressing Launch -- the redirect has to be in place
before the engine's first instruction.

The other two runtimes are for real VR: **Virtual Desktop (streamer)** launches the
game through `VirtualDesktop.Streamer.exe`, **Direct (Meta / Oculus default)** starts it
on its own, and the launcher waits for the engine log to confirm the OVR session came
up, then injects `LEFreecam.dll`. If the game is already running in one of those
modes, press **Inject into running game**. Status and a running log sit in the same
window. The GUI is built with WinUI 3 (Windows App SDK 2.7) — the native Windows desktop
toolkit, not raw Win32 controls.

Or the scripted path:

```powershell
.\launch.bat
```

or

```powershell
.\launch.ps1                 # launch through Virtual Desktop, inject when the session is live
.\launch.ps1 -Direct         # skip VD, use whatever runtime the game resolves
.\launch.ps1 -NoInject       # launch and report only
```

The launcher starts the game through `VirtualDesktop.Streamer.exe` when VD is installed,
waits for the engine to write **either** `Successfully initialized OVR session.` **or** a
failure line, and only then injects. Half the work is done before the injector runs: a game
that never got a headset cannot be helped by a freecam.

### The Meta app is not the requirement

Lone Echo does not need the Oculus/Meta client running. It needs **a runtime with a headset
attached**. Virtual Desktop supplies both: it ships `VirtualDesktop.LibOVRRT64_1.dll`, its
own Oculus runtime, and hands the game an HMD over its own IPC. That is why
`launch.ps1` goes through the streamer.

What does not work, recorded so it is not retried: copying `VirtualDesktop.LibOVRRT64_1.dll`
next to `loneecho.exe` as `LibOVRRT64_1.dll`. The shim needs the streamer process to talk to.
Loaded standalone the engine writes `Failed to initialize OVR library:` and stops. Tried,
measured, reverted.

### When it refuses to start

The engine names the reason in `_local\r14logs`. Three shapes seen on this machine:

```
Failed to create OVR session: ovr_Create: No HMD attached.     # -1007, ovrError_NoHmd
Failed to initialize OVR library:                              # a shim with nothing behind it
Failed to create OVR session:                                  # VD launch with no stream running
```

All three mean the same thing: no headset on the runtime the game loaded. Nothing to do
with entitlement, nothing to do with the Meta app. Power the headset on, connect Virtual
Desktop, run `launch.bat` again.

`launch.ps1` reads that verdict itself and prints the reason instead of leaving you with
the game's own dialog.

---

## Manual install

If you would rather launch it yourself:

1. Start Lone Echo however you normally do, and let the headset connect.
2. Run:
   ```powershell
   .\LEFreecamInject.exe loneecho.exe .\LEFreecam.dll
   ```
   It waits for the process, injects once, and exits. Needs the same elevation the game
   has — if the game was started as admin, run the injector as admin too.
3. `LEFreecam.log` and `freecam.ini` appear next to `LEFreecam.dll`.

The mod waits up to ten minutes for `LibOVRRT64_1.dll` to appear, so injecting early is
safe. If the log says `detour refused`, the export prologue was outside the length
decoder's supported subset — send the log.

---

## How it is built

```
src/hook.cpp      x64 inline detour: length decoder, ±2 GB gateway, relocated
                  RIP-relative operands, absolute trampoline return
src/ovrhook.cpp   finds LibOVRRT64_1.dll, detours both tracking exports, depth
                  guard so a nested call writes the offset once
src/freecam.cpp   input, integration, pose composition, hand-layout scan
src/config.cpp    INI parse with per-key validation and hot reload
src/osd.cpp       click-through status strip on the desktop mirror
src/dllmain.cpp   worker thread lifecycle
```

Two details worth knowing:

**The hook never declares the returned struct.** It takes the hidden return pointer
explicitly:

```cpp
using GetTrackingStateFn = void* (*)(void* retBuf, void* session, double absTime, int latencyMarker);
```

which produces byte-identical argument placement to the real by-value signature, without
having to guess `sizeof(ovrTrackingState)`. Only the first 28 bytes — `HeadPose.ThePose` —
are written unconditionally, and that is the one offset that has never moved.

**Hand poses are found by shape, not by constant.** `ovrTrackingState` is
`HeadPose, StatusFlags, HandPoses[2], HandStatusFlags[2], CalibratedOrigin` — and
`CalibratedOrigin` was appended after the hand array, so the offset differs between SDK
builds. Rather than pin a number, the mod scans the 92–152 byte window for two unit
quaternions exactly 88 bytes apart whose positions sit within arm's reach of the head.
Every read stays inside the smallest shipped struct (280 bytes).

---

## Verification

Three tests, all green, `/W4 /permissive-` clean.

`LEFreecamSelftest` proves the detour engine itself: RIP-relative relocation, a fat
prologue, and a detour on a third-party export (`kernel32!GetTickCount`) that the test
did not author.

`LEFreecamRealRuntime` runs the shipping detour engine across **the runtime actually
installed on this machine** — resolved through the registry, loaded through its forwarder,
hooked in the Impl module:

```
patch site: 00007FFE0C241ED0 in LibOVRRTImpl64_1.dll
prologue : 48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 81
trampoline: 48 89 5C 24 10 FF 25 00 00 00 00 D5 1E 24 0C FE
first instruction relocated byte-for-byte            ok
detour reached through the real export               ok
ovr_GetTrackingStateWithSensorData resolved          ok
detour reached through the sensor export             ok
sensor export restored byte-for-byte                 ok
```

`FakeGame` proves the whole thing end to end. It loads a stand-in `LibOVRRT64_1.dll` whose
`ovr_GetTrackingState` is byte-exact to the real SDK layout, loads `LEFreecam.dll`,
drives a frame loop, and walks a session:

```
pose passes through before any input                 ok
head pose flew forward on W                          ok
head held its height                                 ok
hand pose followed the same delta                    ok
nested sensor-export call applies one offset only    ok
Insert returns the real head pose                    ok
Insert again restores the freecam position           ok
Delete snaps back to the body                        ok
```

What that does **not** prove is the RAD engine's own behaviour — specifically whether it
re-derives the player body root from the head pose every frame or treats the head pose as
an offset from a separately simulated root. If it is the latter, the camera still flies
free but area triggers stay behind, and `End` becomes the way through. First run in the
real game will tell you; the log records which path it took.
