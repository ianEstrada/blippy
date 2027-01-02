#!/usr/bin/env bash
set -euo pipefail

# User-local installer for Blippy on Linux (no root required).
# Installs:
#   ~/.local/bin/blippy
#   ~/.local/share/applications/blippy.desktop
#   ~/.local/share/icons/hicolor/{scalable,256x256}/apps/com.blippy.Blippy.{svg,png}
#
# Usage:
#   ./install.sh [path/to/blippy-binary]
# Optional flags:
#   --autostart    Also enable ~/.config/autostart/blippy.desktop

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_ID="com.blippy.Blippy"
ENABLE_AUTOSTART=0
BLIPPY_BIN=""

for arg in "$@"; do
  case "${arg}" in
    --autostart)
      ENABLE_AUTOSTART=1
      ;;
    -h|--help)
      sed -n '3,14p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      BLIPPY_BIN="${arg}"
      ;;
  esac
done

if [[ -z "${BLIPPY_BIN}" ]]; then
  if [[ -f "${SCRIPT_DIR}/blippy" ]]; then
    BLIPPY_BIN="${SCRIPT_DIR}/blippy"
  elif [[ -f "${SCRIPT_DIR}/../../build/linux/blippy" ]]; then
    BLIPPY_BIN="${SCRIPT_DIR}/../../build/linux/blippy"
  else
    echo "error: blippy binary not found. Pass path as first argument." >&2
    exit 1
  fi
fi

if [[ ! -f "${BLIPPY_BIN}" ]]; then
  echo "error: binary not found at: ${BLIPPY_BIN}" >&2
  exit 1
fi

DESKTOP_SRC="${SCRIPT_DIR}/blippy.desktop"
SVG_SRC="${SCRIPT_DIR}/icons/${APP_ID}.svg"
PNG_SRC="${SCRIPT_DIR}/icons/${APP_ID}.png"

XDG_DATA_HOME="${XDG_DATA_HOME:-${HOME}/.local/share}"
XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${HOME}/.config}"
BIN_DIR="${HOME}/.local/bin"
APPS_DIR="${XDG_DATA_HOME}/applications"
ICON_SVG_DIR="${XDG_DATA_HOME}/icons/hicolor/scalable/apps"
ICON_256_DIR="${XDG_DATA_HOME}/icons/hicolor/256x256/apps"

install -Dm755 "${BLIPPY_BIN}" "${BIN_DIR}/blippy"

if [[ -f "${DESKTOP_SRC}" ]]; then
  mkdir -p "${APPS_DIR}"
  sed "s|^Exec=.*|Exec=${BIN_DIR}/blippy %U|; s|^TryExec=.*|TryExec=${BIN_DIR}/blippy|" \
    "${DESKTOP_SRC}" > "${APPS_DIR}/blippy.desktop"
  chmod 644 "${APPS_DIR}/blippy.desktop"
fi

if [[ -f "${SVG_SRC}" ]]; then
  install -Dm644 "${SVG_SRC}" "${ICON_SVG_DIR}/${APP_ID}.svg"
fi

if [[ -f "${PNG_SRC}" ]]; then
  mkdir -p "${ICON_256_DIR}"
  if command -v python3 >/dev/null 2>&1 && python3 -c "from PIL import Image" >/dev/null 2>&1; then
    python3 -c "
from PIL import Image
im = Image.open('${PNG_SRC}').convert('RGBA')
im = im.resize((256, 256), Image.LANCZOS)
im.save('${ICON_256_DIR}/${APP_ID}.png')
"
  else
    install -Dm644 "${PNG_SRC}" "${ICON_256_DIR}/${APP_ID}.png"
  fi
fi

if [[ "${ENABLE_AUTOSTART}" -eq 1 && -f "${APPS_DIR}/blippy.desktop" ]]; then
  AUTOSTART_DIR="${XDG_CONFIG_HOME}/autostart"
  mkdir -p "${AUTOSTART_DIR}"
  sed "s|^Exec=.*|Exec=${BIN_DIR}/blippy --background|" "${APPS_DIR}/blippy.desktop" \
    > "${AUTOSTART_DIR}/blippy.desktop"
  echo "X-GNOME-Autostart-enabled=true" >> "${AUTOSTART_DIR}/blippy.desktop"
  chmod 644 "${AUTOSTART_DIR}/blippy.desktop"
  echo "Enabled autostart: ${AUTOSTART_DIR}/blippy.desktop"
fi

if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database "${APPS_DIR}" >/dev/null 2>&1 || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -f -t "${XDG_DATA_HOME}/icons/hicolor" >/dev/null 2>&1 || true
fi

echo "Installed Blippy:"
echo "  Binary : ${BIN_DIR}/blippy"
echo "  Desktop: ${APPS_DIR}/blippy.desktop"
echo "  Icons  : ${ICON_SVG_DIR}/${APP_ID}.svg"
echo "           ${ICON_256_DIR}/${APP_ID}.png"

case ":${PATH}:" in
  *":${BIN_DIR}:"*) ;;
  *)
    echo
    echo "note: ${BIN_DIR} is not in your PATH. Add this to your shell profile:"
    echo "  export PATH=\"\$HOME/.local/bin:\$PATH\""
    ;;
esac

cat <<'EOF'

Suggested global save-clip keybind snippets (Alt+F10):
  Hyprland (~/.config/hypr/hyprland.conf):
    bind = ALT, F10, exec, blippy --save-clip

  Sway (~/.config/sway/config):
    bindsym Mod1+F10 exec blippy --save-clip

  GNOME (Settings -> Keyboard -> Custom Shortcuts):
    Command : blippy --save-clip
    Shortcut: Alt+F10

  KDE Plasma (System Settings -> Shortcuts -> Custom Commands):
    Command : blippy --save-clip
    Trigger : Alt+F10
EOF
