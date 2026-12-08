# whacked-recomp

A static recompilation PC port of ***Whacked!*** (2002, Original Xbox), built on [`xboxrecomp`](xboxrecomp/).

> **Legal / Copyright Notice**
>
> This repository **does not** contain any copyrighted game assets, Xbox binaries (`*.xbe`, `*.iso`), or recompiled game code (`whacked_recomp/src/recomp/gen/`). You must supply your own legally dumped copy of *Whacked!* for the Original Xbox to regenerate and play the game.

## Features

- **Hardware D3D11 NV2A Renderer:** Native D3D11 backend with indexed GPU drawing, hardware culling, and AVX2/FMA vertex shader JIT.
- **XAudio2 Audio:** Native 48 kHz stereo audio via XAudio2 (`RECOMP_AC97_READY=1`).
- **PC Keyboard & Mouse Support:** Native raw-input + `WM_MOUSEMOVE` fallback (`RECOMP_MKB=1`) with cursor lock/unlock, plus XInput controller support.
- **Linux / Wine & Windows Compatible:** Includes `play_whacked.sh` for running `whacked.exe` under Wine on Linux.

## Directory Layout

- `whacked_recomp/` — Game-specific CMake project, manual overrides (`src/main.c`, `src/recomp_manual.c`, `src/whacked_d3d.c`), and `tools/regen.sh`.
- `xboxrecomp/` — Static recompilation runtime & toolkit (with D3D11, AVX2/FMA VSH JIT, VBlank wait, and PC mouse+keyboard input).
- `scripts/` — Ghidra / XBE analysis helper scripts.
- `play_whacked.sh` — Wine launcher with recommended environment flags.

## Setup & Build

### 1. Supply Your Own Game Files

Place the extracted contents of your legally-owned *Whacked!* Xbox disc into `game/` at the repository root (so `game/Default.xbe` and the game asset directories exist).

### 2. Regenerate Recompiled C Sources

Install the Python dependencies (`requirements.txt`, one-time) and run `regen.sh` (on a fresh clone it automatically runs `tools.disasm` -> `tools.func_id` -> `tools.abi_analysis` -> `tools.recomp` on `game/Default.xbe`):

```bash
python3 -m venv .venv
.venv/bin/pip install -r requirements.txt
./whacked_recomp/tools/regen.sh
```

`regen.sh` also applies the NV2A VBlank blocking-wait patch (`xbox_Nv2aWaitVblankClear` at `loc_00242A10`) so the game does not busy-spin a CPU core waiting on VBlank.

### 3. Build (`llvm-mingw` / Windows)

```bash
cmake -S whacked_recomp -B whacked_recomp/build \
  -DCMAKE_TOOLCHAIN_FILE=xboxrecomp/cmake/mingw-w64-x86_64.cmake \
  -DCMAKE_BUILD_TYPE=Release
cmake --build whacked_recomp/build --target whacked -j8
```

### 4. Run

On Linux with Wine:

```bash
./play_whacked.sh
```

## Controls (PC Keyboard & Mouse)

| PC Input | Xbox Action |
| :--- | :--- |
| **Click window** or **`F9`** | Capture / unlock mouse cursor |
| **`W` / `A` / `S` / `D`** | Move (Left Stick) |
| **Mouse Move** (captured) | Camera (`DPAD_LEFT/RIGHT` + Right Stick) |
| **Left Click (`LMB`)** / **`R`** | Use Weapon / Primary Attack (`X`) |
| **Right Click (`RMB`)** / **`Backspace`** | Spin / Secondary Attack / Back (`B`) |
| **`Q`** / **`E`** | Sidestep Left / Right (`LT` / `RT`) |
| **`Space`** | Jump / Select (`A`) |
| **Mouse Wheel** / **`MMB`** / **`C`** | Special / Action (`Y`) |
| **`Z`** / **Mouse4 (`X1`)** | `White` |
| **`F`** / **Mouse5 (`X2`)** | `Black` |
| **`Enter`** | `Start` (Pause / Confirm) |
| **`Esc`** | `Start` (Pause Menu) when captured; `B` (Back) when unlocked (also unlocks cursor) |
| **`Tab`** | `Back` |
| **`Arrow Keys`** | `D-Pad` |
| **`F11`** / **`Alt+Enter`** | Toggle Borderless Fullscreen |
| **`Alt+F4`** | Exit game |

## Legal

*Whacked!* is © Microsoft / Presto Studios. This project is not affiliated with or endorsed by them. It contains no game assets, no Xbox BIOS or keys, and no recompiled game code; use it only with a copy of the game you own. Third-party components and their licences are listed in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) (and [`xboxrecomp/NOTICE`](xboxrecomp/NOTICE)).
