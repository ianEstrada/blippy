#!/usr/bin/env bash
set -euo pipefail

# Zero-install Live USB QA script for Blippy on Linux (NVIDIA / AMD / Intel).
# Runs directly from USB or /tmp without installing system files.
#
# Usage:
#   ./qa_linux_live.sh [path/to/blippy-binary] [report-path]
# Environment overrides:
#   BLIPPY_BIN     Path to blippy binary (default: ./blippy)
#   REPORT_PATH    JSON report path (default: ./qa_live_report.json)
#   CAPTURE_SECS   Capture dwell seconds before save-clip attempt (default: 10)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BLIPPY_BIN="${1:-${BLIPPY_BIN:-${SCRIPT_DIR}/blippy}}"
REPORT_PATH="${2:-${REPORT_PATH:-${PWD}/qa_live_report.json}}"
CAPTURE_SECS="${CAPTURE_SECS:-10}"

if [[ ! -x "${BLIPPY_BIN}" ]]; then
  if [[ -f "${SCRIPT_DIR}/../build/linux/blippy" ]]; then
    BLIPPY_BIN="${SCRIPT_DIR}/../build/linux/blippy"
  else
    echo "error: executable blippy binary not found at: ${BLIPPY_BIN}" >&2
    exit 1
  fi
fi

TMP_WORK="$(mktemp -d)"
BLIPPY_PID=""
cleanup() {
  if [[ -n "${BLIPPY_PID}" ]] && kill -0 "${BLIPPY_PID}" 2>/dev/null; then
    kill -TERM "${BLIPPY_PID}" 2>/dev/null || true
    for _ in $(seq 1 20); do
      kill -0 "${BLIPPY_PID}" 2>/dev/null || break
      sleep 0.1
    done
    kill -KILL "${BLIPPY_PID}" 2>/dev/null || true
  fi
  rm -rf "${TMP_WORK}"
}
trap cleanup EXIT

has_lib() {
  local name="$1"
  if command -v ldconfig >/dev/null 2>&1 && ldconfig -p 2>/dev/null | grep -Fq "${name}"; then
    echo "true"
    return
  fi
  for dir in /usr/lib /usr/lib64 /usr/lib/x86_64-linux-gnu /lib/x86_64-linux-gnu; do
    if [[ -e "${dir}/${name}" ]]; then
      echo "true"
      return
    fi
  done
  echo "false"
}

SESSION_TYPE="headless"
if [[ -n "${WAYLAND_DISPLAY:-}" ]]; then
  SESSION_TYPE="wayland"
elif [[ -n "${DISPLAY:-}" ]]; then
  SESSION_TYPE="x11"
fi

PIPEWIRE_STATUS="missing"
if command -v wpctl >/dev/null 2>&1 && wpctl status >/dev/null 2>&1; then
  PIPEWIRE_STATUS="active (wpctl)"
elif command -v pw-cli >/dev/null 2>&1 && pw-cli info 0 >/dev/null 2>&1; then
  PIPEWIRE_STATUS="active (pw-cli)"
elif command -v wpctl >/dev/null 2>&1 || command -v pw-cli >/dev/null 2>&1; then
  PIPEWIRE_STATUS="installed-inactive"
fi

GPU_INFO="unknown"
if command -v lspci >/dev/null 2>&1; then
  GPU_INFO="$(lspci | grep -iE 'vga|3d|display' | head -n 3 | tr '\n' ';' | sed 's/;$//')"
fi
NVIDIA_SMI_OUT="not-available"
if command -v nvidia-smi >/dev/null 2>&1; then
  NVIDIA_SMI_OUT="$(nvidia-smi --query-gpu=name,driver_version --format=csv,noheader 2>/dev/null | head -n 2 | tr '\n' ';' | sed 's/;$//' || echo "error")"
fi

LIB_NVENC="$(has_lib "libnvidia-encode.so.1")"
LIB_VA="$(has_lib "libva.so.2")"
LIB_PW="$(has_lib "libpipewire-0.3.so.0")"

