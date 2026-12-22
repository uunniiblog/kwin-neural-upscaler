# kwin-neural-upscaler

Command: `kupscale`. Settings window: `kupscale settings`.

A KWin effect for KDE 6.8+ that upscales any window with a neural network model.

It works on any window KWin composites: native Wayland clients, Xwayland
clients and Wine's own Wayland driver. Games keep running at its own
resolution and is never resized. The effect captures its window, upscales it
on the GPU and draws the result, the pointer inputs on the upscaled image are
mapped back to the game's coordinates.

```
 game window ──frame──▶ ┌──────────── KWin ────────────┐
                        │ effect: capture              │
                        │   → engine: changed tiles    │
                        │     → CNN → final resize     │
                        │   → draw: fullscreen,        │
                        │     windowed or framed       │
                        └──────────────▲───────────────┘
                                       │ D-Bus
                       settings window, kupscale
```

- **KWin effect** (`src/effect`): runs inside KWin and captures a game
  window's image each time the game draws a new frame.
- **Engine** (`src/core`): finds the real game frame and the parts that
  changed, runs the neural network on the GPU over just those parts, then
  resizes to the screen.
- **Display**: the result is drawn fullscreen over the screen, enlarged in
  place, or in a separate framed window (`kwin-neural-upscaler-frame`); mouse
  input is mapped back to the real game.
- **Control**: the settings window and `kupscale` talk to the effect over
  D-Bus; profiles, saved windows and rules decide each window's model and
  mode.

## Features

- **Models**: ArtCNN C4F16/C4F32 (light) and R8F64 (heavy), CuNNy
  (veryfast … 8x32) and nene2x (pico … mega). Compact (SRVGG) models such as
  Ani4K v2, AniScale 2 and AniSD can be downloaded with one command. 
  Models are applied in 2x stages, and a final filter
  (Lanczos by default) resamples to the exact target size.
