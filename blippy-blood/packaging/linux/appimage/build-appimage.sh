#!/usr/bin/env bash
set -euo pipefail

# Build an x86_64 AppImage for Blippy.
# Usage:
#   ./build-appimage.sh [path/to/blippy-binary] [output-dir]
# Environment overrides:
#   BLIPPY_BIN      Path to compiled Linux blippy binary
#   OUT_DIR         Output directory for the AppImage (default: ./out)
#   VERSION         Package version (default: 1.2.1)
#   APPIMAGETOOL    Path to appimagetool executable

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LINUX_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

APP_ID="com.blippy.Blippy"
VERSION="${VERSION:-1.2.1}"
ARCH="${ARCH:-x86_64}"
BLIPPY_BIN="${1:-${BLIPPY_BIN:-${LINUX_DIR}/../../build/linux/blippy}}"
OUT_DIR="${2:-${OUT_DIR:-${SCRIPT_DIR}/out}}"
APPIMAGETOOL="${APPIMAGETOOL:-}"

if [[ ! -f "${BLIPPY_BIN}" ]]; then
  echo "error: compiled Linux binary not found at: ${BLIPPY_BIN}" >&2
  exit 1
fi

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

APPDIR="${STAGE_DIR}/Blippy.AppDir"
mkdir -p "${APPDIR}/usr/bin" \
  "${APPDIR}/usr/share/applications" \
  "${APPDIR}/usr/share/metainfo" \
  "${APPDIR}/usr/share/icons/hicolor/scalable/apps" \
  "${APPDIR}/usr/share/icons/hicolor/512x512/apps" \
  "${OUT_DIR}"

install -Dm755 "${BLIPPY_BIN}" "${APPDIR}/usr/bin/blippy"
install -Dm644 "${LINUX_DIR}/blippy.desktop" "${APPDIR}/${APP_ID}.desktop"
install -Dm644 "${LINUX_DIR}/blippy.desktop" "${APPDIR}/usr/share/applications/${APP_ID}.desktop"
install -Dm644 "${LINUX_DIR}/${APP_ID}.metainfo.xml" "${APPDIR}/usr/share/metainfo/${APP_ID}.metainfo.xml"
install -Dm644 "${LINUX_DIR}/icons/${APP_ID}.svg" "${APPDIR}/${APP_ID}.svg"
install -Dm644 "${LINUX_DIR}/icons/${APP_ID}.svg" "${APPDIR}/usr/share/icons/hicolor/scalable/apps/${APP_ID}.svg"
install -Dm644 "${LINUX_DIR}/icons/${APP_ID}.png" "${APPDIR}/${APP_ID}.png"
install -Dm644 "${LINUX_DIR}/icons/${APP_ID}.png" "${APPDIR}/usr/share/icons/hicolor/512x512/apps/${APP_ID}.png"
ln -sf "${APP_ID}.png" "${APPDIR}/.DirIcon"

cat > "${APPDIR}/AppRun" <<'EOF'
#!/usr/bin/env bash
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec "${HERE}/usr/bin/blippy" "$@"
EOF
chmod 755 "${APPDIR}/AppRun"

if [[ -z "${APPIMAGETOOL}" ]]; then
  if command -v appimagetool >/dev/null 2>&1; then
    APPIMAGETOOL="$(command -v appimagetool)"
  elif command -v curl >/dev/null 2>&1; then
    TOOL_CACHE="${STAGE_DIR}/appimagetool-x86_64.AppImage"
    TOOL_URL="https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage"
    echo "Downloading appimagetool from ${TOOL_URL}..."
    if curl -fsSL "${TOOL_URL}" -o "${TOOL_CACHE}"; then
      chmod 755 "${TOOL_CACHE}"
      APPIMAGETOOL="${TOOL_CACHE}"
    fi
  fi
fi

OUT_PATH="${OUT_DIR}/Blippy-${VERSION}-${ARCH}.AppImage"

if [[ -n "${APPIMAGETOOL}" && -x "${APPIMAGETOOL}" ]]; then
  # Prefer --appimage-extract-and-run when /dev/fuse is missing (common in CI/containers).
  if [[ -e /dev/fuse ]] && ARCH="${ARCH}" "${APPIMAGETOOL}" "${APPDIR}" "${OUT_PATH}"; then
    echo "Built AppImage: ${OUT_PATH}"
    exit 0
  elif ARCH="${ARCH}" APPIMAGE_EXTRACT_AND_RUN=1 "${APPIMAGETOOL}" --appimage-extract-and-run "${APPDIR}" "${OUT_PATH}"; then
    echo "Built AppImage (extract-and-run): ${OUT_PATH}"
    exit 0
  fi
fi

FALLBACK_TAR="${OUT_DIR}/Blippy-${VERSION}-${ARCH}-AppDir.tar.gz"
tar -C "${STAGE_DIR}" -czf "${FALLBACK_TAR}" Blippy.AppDir
echo "warning: appimagetool could not run (FUSE or download unavailable); created AppDir archive: ${FALLBACK_TAR}" >&2