CLIP_DIR="${TMP_WORK}/clips"
CFG_DIR="${TMP_WORK}/config"
LOG_FILE="${TMP_WORK}/blippy.log"
mkdir -p "${CLIP_DIR}" "${CFG_DIR}"

echo "Starting Blippy QA run..."
echo "  Binary  : ${BLIPPY_BIN}"
echo "  Session : ${SESSION_TYPE}"
echo "  PipeWire: ${PIPEWIRE_STATUS}"
echo "  GPU     : ${GPU_INFO}"
echo "  Libs    : nvenc=${LIB_NVENC}, va=${LIB_VA}, pipewire=${LIB_PW}"

XDG_CONFIG_HOME="${CFG_DIR}" XDG_VIDEOS_DIR="${CLIP_DIR}" \
  "${BLIPPY_BIN}" --background >"${LOG_FILE}" 2>&1 &
BLIPPY_PID=$!

sleep 2
ALIVE="false"
RSS_KB=0
PSS_KB=0
THREADS=0
GPU_MAPS=""

if kill -0 "${BLIPPY_PID}" 2>/dev/null; then
  ALIVE="true"
  RSS_KB="$(awk '/^VmRSS:/ {print $2}' "/proc/${BLIPPY_PID}/status" 2>/dev/null || echo 0)"
  THREADS="$(awk '/^Threads:/ {print $2}' "/proc/${BLIPPY_PID}/status" 2>/dev/null || echo 0)"
  if [[ -r "/proc/${BLIPPY_PID}/smaps_rollup" ]]; then
    PSS_KB="$(awk '/^Pss:/ {print $2}' "/proc/${BLIPPY_PID}/smaps_rollup" 2>/dev/null || echo 0)"
  fi
  GPU_MAPS="$(grep -iE 'libcuda|libnvidia|libva|libvulkan|libGL|libEGL|libdrm' "/proc/${BLIPPY_PID}/maps" 2>/dev/null | awk '{print $6}' | sort -u | tr '\n' ',' | sed 's/,$//' || true)"
fi

# Attempt a 10 s 120 FPS capture + clip save if the binary stays alive.
SAVE_ATTEMPTED="false"
SAVE_EXIT=0
MP4_FILE=""
MP4_VALID="false"
MP4_METHOD="none"
MP4_DETAIL="no clip produced"

if [[ "${ALIVE}" == "true" && "${SESSION_TYPE}" != "headless" ]]; then
  SAVE_ATTEMPTED="true"
  echo "Waiting ${CAPTURE_SECS}s for ring-buffer capture (120 FPS target)..."
  sleep "${CAPTURE_SECS}"
  XDG_CONFIG_HOME="${CFG_DIR}" XDG_VIDEOS_DIR="${CLIP_DIR}" \
    "${BLIPPY_BIN}" --save-clip >>"${LOG_FILE}" 2>&1 || SAVE_EXIT=$?
  sleep 2
  MP4_FILE="$(find "${CLIP_DIR}" "${HOME}/Videos" -maxdepth 2 -type f -name '*.mp4' -newer "${LOG_FILE}" 2>/dev/null | head -n 1 || true)"
  if [[ -n "${MP4_FILE}" && -f "${MP4_FILE}" ]]; then
    if command -v ffprobe >/dev/null 2>&1; then
      MP4_METHOD="ffprobe"
      if MP4_DETAIL="$(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,width,height,r_frame_rate,duration -of default=noprint_wrappers=1 "${MP4_FILE}" 2>&1)"; then
        MP4_VALID="true"
      fi
    elif command -v python3 >/dev/null 2>&1; then
      MP4_METHOD="python-atoms"
      if MP4_DETAIL="$(python3 - "${MP4_FILE}" <<'PY'
import sys
path = sys.argv[1]
with open(path, 'rb') as f:
    data = f.read()
