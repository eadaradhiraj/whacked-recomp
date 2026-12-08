#!/usr/bin/env bash
set -euo pipefail

# Re-generate C sources in whacked_recomp/src/recomp/gen from the analyzed
# Whacked Default.xbe disassembly using xboxrecomp's static recompiler.

TOOLS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RECOMP_DIR="$(cd "$TOOLS_DIR/.." && pwd)"
ROOT_DIR="$(cd "$RECOMP_DIR/.." && pwd)"
XBOXRECOMP_DIR="${XBOXRECOMP_DIR:-$ROOT_DIR/xboxrecomp}"
PYTHON_BIN="${PYTHON_BIN:-$ROOT_DIR/.venv/bin/python}"

if [[ ! -x "$PYTHON_BIN" ]]; then
    echo "Error: Python virtualenv interpreter not found at $PYTHON_BIN" >&2
    exit 1
fi

cd "$XBOXRECOMP_DIR"

"$PYTHON_BIN" -m tools.recomp \
    --all \
    --split 250 \
    --gen-dir "$RECOMP_DIR/src/recomp/gen" \
    --exclude-manual "$RECOMP_DIR/src/recomp_manual.c" \
    --manual-functions "$RECOMP_DIR/manual_functions.json" \
    "$@"

# Replace the NV2A VBlank busy-spin at loc_00242A10 with a blocking wait
# so the game does not burn a full CPU core polling PCRTC_INTR.
"$PYTHON_BIN" - "$RECOMP_DIR/src/recomp/gen" << 'PY'
import glob, os, re, sys
gen_dir = sys.argv[1]
pat = re.compile(r"(loc_00242A10:\s*;\s*\n)(.*?)(\n\s*loc_00242A1E:\s*;)", re.S)
rep = (
    r"\1    {\n"
    r"        extern void xbox_Nv2aWaitVblankClear(volatile uint32_t *pcrtc_intr, uint32_t ack_val,\n"
    r"                                             volatile uint32_t *pmc_intr, uint32_t mask);\n"
    r"        xbox_Nv2aWaitVblankClear(&MEM32(edi + 0x600100), ecx, &MEM32(edi + 0x100), eax);\n"
    r"    }\n"
    r"    _fa = 0u;\n"
    r"    _fas = 0; /* wait complete: bit cleared */\n"
    r"\3"
)
for path in sorted(glob.glob(os.path.join(gen_dir, "recomp_*.c"))):
    txt = open(path, "r", encoding="utf-8", errors="replace").read()
    if "loc_00242A10:" in txt and "xbox_Nv2aWaitVblankClear" not in txt:
        new_txt, n = pat.subn(rep, txt, count=1)
        if n:
            open(path, "w", encoding="utf-8").write(new_txt)
            print(f"Applied VBlank wait patch to {os.path.basename(path)}")
PY
