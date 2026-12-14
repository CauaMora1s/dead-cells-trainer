#!/usr/bin/env bash
# Runs DeadCellsTrainer.exe inside Dead Cells' Proton prefix (Steam on Linux / Steam Deck).
# The game must be running with Proton (the native Linux build is not supported).
#
# Usage: ./run-linux.sh [path/to/DeadCellsTrainer.exe] [-- extra trainer flags]
set -euo pipefail

APPID=588650
EXE="${1:-$(dirname "$0")/DeadCellsTrainer.exe}"
shift || true
[[ "${1:-}" == "--" ]] && shift
EXE="$(realpath "$EXE")"
[[ -f "$EXE" ]] || { echo "DeadCellsTrainer.exe not found: $EXE" >&2; exit 1; }

URL="http://127.0.0.1:47777"
open_ui() { (sleep 3; xdg-open "$URL" >/dev/null 2>&1 || echo "Open $URL in your browser") & }

if ! pgrep -fi 'deadcells(_gl)?\.exe' >/dev/null; then
  echo "Dead Cells is not running. Start it from Steam (with Proton) and enter a run first." >&2
  exit 1
fi

# 1) protontricks, if installed (native or flatpak)
if command -v protontricks-launch >/dev/null; then
  open_ui; exec protontricks-launch --appid "$APPID" "$EXE" -no-browser "$@"
fi
if command -v flatpak >/dev/null && flatpak info com.github.Matoking.protontricks >/dev/null 2>&1; then
  open_ui; exec flatpak run --command=protontricks-launch com.github.Matoking.protontricks --appid "$APPID" "$EXE" -no-browser "$@"
fi

# 2) Proton directly: find the Steam root, the game's compatdata and a Proton build
STEAM_ROOT=""
for d in "$HOME/.steam/steam" "$HOME/.local/share/Steam" "$HOME/.var/app/com.valvesoftware.Steam/.steam/steam"; do
  [[ -d "$d/steamapps" ]] && { STEAM_ROOT="$(realpath "$d")"; break; }
done
[[ -n "$STEAM_ROOT" ]] || { echo "Steam folder not found. Install protontricks or set STEAM_ROOT." >&2; exit 1; }

LIBS=("$STEAM_ROOT")
if [[ -f "$STEAM_ROOT/steamapps/libraryfolders.vdf" ]]; then
  while IFS= read -r p; do LIBS+=("$p"); done < <(grep -oP '"path"\s+"\K[^"]+' "$STEAM_ROOT/steamapps/libraryfolders.vdf")
fi

COMPAT=""
for l in "${LIBS[@]}"; do
  [[ -d "$l/steamapps/compatdata/$APPID/pfx" ]] && { COMPAT="$l/steamapps/compatdata/$APPID"; break; }
done
[[ -n "$COMPAT" ]] || { echo "Proton prefix for Dead Cells not found. Is the game set to use Proton?" >&2; exit 1; }

PROTON="${PROTON:-}"
# same Proton build the game uses (its wineserver must match): read it from config_info
if [[ -z "$PROTON" && -f "$COMPAT/config_info" ]]; then
  d="$(grep -m1 -oP '^.*?(?=/files/)' "$COMPAT/config_info" || true)"
  [[ -n "$d" && -x "$d/proton" ]] && PROTON="$d/proton"
fi
if [[ -z "$PROTON" ]]; then
  # newest Proton found in any library (or compatibilitytools.d)
  PROTON="$(ls -dt "${LIBS[@]/%//steamapps/common}"/Proton*/proton "$STEAM_ROOT"/compatibilitytools.d/*/proton 2>/dev/null | head -1 || true)"
fi
[[ -x "$PROTON" ]] || { echo "Proton not found. Set PROTON=/path/to/Proton/proton" >&2; exit 1; }

echo "Prefix: $COMPAT"
echo "Proton: $PROTON"
export STEAM_COMPAT_DATA_PATH="$COMPAT" STEAM_COMPAT_CLIENT_INSTALL_PATH="$STEAM_ROOT"
open_ui
exec "$PROTON" run "$EXE" -no-browser "$@"
