# Sega GT Online — PC Recompilation

![Sega GT Online PC Recompilation — Mitsubishi Lancer Evolution VI Showroom](docs/media/compare-showroom-on.png)

A complete, standalone native **Windows & Linux** recompilation of **Sega GT Online** (Original Xbox).

> **[Download Latest Release (Windows & Linux x64)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)** · **[Optional HD Texture Pack (112 MB)](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)** · **[Report a Bug / Suggest a Feature](https://github.com/PanosK92/sega_gt_online_recompilation/issues)** · **[Project Page](https://panoskarabelas.com/ports/sega-gt-online/)**

---

## Platforms

[![Windows](https://img.shields.io/badge/Windows-x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)
[![Linux](https://img.shields.io/badge/Linux-x64-FCC624?style=for-the-badge&logo=linux&logoColor=black)](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)

- **Windows:** `sega_gt_online_windows.exe`
- **Linux:** `sega_gt_online_linux`

---

## How It Works

- **Original Xbox game logic** is statically translated ahead of time into C++ and compiled into a native Windows or Linux executable — preserving exact physics, AI, rules, menus, and career progression at negligible CPU cost.
- **Native PC subsystems** replace Xbox hardware on **SDL3**: Direct3D 12 & Vulkan rendering, modern PBR lighting & post-processing, HRTF 3D audio, DualSense & steering wheel input, local saves, and System Link multiplayer.
- **Single standalone executable**: the launcher, compiled shaders, patched SDL3, and platform runtime libraries are all bundled inside `sega_gt_online_windows.exe` (~150 MB) or `sega_gt_online_linux` (~50 MB).

---

## Before & After (`Ctrl+G`)

Press **`Ctrl+G`** anytime in-game to toggle all visual enhancements on or off live.

### Car Showroom — True Paint Color, Clear-Coat PBR & IBL
*Look at the selected violet-blue swatch on the left: the original fixed-function renderer washes the Lancer Evolution VI into flat slate-teal, while the enhanced PBR renderer restores its **true intended metallic paint color** — with clear-coat reflections, live IBL, CORTAO ambient occlusion with indirect bounce, and grounded floor reflections.*

| Original (`Ctrl+G` off) | Enhanced (`Ctrl+G` on) |
| :---: | :---: |
| ![Mitsubishi Lancer Evolution VI showroom with upgrades off](docs/media/compare-showroom-off.png) | ![Mitsubishi Lancer Evolution VI showroom with upgrades on](docs/media/compare-showroom-on.png) |

### Starting Grid — Volumetric Sun Shafts, Cascaded Shadows & GT7 Tone Mapping
*Filtered volumetric sunset shafts, full-track cascaded sun shadows, PBR car paint & chrome reflections, and Gran Turismo 7 highlight roll-off.*

| Original (`Ctrl+G` off) | Enhanced (`Ctrl+G` on) |
| :---: | :---: |
| ![Toyota Celica 1600GT starting grid with upgrades off](docs/media/compare-race-off.png) | ![Toyota Celica 1600GT starting grid with upgrades on](docs/media/compare-race-on.png) |

### Depth of Field — Optical Circular Bokeh
*5-pass linear-HDR thin-lens circular bokeh depth of field focused on your car across the whole game — with a generous focal range keeping your car, surrounding track, and nearby traffic tack-sharp while smoothly defocusing foreground edges and distant scenery with zero silhouette halos.*

| Original (`depth_of_field = false`) | Optical Bokeh DoF (`depth_of_field = true`) |
| :---: | :---: |
| ![Buffalo Hill with depth of field off](docs/media/compare-dof-off.png) | ![Buffalo Hill with optical bokeh depth of field on](docs/media/compare-dof-on.png) |

### Feature Highlights

#### New Chassis-Mounted Hood Camera & Scaled Rear-View Mirror
*Adds a brand-new hood camera to the camera cycle, showing cascaded overpass & foliage shadows, volumetric sunlight, and independent high-res mirror scaling.*

![New chassis-mounted hood camera with cascaded shadows and volumetric sunlight](docs/media/hood-camera.png)

#### Motion Blur — Even Radial for Spinning Wheels
*Depth-aware camera and object motion blur with true curved radial sampling around each spinning wheel's 3D hub — streaking spokes circularly while keeping tires, wheel arches, brake calipers, and the HUD sharp.*

![Toyota Celica 1600GT in motion showing depth-aware motion blur with curved radial wheel blur on both spinning wheels](docs/media/radial-wheel-motion-blur.png)

#### Handpick Single Race Opponents
*Optional Gameplay toggle (off by default) that turns Quick Battle Single Race into a 6-car grid picker — choose every AI opponent's car, paint color, Light Tuned setup, or Career Garage build with full tuning & cosmetics while driving Car 1 with AT/MT.*

![Handpicking 6 cars for Quick Battle Single Race in the 6-car grid picker](docs/media/handpick-opponents.png)

#### Online Upgrade Parts & Rebalanced Career Progression
*Enabled by default in Gameplay: integrates all 7 discontinued Xbox Live upgrade parts into SEGA GT 2002 Official Races in strict strength order alongside the 12 classic Career unlocks (with retroactive unlocks for existing saves), replaces placeholder `Custom1`/`Custom2` and Engrish tier names with clear motorsport labels (`GT Spec`, `Works Spec`, `Circuit Spec`, `Stage 1–4`, `Close-Ratio`/`Long-Ratio`), and rewrites Parts Shop descriptions.*

![Parts Shop showing newly renamed and unlocked upgrades alongside classic tiers](docs/media/online-upgrade-parts.png)

#### 11 Unreleased Cut Cars & Full Greek Localization
| **11 Unreleased Cars Restored**<br>Optional *Unreleased & Unfinished* shop maker unlocking 11 cut original models left on the disc | **Full Greek Localization & 4× HD Fonts**<br>Complete Greek translation added alongside the 6 original European languages, rendered with crisp 4× re-rasterized fonts |
| :---: | :---: |
| ![Unreleased & Unfinished 11 cut models in Car Maker Select](docs/media/unreleased-cars.png) | ![Greek localization in SEGA GT 2002 career menu](docs/media/language-greek.png) |

*(Interactive drag-slider comparisons are available on [panoskarabelas.com/ports/sega-gt-online](https://panoskarabelas.com/ports/sega-gt-online/).)*

---

## Features

### Graphics (All Optional — Toggle Live with `Ctrl+G`)
| Feature | Details |
| :--- | :--- |
| **PBR & car paint** | Inferred roughness/metalness, clear-coated car paint, per-pixel course lighting, and dynamic headlights |
| **HD texture pack (optional)** | Curated bang-for-buck pack targeting the textures you see most — 2K PBR track/showroom/tire surfaces (albedo, tangent normal, Toksvig ORM) and 4× remastered title screen, menus, badges & HUD — compressed in hardware BC7/BC5 and auto-detected by the launcher when `textures/` is placed next to the executable |
| **Image-based lighting (IBL)** | Live sky & environment cube-map lighting and real-time car reflection updates |
| **SSAO & indirect bounce** | CORTAO screen-space ambient occlusion with one diffuse indirect light bounce (SSGI) |
| **Shadows** | Cascaded sun shadow maps, dedicated player-car shadow map, headlight shadows, and screen-space contact shadows |
| **Reflections (SSR)** | Live car environment reflections plus screen-space reflections of track scenery and nearby cars |
| **Volumetric sun shafts** | Filtered, shadowed volumetric sunlight shafts during races |
| **HDR & GT7 tone mapping** | 16-bit linear HDR rendering & Windows HDR display output, Gran Turismo 7 highlight roll-off curve, and percentile auto-exposure |
| **Bloom & motion blur** | Multiscale glow on headlights/highlights plus depth-aware camera/car motion blur and curved radial wheel motion blur around each spinning wheel's 3D hub (keeping tires, fenders, calipers, and HUD sharp) |
| **Depth of field** | 5-pass linear-HDR optical circular bokeh DoF across the whole game, automatically focused on your car with a wide focal range, halo-free car silhouettes, and a live graphics toggle |
| **Sharpening & filtering** | AMD FidelityFX CAS sharpening, 16× anisotropic filtering on 3D surfaces, and smooth UI filtering |

### Display & Audio
| Feature | Details |
| :--- | :--- |
| **Graphics API** | Native Direct3D 12 (default) or Vulkan |
| **Display mode** | Windowed, Borderless Windowed, or Fullscreen (live switch + `Alt+Enter` toggle) |
| **Resolution & mirror scale** | Up to 12× internal render scale (`7680×5760`) plus independent 1×–8× rear-view mirror scale |
| **Upscalers** | NVIDIA DLSS / DLAA, AMD FSR, and Intel XeSS on Direct3D 12 (Quality–Ultra Performance / Native) |
| **Frame generation** | Vendor-agnostic 2× FPS doubling on Direct3D 12 (NVIDIA, AMD, and Intel GPUs) with HUD-less separation |
| **Aspect ratio** | 4:3 original, 16:9 widescreen, and 21:9 ultrawide with automatic HUD and menu anchoring |
| **Frame rate & V-Sync** | 30–1000 FPS cap (or `0` = uncapped) with live V-Sync; game physics stay locked at 60 Hz |
| **HD fonts** | 4× traced and re-rasterized bitmap UI fonts for crisp high-DPI text |
| **Spatial 3D audio** | Native SDL3 mixer with HRTF 3D spatialization and Xbox custom soundtrack (`MUSIC` / `ST.DB`) support |

### Controls
| Feature | Details |
| :--- | :--- |
| **Modern controls** | Gran Turismo 7-style gamepad layout (`RT` gas, `LT` brake/auto-reverse, quick camera & shifting) or classic Xbox layout |
| **PS5 DualSense** | Adaptive trigger throttle/brake resistance, grip-loss trigger pulses, enhanced haptics, and PlayStation glass button icons |
| **Steering wheels & sim rigs** | Built-in calibration (`Wheel > Calibrate controls`) for wheels, separate USB pedals, clutch, analog handbrake, paddles, and H-pattern shifters across mixed USB devices |
| **Force feedback & tuning** | Wheel FFB driven by Xbox motor commands, adjustable gain, deadzone, linearity, and full wheel menu navigation |

### Complete Game, Online & Quality of Life
| Feature | Details |
| :--- | :--- |
| **Every game mode** | Full SEGA GT 2002 career (38 Official Events, 5 licenses, 29 makers, 148 showroom cars, My Garage, ending), Quick Battle (1–4P split-screen & Watch), Chronicle (66 stages), Gathering (30 challenges), Time Attack with ghosts, and Replay Studio |
| **9 Xbox Live prize cars** | Originally locked behind discontinued Xbox Live competitions (Mustang GT Coupe Concept, Corvette C1, '69 Camaro Z28, Silvia Spec.R S15, Lancer Evo VIII GSR, Alfa Romeo 156 GTA, Mercedes-Benz SSK, Jaguar XKR, and Firebird Trans Am Ram Air) — now purchasable inside their original retail manufacturers by default (live toggle in the launcher) |
| **Online upgrade parts** | Enabled by default (live toggle): rebalances all 7 discontinued Xbox Live parts (`Works Spec` Suspension, Brakes, Tires, Turbine & Tuned ROM, `Hard` Stabilizer, and `Racing` Flywheel) alongside the 12 classic Career unlocks across First & Second Season Official Races with retroactive unlocks for existing saves, clearer motorsport tier names (`GT Spec`, `Works Spec`, `Circuit Spec`, `Stage 1–4`, `Close-Ratio`/`Long-Ratio`), and rewritten part descriptions |
| **11 unreleased cars** | Optional toggle unlocking 11 cut cars in the shop (`U` / `X` / `Square` from the manufacturer list → *Unreleased & unfinished*) |
| **Handpick opponents** | Optional Gameplay toggle (off by default) turning Quick Battle Single Race into a 6-car grid picker — pick every AI opponent's model, paint color, Light Tuned setup, or Career Garage build with full tuning & cosmetics while driving Car 1 with AT/MT |
| **Cameras** | Chassis-mounted hood camera added to the camera cycle plus smooth 360° right-stick exterior orbit |
| **Showroom & garage** | Car showroom turntable, pause/rotate/zoom/hide-UI inspect controls, stock spec comparison, two-sided 360° Used Parts Shop goods previews, garage sorting & favourites, and idle UI auto-hide |
| **Race & career QoL** | Live `km/h` ↔ `MPH` speedometer toggle (using the disc's original `mph` HUD sprite), quick race retry from results, adjustable AI difficulty (`Auto` or `1–5`), Skip Intro, 3-slot rotating save backups, Sega GT 2002 save import, and optional developer race cheats (`F9`/`F10`) |
| **System Link multiplayer** | UDP multiplayer (port `37680`) for up to 6 PCs via LAN, direct IPv4 peers, or an optional room directory server |
| **Languages** | All 6 original European languages plus Greek localization |

---

## Original Xbox Bug Fixes

Alongside visual and quality-of-life improvements, this recompilation patches bugs present in the original retail Xbox release while preserving authentic physics and game rules:

- **Same-frame photo-finish ties** — On the original Xbox, race standings ranked finished cars solely by integer 60 Hz frame ticks, so two cars crossing the finish line on the same 1/60 s frame were both awarded `1st` place (and the next car `3rd`). Same-frame finishes are now resolved by each car's exact continuous track progress past the finish line, giving every finisher a distinct, accurate position.

---

## Download, Self-Updating & Crash Reporting

1. **Download once** from **[GitHub Releases](https://github.com/PanosK92/sega_gt_online_recompilation/releases/latest)**:
   - **Windows:** place `sega_gt_online_windows.exe` in any writable folder and run it.
   - **Linux:** place `sega_gt_online_linux` in any writable folder, run `chmod +x sega_gt_online_linux`, and launch `./sega_gt_online_linux`.
2. **Select your own legally owned European Sega GT Online Xbox ISO** in the launcher and hit Play.
3. **Optional HD texture pack**: download **[sega_gt_online_hd_textures.zip (112 MB)](https://www.dropbox.com/scl/fi/ftibrjxyeoxjjx9vdenf7/sega_gt_online_hd_textures.zip?rlkey=lp341sw8mdpdwcmwkfj6cd6i8&dl=1)** and extract its `textures/` folder next to the executable. The launcher automatically detects the pack and unlocks **Graphics → HD textures** (otherwise the option stays greyed out).
4. **Automatic updates**: on every launch, the app checks GitHub Releases — if a new version is out, click **Update Now** to download, SHA-256 verify, update the binary in place, and relaunch.
5. **Built-in crash reporter**: if the game ever crashes, it saves a crash report in `crashdumps/` and opens a dialog to inspect the crash folder and report it on GitHub. Attach those files when opening an issue.
6. **Bugs & feature requests**: open an issue anytime on **[GitHub Issues](https://github.com/PanosK92/sega_gt_online_recompilation/issues)**.

---

## Legal Notice

This repository does **not** contain Sega GT Online, any ISO/disc image, or any original game files, artwork, models, or audio. It provides only the recompilation source code and standalone Windows/Linux executables — an unofficial, non-commercial tool to run your own **legally owned European Xbox copy** on PC. Not affiliated with or endorsed by SEGA or WOW Entertainment; all original trademarks and assets belong to their respective owners.
