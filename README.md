# TWFC-VR

A full 6-DoF PC VR + Multiplayer mod for **Transformers: War for Cybertron** (2010), featuring synchronized stereo eye rendering, forearms-only VRIK body & wall climbing, a left-wrist item/grenade dock, physical melee, holographic weapon selection for both robot and vehicle/jet forms, a 360° Cybertron VR menu room, and online multiplayer across all 10 WFC modes.

[Русская версия (Russian)](README.ru.md) · [Modding SDK Guide (RU)](SDK.md)

> [!WARNING]
> **Multiplayer has NOT been tested yet.**
> Online Multiplayer, Co-op, and Escalation (`ONLINE` tab, Steam Spacewar P2P, LAN / Direct IP, and Remote VR IK) are included as an experimental feature and have **not** been tested in live multiplayer sessions. Please report any bugs on the [Issues](https://github.com/liper76/TWFC-VR/issues) page.

## Status

Singleplayer Campaign, Wall Climbing, Vehicles & Jets, Weapons, Left-Wrist Dock, and VR Menus have been tested across Meta Quest 3 headset sessions and off-screen OpenXR (`MockXR`) test runs. **Multiplayer has not been tested.**

---

## Installation (Three Installers)

Download the latest installers from [Releases](https://github.com/liper76/TWFC-VR/releases/latest). None of the installers touch your original `Binaries\TWFC.exe` or vanilla game files — the VR edition installs into `BinariesVR\` and the flatscreen Multiplayer Companion installs into `BinariesMP\`, so your vanilla game continues to launch normally.

### 1. VR Edition (Standard / Retail Build) — `TWFC-VR-Setup.exe`
- Installs into `BinariesVR\` next to `Binaries\` (designed for the patched 2016 `TWFC.exe`).
- Applies the **Large Address Aware (4 GB)** flag to `BinariesVR\TWFC.exe` (keeping the original unflagged binary as `TWFC.exe.noLAA`).
- Creates `Launch VR.bat` / `Запуск VR.bat`, guides, `VR controls.png` / `VR управление.png`, and a Desktop shortcut.

### 2. VR Edition (Steam Build) — `TWFC-VR-Setup-Steam.exe`
- Installs into `BinariesVR\` next to `Binaries\` and writes `BinariesVR\steam_appid.txt` automatically (keep Steam running and logged in when launching VR).
- Enables automatic **2 GB virtual-address-space optimizations** for Steam DRM builds (`DisablePhysXHardware=1` CPU PhysX, 180 MB adaptive texture pool with pressure tightening, and 1600–1800 render caps).

### 3. Multiplayer Companion (for Non-VR PC Players) — `TWFC-VR-Multiplayer-Setup.exe`
- Installs into an isolated `BinariesMP\` folder next to `Binaries\` (leaves both `Binaries\` and `BinariesVR\` untouched; works with Retail and Steam builds).
- **No VR headset or OpenXR required.** Runs natively at your monitor resolution with normal mouse, keyboard, and Alt+Tab behavior (`Enabled=0`, `AlwaysFocused=0`, launched with `-flat`).
- Enables flatscreen PC friends to:
  - Join VR servers via the native in-game **Multiplayer -> Find Game** menu (Steam, LAN, or Direct IP) or host any of the 10 WFC modes (**Host Game** / **Create**) over Steam Spacewar (`AppID 480`).
  - Switch the mod interface language (`English` / `Russian`) directly in **Settings -> Audio -> Mod Language**.
  - See VR players' live head, arm, hand, finger, and weapon movements in third person (**Remote VR IK**).
- Writes `Launch Multiplayer.bat` / `Запуск Мультиплеера.bat`, guides (`Multiplayer - instructions.txt` / `Мультиплеер — инструкция.txt`), and a Desktop shortcut (`Transformers WFC Multiplayer`).

> **Notes:**
> - **Auto OpenXR Detection (VR Edition):** As a 32-bit game, TWFC needs a 32-bit OpenXR runtime (`SteamVR`, `Virtual Desktop`, `Meta Quest Link`, etc.). The mod locates your active runtime automatically — no manual `WOW6432Node` registry edits needed — and automatically retries without broken 32-bit implicit API layers for the game process only if error `-32` occurs. Do **not** launch the game as Administrator.
> - **Steam Spacewar Multiplayer:** All three installers bundle `steam_bridge\twfcvr_steam_bridge.exe` for Steam Spacewar (`AppID 480`) P2P matchmaking out of the box (experimental — not yet tested).

---

## Features

- **Stereo Rendering & VR UI**
  - `StereoPerFrame` + `SingleThreadRender` per-eye frame lock, separate `RightViewState` motion-clean eye buffers, `MotionBlur=0`, and `DisableDof=1`.
  - **360° Cybertron VR Menu Room** (`wfc_cybertron.jpg` cubemap dome) with a curved virtual menu screen, right-hand laser clicking (`RT`), right-stick list scrolling, and a docked `VR SETTINGS | SERVERS` bar above menus.
  - **5-Tab VR Settings Menu** (`MAIN`, `BODY & HANDS`, `COMBAT & HUD`, `CONTROLS`, `ONLINE`) editable live inside the headset.
  - Split HUD layers (head-tracked panel, 3D `MarkersInEyes`, weapon-aligned `ReticleStyle` crosshair, scaled `SubtitleLayer`, peripheral `DamageVignette`, synthesized `UISound` cues, and RU/EN VR button prompts with gesture icons).
- **6-DoF Body IK, Locomotion & Climbing**
  - Forearms-only 1P view (elbows to hands; upper arms/shoulders hidden for clear sightlines and zero walking arm bob), planted-foot VRIK legs (`ShowBody`), `ArmFit` + one-click **T-Pose auto-calibration**, and finger tracking on free hands (`FingerPoses`).
  - IRL + right-stick smooth crouch (`StickCrouch`), tightened single-player wall approach hitbox (`TightWallApproach`), and Bonelab progressive sprint (`BonelabSprint` via double-flick, hold, or arm swing).
  - **Physical Wall Climbing (`PhysClimb`):** Works in both Singleplayer and Multiplayer — grab walls/ledges with either free grip, pull yourself up with automatic leg-tuck clearance, or swing and release to fling yourself off walls with hand momentum.
- **Weapons & Physical Interactions**
  - Rigid weapon anchoring immune to gun recoil/ADS animation jitter, physical VR recoil (`RecoilScale`) paired with weapon/hit/XInput haptics, 2-handed virtual gunstock (`Gunstock`), and `PhysicalAim` (raise two-handed weapon to eye level to auto-zoom).
  - **Holo Weapon Wheel (`B` hold `0.35s`):** Curved fan-arc weapon selector (`HoloWeaponSelect`) with native WFC weapon silhouettes in both Robot and Vehicle/Jet forms.
  - **Left-Wrist Item & Grenade Dock (`WristMenu`):** Aligned cleanly to the left wrist with grenades & pickups; approaching with the right hand auto-holsters your gun so you can grab a grenade, arm it with trigger, and throw cleanly along a body-local arc.
  - **Physical Melee:** Swing to hit enemies and smash crates using **either** an empty hand or a weapon-holding hand with native engine damage.
  - **Gravity Pull & Props:** Point a free hand at health/ammo/weapon pickups and squeeze grip (`Pull`) to pull them smoothly into your hand, grab/throw PhysX props, and operate two-handed mounted turrets.
- **Vehicles & Flyers**
  - First-person cockpit camera (per vehicle/character profiles) with smooth 3P orbit transform camera transition, chest-spread transform gesture (`TransformGesture`), and boost steering assist.
  - **Flying Jets:** Dedicated Jet Weapon Wheel (`B` hold switches cleanly between Jet Machine Gun and Homing Rockets with native icons) and **Right Stick Up/Down altitude control** (Ascend / Descend).
- **Multiplayer & Escalation (`ONLINE` Tab) *(experimental — not tested)***
  - Play all 10 WFC modes (Co-op Campaign, Competitive Co-op, Escalation, Team Deathmatch, Deathmatch, Conquest, Code of Power, Countdown to Extinction, Power Struggle) via runtime `IpDrv.TcpNetDriver` + bundled `twfcvr_steam_bridge.exe` (Steam Spacewar `AppID 480`), LAN broadcast, or Direct IP, with **Remote VR IK** compatible with flatscreen players.

---

## Controls & Bindings

![Transformers: War for Cybertron VR Controls](_vrmod/docs/controls_en.png)

### Primary Controller Mapping

| Control | Standard Gameplay | Vehicles / Jets / Special | Menus / UI |
|---|---|---|---|
| **Left Stick** | Move (head or hand dir) · Double-flick / hold: Sprint | Drive / steer | Navigate UI |
| **Left Stick Click (`L3`)** | Transform (Robot ↔ Vehicle) | Transform back to Robot | — |
| **Right Stick** | Turn · Up/Down: Smooth Crouch (`StickCrouch=1`) | Jets: Up/Down = Ascend/Descend · Ground vehicles: Up/Down = swap weapon | Scroll lists |
| **Right Stick Click (`R3`)** | Second Ability (`LB`, held while pressed) | Vehicle second action (`LB`) | — |
| **Right Trigger (`RT`)** | Fire weapon (aims along right controller) | Fire vehicle weapons · Arm held grenade | Laser Click UI |
| **Left Trigger (`LT`)** | Fine Aim (`ADS`) / Weapon Alt-Fire | Vehicles: Boost · Arm grenade in left hand | — |
| **`A`** | Jump / Hover | Jet Ascend | Confirm (`A`) |
| **`B` (Tap)** | Main Ability (`RB`) | Vehicles: Special maneuver (`RB`) | Back (`B`) |
| **`B` (Hold `0.35s`)** | Open Holo Weapon Wheel (right hand) | Vehicles & Jets: Vehicle Weapon Wheel | — |
| **`X`** | Reload / Use / Pick up weapon | Dismount turret | UI action (`X`) |
| **`Y`** | Throw grenade (game `B`) | Jet Descend · Hold `0.6s` in cutscenes: Skip video | Swap / Alt (`Y`) |
| **Left Grip** | Foregrip (2-hand hold) · Wall Climb & fling · Gravity Pull · Grab/throw props · Use (`X`) | Turret left handle | `LB` (menu tabs) |
| **Right Grip** | Grab grenade/item from Left-Wrist Dock · Wall Climb · Empty hand: Pull, grab/throw props, Use (`X`) | Turret right handle | `RB` (menu tabs) |
| **`Menu`** | Tap: Pause · Hold `1.5s`: VR Settings | Pause / Resume | Tap: Close VR Settings · Hold `0.6s`: Back |

### Shortcuts & Physical Gestures

| Combo / Gesture | Action |
|---|---|
| **`Menu + A`** *(or hold `Menu` `1.5s`, hold `L3 + R3` `0.8s`, or `F2`)* | Open / close in-headset **VR Settings & Online Multiplayer** menu (`Esc` also closes) |
| **Physical Melee Swing** | Swing empty hand **or** weapon hand briskly to strike enemies and smash crates |
| **Left-Wrist Item & Grenade Dock** | Approach left wrist with right hand (auto-holsters gun), grab grenade/item with Right Grip, squeeze trigger to arm, and throw |
| **Physical ADS (`PhysicalAim`)** | Hold a two-handed weapon with Left Grip on foregrip and raise to eye level to auto-zoom |
| **Chest-Spread Gesture (`TransformGesture`)** | Squeeze both grips near chest and spread hands outward to transform |
| **Wall Climbing & Fling (`PhysClimb`)** | Grip walls/ledges (works in SP & MP), pull up (legs tuck automatically), or swing & release to launch off |
| **Gravity Pull (`Pull`)** | Point a free hand at ammo/health/weapons and squeeze grip to pull them to your hand |
| **Hold `A` / `B` / `X` / `Y` (`0.6s`)** | Skip intro / story Bink videos |

---

## Settings & Logs

- All runtime options can be edited live inside the headset via **`Menu + A`** (or the docked **`VR SETTINGS`** button) or manually in `BinariesVR\twfcvr.ini` (or `BinariesMP\twfcvr.ini` for non-VR multiplayer; changes apply within ~1 second while running, except `RenderWidth` / `RenderHeight`).
- Launch flags supported on `TWFC.exe`: `-flat` or `-novr` (or `TWFCVR_FLAT=1`) forces flatscreen companion mode cleanly.
- If a build fails to launch, crashes, or falls back to desktop, inspect or attach `BinariesVR\twfcvr.log` (`BinariesVR\twfcvr_headset.log` for the previous headset session, or `BinariesMP\twfcvr.log` for flatscreen multiplayer).

## Repository Layout

| Path | Description |
|---|---|
| `_vrmod\src\` | Mod C++ sources (`xinput1_3.dll` + `twfcvr_steam_bridge.exe`, MSVC x86) |
| `_vrmod\build.bat` | Compiles DLL & Steam bridge and deploys to `BinariesVR\` |
| `_vrmod\installer\` | Builds `TWFC-VR-Setup.exe`, `TWFC-VR-Setup-Steam.exe`, and `TWFC-VR-Multiplayer-Setup.exe` into `_vrmod\dist\` |
| `_vrmod\docs\` | Controller render, `wfc_cybertron.jpg` dome, and `controls_en.png` / `controls_ru.png` |
| `_vrmod\tools\` | MockXR test scripts, off-screen runner, diagnostic utilities |
| `BinariesVR\dgVoodoo.conf` | Pre-tuned dgVoodoo configuration used by VR mode |
| `SDK.md` | Full Multiplayer Modding SDK guide (custom maps, modes, characters, RU) |
| `TWFC_SDK\` | Blender 3.x/4.x addon (`io_twfc_sdk.py`), zero-dep CLI (`twfc_sdk.py`), and starter templates |

## Building from Source

1. Requires Visual Studio 2022 Build Tools (x86 MSVC), Windows SDK, and `.NET Framework 4` (`csc.exe`, ships with Windows), plus OpenXR SDK & MinHook headers (`TOOLS` env var in `_vrmod\build.bat`).
2. Build binaries:
   ```bat
   _vrmod\build.bat
   ```
3. Build all three installers (`TWFC-VR-Setup.exe`, `TWFC-VR-Setup-Steam.exe`, `TWFC-VR-Multiplayer-Setup.exe` in `_vrmod\dist\`):
   ```bat
   _vrmod\installer\build_installer.bat
   ```

## Credits

- **dgVoodoo 2** by Dege
- **MinHook** by Tsuda Kageyu
- **OpenXR SDK** by The Khronos Group
- *Transformers: War for Cybertron* is © Hasbro / Activision; this repository contains **zero game assets or copyrighted binaries**.
