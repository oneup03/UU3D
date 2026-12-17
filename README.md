![UU3D - Unreal Universal 3D](assets/UU3D-banner.png)

# Unreal Universal 3D

## Terms of Use

**Non-commercial use only.** Unreal Universal 3D (UU3D) is provided free of
charge for personal, non-commercial use. It may not be sold, licensed, rented,
sublicensed, or otherwise distributed for a fee or other consideration, nor
used to derive commercial gain.

**No commercial affiliation or incorporation.** UU3D may not be bundled with,
integrated into, redistributed as part of, or otherwise presented as a
component of any commercial product, service, hardware, or software offering,
whether paid or provided at no cost. No company, product, or service may
represent UU3D as its own work, as an official feature, or as being endorsed
by, affiliated with, or supported by this project or its contributors.

All rights not expressly granted are reserved. The full terms are in
[LICENSE-UU3D.md](LICENSE-UU3D.md); [LICENSE](LICENSE) is the notice governing
the underlying UEVR framework and is unchanged by them.

## Overview

UU3D can output stereo 3D directly to a screen — no headset, no SteamVR
or OpenXR install — as a third runtime alongside OpenVR/OpenXR. The game
renders in stereo through its normal render pipeline; instead of submitting to a
VR compositor, the two eyes are woven into the game's own backbuffer in your
chosen 3D format and presented normally. Works on 3D TVs, 3D projectors,
Interlaced, LeiaSR, AR glasses, Frame Sequential, and plain monitors via
anaglyph output.

## Download

