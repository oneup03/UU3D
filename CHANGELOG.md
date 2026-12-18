# Changelog

Notable changes to UU3D, newest first. Nightly builds are numbered one per release
(`00024`, `00025`, …) — see the
[releases page](https://github.com/oneup03/UU3D/releases). Up to `00046` the
number was the workflow run counter, so those skip values.

From **00037** a release ships **both backends** in one package (Legacy at the
root, Modern under `modern\`), so entries apply to both unless a heading says
otherwise. Earlier nightlies were a single build, alternating between the two
bases depending on which branch produced them.

## Nightly 00058

### Fixed
- **Legacy: Native Stereo Fix could corrupt memory, with a different symptom
  on each launch (FINAL FANTASY VII REBIRTH).** Seen there as a crash when the
  UU3D menu opened, as "one of the plugins has an error" repeating in the log
  on every tick, or as a crash a few seconds into gameplay. A piece of
  headset-only bookkeeping in the Native Stereo Fix path also ran for 3D
  displays, where it wrote into memory it did not own on every frame that
  carried both eyes. It is skipped for 3D displays now. Modern never had the
  fault; Legacy has had it since its first nightly, so a Legacy game that
  crashed unpredictably under Native Stereo Fix is worth trying again.

## Nightly 00057

### Experimental: Katanga output
The three changes below have not been tested with a Katanga viewer yet
(Katanga.exe, VRScreenCap, NV3D-Glass, WibbleWobble). If Katanga output is
worse for you than before, go back to
[Nightly 00056](https://github.com/oneup03/UU3D/releases/tag/nightly-00056-6958061705d8086e5e77cb9cff1651a73657edf6)
and report what you saw.

- **Katanga output no longer forces the game into a normal window.** The game
  is held borderless at the display's resolution like every other output
  mode, and the image shared with the viewer is sized the same way: from the
  display, the in-game resolution and *3D Render Resolution* (all three
  *Applied To* choices). Before, the shared image took the size of the game's
  window, which the desktop often clamps below the display's resolution, so
  the picture came out softer than in Side-by-Side, and a percentage meant a
  percentage of the window. The pointer now also lines up with a full-screen
  viewer's picture.
- **Katanga with Frame Generation under Native Stereo / Native Stereo Fix: no
  gain in smoothness.** The game hands over the generated and the real pair
  almost back to back, and UU3D put both into Katanga's shared image at once,
  so the real pair replaced the generated one about a millisecond later and
  the viewer hardly ever showed a generated pair. With *Even Frame Pacing* on
  (the default), the real pair is now shared half a pair interval after the
  generated one, without holding up the game. Alternating and Synchronized
  Sequential were already evenly spaced. Viewers that wait for UU3D's
  frame-ready signal (NV3D-Glass, WibbleWobble) also got that signal too early
  with Frame Generation: when a pair was queued, 12-19 ms before its picture
  was in the shared image, and the two signals of a frame came only a few
  milliseconds apart, so one of the two pairs was dropped. The signal now comes
  when the picture is there.
- **VSync Override = Force 1/2 with Frame Generation under Native Stereo: the
  frame rate dropped and motion was choppy.** Each of the two presents of a
  frame was held for two refreshes on its own, which held up the game's next
  frame and still left the two pairs back to back. Force 1/2 now paces the
  generated and the real pair together, one of each per four refreshes (pairs
  at half the refresh rate, as before), and the real pair lands in between.
  This one applies to every output mode that uses Force 1/2, not only Katanga.

Which VSync Override to use with Katanga: frame-sequential viewers (NV3D-Glass,
WibbleWobble) want *Force 1/2*, with or without Frame Generation; VR viewers
(Katanga.exe, VRScreenCap) want *No-Tear Fast* or *Use In-Game Setting*. The
README has the reasons.

### Fixed
- **Game froze right after injection, with no crash (seen in FINAL FANTASY VII
  REBIRTH).** The controller hook and the DirectInput hook are installed by two
  threads at the same moment. When the two system DLLs sit close together in
  memory, both hooks share one page of helper code, and the two threads could
  leave that page marked as not executable. The game then got stuck retrying
  the same instruction forever. Hook installs now take turns, and a page left
  like that is repaired instead of retried. It depended on timing and on where
  Windows loaded the DLLs, so it could hit any game on some launches only.
- **Launcher: importing a profile that contains a plugin DLL failed** with
  "Provide value on 'System.Windows.Baml2006.TypeConverterMarkupExtension' threw
  an exception" (00056). The DLL warning dialog still asked for the old icon
  file. The Virtual Desktop warning had the same fault.

## Nightly 00056

### Added
- **Frame Generation for 3D (DX12 games).** On the 3D Display page, under
  *VSync Override*. UU3D runs AMD FSR 3.1 frame generation on each eye on its
  own, before the 3D image is packed, so every output mode keeps working:
  Side-by-Side, Top-and-Bottom, interlaced, checkerboard, anaglyph, LeiaSR and
  Katanga. It works on NVIDIA, AMD and Intel GPUs and does not need the game
  to offer frame generation.
  - The game renders at half the rate of the 3D pairs you see; every other
    pair is generated. Latency rises by about one pair interval.
  - Works with *Synchronized Sequential*, *Alternating* (where it also turns
    the half-stale pairs into pairs from one moment in time) and *Native
    Stereo*, including *Native Stereo Fix* with any depth source (the left
    eye's depth comes from a copy of the first scene pass where the source has
    one, otherwise it is rebuilt from the right eye's). It is not available
    with AFW; use Alternating or Synchronized Sequential there.
  - Also works with *Extreme Compatibility Mode*. The HUD is part of the
    game's picture there, so it is interpolated with the scene and smears or
    warps while the camera moves; and since that mode renders each eye at full
    output resolution, frame generation costs more.
  - It needs a working depth source. Motion comes from the game's DLSS inputs
    or its velocity buffer when available (Alternating and Synchronized
    Sequential need the Ghosting Fix active for that), otherwise from camera
    motion alone.
  - Under *Native Stereo Fix* each eye uses the motion vectors of its own
    scene pass. Games whose DLSS takes motion vectors at the output resolution
    (*Star Wars Jedi: Survivor*) are handled; before, moving objects smeared
    there.
  - One status line under the checkbox shows whether it is generating and
    the frame rate each eye is shown at, split into rendered and generated
    frames, or why it is off. Hover it for the depth source, the motion
    source and the memory in use. A warning appears below it when the game is over the video memory
    budget Windows gives it (that causes stutter; lower the texture quality
    or the resolution).
  - The game's own DLSS Frame Generation or FSR Frame Interpolation is
    switched off while UU3D's is on.
  - *VSync Override* keeps its meaning. *No-Tear Fast* still works for
    Alternating and Synchronized Sequential. Under Native Stereo, frame
    generation presents at interval 1 instead, because the generated and the
    real pair are handed over back to back. *Force 1/2* gives pairs at half the
    refresh rate, for frame-sequential displays.
  - *Even Frame Pacing* (under the checkbox, on by default; Native Stereo and
    Native Stereo Fix): the game hands over the generated and the real pair
    almost back to back, which a G-Sync / VRR display shows as brightness
    flicker and which leaves the generated pair on screen only briefly. This
    presents each real pair from a timer so it lands halfway between two
    generated ones, without holding up the game. Real frames are shown about
    half a frame later; no effect with Katanga. Hover the status line for both
    intervals and the delay. Alternating and Synchronized Sequential are
    evenly spaced on their own (the log line shows their spacing).
  - Native Stereo needs games that still present when UU3D skips a frame. If a
    game doesn't, frame generation turns itself off for the session and says
    so; use Synchronized Sequential or Alternating there.
  - Each eye costs about 1.5-2 ms of GPU time and 150 MB of video memory at
    1080p, and about 5-6 ms and 430 MB at 4K (measured on an RTX 2080 Ti).
    The first time it turns on, the driver may pause for under a second.
  - Advanced options: *Frame Gen Debug Show* (generated or real frames only)
    and *Frame Gen FSR Debug View*.
  - The FSR runtime, `amd_fidelityfx_framegeneration_dx12.dll` (about 30 MB),
    ships once, in the main UU3D folder, and serves both backends. Keep it
    there: the Modern backend looks for it one folder above `modern\`.
- **HDR pass-through (experimental, DX12).** *Force SDR Output* on the 3D
  Display page is now **HDR Output**: *Force SDR* (the default, as before) or
  *Follow the Game*. With *Follow the Game*, a game that outputs HDR keeps
  its own HDR picture in Side-by-Side, Top-and-Bottom, interlaced,
  checkerboard, Dual Display and Frame Packed output, and through the
  LeiaSR weave (below). Anaglyph and Katanga still switch the game to SDR.
  A line under the setting says what is in effect and why.
  - Why HDR looked washed out before: UU3D made the game render its eyes in
    8 bits and then encoded them to HDR a second time. The eyes now keep the
    game's 10-bit or floating-point HDR format, including the right eye under
    *Native Stereo Fix*, and are passed through untouched. On Unreal Engine 5
    the Native Stereo Fix capture is also tone-mapped for HDR like the game's
    own picture (left on its own it renders SDR, so the right eye came out
    darker and in other colors than the left).
  - The HUD, the UU3D menu and the cursor are drawn at the Windows *SDR
    content brightness* (*HUD Brightness: Auto*), or at a level you set.
  - 3D screenshots of an HDR picture are saved as a normal SDR JPG.
  - Frame generation follows the game's HDR format.
  - If the game will not give UU3D an HDR render target, it falls back to
    SDR and says so. An old profile with *Force SDR Output* turned off becomes
    *Follow the Game*.
  - *Force HDR On (experimental)*, the third choice: switches Unreal's own
    HDR output on in a game that has it off or offers no HDR option (DX12,
    or Unreal Engine 5 on DX11; Windows HDR must be on for the display). If
    the game refuses, the status line says so and it stays SDR. *Use Windows
    HDR calibration* (on by default there) gives the engine the display peak
    from the Windows HDR Calibration profile: exactly on Unreal Engine 5.1
    and later, as a choice between the 1000 and 2000 nit curves on Unreal
    Engine 4. Leaving the setting puts the game back as it was.
  - Hogwarts Legacy uses its own HDR output type; it is recognised.
  - With *Extreme Compatibility Mode* the game draws its HUD straight into
    the HDR picture, so its own HDR blending of the HUD stays on there
    (*Disable HDR Composition* no longer turns it off in that case, which gave
    the HUD wrong colors).
  - After *Force SDR* (or an SDR-only output) switched a game's HDR off,
    choosing *Follow the Game* switches it back on without restarting the game.
  - LeiaSR (experimental): the game's HDR goes through the LeiaSR weave. The
    picture is scaled into the range the weaver is built for, woven, and
    scaled back up to the display's peak. Ghosting is stronger than in SDR
    and the weaver's crosstalk sliders help less; *Force SDR* avoids it. If
    the weave cannot be set up, LeiaSR goes back to SDR and the status line
    says so.
  - *Force HDR On* on Unreal Engine 4 with DX11 (even more experimental):
    the engine's own HDR switch only works in exclusive fullscreen there, so
    UU3D sets HDR10 up itself - a 10-bit picture, the game's tone mapper in
    HDR10 and the HDR10 color space on the game's swap chain. It needs the
    game windowed or borderless (not exclusive fullscreen), recreating its
    swap chain in 10 bits, and Windows accepting HDR10 on it; if not, the
    status line says so and it stays SDR. If an older game stays SDR, try
    turning on Windows 11's *Optimizations for windowed games*.
  - Windows Auto HDR is neither switched on nor blocked by UU3D.
- **Launcher: a 3D Output Mode override for every game.** A new dropdown in
  the launcher (UU3DInjector), in the row under *Auto inject*: *Use profile
  setting* (the default) or one of the output modes. The chosen mode is used
  for every game without changing any profile, for a PC that is on another
  display than its profiles were set up for. It applies to a running game at
  once, and the in-game menu shows a line under *Output Mode* while it is in
  effect; the setting there stays the profile's own.
- **Launcher: command line switches.** All optional:
  - `--backend=legacy` or `--backend=modern`: use that backend for this run
    of the launcher, whatever each game's own Legacy/Modern choice is. The
    saved choices are not changed.
  - `--output-mode=<value>`: set the 3D Output Mode override, like picking it
    in the dropdown (it is saved). A number 0-19, `profile` to turn it off,
    or a name: `sbs`, `tab`, `row`, `column`, `checkerboard`, `leiasr`,
    `fp720p60`, `fp1080p24`, `fp1080p60`, `dual`, `dualflip`, `katanga`,
    `anaglyph`, and the anaglyph variants listed in the launcher's README.
  - `--inject-and-exit`: inject as soon as a game is found, then close the
    launcher once UU3D has started in the game. The game keeps running. Best
    used with `--attach=<game exe>`, which names the game to wait for;
    without it the launcher injects whatever its *Inject* button would.
  - Restarting the launcher as administrator now keeps these switches
    (`--attach` used to be dropped).

### Changed
- **3D screenshots are saved as JPG instead of PNG.** Ctrl+F12 (or *Take 3D
  Screenshot*) now writes `sbs_<timestamp>.jpg` and
  `sbs_<timestamp>_crossview.jpg` at 90% quality. A 3840x1080 PNG (two 1080p
  eyes) came to 4-5 MB, too large to attach or post in most places 3D
  screenshots get shared; the same shot as a JPG is about 0.65 MB, with no
  visible loss for parallel or cross viewing. Existing PNGs in
  `flat3d_screenshots` are left alone.
- **UU3D logo.** The launcher (UU3DInjector) shows the UU3D logo as its
  icon in Explorer and the taskbar and in its title bar, instead of UEVR's.
- **Launcher: more settings show their names instead of numbers.** *VSync
  Override* lists *Force 1/2*, and *HDR Output*, *Render Resolution Stage*,
  *FoV Axis*, the crosshair activation settings, *LeiaSR Crosstalk Mode* and
  *Frame Gen Debug Show* are dropdowns in the launcher's settings list. *HDR
  Output* and *Frame Generation* have tooltips there.

### Fixed
- **DX11: a crash right after the game's swap chain was recreated (a
  resolution or window change) while the UU3D menu was up.** The menu could
  be drawn once more with a font texture the reset had just destroyed. It is
  now skipped until a fresh menu frame exists. Seen in The Pathless as a
  crash inside Direct3D.
- **A window resize made while the UU3D menu was open could be lost.** With
  the cursor over the menu, UU3D kept the game from hearing that its own
  window had changed size or position, so the window changed and the game's
  picture did not follow. Window size and position messages now always reach
  the game; input is still kept from it as before.
- **Frame Packed, full Side-by-Side and Dual Display: the UU3D menu opened
  half off the right or bottom edge, with its close button out of reach.**
  The menu was centered once, right after injection, on the middle of the
  whole output (often still the desktop resolution at that moment) instead
  of on the one-eye area it is drawn into, and it was never placed again
  after the display switched to the packed mode. It is now centered in the
  area that is actually shown, and it is fitted and centered again whenever
  that area changes and the menu no longer fits inside it. A menu that still
  fits stays where you put it.
- **Depth Source = DSV Observer found no depth in games that upscale.** It
  only accepted a depth buffer at the display resolution, but with DLSS, TSR,
  FSR, XeSS or a screen percentage below 100 the game renders its depth
  smaller (Hogwarts Legacy with DLSS Quality: 1284x724 for a 1920x1080 eye),
  so Auto-Convergence, the depth-based HUD and crosshair modes and frame
  generation got nothing from it. It now also accepts the same shape at a
  render resolution, picking the largest such buffer, but only once no
  display-size depth has shown up for about half a second, so games where it
  already worked keep the depth they had. Auto-Convergence and HUD depth also
  read the correct half of a render-resolution depth buffer that holds both
  eyes, with any depth source.
- **Depth Source = DSV Observer flickered between the scene depth and an
  empty buffer.** Games keep other depth buffers of the same size as the scene
  depth (Unreal's custom depth, used for outlines and highlights), and the
  observer followed whichever was written last. In Hogwarts Legacy a waypoint
  marker under *Depth-Adaptive* HUD jumped between the scene's depth and the
  flat HUD depth, Auto-Convergence lost its depth on and off, and frame
  generation under *Native Stereo Fix* dropped back to real frames about half
  the time. The observer now keeps to the scene depth: the buffer the game's
  upscaler reads as its depth input when DLSS is on, otherwise the one the
  game writes and reads most often per frame.
- **Synchronized Sequential: a world marker under *Depth-Adaptive* HUD jumped
  between its scene depth and the flat HUD depth while the camera moved.**
  The HUD pass decides that an icon is a world marker by checking that it
  moves across the screen the way the camera turned. Under Synchronized
  Sequential the camera was measured once per pair of frames, while with the
  *Skip Draw* method the game moves its HUD on every frame, so the expected
  movement was twice the real one and a small marker kept failing the check
  during a pan (Hogwarts Legacy waypoints). The camera is now measured once
  per engine tick in this method. The other rendering methods are unchanged.

## Nightly 00055

### Fixed
- **Frame Packed output: the game's menus and HUD were oversized and cut off
  at the top and right (Scorn).** The game sized itself to the whole packed
  frame (1920x2205, taller than it is wide) instead of to one eye. It is now
  shown a window of one eye's size (1920x1080, or 1280x720 for Frame Packed
  720p) while the output keeps the packed timing, the same way full
  Side-by-Side already works, so the scene and the UI are laid out for a
  normal 16:9 screen. Each eye is also rendered at exactly its 1080 (or 720)
  rows now, without the blank gap counted in. A custom 3840x2205 desktop
  resolution is no longer needed; it still works if you have one set up. A
  full Top-and-Bottom surface (for example 1920x2160) gets the same handling.
  Reported by GeoFly.
- **Full Side-by-Side (32:9 panel or Dual Display): a game that was already at
  the full panel size when UU3D started kept rendering half an eye (Persona 3
  Reload).** The game is shown a one-eye window, but it only reads its window
  size when the window changes, and a window that was already full size never
  did. UU3D now asks the game to read it again, checks a few seconds later
  that the game's viewport has one eye's shape, and only re-applies the game's
  resolution if it has not. The log says which happened ("engine viewport ...
  matches", or what to set in the game if it could not be fixed).
- **Full Side-by-Side: Depth-Adaptive HUD, full-screen menu detection and the
  HUD exclusion zones were measured against the wrong part of the screen.**
  With the game's UI drawn into one half of a double-wide surface, markers
  took their depth from half a screen to the side, a full-screen menu counted
  as half covered (so the 3D HUD and crosshair features did not switch off in
  menus), and exclusion zones and the central marker safe zone sat off-centre.
  All of them now work in the part of the surface the eye shows. Frame Packed
  uses the same code.
- **Full Side-by-Side and Frame Packed: the mouse could leave the game's view,
  and the cursor showed in one eye only.** The game's clickable area is one
  eye's part of the display (the left half of a full Side-by-Side panel, the
  top image of a Frame Packed frame); a pointer moved outside it clicked
  nothing. While the game is in front the mouse is now kept inside that area,
  and the per-eye cursor (the *Stereo Cursor* option) is drawn across the whole
  image in both eyes even when the option is set to None, at GUI Depth.
- **Dual Display and full Side-by-Side: the UU3D menu was squeezed to half
  width and cut off at the middle of the screen.** The menu took its size from
  the game's own UI layer. In games whose UI layer is already one eye's size
  (or that have none), the menu was drawn at half width, and anything in its
  right half was cut off unless the window was dragged to the left. The menu
  is now sized from its own image, so it fills each eye at full size. Reported
  by StefanR85 (#11) on a dual-projector setup.

### Upstream (Modern only)
The Modern backend merged Joey Hodge's `ue57performance` branch again (35
upstream commits, 2026-11-07 to 2026-11-27). As before, these target the VR
path. The renderer, UI-routing and startup parts that UU3D shares may help these
titles under Flat3D too, but none have been verified in UU3D:
- Engine-wide: Unreal Engine 5.9 support (stereo and render-hook discovery),
  and stock UE 5.8.4 Shipping and Development builds (Native Fix and the
  render-thread callbacks). The UE 5.9 Native Fix on D3D11 is VR only.
- *Subnautica 2* (beta) - the viewport texture handoff, clipped UI, and a hang
  when Native Fix was already on at injection.
- *ParadoxDrive* - Native Fix rendering one view family twice, and its
  render-thread command handoff.
- *ABZU* - Native Fix rendering and eye colors.
- *San Andreas* - Native Stereo Fix.
- *Soul Touch* - Native Fix discovery that stalled.
- *Seeds Fall* - engine hooks now wait until the game has published its
  version data, for injection early in startup.
- Quitting a game: UU3D no longer tears itself down while the game process is
  exiting. That could leave the game as a hung process after its window closed
  (seen upstream with the TEKKEN 8 Demo on an Intel GPU).
- VR only, no effect on 3D displays: opt-in OpenXR wait-only pacing, safer
  OpenXR image copies, world-locked movie layers for *Dispatch*, the *MIB
  Chase* HUD, and a frame pacing capture with game health checks (off by
  default).

## Nightly 00054

### Fixed
- **Native output on TVs that list a larger mode than the desktop runs.**
  Native output used to take the largest mode a display lists as its native
  size. Many 4K TVs list a 4096x2160 (DCI) mode next to the 3840x2160 desktop
  they actually run, so UU3D held the game at 4096 on a 3840 desktop. Every
  frame was scaled, so interlaced and other pixel-exact modes no longer lined
  up, and UU3D kept asking the game to resize to a size it couldn't reach.
  Native now comes from the mode the desktop is running. Displays that
  already run their largest mode are unaffected. To output at 4096x2160, set
  the Windows desktop to it. *Frame Packed* also now matches the display mode
  it switches to. Reported by bonowook-ops with Stupid Never Dies and Star
  Wars: Zero Company, where the Modern crash on injection started right after
  one of these resize requests.
- **Stupid Never Dies stuttered heavily on Legacy.** On Legacy, the search
  for the game's UI render target took about 0.7 seconds and ran again on
  every frame until it succeeded, which it never does in this game. It now
  backs off the same way Modern does since 00053.

## Nightly 00053

Also covers **00051** and **00052**, which shipped without a changelog entry.

### Fixed
- **Games no longer hang on exit** (from 00051, contributed by murdavs). When a
  game closed, UU3D's crash handlers could keep running on objects that had
  already been torn down. The process then stayed alive for seconds after the
  window disappeared, or until it was ended by hand. The handlers now stand
  aside while UU3D unloads.
- **Native Stereo Fix stops hammering a scene capture the game refuses**
  (Modern, from 00051, contributed by murdavs). A failed capture is now retried
  after 0.5, 1, 2 and then 4 seconds instead of in a fixed loop. The log says
  what was wrong with the refused texture, and each attempt no longer logs the
  same lines every frame.
- **Phantom Blade Zero UI** (Modern, from 00052, contributed by PureDark). Fixed
  half-width UI with Native Stereo and the UI being warped along with the scene
  by AFW. 00053 replaces this with Joey Hodge's fuller version of the same fix
  (see Upstream below).
- **Stupid Never Dies no longer crashes on injection with Legacy** (contributed
  by bonowook-ops). UU3D mistook a name-creation call for the game's texture
  creation function. Modern gets the same fix from upstream.
- **Periodic hitch while looking for the game's UI render target** (Modern,
  contributed by bonowook-ops). In games where UU3D can't find it, the search
  ran again every 2 seconds and stuttered each time. It now waits longer
  between attempts, up to once a minute. Once it has succeeded, it never
  backs off.
- **Gears of War: E-Day clipped the player and nearby walls under Flat3D**
  (Modern, contributed by bonowook-ops). The near plane UU3D falls back to was
  far larger than the one the game renders with, so the third-person view
  looked first-person. This game now uses Unreal's default of 10 unless
  *Custom Z Near* is set.

### Upstream (Modern only)
The Modern backend merged Joey Hodge's `ue57performance` branch again (49
upstream commits, 2026-10-16 to 2026-11-04). As before, these target the VR
path. The renderer, UI-routing and startup parts that UU3D shares may help these
titles under Flat3D too, but none have been verified in UU3D:
- *Gears of War: E-Day* (UE 5.6.1, Steam and Game Pass) - new: scene and object
  discovery, dedicated UI and Native Fix. HMD aiming is VR only.
- *Star Wars: Zero Company* - game build 199049, with its Native Fix hologram
  passes guarded.
- *Stupid Never Dies* - the injection crash, the UI routed to its own target,
  and the UI kept aligned after the window is resized.
- *Phantom Blade Zero* - UI startup, Native Fix capture using the game's own
  stereo data, and a UI hook that keeps working after the game's patches.
- *Avowed* - stereo startup, a validated Native Fix capture target and scene
  counter, and the forced ten-second pause on transitions removed.
- *Stellar Blade* - both views kept stable during startup.
- *Black Myth: Wukong* - Native Fix found the wrong renderer function and never
  got an eye pair.
- *Fatekeeper* - validated viewport Draw override.
- *What Remains of Edith Finch* - Native Fix capture, viewport and eye color.
  HMD and controller aiming and the readable journal are VR only.
- *The Sinking City 2* - Draw and Native Fix eye handling.
- *Glory to the Heroes* (UE 5.5.4) - dedicated UI route and name creation.
- *Galactic Racer* - opt-in cinematic letterbox stereo repair, opt-in Panini
  toggles, and movie seeking for game build Auto-386500.
- `FFRS-Win64-Shipping.exe` and `Hotel188-Win64-Shipping.exe` - Native Fix
  discovery, and scene textures adopted only after a completed draw.
- *Dune: Awakening* - Mono render-frame handoff restored (VR Mono only).
- *S.T.A.L.K.E.R. 2* - safer console discovery.
- Engine-wide: UE 5.8.4 support, UE 5.8 Native Stereo Fix crashes fixed,
  sturdier pre-5.7 Slate UI discovery, and CVar sliders the engine rejects on
  UE 5.7/5.8 can retry once. A D3D11 fix (contributed upstream by GmoLargey)
  moves two shader hooks onto the functions they were meant for. On the wrong
  ones, some D3D11 games could crash. Legacy never had these hooks.

## Nightly 00050

Also covers **00048** and **00049**, which shipped without a changelog entry.
Both carried the crosshair activation below.

### Added
- **Turn the crosshair on with a key or mouse button** (from 00048,
  contributed by Vic Lee). Under the 3D Display crosshair settings, *Key
  Activated* and *Mouse Activated* each take `Off`, `Hold` or `Toggle`. With
  either one set, the Game Crosshair depth or Laser Sight only shows while the
  button is held (Hold) or after a press switches it on (Toggle). That lets you
  keep it for aiming and drop it the rest of the time. The *Crosshair Key*
  defaults to the gamepad's **left trigger** (the usual aim button) and can be
  rebound to any keyboard key or gamepad button. *Mouse Button* picks right,
  middle or left. With both left at `Off` the crosshair is always on, as before.
  Presses are ignored while the UU3D menu is open.
- **LeiaSR: the panel's own crosstalk cancellation is now adjustable.** At the
  top of *Ghost Reduction (Crosstalk)*, shown only while LeiaSR is weaving:
  - *Weaver Crosstalk Mode*: Display Default, Off, Static, or Dynamic (follows
    your tracked eyes).
  - *Weaver Crosstalk Strength*: how hard the panel cancels, as a multiple of
    its own factory value.
  - *Weaving Contrast*: the weaver's own contrast.

  All three default to the display as shipped, so nothing changes until you
  move them, and *Display Defaults* puts them back. A good place to start is
  Strength `1.30` and Weaving Contrast `0.97`. Raising Strength removes more
  ghosting but clips dark areas, so pair it with *Black Lift*. They are the
  display's own settings, so they work separately from the Contrast and Black
  Lift sliders and don't affect 3D screenshots. On an SR runtime too old to
  offer them, the controls stay hidden.

### Upstream (Modern only)
The Modern backend merged Joey Hodge's `ue57performance` branch again (31
upstream commits, 2026-09-30 to 2026-10-11). As before, these target the VR
path. The renderer, UI-routing and startup parts that UU3D shares may help these
titles under Flat3D too, but none have been verified in UU3D:
- *Dune: Awakening* - relocated renderer and frame handoff validation, the
  constructor eye pair kept through Native Fix startup, missing SmartGI
  parameters on the second eye repaired. These Native Fix repairs only engage
  in VR (OpenXR) for now, not under Flat3D.
- *Star Wars: Zero Company* - support for game build 197649 (Slate, render
  targets, Nanite/hologram passes, native texture access).
- *Galactic Racer* - scene, extracted UI, stereo capture and movie routing;
  separate UI and capture resources; opt-in overlay movie seeking.
- *Satisfactory* - modular Native Fix with both eye families rendered in one
  renderer call (Steam and EGS, UE 5.6.1).
- *The Outer Worlds 2* - bounded UObject tracking and guarded component reads.
- *Minecraft Dungeons (UE 5.6.1)* - DX12 Slate routed to the dedicated UI.
- *Townfall* - console discovery after the game's update.
- *Hellraiser (UE 5.6.1)* - validated Native Fix capture resource.
- *S.T.A.L.K.E.R. 2* - an opt-in Native Fix transaction pairing experiment (VR
  texture-array submit only).
- Engine-wide: UE 5.8 object discovery and dedicated UI in stats-enabled
  builds, PostInitProperties validation, Native Fix capture components
  finished once after configuration, and a Kananlib readable-page fix for
  signature scans. Also VR-only input work that does nothing under Flat3D:
  Steam Frame controller support, Quest Touch defaults, gamepad recovery, and
  Lua input/FName binding fixes.

## Nightly 00047

### Added
- **Alternate Frame Warping without DLSS.** AFW used to engage only when the
  game ran DLSS (or the raw harvest found a DLSS-shaped depth buffer); any
  other title silently fell back to plain AFR. The warp now takes its depth
  from the Flat3D depth source (3D Display page; DSV Observer is the usual
  choice on D3D12) whenever no DLSS depth arrived, so AFW works in titles
  that never load DLSS. The AFW settings show what feeds the warp (*Warp
  depth feed* / *Warp MV feed*).
- **Per-Object Motion Vectors (UE velocity)** under Alternate Frame Warping,
  for titles without DLSS: harvests Unreal's velocity buffer per eye and
  decodes it into motion vectors for moving objects (camera motion from
  depth plus the object's own motion; static pixels stay zero, so *Ignore
  Motion Threshold* keeps working), which tightens fast-moving characters in
  the warped eye. Off by default; with *Warp MV Type* and two scale sliders
  for the sign/magnitude conventions.
- AFW *Warp MV Type* Auto now tells the warp that the previous frame belongs
  to the other eye unless the Ghosting Fix is actually active (per-eye scene
  histories), not merely enabled; the AFW page shows *Ghosting fix active*.
- **Convergence presets on a key.** Under the Convergence slider: a *Cycle
  Key* (default **F2**, click to rebind to any keyboard key or gamepad button)
  and a *Cycle Values* box holding comma-separated convergence distances
  (default `0.5, 1, 2, 4`). Each press steps Convergence to the next entry,
  wrapping at the end. Handy for games that alternate between a close
  dialogue camera and open play.
- **VSync Override: Force 1/2, for frame-sequential 3D.** If you watch
  through Katanga (3D Vision via vrscreencap / geo-11, NV3D-Glass) or
  WibbleWobble, those consumers cover the game window with their own
  fullscreen output, which stops DXGI from throttling the game. Under No-Tear
  Fast the only pacer left is then the `t.MaxFPS` timer, and a timer is not
  the display: the two clocks beat against each other and every few minutes a
  world update is dropped or doubled, which comes through as a periodic
  hitch in the glasses. Force 1/2 hands the clock back to the display: the
  stereo pair rate becomes exactly half the panel refresh, timed on its
  vblank even while the window is covered, with `t.MaxFPS` left uncapped so
  there is no second clock. Native Stereo presents every second refresh;
  AFR / Synced Sequential / AFW present every refresh, one eye each. A
  `[Flat3D][pace]` log line reports how often the guard had to wait. Along
  the way, the frame cap under No-Tear Fast no longer engages at random:
  two code paths were both writing `t.MaxFPS` every frame and disagreeing.
  (**Legacy** also had to start honouring the requested present interval in
  its D3D12 present hook, which it had silently ignored.)

### Fixed
- AFW *Ignore Motion Threshold* and *Clear Before Framewarp* were never saved
  to the profile and reset on every launch.
- **The adaptive crosshair reads the depth under the reticle, not beside it.**
  The depth buffer is a per-eye image, so whatever is under your reticle sits
  a little to one side in it, by an amount that depends on its distance. The
  sampler used to cover that by reading a wide band around the centre and
  taking the nearest surface — which also grabbed any near object merely
  *beside* the reticle. It now shifts the sample to where the target actually
  is and reads a narrow window there. Under Native Stereo Fix that image is
  the right eye's, not the left's as assumed, which had put the correction on
  the wrong side and read as the crosshair taking its depth from the wrong
  place (*Returnal*). The geometry cursor and the depth-adaptive HUD carried
  the same bias and share the fix.
- **The DirectX 11 depth readback no longer copies straight out of the depth
  buffer.** D3D11 silently refuses that for depth-stencil and multisampled
  targets, so every sample read as zero and the adaptive crosshair,
  auto-convergence and HUD depth stayed flat on D3D11 titles. Depth is now
  read through a shader pass, and Per-Draw Capture also hooks the
  render-target bind UE4's D3D11 path uses whenever compute resources are
  bound, which it had been missing. The log now records each depth resource
  it reads (`[depth-src]`) and a per-draw summary. Confirmed on *RAIN CODE*
  with the **Engine Pool** source: adaptive crosshair, auto-convergence and
  HUD depth all read real depth there now, the first D3D11 title to. The
  earlier all-zero readback through the new path was taken on a loading
  screen, where the depth buffer is simply cleared. **Per-Draw Capture on
  D3D11 still does not publish** (it sees the depth targets but attributes no
  draws to them) - use Engine Pool on D3D11 for now.

- **High-DPI displays: the image no longer sits top-left with black bars.**
  On a display scaled above 100%, a UE4 game in Windowed Fullscreen sizes
  itself to the desktop divided by the scale (2560×1440 on a 4K panel at
  150%) and substitutes that for any larger request, so it kept a 2560×1440
  swapchain inside the native window. Whether UU3D's DPI spoof headed that
  off was a startup race, won on some launches and lost on others with
  identical settings. The lost case now has an exact signature (the engine's
  size equals native divided by the scale while the spoof is active), and
  once the ordinary resize requests are ignored UU3D switches the engine to
  Windowed at native, which UE applies literally; native output keeps the
  window borderless, so it looks the same, and the game's own saved settings
  are untouched. (*RAIN CODE*, UE 4.27.) The recovery path has not yet been
  seen running: every launch since it landed has won the race and come up at
  native on its own, and an in-game resolution change cannot reproduce the
  lost case because by then the spoof is in effect. Treat it as unverified
  until a launch logs "applying ... as Windowed".

### Changed
- **Auto-convergence snaps on camera cuts** instead of easing over a second
  at the wrong depth: a cut to a close framing is detected within a couple of
  frames and convergence jumps to it. Only cuts toward the camera snap; cuts
  away still ease, which keeps anything moving close to the camera from
  making convergence thrash. Easing back out is also slower than pulling in
  now, so a receding object no longer reads as the image drifting.
- **README caught up with the Separation scheme** from 00046 (it still
  described Depth / Reference FoV), and now documents Hold Window Size, Keep
  Game's Saved Video Settings, 3D Render Resolution, Applied To, Camera FoV
  Axis, 3D FoV Multiplier, Marker Region Radius and Stem Reach.

### Upstream (Modern only)
The Modern backend merged Joey Hodge's `ue57performance` branch three times
since 00046 (149 upstream commits, 2026-08-13 to 2026-09-29). Those commits
target the VR path, but the parts UU3D shares with it (Native Stereo Fix
renderer discovery, UObject / CVar startup hardening, dedicated UI routing,
UE 5.7 / 5.8 support) may improve these titles under Flat3D as well. None of
them have been verified in UU3D; the list is what upstream's commits name:
- *Kingdom Hearts III* - UObject tracking, Ghost Fix, Native Fix capture.
- *Dune: Awakening* - Native Fix render-frame handoff, D3D12 residency,
  view-extension callbacks, the WinGDK build and the public-test ABI.
- *S.T.A.L.K.E.R. 2* - CVar startup stall, Synced scene publication,
  dedicated UI target, attachment lifetimes, DeepDVC disabled in VR.
- *Star Wars: Zero Company* - DX12 scene and Slate output, hologram passes,
  viewport conversion, the post-update stereo hooks.
- *Days Gone* - native stereo, right-eye snapshots, AHUD flicker and Slate
  composition, weapon aim / reticle projection, UI alpha.
- *Suicide Squad: Kill the Justice League* - Native Fix renderer entry,
  stereo views, per-eye resources, paired render resources.
- *NASCAR 25* and *NASCAR 26* - stereo and UI compatibility, Native Fix
  capture gamma, per-eye copy states.
- *Borderlands 4* - UE 5.5.4 dedicated UI routing, Slate guards.
- *Hi-Fi RUSH* - Native Fix renderer discovery, protected Tick hook.
- *Stellar Blade* - Native Fix renderer entry selection.
- *Bodycam* - UE 5.5 rendering, owned UI, Native Fix eye exposure, OpenXR
  mode transitions.
- *Mafia: The Old Country* - UE 5.4.4 discovery, Native Fix command ownership.
- *Hellblade: Senua's Sacrifice* - UE 4.25 Native stereo rendering.
- *Sifu* - DX11 Native mesh bindings and renderer discovery.
- *Halloween* - validated Native Fix family copies, scene allocation, Slate
  UI ABI.
- *Breathedge 2* - inventory world rendering.
- *The Sinking City 2* - Slate UI routing after the game's update.
- *Deadzone 2*, *The Medium*, *Observer*, *Townfall*, *Far Far West*,
  *StormEscape*, *Captain Tsubasa*, *Pokemon Emerald (UE 5.6)* - one or two
  renderer-hook, capture or projection fixes each.
- Engine-wide: UE 5.7 and 5.8 (up to 5.8.3) stereo, CVar and UI discovery,
  Bink overlay compatibility, Nanite hologram pass guards, praydog's D3D12
  destination-barrier fix, the FRenderTarget gamma hook landing on a garbage
  vtable slot, an on-demand anisotropic filtering CVar.

## Nightly 00046

### Changed
- **Depth is now Separation, and it means something you can see.** The old
  Depth slider was an eye separation in metres, which is not a quantity anyone
  perceives, and it needed a **Reference FoV** slider beside it to stay
  consistent when a game zoomed. Separation replaces both: it is the background
  3D strength expressed as a fraction of your screen's width, so a value of
  0.05 puts distant objects 5% of the screen apart. Your existing Depth,
  Convergence and Reference FoV settings are converted automatically the first
  time a profile loads, and the picture is unchanged - nothing to re-tune.
  **Reference FoV is gone**; it no longer has anything to calibrate.
- **The 3D effect now holds through zoom/ADS instantly.** It was already meant
  to, but the old scaling settled over several frames after a hard FoV cut, so
  depth was briefly wrong every time you aimed down sights. Separation is
  independent of FoV by construction, so there is nothing left to settle.
- **Convergence no longer changes background depth.** Moving the screen plane
  used to quietly weaken or strengthen the whole image; now it only moves what
  sits in front of the screen, and the background stays where Separation put
  it. Worth knowing if you are used to compensating for the old coupling. On
  autostereo panels this also makes Separation a directly comparable crosstalk
  budget across games - lower it if you see ghosting.
- **World Scale and Depth Scale are hidden in 3D mode.** Neither did anything
  useful there. World Scale had become a second, invisible depth multiplier
  that fought the Separation slider, and Depth Scale only ever affected OpenXR
  headset submission.
- **L3+R3 now needs a deliberate long press by default**, so an incidental
  stick click no longer opens the menu.
- **Convergence now goes up to 25m** instead of 5m. The Ctrl+F5/F6 hotkeys
  already reached 25m, so the slider simply could not show or recover from
  where they could put you.
- **The adjust hotkeys are time-based, and convergence moves proportionally.**
  Ctrl+F3..F6 used to apply a fixed step per rendered frame, so a 144Hz game
  swept nearly five times faster than a 30fps one. They are now rates per
  second and behave identically at any framerate. Convergence also scales its
  step with the current value, which is what makes a 0.001-25m range usable:
  about 13 seconds end to end while still moving in ~1cm increments down at
  1m, where you actually tune it.

### Fixed
- **World-anchored HUD icons no longer fall back to flat at higher
  convergence.** Reported in SMT5V: icons held their world depth below 5m
  convergence and popped back to HUD depth somewhere between 5 and 10. The
  classifier's "the camera is moving sideways, so world-anchored UI should
  slide" test was measuring that motion against the convergence distance, so
  pushing the screen plane out raised the bar in proportion - about 0.18 m/s
  of sideways movement at 1m, but 1.8 m/s at 10m, which ordinary walking never
  reaches. It now measures against a fixed reference depth, so convergence has
  no say in it.
- **The HUD no longer stops tracking depth for close-up content.** Its depth
  shift was capped at the same limit in both directions. That limit is right
  for things behind the screen, where too much separation forces your eyes
  apart and the image stops fusing, but in front of the screen your eyes turn
  inward instead and the cap only clipped valid pop-out. Anything nearer than
  about a third of the convergence distance simply stopped tracking. The
  in-front limit is now three times larger; the behind-the-screen one is
  unchanged.
- **The menu no longer clips at larger font sizes.** The window and its sidebar
  were both sized for the old 16px font, so raising the font size ate the page
  area and cut off the longer sidebar labels. Both now scale with the font, and
  the window stays fully on screen at 1080p.
- **Jedi Survivor no longer crashes in Native Stereo (Legacy backend).** Its
  view array resolved to a bogus offset, and the multi-view hide then wrote a
  zero over unrelated engine data. The write is now rejected when the offset
  cannot be real. **The Modern backend still crashes here** - the same fix did
  not address its failure, so it is not applied there; use Legacy, or
  Synchronized Sequential, for this title.
- **3D Render Resolution had no tooltip and the 3D FoV Multiplier showed the
  wrong one.** The render-resolution help had drifted onto the FoV control, and
  the multiplier's own explanation only appeared after you had already changed
  it. Both now describe what they actually do.

## Nightly 00037

### Added
- **Legacy and Modern backends in a single package.** Legacy at the package
  root, Modern under `modern\`, each with its own matching `LuaVR.dll` and
  `PDAFWPlugin.dll`.
- **Backend switch in UU3DI.** Radio pair on the inject row picks Legacy or
  Modern, saved per game profile and carried by Export/Import Config. Defaults
  to Legacy.
- **Auto inject in UU3DI.** Watches for games once a second and injects 20
  seconds after one appears, then stays idle until it exits. A game opts in by
  having a saved profile. Global setting, off by default.
- **Ghost Reduction (Crosstalk).** Two sliders — a contrast squeeze toward
  mid-grey, and a black-floor lift ("foot-room") aimed at the bottom-end
  clipping that displays with their own crosstalk cancellation suffer. SDR only;
  3D screenshots are captured without them.

### Changed
- **Color Correction (SDR) has been removed**, replaced by Ghost Reduction
  above. It existed to fight ghosting and needed eleven sliders to do what those
  two now do. Its `Flat3D_ColorCorrection`, `Flat3D_Lift*`, `Flat3D_Gamma*`,
  `Flat3D_Gain*` and `Flat3D_SCurve` config entries are ignored and dropped the
  next time settings are saved.
- Nightly releases are now published manually or on a schedule, and one release
  contains both backends rather than whichever branch built last.

### Fixed
- **"Applied To" and the FoV axis no longer reset on every injection.** Both
  settings were being applied for the session but never written to `config.txt`,
  so they reverted to their defaults each time. Affected every game.
- Auto camera FoV axis detection, which now defaults to Horizontal.

## Nightly 00035

### Added
- **Legacy backend.** First build on the plain praydog nightly + PureDark AFW
  base, rather than the Joey Hodge merged fork everything before this was built
  from. It is the more conservative of the two and is what later became the
  **Legacy** half of the dual-backend package.

## Nightly 00028

### Added
- **Render resolution now runs through `r.ScreenPercentage`**, with an
  **Applied To** selector choosing where it lands: *Primary* (the upscaler's own
  input resolution, which is what DLSS/TSR set), *Secondary* (stacks on top of
  DLSS/TSR), or *Stereo Render Target* (the previous behaviour). Lets you render
  below native and let the game's own upscaler do the work.

### Fixed
- Alternating/AFR rendering only filling half the frame at some resolutions.
- Camera FoV axis detection.

## Nightly 00026

### Added
- **LeiaSR now releases the display's switchable lens when you stop weaving.**
  Leaving LeiaSR - by switching output mode, or by the weaver failing - used to
  leave the panel lensed over every other 3D mode, other applications, and the
  desktop.
- LeiaSR is driven through SR-lib's wrapper rather than the SR SDK directly,
  which brings the DLL preflight and exception containment with it.

### Fixed
- **Engine-version misdetection on some UE5.6 titles.** A game reporting its own
  version instead of the engine's made every version gate take the wrong branch,
  which could hang the render thread for a minute at startup before failing.
- Eye parity (frames latching to one eye) and the Native Stereo Fix hook.

## Initial Release - 00024

### Features:
- Based on Upstream PureDark AFW Joey Hodge fork
- Additional Alternate Frame Warp render mode - a geometric 3D mode with only 20-30% render cost but some artifacts
- Output modes: SbS, TaB, Row/Column Interlaced, Checkerboard, LeiaSR, FramePacked (untested), Dual Display (untested), Katanga (for VR/3DVision/Frame Sequential via vrscreencap/NV3D-Glass/WWInjector)
- Auto FoV adjustment - working scopes and zoom, comfortable 3D and cinematic cutscenes
- Auto GUI resizing to match current FoV
- Auto Convergence based on depth buffer
- Dynamic Crosshair
- Dynamic GUI elements that can be setup based on several parameters
- Stereo Cursor with either static or dynamic depth
- Open Track (Untested)
- Color Correction - adjust brightness/contrast/colors to help with games that are too dark or have too much crosstalk on your display
### Created profiles for: 
Black Myth Wukong, Final Fantasy 7 Rebirth, The Plucky Squire, Expedition 33, Shin Megami Tensei 5V, Stellar Blade, Returnal, Palworld, Persona 3R, Jedi Survivor, Hogwarts Legacy, Hellblade 2, Gotham Knights, and Denshattack
https://github.com/oneup03/UU3D-Profiles