- **Only what changes is upscaled.** Clients often report the whole window as
  damaged on every frame (Wine's Wayland driver does). The effect compares
  frames on the GPU in 16x16 tiles, so a typewriter text box only costs the
  few tiles under the new letters.
- **Heavy models stay interactive.** When a full frame would take longer than
  the budget (8 ms), a light preview model is shown at once. The heavy model
  then refines the image in strips once the frame has settled. Changed
  regions are composited, so only the area that is still waiting shows the
  preview.
- **Presentation modes**:
  - `fullscreen`: the game is shown fitted and centred on its output, with
    black bars, even if the game itself runs in a window. An overlay keeps
    other windows and the panel off the screen.
  - `surface`: the image replaces the window's content in place. Use it when
    the game window is fullscreen, or Wine scales it.
  - `framed`: the game gets a real window of its own, with a KWin title
    bar. Can be moved, resized, maximized, minimized, tiled and closed like any
    other window.
  - `windowed`: the image is drawn k× larger at the game window's position,
    clamped to the output. KWin still sees the original window, so
    Meta+drag moves it.
  - `auto` (default): `surface` when the window is already scaled up or
    fullscreen, else the `AutoFallback` mode (`fullscreen`).
- **Emulated display modes (DirectDraw / ChangeDisplaySettings).** Many old games
  that use directdraw ask Windows to change the display to lower resolutions. On
  Wayland, Wine can't change the real display mode. so what Kwin receives depends on
  the wine display driver:
  - **X11 driver**: a window with the size of the screen and the frame in a small
    window in top left corner.
  - **Wayland driver**: the frame stretched with bilinear filtering and
    pillarboxed. Proton builds differ in how they align the stretch but
    it's mostly a a blurry simple filtering. 

  The effect detects both cases and then presents the recovered frame upscaled with 
  the neural network. So you can use it over fullscreened old games.
- **Input remapping**: pointer motion, buttons and scroll on the upscaled
  image go to the game at the matching native position. The game stays the
  active window, so it keeps the keyboard focus.
- **Profiles**: Model and filtering settings saved by profile to switch
    between settings.
- **Saved windows**: Save any window with a preconfigured profile, mode, crop
  and resolution every time it opens, and can be upscaled at once.
- Shortcuts: Change between models, presentation mode, etc on the fly:

| shortcut | action |
|---|---|
| Meta+Shift+U | upscale the active window / stop |
| Meta+Shift+M | next model (this window, this session) |
| Meta+Shift+I | next presentation mode (this window, this session) |
| Meta+Shift+K | next profile (this window, this session) |
| Meta+Shift+P | screenshot of the upscaled image |
| Meta+Shift+O | show or hide the on-screen stats |

Can be changed in settings window or in System Settings › Shortcuts › KWin.

## Requirements

- KWin 6.8 (built and tested against 6.8.4; older versions have a different
  effect API), using the OpenGL compositor with GLES 3.1 or desktop GL 4.3
  (compute shaders). Tested with Mesa radeonsi.
- Build dependencies: CMake, extra-cmake-modules, Qt 6.8 (Core, Gui, DBus,
  Widgets), KF6 (CoreAddons, Config, GlobalAccel, WidgetsAddons, XmlGui,
  KIO, DBusAddons, WindowSystem), libepoxy and the KWin development headers.
  On Arch these are `kwin`, `extra-cmake-modules`, `qt6-base`, `kconfig`,
  `kglobalaccel`, `kcoreaddons`, `kwidgetsaddons`, `kxmlgui`, `kio`,
  `kdbusaddons`, `kwindowsystem` and `libepoxy`.

KWin effects link against KWin's private API. Rebuild the plugin after every
KWin update, or KWin will refuse to load it.

## Build and install

### Arch Linux, step by step

1. Install the build tools and dependencies (`qt6-tools` provides `qdbus6`,
   which `kupscale` uses):

   ```sh
   sudo pacman -S --needed git base-devel cmake extra-cmake-modules \
       qt6-base qt6-tools kwin kconfig kglobalaccel kcoreaddons \
       kwidgetsaddons kxmlgui kio kdbusaddons kwindowsystem libepoxy
   ```

2. Get the source:

   ```sh
   git clone https://github.com/uunniiblog/kwin-neural-upscaler
   cd kwin-neural-upscaler
   ```

3. Build and install (to `/usr`, so KWin finds the plugin; the models are
   installed too):

   ```sh
   cmake -B build -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=Release
   cmake --build build
   sudo cmake --install build
   ```

4. Log out and log back in. KWin loads effect plugins when the session
   starts, and a Wayland session cannot restart KWin on its own.

5. Enable the effect: System Settings › Window Management › Desktop Effects › "KWin Neural Upscaler"

6. Try it: focus a window and press Meta+Shift+U. 
   `kupscale settings` opens the settings window.

### Updating

```sh
cd kwin-neural-upscaler
git pull
cmake --build build
sudo cmake --install build
```

Then log out and back in: the running KWin keeps the old plugin loaded.

**After every KWin update**: rebuild and reinstall the same way, or KWin refuses 
to load the plugin and the effect disappears from Desktop Effects. 
If the build fails after a KWin update, start with a clean build directory: `rm -rf build` and repeat step 3.
kupscale status command should give a warning about this.

### Uninstall

Disable the effect, then remove the installed files listed by the install:

```sh
sudo xargs rm -v < build/install_manifest.txt
```

### Other distributions

The same CMake commands work anywhere with the dependencies from
Requirements; the package names differ.

## Usage

### Settings window

`kupscale settings`, or "KWin NeuralUpscaler Settings" in the application menu:

- **General**: Window settings.
- **Profiles**: Quality filter configuration, separated by profiles. Default profile
  is chosen automatically when no profile is chosen.
- **Models**: Enabled Models can be chosen by profiles and the shortcut cycle.
- **Saved**: windows that get their settings every time they open (see below).
- **Windows**: All opened windows and their state. Can start or stop upscaling from here.
- Screenshots, Shortcuts, Debugging.

### Shortcuts
| shortcut | action |
|---|---|
| Meta+Shift+U | upscale the active window / stop |
| Meta+Shift+M | next available model |
| Meta+Shift+I | next presentation mode (fullscreen, window, etc) |
| Meta+Shift+K | next profile |
| Meta+Shift+P | screenshot of the upscaled image |
| Meta+Shift+O | show or hide the on-screen stats |

Can be changed in settings window or in System Settings › Shortcuts › KWin.

### CLI

```sh
kupscale run -m artcnn-c4f32 -M fullscreen -- wine Game.exe # Launch game with upscale active
kupscale run -M windowed -w 2 -- %command%      # Steam launch options
kupscale run -M framed -- %command%             # in a resizable window
kupscale run -P "Bilinear CRT" -- wine Game.exe # Launch with profile

kupscale profiles                 # List profiles
kupscale profile "Pixel art"      # this window, this session; no name: the next
kupscale profile save             # keep this window's changes in its profile
kupscale reset                    # undo them

kupscale toggle | off | status | models
kupscale model cunny-8x32
kupscale mode framed
kupscale scale 0          # windowed: largest integer factor that fits
kupscale source 640x480   # force the native size, `auto` to detect
kupscale screenshot       # prints the file name
kupscale settings
kupscale debug file ~/kup.log
kupscale dump /tmp/frame.png
```

`run` marks the launched process tree with an environment tag, then upscales
any window from that tree as it appears. It still works when Wine reparents
the game process, or when a launcher starts the game. You can also call the
D-Bus methods directly: `qdbus6 org.kde.KWin /NeuralUpscaler`.

### Configuration

`~/.config/kwinneuralupscalerrc`:

```ini
[General]
Model=cunny-4x16
# auto | none | a model name
PreviewModel=auto
# auto | surface | fullscreen | windowed | framed
Mode=auto
AutoFallback=fullscreen
# final resampling: lanczos | catmullrom | bilinear | nearest
Filter=lanczos
# final resampling: remove halos at hard edges / resize in linear light
AntiRing=false
LinearLight=false
# screenshots ("" = ~/Pictures/Neural Upscaler, wildcards allowed in both);
# png | jpg | webp | avif | jxl
ScreenshotDir=
ScreenshotName={title} {date} {time}
ScreenshotFormat=png
ScreenshotQuality=95
ScreenshotOriginal=false
# what Meta+Shift+I / Meta+Shift+M go through ("all" models = every installed one)
CycleModes=auto,framed
CycleModels=cunny-8x32,cunny-4x16,cunny-fast,nene2x-silly,none
# log details / also write the log to this file (started afresh each session)
Debug=false
DebugLogFile=
# windowed (framed: first size); 0 = largest integer factor that fits
WindowedScale=2
# fullscreen: as big as the screen allows; false = only the model's exact
# 2x output (one pass, no final resize), centered on black
FillScreen=true
# model "none" only: nearest by whole factors, bilinear for the rest
SharpPixels=false
# CRT look instead of the final resize: off | subtle | monitor | tv; scanlines
# follow the game's real lines, with any model
Crt=off
# only used while Crt is not off: curved glass with rounded corners
# (off | light | crt) and tube brightness in percent (100 = unchanged)
CrtCurvature=crt
CrtBrightness=130
# auto | full | WxH
Source=auto
# remove a Win32 menu bar (Wine windows): off | auto | TOP | TOP,RIGHT,BOTTOM,LEFT
Crop=off
# adaptive sync while upscaling: a KWin window rule forcing it for the game,
# written while it is upscaled (kwinrulesrc, group kwin-neural-upscaler-vrr-*)
AdaptiveSync=false
# smooth colour banding before the model: off | low | medium | high
Deband=off
# on-screen stats over the upscaled image
Stats=false
# GPU time per frame for heavy models
RefineBudgetMs=8
# wait this long after a big change before refining
SettleMs=150
# upscaled frames per second at most; 0 = every frame, up to the refresh rate
MaxFps=0

# Profiles: the look keys above (Model, PreviewModel, MaxStages, MaxFps,
# AdaptiveSync, PerChannel, Deband, Filter, AntiRing, LinearLight,
# SharpPixels, Crt, CrtCurvature, CrtBrightness, RefineBudgetMs, SettleMs).
# Unset ones are as in [General].
[Profile-Bilinear CRT]
Model=none
Filter=bilinear
Crt=monitor

# Saved windows (written by the settings window's Saved page)
[Saved-My Game]
Name=My Game
Executable=MyGame\.exe
AutoEnable=true
Profile=Sharp VN
Mode=framed

# Rules written by hand: every group named Rule* whose patterns all match
# (regular expressions; unset ones are ignored) applies, after the Saved-*
# groups and in file order, so later rules win. Any [General] key can be
# overridden, and Profile= picks a profile. The settings window shows them
# on the Saved page but does not change them.
[Rule-Sakura]
# matched against the process command line
Executable=SakuraGame\.exe
# upscale as soon as the window appears
AutoEnable=true
Mode=fullscreen
Model=artcnn-r8f64

[Rule-Steam]
Class=^steam_app_12345$
Caption=Some Game
```

Run `kupscale reload` after editing.

### Models

The install includes, already converted to `.vnm`: ArtCNN C4F16, C4F32 and
R8F64; CuNNy veryfast, fast, 4x16 and 8x32; and all ten nene2x sizes (pico,
nano, micro, mini, small, medium, big, big2, silly, mega); and Mirai tiny and
silly-kasane. 

The remaining ArtCNN and CuNNy variants (artcnn-r16f96, artcnn-c4f32-ds, cunny-faster,
cunny-3x12, …) can be fetched and converted into
`~/.local/share/kwin-neural-upscaler/models` with:

```sh
tools/fetch-models.sh --all                  # every variant, for yourself
tools/fetch-models.sh --dest models          # regenerate the shipped set
tools/fetch-models.sh --dest models --only nene2x   # update one family
```

To update the shipped models, change the pinned revision in the script and
regenerate them with `--dest models`.

Compact models can be installed for yourself with:

```sh
tools/fetch-models.sh --only compact
```

This downloads Sirosky's Ani4K v2 (Compact and UltraCompact), AniScale 2,
AniSD and OpenProteus at pinned files and converts them. Needs to restart the settings
application to show them.

Measured full-frame times on an RX 9070 XT, filling a 4K screen from two
visual novel screenshots: a 1280x720 game to 3840x2160 and a 640x480 game to
2880x2160 (two 2x passes, then Lanczos). Only changed tiles are processed
after the first frame, so a still scene with a new line of text costs a small
part of this. When a full frame takes longer than the 8 ms refine budget, the
effect shows the preview model first and refines still scenes with the chosen
model.

| model | 720p → 4K (ms) | 480p → 4K (ms) | 720p quality (dB) | 480p quality (dB) | notes |
|---|---|---|---|---|---|
| none (Lanczos) | – | – | 28.3 | 24.4 |  |
| cunny-veryfast | 3.1 | 1.1 | 29.6 | 26.4 |  |
| cunny-fast | 3.5 | 1.3 | 30.1 | 27.3 |  |
| nene2x-small | 4.7 | 1.7 | 29.9 | 26.9 |  |
| cunny-4x16 | 5.7 | 2.2 | 30.9 | 28.9 | default |
| artcnn-c4f16 | 5.9 | 2.2 | 30.4 | 28.1 | default preview model |
| nene2x-medium | 9.0 | 2.8 | 30.2 | 27.7 |  |
| mirai-tiny | 12.3 | 3.8 | 31.2 | 29.7 |  |
| artcnn-c4f32 | 16.3 | 5.2 | 30.6 | 28.5 |  |
| cunny-8x32 | 23.7 | 7.6 | 31.7 | 30.7 |  |
| nene2x-silly | 37.1 | 11.9 | 30.2 | 28.1 |  |
| mirai-silly-kasane | 66.7 | 21.6 | 32.2 | 32.3 |  |
| artcnn-r8f64 | – | 96.1 | 31.0 | 29.4 | refinement only; at 720p one full-frame pass is too long to time in one go |

**Image quality.** On the same screenshots (eyes, hair and dialogue text):

- **No model (Lanczos)**: soft lines and fuzzy text edges.
- **cunny-fast / cunny-4x16**: already much crisper lines and text, at very
  little cost; the best value for most games.
- **cunny-8x32**: the cleanest line art and the sharpest text of the
  real-time models.
- **artcnn-c4f32 / artcnn-r8f64**: smooth and clean, a little softer than
  CuNNy, with the smoothest gradients.
- **nene2x-silly**: the smoothest, almost painterly; flattens fine texture
  such as blush shading.
- **mirai-tiny**: like cunny-4x16 with slightly bolder lines.
- **mirai-silly-kasane**: the most defined, darkest lines and outlines, and
  the best restore score on both screenshots.

The quality columns come from a restore test: each screenshot is shrunk to half
size (640x360 and 320x240), upscaled back 2x and compared with the original
(PSNR of the brightness, higher is closer). The ranking is the same on both
pictures, but the gaps are wider on the 480p one: Lanczos loses more there,
and the models recover more of it.

To benchmark on your own GPU:
`kupscale-bench -m /usr/share/kwin-neural-upscaler/models/artcnn-c4f32.vnm -i screenshot.png --size 1920x1080 --iters 30`

### Custom models

Models are `.vnm` files; a model is picked up from
`~/.local/share/kwin-neural-upscaler/models` (named after its file) as soon
as the effect reloads its settings (opening the settings window does it, or
`kupscale reload`). Models in other formats are converted first:

| source | converter |
|---|---|
| 2x Compact / UltraCompact (`.pth`, `.safetensors`) | `tools/convert_compact.py MODEL.pth OUT.vnm` |
| Mirai, exported for Magpie (`Mirai-*.hlsl`) | `tools/convert_mirai.py Mirai-tiny.hlsl OUT.vnm` |
| ArtCNN, CuNNy, nene2x (upstream repositories) | `tools/fetch-models.sh` |

```sh
tools/convert_mirai.py ~/Downloads/Mirai-tiny.hlsl \
    ~/.local/share/kwin-neural-upscaler/models/mirai-tiny.vnm --check screenshot.png
```

`convert_mirai.py` reads the shader as data: every line of every pass must
match what the Mirai exporter writes, otherwise it stops with the line it
did not understand. `--check` runs the converted model and a literal
pass-by-pass replay of the shader on an image and compares them.

To install models together with the program, put the `.vnm` files in
`models-private/` in the source folder: `cmake --install` copies them next
to the bundled models. The folder is ignored by git, for models whose
licence does not allow redistribution. mirai-tiny and mirai-silly-kasane are
bundled in `models/` (with the author's permission). Only 2x
models are supported. Measured on an RX 9070 XT, 800x600 → 1600x1200:
mirai-tiny 1.4 ms, mirai-silly 6.6 ms.


## Limitations

- Only the pointer is remapped. Touch and tablet input are not.
- Fullscreen and windowed modes draw the game where KWin doesn't think it
  is. Screenshots of the whole screen show the upscaled image, but
  window-only screenshots and screencasts of the game window show the
  original. In framed mode, window screenshots of the frame and the
  Overview and task switcher thumbnails show it black.
- Framed mode: while an animation transforms the frame (opening,
  minimizing), only the black frame is drawn.
- The emulated-display-mode detector expects a standard mode size (320x200
  up to 1920x1200). For other sizes, set `Source=WxH`.
- KWin's rounded window corners are applied to the captured window.
- Adaptive sync (VRR): with the screen's policy on Automatic, KWin turns it
  on only while the active window is fullscreen. In `surface` mode the game
  is, so it works. In `fullscreen`, `windowed` and `framed` modes the game
  window itself is a normal window, so VRR stays off unless a KWin window
  rule forces it. `AdaptiveSync=true` (`kupscale vrr on`) writes such a
  rule for each game while it is upscaled and removes it afterwards. The
  stats (Meta+Shift+O) show whether it is on.

## Licenses

- The code is GPL-2.0-or-later (`LICENSE`).
- The converted model files keep their upstream licenses (`models/LICENSES`):
  - ArtCNN © João Chrisóstomo, MIT;
  - CuNNy by funnyplanter, LGPL-3.0;
  - nene2x by Oomfievroomfie, CC0 / 0BSD / Unlicense (your choice), shipped
    under CC0; see `models/LICENSES/nene2x-CC0-0BSD-Unlicense.txt`.
  - Compact models by Sirosky (not shipped; `fetch-models.sh --only
    compact`), CC BY-NC 4.0 or CC BY-NC-SA 4.0: see each release on
    https://github.com/Sirosky/Upscale-Hub.
  - Mirai (mirai-tiny, mirai-silly-kasane): not published by their author,
    no licence yet; included with the author's permission
    (`models/LICENSES/Mirai-permission.txt`).