has_ftyp = b'ftyp' in data[:64]
has_moov = b'moov' in data
print(f"size={len(data)} ftyp={has_ftyp} moov={has_moov}")
sys.exit(0 if (has_ftyp and has_moov and len(data) > 64) else 1)
PY
)"; then
        MP4_VALID="true"
      fi
    else
      MP4_METHOD="bash-size"
      SIZE="$(wc -c < "${MP4_FILE}")"
      MP4_DETAIL="size=${SIZE}"
      if [[ "${SIZE}" -gt 64 ]]; then
        MP4_VALID="true"
      fi
    fi
  fi
fi

# Clean shutdown.
SHUTDOWN_CLEAN="false"
if kill -0 "${BLIPPY_PID}" 2>/dev/null; then
  kill -TERM "${BLIPPY_PID}" 2>/dev/null || true
  for _ in $(seq 1 20); do
    if ! kill -0 "${BLIPPY_PID}" 2>/dev/null; then
      SHUTDOWN_CLEAN="true"
      break
    fi
    sleep 0.1
  done
  BLIPPY_PID=""
fi

export REPORT_PATH BLIPPY_BIN SESSION_TYPE PIPEWIRE_STATUS GPU_INFO NVIDIA_SMI_OUT \
  LIB_NVENC LIB_VA LIB_PW ALIVE RSS_KB PSS_KB THREADS GPU_MAPS \
  SAVE_ATTEMPTED SAVE_EXIT MP4_FILE MP4_VALID MP4_METHOD MP4_DETAIL SHUTDOWN_CLEAN

python3 - <<'PY'
import json, os, time

report = {
    "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "binary": os.environ["BLIPPY_BIN"],
    "session_type": os.environ["SESSION_TYPE"],
    "pipewire": os.environ["PIPEWIRE_STATUS"],
    "gpu": {
        "lspci": os.environ["GPU_INFO"],
        "nvidia_smi": os.environ["NVIDIA_SMI_OUT"],
    },
    "libs": {
        "libnvidia-encode.so.1": os.environ["LIB_NVENC"] == "true",
        "libva.so.2": os.environ["LIB_VA"] == "true",
        "libpipewire-0.3.so.0": os.environ["LIB_PW"] == "true",
    },
    "process": {
        "alive_after_start": os.environ["ALIVE"] == "true",
        "rss_kb": int(os.environ["RSS_KB"] or 0),
        "pss_kb": int(os.environ["PSS_KB"] or 0),
        "threads": int(os.environ["THREADS"] or 0),
        "mapped_gpu_libs": [x for x in os.environ["GPU_MAPS"].split(",") if x],
        "shutdown_clean": os.environ["SHUTDOWN_CLEAN"] == "true",
    },
    "capture_test": {
        "attempted": os.environ["SAVE_ATTEMPTED"] == "true",
        "save_clip_exit": int(os.environ["SAVE_EXIT"] or 0),
        "mp4_file": os.environ["MP4_FILE"],
        "mp4_valid": os.environ["MP4_VALID"] == "true",
        "validator": os.environ["MP4_METHOD"],
        "detail": os.environ["MP4_DETAIL"].strip(),
    },
}

out_path = os.environ["REPORT_PATH"]
with open(out_path, "w", encoding="utf-8") as f:
    json.dump(report, f, indent=2)
print(json.dumps(report, indent=2))
PY

echo
echo "=== Blippy Live QA Summary ==="
echo "  Report        : ${REPORT_PATH}"
echo "  Session       : ${SESSION_TYPE}"
echo "  Alive         : ${ALIVE} (clean shutdown: ${SHUTDOWN_CLEAN})"
echo "  Memory / Thds : RSS=${RSS_KB} KiB, PSS=${PSS_KB} KiB, Threads=${THREADS}"
echo "  Mapped GPU .so: ${GPU_MAPS:-none}"
echo "  Capture/MP4   : attempted=${SAVE_ATTEMPTED}, valid=${MP4_VALID} (${MP4_METHOD})"
