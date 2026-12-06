# Sega GT Online — PC Recompilation

![Sega GT Online PC Recompilation — Mitsubishi Lancer Evolution VI Showroom](docs/media/compare-showroom-on.png)

Standalone native **Windows & Linux** recompilation of **Sega GT Online** (Original Xbox).

> **[Download Latest Release (Windows & Linux x64)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)** · **[Optional HD Texture Pack (775 MB)](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)** · **[Report a Bug / Suggest a Feature](https://github.com/PanosK92/sega_gt_online_recompilation/issues)** · **[Project Page](https://panoskarabelas.com/ports/sega-gt-online/)**

---

## Platforms

[![Windows](https://img.shields.io/badge/Windows-x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![Linux](https://img.shields.io/badge/Linux-x64-FCC624?style=for-the-badge&logo=linux&logoColor=black)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)

- **Windows:** `sega_gt_online_windows.exe`
- **Linux:** `sega_gt_online_linux`

---

## How It Works

- **Original Xbox code** is statically recompiled into C++, keeping exact physics, AI, rules, menus, and career progression.
- **Native PC subsystems** run on **SDL3**: Direct3D 12 & Vulkan rendering, modern lighting and post-processing, HRTF 3D audio, DualSense & steering wheel input, local saves, and System Link multiplayer.
- **Single self-updating binary**: launcher, shaders, patched SDL3, and runtime libraries are all bundled inside one executable.

---

## Before & After (`Ctrl+G`)

Press **`Ctrl+G`** anytime in-game to toggle visual upgrades on or off live.

### Car Showroom — PBR Paint & Reflections
*Restores true metallic paint color with clear-coat PBR, live IBL, CORTAO ambient occlusion, and grounded floor reflections.*

| Original (`Ctrl+G` off) | Enhanced (`Ctrl+G` on) |
| :---: | :---: |
| ![Mitsubishi Lancer Evolution VI showroom with upgrades off](docs/media/compare-showroom-off.png) | ![Mitsubishi Lancer Evolution VI showroom with upgrades on](docs/media/compare-showroom-on.png) |

### In-Game — Sun Shafts, Shadows & Tone Mapping
*Volumetric sun shafts, cascaded track & car shadows, PBR materials, and GT7 tone mapping.*

| Original (`Ctrl+G` off) | Enhanced (`Ctrl+G` on) |
| :---: | :---: |
| ![Toyota Celica 1600GT in-game with upgrades off](docs/media/compare-race-off.png) | ![Toyota Celica 1600GT in-game with upgrades on](docs/media/compare-race-on.png) |

### Depth of Field
*Linear-HDR circular bokeh focused on your car, keeping nearby cars and track sharp while softly blurring the background.*

| Original (`depth_of_field = false`) | Depth of Field (`depth_of_field = true`) |
| :---: | :---: |
| ![Buffalo Hill with depth of field off](docs/media/compare-dof-off.png) | ![Buffalo Hill with depth of field on](docs/media/compare-dof-on.png) |

### Optional HD Texture Pack — PBR Surfaces & 4× UI
*Curated upgrade for the textures you see most: 2K PBR track, showroom, garage, and tire materials (albedo, tangent normal, roughness/metalness) plus 4× remastered menus, logos, badges, and HUD in hardware BC7/BC5. Extract `textures/` next to the executable and **Graphics → HD textures** unlocks automatically.*

![HD UI panels, logos, and license badges from the optional HD texture pack](docs/media/hd-textures-showcase.png)

### Feature Highlights

#### Photo Mode (`P` / `L3+R3`)
*Freeze any 3D race, replay, showroom, or garage scene with full 6-DoF Free Cam and Orbit Car controls, adjustable focal length and roll, optical thin-lens bokeh depth of field, 6 real-time color filter presets, exposure/contrast/saturation/temperature/vignette/film grain grading, composition grids, cinematic letterbox, and clean HUD-less lossless PNG export.*

![Photo Mode in Sega GT Online showing Orbit Car framing, Rule of Thirds grid, and real-time color grading controls](docs/media/photo-mode.png)

#### Hood Camera & High-Res Mirror
*Adds a chassis-mounted hood camera to the camera cycle, alongside cascaded shadows, sun shafts, and independent mirror scaling.*

![Chassis-mounted hood camera with shadows and volumetric sunlight](docs/media/hood-camera.png)

#### Motion Blur & Spinning Wheels
*Depth-aware camera/object motion blur plus curved radial blur on spinning wheel spokes while keeping tires, arches, calipers, and HUD sharp.*

![Toyota Celica 1600GT in motion with curved radial wheel motion blur](docs/media/radial-wheel-motion-blur.png)

#### Handpick Single Race Opponents
*Optional `Mods` toggle turning Quick Battle Single Race into a 6-car grid picker — choose every AI car, paint color, Light Tuned setup, or Career Garage build.*

![6-car grid picker in Quick Battle Single Race](docs/media/handpick-opponents.png)

#### Restored Online Upgrade Parts
*Enabled by default: unlocks all 7 discontinued Xbox Live upgrade parts across SEGA GT 2002 Official Races (with retroactive save unlocks) and replaces placeholder names with clear motorsport tiers.*

![Parts Shop showing restored online upgrades and cleaned-up tier names](docs/media/online-upgrade-parts.png)

#### 11 Cut Cars & Greek Localization
| **11 Cut Cars Restored**<br>Optional *Unreleased & Unfinished* maker unlocking 11 cut models left on the disc | **Greek Localization & 4× HD Fonts**<br>Full Greek translation alongside the 6 original European languages with 4× HD fonts |
| :---: | :---: |
| ![11 cut models in Car Maker Select](docs/media/unreleased-cars.png) | ![Greek localization in SEGA GT 2002 career menu](docs/media/language-greek.png) |

*(Interactive drag-slider comparisons on [panoskarabelas.com/ports/sega-gt-online](https://panoskarabelas.com/ports/sega-gt-online/).)*

---

## Videos

| [![Sega GT Online PC Port 4K 120FPS — PC RECOMPS](https://img.youtube.com/vi/8ikKN8Wbc_0/maxresdefault.jpg)](https://www.youtube.com/watch?v=8ikKN8Wbc_0) |
| :---: |
| **[Sega GT Online PC Port 4K 120FPS](https://www.youtube.com/watch?v=8ikKN8Wbc_0)** — [PC RECOMPS](https://www.youtube.com/@PCRECOMPS) |

---

## Features

### Graphics (All Optional — Toggle Live with `Ctrl+G`)
| Feature | Details |
| :--- | :--- |
| **PBR & lighting** | Clear-coat car paint, inferred PBR materials, per-pixel track lighting, dynamic headlights, and live IBL |
| **HD texture pack (optional)** | Curated 2K PBR surfaces (roads, grass, curbs, showroom, garage, tires) and 4× remastered UI/menus/badges in BC7/BC5 |
| **AO & GI** | CORTAO ambient occlusion with one diffuse indirect bounce (SSGI) |
| **Shadows & SSR** | Cascaded sun shadows, player-car shadow map, headlight shadows, contact shadows, and screen-space reflections |
| **Post-processing** | Volumetric sun shafts, 16-bit HDR + GT7 tone mapping, auto-exposure, bloom, radial wheel motion blur, optical bokeh DoF, and FidelityFX CAS |
| **Filtering** | 16× anisotropic filtering on 3D surfaces and smooth UI filtering |

### Display & Audio
| Feature | Details |
| :--- | :--- |
| **Graphics API & display** | Native Direct3D 12 (default) or Vulkan; Windowed, Borderless, or Fullscreen (`Alt+Enter`) |
| **Scale & upscaling** | Up to 12× internal scale (`7680×5760`), independent 1×–8× mirror scale, DLSS/DLAA, FSR, XeSS, and 2× Frame Generation (DX12) |
| **Aspect & frame rate** | 4:3, 16:9, or 21:9 with auto-anchored HUD; 30–1000 FPS cap (or uncapped) while physics stay at 60 Hz |
| **Fonts & audio** | 4× re-rasterized HD bitmap fonts, HRTF 3D spatial audio, and Xbox custom soundtrack (`MUSIC` / `ST.DB`) support |

### Controls
| Feature | Details |
| :--- | :--- |
| **Modern & classic layouts** | GT7-style triggers/shifting or classic Xbox controls |
| **PS5 DualSense** | Adaptive trigger resistance, grip-loss pulses, enhanced haptics, and PlayStation button prompts |
| **Steering wheels & rigs** | Built-in calibration (`Wheel > Calibrate controls`) for wheels, USB pedals, clutch, handbrake, paddles, H-shifters, and force feedback |

### Game, Online & Quality of Life
| Feature | Details |
| :--- | :--- |
| **Every mode** | Full SEGA GT 2002 career, Quick Battle (1–4P split-screen & Watch), Chronicle, Gathering, Time Attack, and Replay Studio |
| **Restored Xbox Live content** | All 9 Xbox Live prize cars and 7 online upgrade parts integrated into Career by default (both toggleable) |
| **Mods (optional, default off)** | Custom Car Paint & Finish Studio in the Garage (`K` / `X` / `Square`: live HSV color, 12 automotive swatches, 7 PBR finishes from Gloss & Pearlescent to Satin/Matte/Chrome, `$1,500` per respray, free factory restore), expanded Career grids (`8–16` cars on Official & circuit Event Races with spline-following starting grids), independent Career cash prize multiplier (`1.5×–3×`), extra race laps (`+1` to `+20`), Quick Battle 6-car opponent picker, 11 cut disc cars (*Unreleased & Unfinished* maker), unrestricted Parts Shop upgrades, and race cheats |
| **Career randomizer (live, seeded)** | All cars buyable in Car Shop, shuffled car prices with Day-1 starter protection, randomized Career prize cars (`Shuffle` or `Any car`), randomized Career AI rivals (`Class-matched` or `Any car`), random New Career starter car (`Starter tier <= $20k` or `Any car`), and custom New Career starting cash (`$13,000` to `$1,000,000`) driven by a shared seed |
| **Camera & FOV (live)** | Adjustable driving FOV (`40°–85°`), dynamic speed FOV (`+0°–15°`), chase camera distance (`-2.0 m` to `+3.0 m`), height (`-0.4 m` to `+1.2 m`), yaw stiffness (original loose to rigid), look-to-apex (`0°–15°`), hood camera, and 360° right-stick orbit |
| **Photo Mode (`P` / `L3+R3`)** | Freezes any 3D scene with Free Cam & Orbit Car, focal length (`18°–90°`), camera roll (`±45°`), optical thin-lens bokeh DoF (Auto Car / Manual / Off), 6 color presets (`Cinematic`, `Warm Sunset`, `Cool Drift`, `Classic Film`, `B&W Noir`, `Vintage 2002`), exposure/contrast/saturation/temperature/vignette/grain, composition grids, cinematic letterbox (`2.39:1` / `16:9`), and clean HUD-less lossless PNG capture |
| **Showroom & garage** | Showroom inspect/zoom/hide-UI, stock spec comparison, 360° parts preview, live Parts Shop torque-curve dyno & chassis stat card (comparing current vs. preview RPM curves, grip, braking, suspension stiffness/ride height, and GT/Works Spec trade-offs), and garage sorting & favourites |
| **QoL & multiplayer** | Live `km/h` ↔ `MPH` toggle, quick retry, AI difficulty, Skip Intro, rotating save backups, Sega GT 2002 save import, UDP System Link (up to 6 PCs, port `37680`), and 7 languages (6 original + Greek) |

---

## Original Xbox Bug Fixes

- **Same-frame photo-finish ties** — Original Xbox ranked finishers by integer 60 Hz ticks, awarding duplicate `1st` places when two cars crossed on the same frame. Finishes are now resolved by continuous track progress past the line.

---

## Download & Install

1. **Download** from **[GitHub Releases](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)**:
   - **Windows:** place `sega_gt_online_windows.exe` in any writable folder and run it.
   - **Linux:** place `sega_gt_online_linux` in any writable folder, `chmod +x sega_gt_online_linux`, and run it.
2. **Select your legally owned European Sega GT Online Xbox ISO** in the launcher and hit Play.
3. **Optional HD texture pack**: download **[sega_gt_online_hd_textures.zip (775 MB)](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)** and extract `textures/` next to the executable to unlock **Graphics → HD textures**.
4. **Auto-updates & crash reports**: the app checks GitHub Releases on launch (SHA-256 verified in-place updates) and saves crash dumps in `crashdumps/` with a quick link to **[GitHub Issues](https://github.com/PanosK92/sega_gt_online_recompilation/issues)**.

---

## Legal Notice

This repository does **not** contain Sega GT Online, any ISO/disc image, or any original game assets. It provides only the recompilation source code and standalone PC executables to run your own **legally owned European Xbox copy**. Not affiliated with SEGA or WOW Entertainment.