Grab the latest nightly build from
[github.com/oneup03/UU3D/releases/latest](https://github.com/oneup03/UU3D/releases/latest)
— download `UU3D.zip` and extract it anywhere.

Ready-made game profiles live at
[github.com/oneup03/UU3D-Profiles](https://github.com/oneup03/UU3D-Profiles) —
import them via **Import Config** below.

## Injecting with UU3DI

1. Launch the game, then open **UU3DI** and select the game's process from
   the running-process list.
2. Optionally **Import Config** to load a profile zip. The zip's filename
   must **exactly match the game's exe name** (e.g. `Game-Win64-Shipping.zip`
   for `Game-Win64-Shipping.exe`) or it won't be associated with the game.
   If the zip contains a DLL plugin you'll be asked to confirm — only accept
   plugins from sources you trust.
3. Optionally adjust the settings UU3DI shows for the selected game before
   injecting — they're saved to the game's `config.txt` and take effect at
   injection.
4. Hit **Inject**. From there, everything is driven from the in-game
   **UU3D menu** — press **Insert** to open or close it (rebindable via the
   menu key setting).

### Legacy or Modern backend

The package ships **two builds of UU3D**, and the radio pair on the inject row
picks which one gets injected:

| | Where it lives | Use it when |
|---|---|---|
| **Legacy** (default) | package root | The more stable of the two. Start here. |
| **Modern** | `modern\` subfolder | A newer title doesn't work on Legacy. |

They're built from different bases, so a game that misbehaves on one is worth
retrying on the other before assuming it's unsupported.

**The choice is saved per game**, in the game's profile folder, and the radios
update to match whenever you select a different process.

### Auto inject

With **Auto inject** ticked, UU3DI watches for games once a second and injects
on its own **20 seconds after one appears**, then sits idle until that game
exits. It's a global setting, not per game.

A game opts in simply by **having a saved profile** — that is, once you've
injected into it or changed one of its settings at least once. Games you've
never set up are ignored, so it won't fire on arbitrary programs.

It stands down while a UU3D session is already running (including one you
injected by hand) and while UU3DI was launched with `--attach=`, so the two
never race for the same process.

> The 20-second delay is deliberate — injecting into a title that is still
> spinning up its renderer is a good way to get a crash. If a game needs longer
> than that, inject it manually instead.

## The Unreal tab in one minute

3D Display composites whatever stereo pair the **Unreal** tab produces, so
three options there matter most:

- **Rendering Method** — how the stereo pair is generated:
  - *Native Stereo* (default) — the engine renders both eyes every frame.
    Cleanest image and no eye lag, but full double-render GPU cost.
  - *Synchronized Sequential* — both eyes are rendered on the same game tick
    as two sequential full renders, then presented together. Same
    double-render GPU cost as Native Stereo; the compatibility path for games
    where the engine's native stereo pass misbehaves.
  - *Alternating/AFR* — each engine frame renders one eye, presented as they
    come. Still a full render per eye — no cheaper overall — and the two eyes
    show different ticks, so fast motion shows eye lag.
  - *Alternate Frame Warping* — the only method that actually cuts GPU cost:
    one eye is rendered per frame and the other is reprojected by PureDark's
    AFW plugin using depth and motion vectors. DX12 only (DX11 falls back to
    AFR). With in-game DLSS enabled it uses DLSS's depth and motion vectors;
    without DLSS it takes depth from the 3D Display tab's **Depth Source**
    (see below). The first moments after injection run Synced Sequential
    while AFW warms up. The AFW panel shows what is feeding the warp
    (*Warp depth feed* / *Warp MV feed*). Its settings:
    - *Ignore Motion Threshold* — how much motion the warp ignores as noise.
      Raising it settles shimmer on things the depth buffer can't place
      exactly, such as objects seen through water. It is saved per game.
    - *Per-Object Motion Vectors (UE velocity)* — only shown when the game
      isn't running DLSS. It reads Unreal's velocity buffer so fast-moving
      objects land in the right place in the warped eye. Off by default;
      leave it off if moving characters look worse with it. *Warp MV Type*
      stays on Auto, and the two scale sliders fix the direction or distance
      of a moving object's trailing copy if it lands wrong.
- **Ghosting Fix** — gives each eye its own temporal-history (TAA) view state
  so the alternating-eye methods don't smear one eye's history into the
  other. Watch its status badge; leave *Bootstrap Separate View States* off
  unless the badge never reaches "active". Under AFW an *active* Ghosting Fix
  also improves the warp, which then knows each eye's previous frame is its
  own.
- **Native Stereo Fix** — for titles whose engine won't produce a correct
  second eye under *Native Stereo*: runs an extra capture pass each frame to
  obtain the other eye. Only applies to the Native Stereo method (the
  Synced/AFR/AFW paths ignore it), and turns itself off for the session if
  the extra pass crashes.

This page walks through the **3D Display** tab in the UU3D menu, top to bottom.

## Output Mode

Pick how the stereo pair is packed into the screen image:

- **Side by Side**, **Top and Bottom** — for 3D TVs/projectors set to the
  matching SBS/TAB mode, and for most VR video players.
- **Row Interlaced**, **Column Interlaced**, **Checkerboard** — for passive
  3D displays. These patterns are drawn in real display pixels, so any render
  resolution stays line-exact — but the game must run **borderless fullscreen
  at the display's native resolution** (any scaling applied after us breaks
  the pattern; you'll get an on-screen warning if a mismatch is detected).
- **LeiaSR (SR display)** — glasses-free Leia/Dimenco panels. Needs a 
  running SRService (D3D11/D3D12); falls back to Side by Side otherwise.
- **Frame Packed 720p60 / 1080p24 / 1080p60** — HDMI 1.4 "3D" for 3D TVs. Emits
  Top-and-Bottom with the HDMI blanking gap **and auto-applies the matching
  display timing** (NVIDIA/AMD, or a CRU-preconfigured mode), which is what
  makes the TV show its 3D icon. The timing reverts on exit. Intel GPUs need
  the mode pre-added in CRU.
- **Dual Display** / **Dual Display (Flip)** — send one eye to each of two
  monitors arranged side by side (Flip vertically mirrors the left eye for
  mirror-style rigs).
- **Katanga (shared texture)** — publishes the pair as a shared texture for
  VR and Frame Sequential viewers (Katanga.exe / VRScreenCap / NV3D-Glass /
  WibbleWobbleInjector); launch any app in any order. The game window shows a
  flat left-eye preview. The shared image is sized like every other mode's
  (the display's resolution, the in-game resolution and *3D Render
  Resolution*).
- **Anaglyph** (Red/Cyan, Green/Magenta, Blue/Amber, plus Dubois / Deghosted /
  Compromise variants) — for colored 3D glasses on any ordinary screen.

**Swap Eyes** — flips left/right if the depth looks inverted (also flips the
interlace phase for passive displays).

**VSync Override** — *No-Tear Fast* (default), *Force On*, *Force 1/2*, or
*Use In-Game Setting*. No-Tear Fast overrides the game's own VSync: presents
run uncapped at sync interval 0 with the DXGI tearing flag stripped, so a
flip-model swapchain (all DX12 games) still flips on vblank only — tear-free
**and** both eyes of an AFR-family pair land every refresh. The frame cap
(`t.MaxFPS`) is managed automatically: twice the display refresh under
Synced Sequential / AFR / AFW, native refresh under Native Stereo. (DX11
exclusive-fullscreen can still tear at interval 0 — use *Force On* there, or
run borderless windowed.)

*Force 1/2* is for frame-sequential outputs (3D Vision through Katanga,
NV3D-Glass or WibbleWobble): the stereo pair rate becomes half the display
refresh, locked to the display. Native Stereo presents every second refresh,
AFR / Synced Sequential / AFW present every refresh (one eye each). Those
consumers cover the game window with their own fullscreen output, which stops
DXGI from throttling the game; under No-Tear Fast the only pacer left is the
`t.MaxFPS` timer, which drifts against the panel's clock and shows up as a
stutter every few minutes. Force 1/2 paces presents on the display's vblank
even while covered, with `t.MaxFPS` uncapped, so there is no second clock to
beat against. With Frame Generation under Native Stereo the pair rate stays at
half the refresh: the game renders one pair per four refreshes and a generated
pair goes in between (30 rendered + 30 generated at 120 Hz).

Katanga viewers come in two kinds, and they want different pacing:

- *VR viewers* (Katanga.exe, VRScreenCap) read the shared image on the
  headset's own clock. Leave VSync Override on *No-Tear Fast* or *Use In-Game
  Setting*; Force 1/2 would only halve the frame rate. The game is still paced
  by your monitor, not by the headset, so a low-refresh monitor limits what the
  headset gets.
- *Frame-sequential viewers* (NV3D-Glass, WibbleWobble; 3D Vision glasses) show
  one pair per two refreshes: 60 pairs a second at 120 Hz. Use *Force 1/2*.
  Anything faster is dropped unevenly by the viewer and looks less smooth, not
  more. Frame Generation is worth turning on there when the game cannot hold
  half the refresh rate on its own.

**Frame Generation** (DX12) — AMD FSR 3.1 frame generation on each eye before
the 3D image is packed, so every output mode keeps working. The game renders
half the pairs you see; the other half are generated, and latency rises by
about one pair interval. Works with Synchronized Sequential, Alternating,
Native Stereo (including Native Stereo Fix) and Extreme Compatibility Mode; not
with AFW. It needs a working **Depth Source**; moving objects use the game's
DLSS or velocity motion vectors when available (Alternating and Synchronized
Sequential need an active Ghosting Fix for that), otherwise camera motion only.
The line under the checkbox shows the rendered and generated frame rate per
eye, or why it is off. **Even Frame Pacing** (on by default; Native Stereo and
Native Stereo Fix) spaces generated and real frames evenly: real frames are
presented from a timer between the game's frames, about half a frame later.
Without it a G-Sync / VRR display can show the uneven spacing as brightness
flicker. With Katanga the pair reaches the shared image at the same evened
times, and viewers that wait for UU3D's frame-ready signal get it at that
moment. Each eye costs about 1.5-2 ms and 150 MB at 1080p, about
5-6 ms and 430 MB at 4K. Keep `amd_fidelityfx_framegeneration_dx12.dll` in the
main UU3D folder (the Modern backend looks for it there too).

**HDR Output** — *Force SDR* (the default) switches the game's HDR output off.
*Follow the Game* lets the game's own HDR through to the 3D output (not with
Anaglyph or Katanga; experimental with LeiaSR, where ghosting is stronger than
in SDR); the line under it shows what is in effect. The
brightness of the HUD, the UU3D menu and the cursor on an HDR picture follows the
Windows SDR content brightness (**HUD Brightness: Auto**, on by default); with it
off, **HDR Paper White (nits)** sets it. A config that had **Force SDR Output**
off starts on *Follow the Game*. *Force HDR On (experimental)* also switches
Unreal's own HDR output on in a game that has it off or has no HDR option (DX12,
or DX11 in UE5; Windows HDR must be on for the display). It gives up after three
tries if the game stays SDR, and switching to another option hands the game its
HDR setting back. On DX11 in UE4, where the engine's own switch only works in
exclusive fullscreen, UU3D sets up HDR10 itself (even more experimental): this
needs the game windowed or borderless (not exclusive fullscreen), a swap chain
Windows accepts HDR10 on and a game that recreates it in 10 bits; the line
under the setting says so when it stays SDR. If an older game stays SDR, try
turning on Windows 11's *Optimizations for windowed games*. **Use Windows HDR Calibration** (on by default) gives the
engine the display's calibrated peak and black level (UE4: the nearer of its
1000 and 2000 nit tone curves).

**Hold Window Size** — keeps the game window pinned borderless at the display's
native rect: the game's own resize and move calls are rewritten to it instead of
obeyed. Fixes titles that fight the forced fullscreen by re-applying their
in-game resolution to the window every few frames (*Hellblade 2*). Turn it off
if a game needs to own its window (windowed play, odd alt-tab).

**Keep Game's Saved Video Settings** — native output switches the game to
borderless-at-native through its own settings, and some games then *save* that
and boot at full native render resolution next time. With this on, a save of
our imposed state writes your own resolution and window mode instead; anything
you change in-game yourself is saved as-is. Turn off to let the game save
whatever it holds. On a display scaled above 100% see the high-DPI note under
*Compatibility notes*: a UE4 title can present the desktop *divided by the
scale* as its resolution, and this guard then keeps writing that back.

Output is always held at the display's native resolution; the **in-game**
resolution setting controls the 3D render resolution, which is upscaled
correctly and won't break interlaced/checkerboard modes.

**3D Render Resolution** — the scene render resolution as a fraction of the
display (*Auto* leaves the game's own value alone), applied through
`r.ScreenPercentage`. **Applied To** picks where: *Primary* is the upscaler's
own input resolution (a DLSS/TSR preset overrides it rather than stacking),
*Secondary* runs after the upscale and multiplies with it, and *Stereo Render
Target (legacy)* shrinks UU3D's own render target for games that ignore both
cvars — it can crop the frame to a corner, so try it last.

**Camera FoV Axis** — which axis the game's FoV angle refers to. *Horizontal*
is right for most titles; switch to *Vertical* if the view looks zoomed in, or
back to *Horizontal* if it's too wide. *Auto* reads the engine's own
constraint, which doesn't always match what the game renders — use it only if
both fixed choices look wrong.

**3D FoV Multiplier** — scales the game's FoV on top of its live camera value,
so ADS zoom and cine cameras keep working; above 1.0 widens the frustum, which
zooms the scene out. 1.0 = as-is.

### Full-width side-by-side panels (32:9)

Some 3D displays are a single ultra-wide panel — e.g. 3840×1080 (32:9), where
each eye is a full 16:9 half. When **Side by Side** is selected on a panel wider
than ~2.5:1, UU3D detects this automatically and switches to **Native Render +
Upscale**: the game is told its window is one eye wide (via a client-rect
spoof), so it renders each eye at native 16:9 instead of being squeezed to 32:9,
and the two eyes are composited back across the full panel. The result is full
per-eye sharpness with no configuration. It's a no-op on ordinary half-width SbS
displays (1920×1080), where the display itself stretches each half.

Because the engine believes its window is one eye wide, the game's UI, the UU3D
menu and the mouse cursor are all authored at that perceived per-eye size and
composited into each eye — see the limitation in *Compatibility notes* for the
rare title that ignores this.

## 3D Calibration

Two settings, saved together per game:

- **Separation** — the 3D strength: how far apart the two eyes see the distant
  background, as a fraction of your screen's width. The default 0.05 puts far
  objects 5% of the screen apart. The comfort ceiling is roughly your eye
  spacing divided by the screen width — about 0.10 on a 27" 16:9 monitor;
  beyond that the eyes have to diverge and the image won't fuse. On
  autostereo (SR) panels it doubles as a crosstalk budget: lower it if you see
  ghosting.
- **Convergence** — the distance that sits exactly on the screen plane. Things
  nearer than this pop out toward you; things farther sit behind the screen.
  It only moves what is in front of the screen — the background stays where
  Separation put it.

Separation is a screen-space quantity, so the 3D effect holds through zoom and
ADS by construction: nothing to calibrate against the game's FoV, and nothing
to settle after a hard FoV cut. The game's FoV is never overridden — only the
stereo shear is injected into its own projection.

Profiles saved before this scheme (Depth / Convergence / Reference FoV) convert
automatically the first time they load, and the picture is unchanged.

**Cycle Key** / **Cycle Values** — convergence presets. Type a comma-separated
list of convergence distances in metres (default `0.5, 1, 2, 4`) and each press
of the key (default **F2**) steps Convergence to the next entry, wrapping at the
end. Click the key button to rebind it to any keyboard key or gamepad button;
Esc or Backspace while binding clears it.

Hotkeys (hold to repeat): **Ctrl+F3 / F4** separation −/+, **Ctrl+F5 / F6**
convergence −/+ (proportional, so the whole 0.001–25 m range is reachable). **Ctrl+F12** (or the **Take 3D Screenshot** button at the
top of the menu) saves the composited stereo pair — the game, its own HUD, the
crosshair and the stereo cursor at the current convergence, with only the UU3D
menu hidden for the capture and both eyes valid even under AFR — as two 90% quality JPGs
under `<persistent>/flat3d_screenshots/`, regardless of the on-screen output
mode: a canonical parallel-view (`sbs_<timestamp>.jpg`, left|right) and a
cross-view companion (`…_crossview.jpg`, right|left) for cross-eyed free-viewing.
The capture spans the 1–2 presents it takes to refresh both eyes with the menu
hidden, so the menu briefly blinks off on screen as the shot is taken. An HDR
picture is saved converted to SDR: the HUD brightness becomes SDR white and
brighter highlights clip.

## Depth Source

The scene-depth source for **Adaptive Crosshair**, **HUD Depth**, and
**Auto-Convergence**:

- **Per-Draw Capture** (default) — a safe, API-level capture of the game's
  rendering. Works on most titles, but it's blind to depth the game allocates
  once at load time; in that case the depth features simply stay flat.
- **Engine Pool (SceneDepthZ)** — reads the engine's own scene depth from its
  render-target pool. Fixes titles that allocate depth at load (e.g. *SMT V:
  Vengeance*), but it installs an engine hook that crashes a few games (e.g.
  *Jedi: Survivor*). Enable it per-game. (Replaces the old **Use Engine Depth
  Buffer** toggle; saved configs carry over.)
- **DSV Observer** (D3D12 only) — watches depth-stencil views and resource
  barriers at the API level and snapshots the live scene depth each frame.
  Installs **no engine hook** (safe where Engine Pool crashes) and sees depth
  allocated at any time (works where Per-Draw stays flat). A status line under
  the combo shows what the observer is tracing.
- **DLSS Depth** (D3D12 only) — snapshots the exact depth the game feeds DLSS,
  captured from the DLSS call itself (no engine hook, no plugin). Only has
  data while DLSS is enabled in the game's graphics settings; works in any
  rendering method and is the natural choice when playing with AFW.

The depth source also feeds **Alternate Frame Warping** when the game isn't
running DLSS: on D3D12 pick **DSV Observer** there and AFW reprojects from it.

On DirectX 11 only the first two sources exist; selecting a D3D12-only source
there runs Per-Draw Capture.

## Auto-Convergence

Automatically pulls the screen plane just in front of the nearest significant
object so its pop-out never exceeds **Target Disparity** (a fraction of screen
width). Your manual Convergence acts as the ceiling; turning this off snaps back
to it.

- **Smoothing** — how fast convergence chases its target when pulling *in*.
  Easing back out is deliberately slower (about half this rate), so a
  receding object never reads as the image drifting.
- **Min Convergence** — never pulls the plane closer than this (raise it if
  nearby objects drag the whole scene too deep).
- **Log Samples** — diagnostic logging of the control loop.

Camera cuts snap rather than ease: a cut to a close framing is detected within
a couple of frames and convergence jumps to it, instead of taking a second to
arrive at the wrong depth. Only cuts *toward* the camera snap; cuts away ease
on the normal path, which is the comfortable direction to be slow in and also
stops anything moving close to the camera from making convergence thrash.

Only the screen plane moves: background depth is set by Separation alone, so
the pull-in costs nothing at the back of the scene. This reads the scene depth
buffer (see above).

## Crosshair

Put the aiming reticle at the right depth so it lands on the target instead of
floating on the screen plane.

- **Mode** — *Off*, *Game Crosshair* (re-projects the game's own reticle to the
  aimed depth by extracting a small region of its UI), or *Laser Sight* (a
  separate depth-aware dot, classic 3D-Vision style).
- **Adaptive Depth** — read the aim depth from the depth buffer, at the spot
  the reticle is actually on: a near object just *beside* the reticle is
  ignored until you aim at it. When no depth is available the **Static
  Depth** slider is used instead.
- Game Crosshair: **Region Radius** (size of the extracted center patch — HUD
  inside it rides along) and **Region Center Y** (its vertical position).
- Laser Sight: **Dot Size** and **Dot Color**.

## GUI

Controls the depth of the game's 2D UI (health bars, menus, markers), the
UU3D menu, and the mouse cursor.

**HUD Depth Mode**

- **Flat (GUI Depth)** — the whole UI sits on one plane at **GUI Depth**.
- **Depth-Adaptive (Auto-Classified)** — UI that *moves with the camera*
  (waypoints, nameplates, floating markers) is placed at the scene depth beneath
  it, while static HUD stays flat. It learns which is which as you look around;
  needs a working scene depth source. See tuning below.
- **World Markers (Auto-Detected)** — hooks the engine's world→screen
  projection and puts UI at each marker's true 3D position. Coverage depends on
  how the game drives its HUD. **Marker Region Radius** sets how far around
  each detected marker that depth applies, with a soft edge back to the flat
  plane.

**Full-Screen UI Coverage %** — when the game's UI covers at least this much of
the screen, HUD/crosshair depth flattens automatically. This catches full-screen
menus (map, inventory, controller menus) that don't show a mouse cursor. Raise it
if a busy gameplay HUD trips it; lower it if a full-screen menu isn't caught; 0
disables the coverage check (paused-game detection still applies).

**Depth-Adaptive tuning** (only shown in that mode):

- **Icon Region Radius** — how far around a detected moving element the depth
  shift spreads, so a whole icon and its text move as one piece.
- **Stem Reach** — for markers with a thin leader line hanging off the icon:
  extends the depth region only along that line (positive = the stem hangs
  down, negative = up), so the stem inherits the icon's depth without widening
  the region sideways. 0 = off.
- **Show Classification (debug)** — tints the HUD so you can tune it: red =
  treated as world (gets scene depth), green = treated as flat HUD. Look around
  to train it.
- **False-Positive Rejection** — stops animated-but-fixed HUD (a spinning
  minimap, gauges) and menu backdrops from being mistaken for world-tracking UI:
  - **Suppress Permanent Panels** — UI that's on-screen every frame (a minimap
    disc, a gauge cluster) is forced flat, along with a small halo around it.
    **Panel Occupancy** sets how "always there" it must be; **Panel Halo** grows
    the flat margin; **Marker Safe Zone W/H** is a central box where this
    suppression is turned off, so real markers near the middle are never
    flattened.
  - **Reject Large UI Fills** — a big solid region of UI (a menu backdrop or
    blurred scrim) is never a marker — a marker is a small island. This forces
    such fills flat immediately, even in the center. **Fill Radius** sets how
    large "big" is; **Fill Coverage** how solidly filled it must be.
  - **Translation / Rotation Gate**, **Translation Floor** — how much motion
    evidence is required before UI is called "world." Raise the gates for fewer
    false positives (may miss subtle markers); the floor ignores tiny camera
    drift.
  - **Exclusion Zones** — up to four rectangles you mark as always-flat HUD
    (center + half-size in screen fractions, 0..1). Set a zone's half-size to 0
    to disable it.

**GUI Depth** — depth of the flat UI plane. **UU3D Menu Depth** — depth of
the UU3D menu. Depths are relative to convergence: **1.0 = the screen plane**
(no shift), below 1 pops out, above 1 sits behind. Layers scale down as they
shift so nothing is pushed off-screen.

**Stereo Cursor** — replaces the flat system cursor (which the OS would draw at
screen depth in one eye only) with a proper per-eye cursor whenever the game
shows one: *None*, *GUI Depth* (at the UI plane), or *Geometry (Under Cursor)*
(lands on the scene surface right under the tip; needs a scene depth source, and
falls back to GUI depth over full-screen menus). **Cursor Size** sets its size.

> The UU3D menu's font size is set from the main UU3D menu → Configuration →
> Font Size.

## Head Tracking (OpenTrack)

Point OpenTrack's **UDP over network** output at `127.0.0.1:<port>` (default
4242). Two independent gains:

- **Look Sensitivity** — adds head yaw/pitch/roll on top of the game's camera
  (TrackIR-style).
- **Parallax Sensitivity** — shifts the eye origin with head x/y/z for a
  fishtank / head-coupled effect (natural on SR displays).

Use OpenTrack's own **Center** hotkey to zero the neutral pose. Off by
default and a pure no-op when disabled.

## Ghost Reduction (Crosstalk)

### LeiaSR Weaver (LeiaSR only)

On a LeiaSR panel the weaver cancels crosstalk itself, using factors measured for
that specific panel. These three controls tune that correction. They appear at the
top of the section only while LeiaSR is actually weaving and the installed SR
runtime accepts them, and are hidden in every other output mode.

- **Weaver Crosstalk Mode** — `Display Default` keeps the panel's own choice
  (Dynamic on current panels). `Dynamic` follows your tracked eye position,
  `Static` is a fixed correction, `Off` disables cancellation.
- **Weaver Crosstalk Strength** (`1.00` = the display as shipped) — a multiple of
  the panel's own factors, `0`–`3`. Higher cancels more ghosting but clips more in
  dark areas, so pair it with **Black Lift** below. Try `1.30` first.
- **Weaving Contrast** (`1.00` = the display as shipped) — the weaver's own
  contrast, `0.5`–`1.0`. Behaves much like **Contrast** below, inside the weaver.
  Try `0.97` first.

**Display Defaults** puts all three back to the panel as shipped. These are the
display's settings rather than part of the compose shader, so they work
independently of the sliders below and are not captured in 3D screenshots.

### Contrast and Black Lift (all output modes)

Two sliders that reduce ghosting by compressing the signal range before it
reaches the display — the standard range-compression approach from the stereo
crosstalk literature. Both are off by default and both run in linear light.

Every stereo display leaks some of each eye's image into the other, and how
visible that leak is depends on the brightness difference between the eyes.
Some displays also cancel crosstalk themselves, pre-subtracting part of the
opposite eye; that pushes values past the ends of the range, where they get
clipped, and the clipped part is what survives as a ghost.

- **Contrast** (`1.00` = off) — squeezes both eyes toward mid-grey. Shrinks the
  inter-eye difference directly, and leaves headroom at both ends of the range.
  Try `0.90` first and go lower only if edges still ghost.
- **Black Lift** (`0.00` = off) — raises the black floor and leaves white alone.
  Cancellation clips at the *bottom*, so this targets that specifically and pays
  in black level rather than contrast; the literature calls the resulting margin
  "foot-room". Only helps on displays that actually cancel. Try `0.02`–`0.05`.

Black Lift is applied after Contrast, so the two stack — test one at a time. The
cost is real either way, so turn them only as far as the ghosting requires. SDR
output only (ignored under HDR), and 3D screenshots are captured without them.

> Replaces the old **Color Correction (SDR)** section (lift / gamma / gain plus
> an S-curve). That existed to fight ghosting, which this does with one slider
> instead of eleven. Its `Flat3D_ColorCorrection`, `Flat3D_Lift*`,
> `Flat3D_Gamma*`, `Flat3D_Gain*` and `Flat3D_SCurve` config entries are simply
> ignored now and are dropped the next time settings are saved.

## Advanced

- **D3D12 Debug Layer Log** — diagnostic logging of D3D12 validation messages
  for depth-feature crashes (needs the debug layer enabled on the game's device;
  see the in-menu tooltip). D3D12 only.

## Compatibility notes

- **Synchronized Sequential** shows only complete, matched pairs: both eyes
  come from the same game state (a pair lock holds the first eye until its
  partner arrives), and eye identity is measured per frame rather than
  inferred — no cross-state judder, no inverted eyes, at roughly half the
  effective framerate (each world state is rendered twice).
- **Alternating/AFR** works with a per-eye cache: each frame one eye is fresh
  and the other is one frame old. Fast motion shows the usual AFR shimmer.
- **Alternate Frame Warping (AFW)** renders one eye and reprojects the other
  from color + depth + motion vectors — near-2x scene performance with
  same-state eyes. D3D12 only, needs the real `PDAFWPlugin.dll` beside
  `UEVRBackend.dll` (without it, AFW falls back to plain AFR). With DLSS
  enabled in-game, pair it with the **DLSS Depth** source so the depth
  features read the same depth the warp uses. Without DLSS, the warp takes
  its depth from the **Depth Source** (DSV Observer on D3D12).
- **Native Stereo Fix** titles are handled (eye layout follows the headset
  logic), including modular DLL builds and engines with customized
  scene-view-family layouts (Returnal, Hellblade 2).
- Games that need **AHUD UI compatibility** (UI drawn via the viewport
  render target, e.g. P3R) can look overly transparent — see **UI Invert
  Alpha** and **UI Color Gate** on the main Compatibility page.
- **Recommended: add `-nohmd` to the game's launch arguments.** Titles with
  their own **native HMD/OpenXR stereo path** can misbehave when UU3D drives
  stereo — either the game HUD/UI disappears (e.g. *Stellar Blade*), or the
  game tries to start up SteamVR/an HMD on launch (e.g. *Storybook*). `-nohmd`
  forces the game to mono so UU3D drives stereo cleanly — add **`-noxr`** as
  well if needed.
- On a **full-width (32:9) SbS panel** (see *Full-width side-by-side panels*
  above), a title that draws its UI across the *entire physical panel* rather
  than the per-eye area — e.g. *FF7 Rebirth*, whose menu composites full-width —
  can't be cropped down to a single eye, so that UI is stretched across the
  pair. The in-game HUD, which respects the perceived per-eye size, is
  unaffected, and standard 16:9 displays are never affected. There is no
  per-game fix for this today.
- **High-DPI displays (Windows scaling above 100%).** If the image sits in the
  top-left of the screen with black bars at the bottom and right, the engine is
  holding a smaller swapchain than the window. UE4 sizes *Windowed Fullscreen*
  to the desktop *divided by the scale factor* (2560×1440 on a 4K panel at
  150%) and substitutes that for any larger request, and **Keep Game's Saved
  Video Settings** can then write it back into the game's saved settings as if
  you had chosen it. UU3D detects this (the engine's size equals the desktop
  divided by the scale while its DPI spoof is active) and, once its first two
  resize requests are ignored, switches the engine to **Windowed** at native,
  which UE applies literally; native output keeps the window borderless, so
  the result looks the same, and the game's own saved settings are left as
  they were. If a title still comes up short, the manual form of the same fix
  is to pick Windowed at native in the game's video settings. Seen on *RAIN
  CODE* (UE 4.27).
- **Frame Generation with Extreme Compatibility Mode**: the HUD is part of the
  game's picture in that mode, not a separate layer, so it is interpolated
  along with the scene and smears or warps while the camera moves. Under the
  other rendering methods the HUD is drawn fresh onto every generated pair.
  Extreme Compatibility Mode also renders each eye at full output resolution,
  so frame generation costs more there.
- **HDR**:
  - Check a title in *Force SDR* first. A wrong picture in SDR (blown out,
    flooded with light) is a rendering-method problem, not an HDR one, and HDR
    will show it too; *Star Wars Jedi: Fallen Order*, for one, needs *Native
    Stereo Fix*.
  - The HDR picture is the game's own tone mapping. With *Force HDR On* in a
    game that has no HDR settings, Unreal Engine 4 uses a fixed 1000 or 2000
    nit curve that UU3D cannot tune, which can look washed out or too bright;
    use *Force SDR* if it does.
  - Windows Auto HDR is neither switched on nor blocked by UU3D: under *Force
    SDR* a game that Windows Auto HDR applies to still gets it.
- Both UE4 (float) and UE5 (double-precision) projection paths are supported.
- Quick sanity check: Side by Side with Separation 0 gives two identical
  halves; raise Separation and nearer-than-convergence objects show crossed
  disparity (use **Swap Eyes** if it's inverted).

## Thanks to

- **[praydog](https://github.com/praydog)** — creator and principal author of
  UEVR, the injection and stereo-rendering framework this mode is built on.
- **joeyhodge** - got more recent UE 5.x games working
- **PureDark** - created Alternate Frame Warping
- The UEVR contributors whose work this builds on: narknon, keton, cursey,
  mark-mon, mrbelowski, npt-1707, Raicuparta, Anton-4, and markmontec.
- **MidlifeCrisis / EvilKermitReturns** — for early exploratory work on Unreal
  Engine stereo 3D that shaped several of the design decisions applied here.
