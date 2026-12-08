# Third-Party Notices

This repository (`whacked-recomp`) includes or depends on the following third-party components, each retaining its own copyright and licence:

## 1. `xboxrecomp` (MIT License)

- **Location:** [`xboxrecomp/`](xboxrecomp/)
- **Licence:** MIT — see [`xboxrecomp/LICENSE`](xboxrecomp/LICENSE) and [`xboxrecomp/CONTRIBUTORS.md`](xboxrecomp/CONTRIBUTORS.md)

## 2. `xemu`-Derived MCPX APU & NV2A Components (LGPL-2.1-or-later)

Extracted from [xemu](https://github.com/xemu-project/xemu) and licensed under the **GNU Lesser General Public License, version 2.1 or later** ([`xboxrecomp/LICENSES/LGPL-2.1.txt`](xboxrecomp/LICENSES/LGPL-2.1.txt)). Copyrights belong to their respective authors (`espes`, `Jannik Vogel`, `Matt Borgerson`):

- `xboxrecomp/src/apu/apu.h`
- `xboxrecomp/src/apu/apu_core.c`
- `xboxrecomp/src/apu/apu_dsp.c`
- `xboxrecomp/src/apu/apu_vp.c`
- `xboxrecomp/src/apu/apu_regs.h`
- `xboxrecomp/src/apu/apu_state.h`
- `xboxrecomp/src/apu/apu_debug.h`
- `xboxrecomp/src/apu/fpconv.h`
- `xboxrecomp/src/apu/apu_shim.h`
- `xboxrecomp/src/nv2a/nv2a_regs.h`
- `xboxrecomp/src/nv2a/nv2a_core.c`
- `xboxrecomp/src/nv2a/nv2a_state.h`

See [`xboxrecomp/NOTICE`](xboxrecomp/NOTICE) for per-file copyright details and additional algorithm/reference attributions.

## 3. `capstone` (BSD 3-Clause License, external Python dependency)

- Used at build/regeneration time by `xboxrecomp/tools/` (`pip install -r requirements.txt`).
- Not vendored in this repository; installed separately under its BSD 3-Clause licence.
