#!/usr/bin/env bash
# ==============================================================================
# start_ioc.sh — Portable launcher for the SmarAct PICOSCALE EPICS IOC
# ==============================================================================
set -euo pipefail

IOC_BOOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IOC_TOP="$(cd "${IOC_BOOT_DIR}/../.." && pwd)"

# Load machine-local overrides (prefix, IP, EPICS_BASE) if present
if [[ -f "${IOC_BOOT_DIR}/config.local.env" ]]; then
    set -a
    # shellcheck disable=SC1091
    source "${IOC_BOOT_DIR}/config.local.env"
    set +a
fi

# Resolve EPICS_BASE from env or configure/RELEASE.local
if [[ -z "${EPICS_BASE:-}" && -f "${IOC_TOP}/configure/RELEASE.local" ]]; then
    EPICS_BASE="$(awk -F= '/^[[:space:]]*EPICS_BASE[[:space:]]*=/{gsub(/^[[:space:]]+|[[:space:]]+$/, "", $2); print $2; exit}' "${IOC_TOP}/configure/RELEASE.local")"
fi

if [[ -n "${EPICS_BASE:-}" && -x "${EPICS_BASE}/startup/EpicsHostArch" ]]; then
    export EPICS_BASE
    export EPICS_HOST_ARCH="$("${EPICS_BASE}/startup/EpicsHostArch")"
    export PATH="${EPICS_BASE}/bin/${EPICS_HOST_ARCH}:${PATH}"
    export LD_LIBRARY_PATH="${EPICS_BASE}/lib/${EPICS_HOST_ARCH}:${LD_LIBRARY_PATH:-}"
else
    export EPICS_HOST_ARCH="${EPICS_HOST_ARCH:-linux-x86_64}"
fi

export LD_LIBRARY_PATH="${IOC_TOP}/vendor/lib/${EPICS_HOST_ARCH}:${LD_LIBRARY_PATH:-}"
export EPICS_CA_MAX_ARRAY_BYTES="${EPICS_CA_MAX_ARRAY_BYTES:-50000000}"

mkdir -p "${IOC_BOOT_DIR}/autosave"
cd "${IOC_BOOT_DIR}"

exec "${IOC_TOP}/bin/${EPICS_HOST_ARCH}/picoscale" st.cmd
