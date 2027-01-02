#!/usr/bin/env bash
set -euo pipefail

# User-local uninstaller for Blippy on Linux.
# Removes installed binary, desktop entry, icons, and optional autostart entry.
# Usage:
#   ./uninstall.sh [--purge-config]

APP_ID="com.blippy.Blippy"
PURGE_CONFIG=0

for arg in "$@"; do
  case "${arg}" in
    --purge-config)
      PURGE_CONFIG=1
      ;;
    -h|--help)
      sed -n '3,7p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
  esac
done

XDG_DATA_HOME="${XDG_DATA_HOME:-${HOME}/.local/share}"
XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${HOME}/.config}"

TARGETS=(
  "${HOME}/.local/bin/blippy"
  "${XDG_DATA_HOME}/applications/blippy.desktop"
  "${XDG_DATA_HOME}/applications/${APP_ID}.desktop"
  "${XDG_DATA_HOME}/icons/hicolor/scalable/apps/${APP_ID}.svg"
  "${XDG_DATA_HOME}/icons/hicolor/256x256/apps/${APP_ID}.png"
  "${XDG_DATA_HOME}/icons/hicolor/512x512/apps/${APP_ID}.png"
  "${XDG_CONFIG_HOME}/autostart/blippy.desktop"
  "${XDG_CONFIG_HOME}/autostart/${APP_ID}.desktop"
)

for path in "${TARGETS[@]}"; do
  if [[ -e "${path}" || -L "${path}" ]]; then
    rm -f "${path}"
    echo "Removed: ${path}"
  fi
done

if [[ "${PURGE_CONFIG}" -eq 1 ]]; then
  CFG_DIR="${XDG_CONFIG_HOME}/blippy"
  if [[ -d "${CFG_DIR}" ]]; then
    rm -rf "${CFG_DIR}"
    echo "Removed config directory: ${CFG_DIR}"
  fi
fi

if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database "${XDG_DATA_HOME}/applications" >/dev/null 2>&1 || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -f -t "${XDG_DATA_HOME}/icons/hicolor" >/dev/null 2>&1 || true
fi

echo "Blippy uninstall complete."
