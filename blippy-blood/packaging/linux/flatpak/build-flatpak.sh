#!/usr/bin/env bash
set -euo pipefail

# Build a distributable Flatpak bundle for Blippy (com.blippy.Blippy).
# Usage:
#   ./build-flatpak.sh [path/to/blippy-binary] [output-dir]
# Environment overrides:
#   BLIPPY_BIN   Path to compiled Linux blippy binary
#   OUT_DIR      Output directory for the .flatpak bundle (default: ./out)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LINUX_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

APP_ID="com.blippy.Blippy"
BLIPPY_BIN="${1:-${BLIPPY_BIN:-${LINUX_DIR}/../../build/linux/blippy}}"
OUT_DIR="${2:-${OUT_DIR:-${SCRIPT_DIR}/out}}"

for cmd in flatpak flatpak-builder; do
  if ! command -v "${cmd}" >/dev/null 2>&1; then
    echo "error: required command '${cmd}' not found." >&2
    exit 1
  fi
done

if [[ ! -f "${BLIPPY_BIN}" ]]; then
  echo "error: compiled Linux binary not found at: ${BLIPPY_BIN}" >&2
  echo "Build Blippy for Linux first (requires native Linux backend), then pass its path as \$1 or BLIPPY_BIN." >&2
  exit 1
fi

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

mkdir -p "${STAGE_DIR}/flatpak" "${STAGE_DIR}/icons" "${OUT_DIR}"

cp "${SCRIPT_DIR}/${APP_ID}.yml" "${STAGE_DIR}/flatpak/${APP_ID}.yml"
cp "${LINUX_DIR}/blippy.desktop" "${STAGE_DIR}/blippy.desktop"
cp "${LINUX_DIR}/${APP_ID}.metainfo.xml" "${STAGE_DIR}/${APP_ID}.metainfo.xml"
cp "${LINUX_DIR}/icons/${APP_ID}.svg" "${STAGE_DIR}/icons/${APP_ID}.svg"
cp "${LINUX_DIR}/icons/${APP_ID}.png" "${STAGE_DIR}/icons/${APP_ID}.png"
install -m 0755 "${BLIPPY_BIN}" "${STAGE_DIR}/flatpak/blippy"

BUILD_DIR="${STAGE_DIR}/build"
REPO_DIR="${STAGE_DIR}/repo"
BUNDLE_PATH="${OUT_DIR}/${APP_ID}.flatpak"

flatpak-builder \
  --force-clean \
  --user \
  --install-deps-from=flathub \
  --repo="${REPO_DIR}" \
  "${BUILD_DIR}" \
  "${STAGE_DIR}/flatpak/${APP_ID}.yml"

flatpak build-bundle \
  "${REPO_DIR}" \
  "${BUNDLE_PATH}" \
  "${APP_ID}"

echo "Built Flatpak bundle: ${BUNDLE_PATH}"
