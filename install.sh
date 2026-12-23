#!/usr/bin/env bash
# ==============================================================================
# install.sh — Portable Installer for SmarAct PICOSCALE High-Speed EPICS IOC
#
# Auto-detects EPICS Base, synApps support modules (across any version suffix),
# and HDF5 (from areaDetector ADSupport or system libhdf5-dev), writes git-ignored
# configure/RELEASE.local & configure/CONFIG_SITE.local, compiles the IOC, and
# optionally configures runtime IP/prefix + installs picoscale-ophyd-async.
#
# Usage:
#   ./install.sh [options]
#
# Options:
#   --epics-base DIR       Path to EPICS Base (auto-detected if omitted)
#   --support-dir DIR      Path to synApps support directory (auto-detected if omitted)
#   --prefix PREFIX        Default PV prefix (e.g. ALSPSD:PICOSCALE15:)
#   --ip IP_ADDR           Default PICOSCALE IP address (e.g. 192.168.10.15)
#   --port TCP_PORT        Default PICOSCALE TCP port (default: 55555)
#   --without-hdf5         Compile without C++ HDF5 stream writer
#   --install-python       pip install -e ./python into the active Python environment
#   --clean                Run 'make distclean' before building
#   --jobs N, -j N         Parallel make jobs (default: $(nproc))
#   -h, --help             Show this help message
# ==============================================================================

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EPICS_BASE_ARG="${EPICS_BASE:-}"
SUPPORT_DIR_ARG="${SUPPORT_DIR:-${SUPPORT:-}}"
CFG_PREFIX=""
CFG_IP=""
CFG_PORT=""
WITH_HDF5="AUTO"
INSTALL_PYTHON=0
DO_CLEAN=0
JOBS="$(nproc)"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --epics-base)
            EPICS_BASE_ARG="$2"; shift 2 ;;
        --support-dir)
            SUPPORT_DIR_ARG="$2"; shift 2 ;;
        --prefix)
            CFG_PREFIX="$2"; shift 2 ;;
        --ip)
            CFG_IP="$2"; shift 2 ;;
        --port)
            CFG_PORT="$2"; shift 2 ;;
        --without-hdf5)
            WITH_HDF5="NO"; shift ;;
        --install-python)
            INSTALL_PYTHON=1; shift ;;
        --clean)
            DO_CLEAN=1; shift ;;
        --jobs|-j)
            JOBS="$2"; shift 2 ;;
        -h|--help)
            sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *)
            echo "ERROR: Unknown argument: $1" >&2
            exit 1 ;;
    esac
done

# 1. Auto-detect EPICS_BASE
find_epics_base() {
    local cand
    for cand in "$EPICS_BASE_ARG" "$HOME/epics/base" "/opt/epics/base" "/usr/local/epics/base" "/usr/lib/epics"; do
        if [[ -n "$cand" && -f "$cand/configure/CONFIG_BASE" ]]; then
            realpath -m "$cand"
            return 0
        fi
    done
    return 1
}

EPICS_BASE_DIR="$(find_epics_base || true)"
if [[ -z "$EPICS_BASE_DIR" ]]; then
    echo "ERROR: Could not auto-detect EPICS Base. Pass --epics-base /path/to/base" >&2
    exit 1
fi
EPICS_HOST_ARCH="$("$EPICS_BASE_DIR/startup/EpicsHostArch")"

# 2. Auto-detect synApps SUPPORT directory & module versions
find_support_dir() {
    local cand
    for cand in "$SUPPORT_DIR_ARG" "$(dirname "$EPICS_BASE_DIR")/support" "$HOME/epics/support" "/opt/epics/support" "/usr/lib/epics"; do
        if [[ -n "$cand" && -d "$cand" ]]; then
            if compgen -G "$cand/asyn*" >/dev/null || [[ -f "$cand/dbd/asyn.dbd" ]]; then
                realpath -m "$cand"
                return 0
            fi
        fi
    done
    return 1
}

SUPPORT_DIR="$(find_support_dir || true)"
if [[ -z "$SUPPORT_DIR" ]]; then
    echo "ERROR: Could not auto-detect EPICS support modules (asyn/busy). Pass --support-dir /path/to/support" >&2
    exit 1
fi

find_mod() {
    local pattern="$1"
    local dbd_check="$2"
    # Debian/NSLS-II flat layout (/usr/lib/epics)
    if [[ -f "$SUPPORT_DIR/dbd/$dbd_check" ]]; then
        echo "$SUPPORT_DIR"
        return 0
    fi
    local match
    match="$(find "$SUPPORT_DIR" -maxdepth 1 -mindepth 1 -type d -iname "${pattern}*" | sort -V | tail -n 1)"
    if [[ -n "$match" && -f "$match/dbd/$dbd_check" ]]; then
        echo "$match"
        return 0
    fi
    return 1
}

