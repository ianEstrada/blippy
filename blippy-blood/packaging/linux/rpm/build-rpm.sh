#!/usr/bin/env bash
set -euo pipefail

# Build a Fedora/openSUSE/RHEL .rpm package for Blippy.
# Usage:
#   ./build-rpm.sh [path/to/blippy-binary] [output-dir]
# Environment overrides:
#   BLIPPY_BIN   Path to compiled Linux blippy binary
#   OUT_DIR      Output directory for the .rpm package (default: ./out)
#   VERSION      Package version (default: 1.2.1)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LINUX_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

VERSION="${VERSION:-1.2.1}"
BLIPPY_BIN="${1:-${BLIPPY_BIN:-${LINUX_DIR}/../../build/linux/blippy}}"
OUT_DIR="${2:-${OUT_DIR:-${SCRIPT_DIR}/out}}"

if ! command -v rpmbuild >/dev/null 2>&1; then
  echo "error: required command 'rpmbuild' not found (install rpm / rpm-build)." >&2
  exit 1
fi

if [[ ! -f "${BLIPPY_BIN}" ]]; then
  echo "error: compiled Linux binary not found at: ${BLIPPY_BIN}" >&2
  exit 1
fi

BLIPPY_BIN_ABS="$(cd "$(dirname "${BLIPPY_BIN}")" && pwd)/$(basename "${BLIPPY_BIN}")"
WORK_DIR="$(mktemp -d)"
trap 'rm -rf "${WORK_DIR}"' EXIT

mkdir -p "${WORK_DIR}/BUILD" "${WORK_DIR}/RPMS" "${WORK_DIR}/SOURCES" \
  "${WORK_DIR}/SPECS" "${WORK_DIR}/SRPMS" "${OUT_DIR}"

rpmbuild -bb \
  --define "_topdir ${WORK_DIR}" \
  --define "_version ${VERSION}" \
  --define "_blippy_bin ${BLIPPY_BIN_ABS}" \
  --define "_linux_dir ${LINUX_DIR}" \
  "${SCRIPT_DIR}/blippy.spec"

RPM_FILE="$(find "${WORK_DIR}/RPMS" -type f -name '*.rpm' | head -n 1)"
if [[ -z "${RPM_FILE}" ]]; then
  echo "error: rpmbuild succeeded but no .rpm file was produced." >&2
  exit 1
fi

DEST="${OUT_DIR}/$(basename "${RPM_FILE}")"
cp "${RPM_FILE}" "${DEST}"
echo "Built RPM package: ${DEST}"
