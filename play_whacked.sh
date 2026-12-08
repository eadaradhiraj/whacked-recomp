#!/usr/bin/env bash
set -euo pipefail

# Launch the statically recompiled Whacked! (whacked.exe) under Wine.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$ROOT_DIR/whacked_recomp/build"
EXE_PATH="$BUILD_DIR/whacked.exe"
SAVE_DIR_POSIX="$ROOT_DIR/whacked_recomp/saves"
LOG_FILE="$ROOT_DIR/whacked_recomp/last_run.log"

if [[ ! -f "$EXE_PATH" ]]; then
    echo "Error: $EXE_PATH not found. Build whacked_recomp first." >&2
    exit 1
fi

if ! command -v wine >/dev/null 2>&1; then
    echo "Error: wine not found on PATH." >&2
    exit 1
fi

mkdir -p "$SAVE_DIR_POSIX"
SAVE_DIR_WIN="$(winepath -w "$SAVE_DIR_POSIX" 2>/dev/null || printf 'Z:%s' "${SAVE_DIR_POSIX//\//\\}")"

export RECOMP_HEAP_RECLAIM="${RECOMP_HEAP_RECLAIM:-1}"
export RECOMP_GPU_BACKEND="${RECOMP_GPU_BACKEND:-d3d11}"
export RECOMP_STRIP_ALT_WINDING="${RECOMP_STRIP_ALT_WINDING:-1}"
export RECOMP_PB_EXEC="${RECOMP_PB_EXEC:-1}"
export RECOMP_FB_WINDOW="${RECOMP_FB_WINDOW:-1}"
export RECOMP_D3D_PRESENT="${RECOMP_D3D_PRESENT:-1}"
export RECOMP_RASTER_THREADS="${RECOMP_RASTER_THREADS:-4}"
export RECOMP_VBLANK="${RECOMP_VBLANK:-fast}"
export RECOMP_AC97_READY="${RECOMP_AC97_READY:-1}"
export RECOMP_ETH_LINK="${RECOMP_ETH_LINK:-0}"
export RECOMP_CONTIG_AVOID_IMAGE="${RECOMP_CONTIG_AVOID_IMAGE:-1}"
export RECOMP_AUDIO_BUF_COUNT="${RECOMP_AUDIO_BUF_COUNT:-8}"
export RECOMP_AUDIO_BUF_SAMPLES="${RECOMP_AUDIO_BUF_SAMPLES:-1024}"
export RECOMP_USB="${RECOMP_USB:-1}"
export RECOMP_MKB="${RECOMP_MKB:-1}"
if [[ "${RECOMP_KEYBOARD+x}" != "x" ]]; then
    if [[ "$RECOMP_MKB" == "1" ]]; then
        export RECOMP_KEYBOARD=0
    else
        export RECOMP_KEYBOARD=1
    fi
fi
export RECOMP_SAVE_DIR="${RECOMP_SAVE_DIR:-$SAVE_DIR_WIN}"

cd "$BUILD_DIR"

if [[ "${WHACKED_VERBOSE:-0}" == "1" ]]; then
    exec wine ./whacked.exe "$@"
fi

echo "Launching Whacked! under Wine..."
echo "  Loading game archives takes ~10-15s before the title menu appears."
echo "  Mouse: Click window or press F9 to capture camera; press F9 / Esc / Alt+Tab to unlock"
echo "  Controls: WASD = Move, Mouse = Camera, LMB / R = Use Weapon (X), RMB / Backspace = Spin/Back (B)"
echo "            Q / E = Sidestep Left / Right (LT / RT), Space = A (Jump/Select), Wheel / MMB / C = Y"
echo "            Z / F = White / Black, Enter / Esc = Start (Pause Menu), Tab = Back, F11 / Alt+Enter = Fullscreen"
echo "  Runtime log: $LOG_FILE (set WHACKED_VERBOSE=1 to print logs here)"
exec wine ./whacked.exe "$@" >"$LOG_FILE" 2>&1