ASYN_DIR="$(find_mod "asyn" "asyn.dbd" || true)"
BUSY_DIR="$(find_mod "busy" "busySupport.dbd" || true)"
AUTOSAVE_DIR="$(find_mod "autosave" "asSupport.dbd" || true)"
CALC_DIR="$(find_mod "calc" "calcSupport.dbd" || true)"
IOCSTATS_DIR="$(find_mod "iocStats" "devIocStats.dbd" || find_mod "deviocstats" "devIocStats.dbd" || true)"
AD_DIR="$(find "$SUPPORT_DIR" -maxdepth 1 -mindepth 1 -type d -iname "areaDetector*" | sort -V | tail -n 1 || true)"

if [[ -z "$ASYN_DIR" || -z "$BUSY_DIR" ]]; then
    echo "ERROR: Required EPICS modules 'asyn' and 'busy' were not found under $SUPPORT_DIR" >&2
    exit 1
fi

# 3. Ensure vendor SmarAct SI shared library symlinks exist
VENDOR_LIB="${REPO_DIR}/vendor/lib/${EPICS_HOST_ARCH}"
if [[ -d "$VENDOR_LIB" ]]; then
    (
        cd "$VENDOR_LIB"
        [[ -f libftd2xx.so.1.4.6 ]] && ln -sf libftd2xx.so.1.4.6 libftd2xx.so
        [[ -f libsmaractio.so.2.0.3 ]] && ln -sf libsmaractio.so.2.0.3 libsmaractio.so.2 && ln -sf libsmaractio.so.2 libsmaractio.so
        [[ -f libsmaractsi.so.2.0.8 ]] && ln -sf libsmaractsi.so.2.0.8 libsmaractsi.so.2 && ln -sf libsmaractsi.so.2 libsmaractsi.so
    )
fi

# 4. Auto-detect HDF5 (areaDetector ADSupport OR system libhdf5-dev)
ADSUPPORT_DIR=""
HDF5_INC_FLAGS=""
HDF5_LD_FLAGS=""
HDF5_LIBS_LIST=""

if [[ "$WITH_HDF5" != "NO" ]]; then
    if [[ -n "$AD_DIR" && -f "$AD_DIR/ADSupport/lib/$EPICS_HOST_ARCH/libhdf5.so" ]]; then
        WITH_HDF5="YES"
        ADSUPPORT_DIR="$AD_DIR/ADSupport"
    elif command -v pkg-config >/dev/null 2>&1 && pkg-config --exists hdf5-serial; then
        WITH_HDF5="YES"
        HDF5_INC_FLAGS="$(pkg-config --cflags-only-I hdf5-serial)"
        HDF5_LD_FLAGS="$(pkg-config --libs-only-L hdf5-serial)"
        HDF5_LIBS_LIST="$(pkg-config --libs-only-l hdf5-serial | sed 's/-l//g')"
    elif command -v pkg-config >/dev/null 2>&1 && pkg-config --exists hdf5; then
        WITH_HDF5="YES"
        HDF5_INC_FLAGS="$(pkg-config --cflags-only-I hdf5)"
        HDF5_LD_FLAGS="$(pkg-config --libs-only-L hdf5)"
        HDF5_LIBS_LIST="$(pkg-config --libs-only-l hdf5 | sed 's/-l//g')"
    elif [[ -f /usr/include/hdf5/serial/hdf5.h ]]; then
        WITH_HDF5="YES"
        HDF5_INC_FLAGS="-I/usr/include/hdf5/serial"
        HDF5_LD_FLAGS="-L/usr/lib/x86_64-linux-gnu/hdf5/serial"
        HDF5_LIBS_LIST="hdf5_serial"
    else
        echo "[Note] HDF5 C library not found; building with WITH_HDF5=NO (EPICS waveforms & caget still enabled)."
        WITH_HDF5="NO"
    fi
fi

# 5. Write git-ignored configure/RELEASE.local & configure/CONFIG_SITE.local
echo "==> Generating configure/RELEASE.local & configure/CONFIG_SITE.local..."
{
    echo "# Auto-generated by ./install.sh"
    echo "SUPPORT     = ${SUPPORT_DIR}"
    echo "ASYN        = ${ASYN_DIR}"
    echo "BUSY        = ${BUSY_DIR}"
    [[ -n "$AUTOSAVE_DIR" ]] && echo "AUTOSAVE    = ${AUTOSAVE_DIR}" || echo "AUTOSAVE    ="
    [[ -n "$CALC_DIR" ]]     && echo "CALC        = ${CALC_DIR}"     || echo "CALC        ="
    [[ -n "$IOCSTATS_DIR" ]] && echo "DEVIOCSTATS = ${IOCSTATS_DIR}" || echo "DEVIOCSTATS ="
    [[ -n "$ADSUPPORT_DIR" ]] && echo "ADSUPPORT   = ${ADSUPPORT_DIR}"
    echo "EPICS_BASE  = ${EPICS_BASE_DIR}"
} > "${REPO_DIR}/configure/RELEASE.local"

