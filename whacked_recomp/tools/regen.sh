#!/usr/bin/env bash
set -euo pipefail

# Re-generate C sources in whacked_recomp/src/recomp/gen from the
# Whacked! Default.xbe using xboxrecomp's static recompilation pipeline.

TOOLS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RECOMP_DIR="$(cd "$TOOLS_DIR/.." && pwd)"
ROOT_DIR="$(cd "$RECOMP_DIR/.." && pwd)"
XBOXRECOMP_DIR="${XBOXRECOMP_DIR:-$ROOT_DIR/xboxrecomp}"
if [[ -x "$ROOT_DIR/.venv/bin/python" ]]; then
    PYTHON_BIN="${PYTHON_BIN:-$ROOT_DIR/.venv/bin/python}"
else
    PYTHON_BIN="${PYTHON_BIN:-$(command -v python3 || true)}"
fi
XBE_PATH="${XBE_PATH:-$ROOT_DIR/game/Default.xbe}"
if [[ ! -f "$XBE_PATH" && -f "$ROOT_DIR/game/default.xbe" ]]; then
    XBE_PATH="$ROOT_DIR/game/default.xbe"
fi

if [[ -z "$PYTHON_BIN" || ! -x "$PYTHON_BIN" ]]; then
    echo "Error: python3 not found (checked $ROOT_DIR/.venv/bin/python and PATH)." >&2
    exit 1
fi

cd "$XBOXRECOMP_DIR"

require_xbe() {
    if [[ ! -f "$XBE_PATH" ]]; then
        echo "Error: XBE not found at $XBE_PATH. Place your legally-owned Whacked! files in game/." >&2
        exit 1
    fi
}

if [[ ! -f "tools/disasm/output/functions.json" ]]; then
    require_xbe
    "$PYTHON_BIN" -m tools.disasm "$XBE_PATH" --text-only
fi

if [[ ! -f "tools/func_id/output/identified_functions.json" ]]; then
    require_xbe
    "$PYTHON_BIN" -m tools.func_id "$XBE_PATH"
fi

if [[ ! -f "tools/abi_analysis/output/abi_functions.json" ]]; then
    require_xbe
    "$PYTHON_BIN" -m tools.abi_analysis "$XBE_PATH"
fi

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
