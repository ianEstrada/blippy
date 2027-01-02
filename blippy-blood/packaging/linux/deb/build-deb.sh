#!/usr/bin/env bash
set -euo pipefail

# Build a Debian/Ubuntu/Linux Mint .deb package for Blippy.
# Usage:
#   ./build-deb.sh [path/to/blippy-binary] [output-dir]
# Environment overrides:
#   BLIPPY_BIN   Path to compiled Linux blippy binary
#   OUT_DIR      Output directory for the .deb package (default: ./out)
#   VERSION      Package version (default: 1.2.1)
#   ARCH         Debian architecture (default: dpkg --print-architecture, fallback amd64)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LINUX_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

PKG_NAME="blippy"
APP_ID="com.blippy.Blippy"
VERSION="${VERSION:-1.2.1}"
ARCH="${ARCH:-$(dpkg --print-architecture 2>/dev/null || echo amd64)}"
BLIPPY_BIN="${1:-${BLIPPY_BIN:-${LINUX_DIR}/../../build/linux/blippy}}"
OUT_DIR="${2:-${OUT_DIR:-${SCRIPT_DIR}/out}}"

if ! command -v dpkg-deb >/dev/null 2>&1; then
  echo "error: required command 'dpkg-deb' not found." >&2
  exit 1
fi

if [[ ! -f "${BLIPPY_BIN}" ]]; then
  echo "error: compiled Linux binary not found at: ${BLIPPY_BIN}" >&2
  echo "Build Blippy for Linux first (requires native Linux backend), then pass its path as \$1 or BLIPPY_BIN." >&2
  exit 1
fi

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

PKG_ROOT="${STAGE_DIR}/${PKG_NAME}_${VERSION}_${ARCH}"
mkdir -p "${PKG_ROOT}/DEBIAN" "${OUT_DIR}"

install -Dm755 "${BLIPPY_BIN}" "${PKG_ROOT}/usr/bin/blippy"
install -Dm644 "${LINUX_DIR}/blippy.desktop" \
  "${PKG_ROOT}/usr/share/applications/${APP_ID}.desktop"
install -Dm644 "${LINUX_DIR}/${APP_ID}.metainfo.xml" \
  "${PKG_ROOT}/usr/share/metainfo/${APP_ID}.metainfo.xml"
install -Dm644 "${LINUX_DIR}/icons/${APP_ID}.svg" \
  "${PKG_ROOT}/usr/share/icons/hicolor/scalable/apps/${APP_ID}.svg"
install -Dm644 "${LINUX_DIR}/icons/${APP_ID}.png" \
  "${PKG_ROOT}/usr/share/icons/hicolor/512x512/apps/${APP_ID}.png"

INSTALLED_SIZE="$(du -sk "${PKG_ROOT}/usr" | awk '{print $1}')"

cat > "${PKG_ROOT}/DEBIAN/control" <<EOF
Package: ${PKG_NAME}
Version: ${VERSION}
Section: video
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_SIZE}
Maintainer: Blippy Contributors <https://github.com/ianEstrada/blippy>
Homepage: https://github.com/ianEstrada/blippy
Depends: libc6, libwayland-client0, libxkbcommon0, libxcb1, libxcb-randr0, libfreetype6, libharfbuzz0b, libfontconfig1, libdbus-1-3, libvulkan1, libpipewire-0.3-0, libpulse0, libavcodec60 | libavcodec61, libavformat60 | libavformat61, libva2, libcurl4
Description: Ultra-lightweight instant replay and video editor
 Blippy is an ultra-lightweight instant replay recorder and video clip
 editor built for low CPU, memory, and disk overhead.
EOF

DEB_PATH="${OUT_DIR}/${PKG_NAME}_${VERSION}_${ARCH}.deb"
dpkg-deb --build --root-owner-group "${PKG_ROOT}" "${DEB_PATH}"

echo "Built Debian package: ${DEB_PATH}"