{
    echo "# Auto-generated by ./install.sh"
    echo "WITH_HDF5 = ${WITH_HDF5}"
    [[ -n "$HDF5_INC_FLAGS" ]] && echo "HDF5_INCLUDE  = ${HDF5_INC_FLAGS}"
    [[ -n "$HDF5_LD_FLAGS" ]]  && echo "HDF5_LDFLAGS  = ${HDF5_LD_FLAGS}"
    [[ -n "$HDF5_LIBS_LIST" ]] && echo "HDF5_SYS_LIBS = ${HDF5_LIBS_LIST}"
} > "${REPO_DIR}/configure/CONFIG_SITE.local"

echo "    EPICS_BASE  = ${EPICS_BASE_DIR} (${EPICS_HOST_ARCH})"
echo "    ASYN        = ${ASYN_DIR}"
echo "    BUSY        = ${BUSY_DIR}"
echo "    AUTOSAVE    = ${AUTOSAVE_DIR:-<none>}"
echo "    DEVIOCSTATS = ${IOCSTATS_DIR:-<none>}"
echo "    WITH_HDF5   = ${WITH_HDF5} ${ADSUPPORT_DIR:+(ADSupport)} ${HDF5_LIBS_LIST:+(system: $HDF5_LIBS_LIST)}"

# 6. Write optional iocBoot/iocpicoscale/config.local.env if --prefix / --ip / --port passed
if [[ -n "$CFG_PREFIX" || -n "$CFG_IP" || -n "$CFG_PORT" ]]; then
    LOCAL_ENV="${REPO_DIR}/iocBoot/iocpicoscale/config.local.env"
    touch "$LOCAL_ENV"
    if [[ -n "$CFG_PREFIX" ]]; then
        # Ensure trailing colon on prefix and <= 21-char IOC_PV
        [[ "$CFG_PREFIX" != *: ]] && CFG_PREFIX="${CFG_PREFIX}:"
        IOC_PV_SHORT="${CFG_PREFIX%:}"
        IOC_PV_SHORT="${IOC_PV_SHORT:0:21}"
        grep -v -E "^PICOSCALE_(PREFIX|IOC_PV)=" "$LOCAL_ENV" > "${LOCAL_ENV}.tmp" || true
        mv "${LOCAL_ENV}.tmp" "$LOCAL_ENV"
        echo "PICOSCALE_PREFIX=\"${CFG_PREFIX}\"" >> "$LOCAL_ENV"
        echo "PICOSCALE_IOC_PV=\"${IOC_PV_SHORT}\"" >> "$LOCAL_ENV"
    fi
    if [[ -n "$CFG_IP" ]]; then
        grep -v "^PICOSCALE_IP=" "$LOCAL_ENV" > "${LOCAL_ENV}.tmp" || true
        mv "${LOCAL_ENV}.tmp" "$LOCAL_ENV"
        echo "PICOSCALE_IP=\"${CFG_IP}\"" >> "$LOCAL_ENV"
    fi
    if [[ -n "$CFG_PORT" ]]; then
        grep -v "^PICOSCALE_TCP=" "$LOCAL_ENV" > "${LOCAL_ENV}.tmp" || true
        mv "${LOCAL_ENV}.tmp" "$LOCAL_ENV"
        echo "PICOSCALE_TCP=\"${CFG_PORT}\"" >> "$LOCAL_ENV"
    fi
    [[ -n "$ADSUPPORT_DIR" ]] && echo "LD_LIBRARY_PATH=\"${ADSUPPORT_DIR}/lib/${EPICS_HOST_ARCH}:\${LD_LIBRARY_PATH:-}\"" >> "$LOCAL_ENV"
    echo "==> Wrote local runtime configuration to ${LOCAL_ENV}"
elif [[ -n "$ADSUPPORT_DIR" && ! -f "${REPO_DIR}/iocBoot/iocpicoscale/config.local.env" ]]; then
    echo "LD_LIBRARY_PATH=\"${ADSUPPORT_DIR}/lib/${EPICS_HOST_ARCH}:\${LD_LIBRARY_PATH:-}\"" > "${REPO_DIR}/iocBoot/iocpicoscale/config.local.env"
fi

# 7. Compile IOC
chmod +x "${REPO_DIR}/iocBoot/iocpicoscale/st.cmd" "${REPO_DIR}/iocBoot/iocpicoscale/start_ioc.sh"
if [[ "$DO_CLEAN" -eq 1 ]]; then
    make -C "$REPO_DIR" clean uninstall || true
fi
echo "==> Compiling picoscale IOC (-j${JOBS})..."
make -C "$REPO_DIR" -j"${JOBS}"

# 8. Optional Python ophyd-async package installation
if [[ "$INSTALL_PYTHON" -eq 1 ]]; then
    echo "==> Installing picoscale-ophyd-async into $(command -v python3)..."
    python3 -m pip install -e "${REPO_DIR}/python"
fi

echo ""
echo "==> Build succeeded! Binary: ${REPO_DIR}/bin/${EPICS_HOST_ARCH}/picoscale"
echo "    Start IOC with: ${REPO_DIR}/iocBoot/iocpicoscale/start_ioc.sh"
