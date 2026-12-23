# SmarAct PICOSCALE High-Speed Async EPICS IOC & `ophyd-async` Driver

A complete, from-scratch EPICS 7 C++ rewrite of the **SmarAct PICOSCALE 3-Channel Interferometer** IOC (`TCP 55555`), built for **high-rate asynchronous streaming (`>10 kHz` up to `312.5+ kHz`)**, simultaneous single-position `caget` monitoring, direct C++ HDF5 streaming, and native **Bluesky / `ophyd-async`** integration.

---

## Fork Origin & How This Repository Differs

This repository (`dream-beam/picoscale-epics-ioc`) is a fork of [allanbugyi/SMARACT_PICOSCALE_IOC](https://github.com/allanbugyi/SMARACT_PICOSCALE_IOC) (originally developed at LNLS by Allan S. B. Bugyi, with subsequent updates by [gabadinho](https://github.com/gabadinho/SMARACT_PICOSCALE_IOC)).

While it retains the upstream SmarAct Sensor Interface (`SA_SI`) C headers/libraries (`vendor/`) and manuals (`docs/`), **the entire C++ `asynPortDriver`, EPICS database, build/install system, and Python client layer have been rewritten from scratch** at the Advanced Light Source (LBNL) to resolve critical data-type, concurrency, and rate limitations in the original IOC:

| Feature / Behavior | Upstream `SMARACT_PICOSCALE_IOC` | This Fork (`dream-beam/picoscale-epics-ioc`) |
| :--- | :--- | :--- |
| **48-bit Position Precision** | Stored PICOSCALE's signed **48-bit** picometer value in `asynParamInt32` (`epicsInt32`), overflowing every **`±2.147 mm`** (`±2^31 pm`) or losing resolution via `SCALEPOS` dividers. | Unpacks uncompressed `SA_SI_INT48_DTYPE` (`SA_SI_NO_COMPRESSION_MODE`) into native **64-bit `int64_t` picometers (`pm`)** and **IEEE-754 `float64` micrometers (`um`)** — exact to `1 pm` across `±4.5 m` with zero wraparound. |
| **Asynchronous Execution** | Ran streaming loops **synchronously inside `writeInt32()` while holding the `asynPortDriver` lock**, freezing all PV access until the stream ended and lacking EPICS put-callback completion. | Dedicated high-priority C++ streaming thread with a true EPICS **`busy` record (`STREAM:ACQUIRE`)** — supports standard async put-callback completion (`caput -c`, `pyepics` `put(..., wait=True)`, and `ophyd-async`). |
| **`caget` During Streaming** | Blocked during streaming (and PICOSCALE hardware allows only **one** TCP client on port `55555`, preventing a second script from polling). | Single IOC handles both seamlessly: polls all 3 channels in `~1 ms` when idle (`SA_PS_SYS_POSITION_ALL_CH_PROP`), and updates `CH{1..3}:POS` at `~50 Hz` directly from incoming stream buffers during `150+ kHz` acquisition. |
| **`>10 kHz` High-Rate Data** | Pushed individual scalar callbacks, saturating EPICS at high rates. | Transfers contiguous `DOUBLE` (`um`) & `INT64` (`pm`) **waveforms** (up to `1,000,000` samples/ch), live per-chunk waveforms (`CHUNK`), Welford burst statistics (`MEAN`, `STD`, `MIN`, `MAX`, `PK2PK`), and **direct C++ HDF5 streaming** (`>156 kHz × 3 ch` tested with `0` dropped buffers). |
| **Triggering** | Software start only. | Both **`Internal`** (immediate software start) and **`External`** (PICOSCALE hardware trigger input with post-trigger frame count). |
| **Build & Bluesky Support** | Manual `RELEASE` edits for EPICS 3.14; no Python package. | Auto-detecting `./install.sh` (EPICS 7 + QSRV/PVA, synApps, optional HDF5), env-var IP/prefix config (no recompile needed), and pip-installable **`picoscale-ophyd-async`**. |

---

## Installation

### Prerequisites
- **EPICS Base 7.0+** (includes `int64in`, `INT64` waveforms, and QSRV PVAccess server)
- **EPICS Support Modules:** `asyn` (`>= R4-40`), `busy`, and optionally `autosave`, `calc`, `iocStats`
- **HDF5 C Library *(optional, auto-detected)*:** either `areaDetector/ADSupport` or `sudo apt install libhdf5-dev`

### Clone & Build

```bash
git clone https://github.com/dream-beam/picoscale-epics-ioc.git
cd picoscale-epics-ioc

# Auto-detects EPICS Base, synApps modules, and HDF5; sets default prefix & IP:
./install.sh \
    --prefix "ALSPSD:PICOSCALE15:" \
    --ip "192.168.10.15" \
    --install-python
```

If EPICS Base or synApps are installed in non-standard paths:

```bash
./install.sh \
    --epics-base /path/to/epics/base \
    --support-dir /path/to/epics/support \
    --prefix "BL531:PICO1:" \
    --ip "192.168.1.50"
```

> **Change Prefix or IP Anytime Without Recompiling:** Runtime settings are read from `iocBoot/iocpicoscale/config.local.env` (or environment variables `PICOSCALE_PREFIX`, `PICOSCALE_IP`, `PICOSCALE_TCP`, `PICOSCALE_POLL_MS`, `PICOSCALE_MAX_SAMPLES`) at IOC startup.

### Start the IOC

```bash
./iocBoot/iocpicoscale/start_ioc.sh
```

---

## Asynchronous Usage Examples

> **Note on PICOSCALE Hardware Sample Rates:** The PICOSCALE FPGA derives streaming frame rates from `10 MHz / 2^N` (e.g., `9765.625`, `19531.25`, `39062.5`, `78125`, `156250`, `312500 Hz`). When you write any target frequency to `STREAM:RATE_HZ`, `STREAM:RATE_RBV` immediately reports the exact FPGA frequency selected.

### 1. Plain EPICS (CLI & Python `aioca` / `pyepics` Without Bluesky)

#### A. Command-Line Async Burst (`caput -c`) + Concurrent `caget`
Because `$(P)STREAM:ACQUIRE` is backed by an EPICS `busy` record, `caput -c` starts the stream asynchronously on the IOC and waits via EPICS put-callback notification (zero client polling) until all samples, waveforms, statistics, and optional HDF5 writes are finished:

```bash
export EPICS_CA_MAX_ARRAY_BYTES=50000000

# Configure a 1-second burst at 156.25 kHz (156,250 samples x 3 channels)
caput ALSPSD:PICOSCALE15:STREAM:MODE "Finite"
caput ALSPSD:PICOSCALE15:STREAM:TRIG_MODE "Internal"
caput ALSPSD:PICOSCALE15:STREAM:RATE_HZ 156250
caput ALSPSD:PICOSCALE15:STREAM:CHUNK_SIZE 4096
caput ALSPSD:PICOSCALE15:STREAM:NUM_SAMPLES 156250

# Optional: also stream full-precision um (float64) + pm (int64) datasets directly to HDF5
caput -S ALSPSD:PICOSCALE15:HDF5:FILE_PATH "/tmp"
caput -S ALSPSD:PICOSCALE15:HDF5:FILE_NAME "picoscale_run"
caput ALSPSD:PICOSCALE15:HDF5:ENABLE 1

# Launch a single-position caget in the middle of the 156.25 kHz acquisition (never blocks!)
(sleep 0.4 && caget -f 6 ALSPSD:PICOSCALE15:STREAM:STATE_RBV ALSPSD:PICOSCALE15:CH2:POS) &

# Trigger burst and wait asynchronously for EPICS busy-record completion:
caput -c -w 10 ALSPSD:PICOSCALE15:STREAM:ACQUIRE 1

# Read burst summary statistics, waveform length, and HDF5 output path:
caget -f 6 ALSPSD:PICOSCALE15:STREAM:RATE_RBV \
           ALSPSD:PICOSCALE15:STREAM:SAMPLES_ACQUIRED \
           ALSPSD:PICOSCALE15:STREAM:INCOMPLETE_BUFFERS \
           ALSPSD:PICOSCALE15:CH2:MEAN \
           ALSPSD:PICOSCALE15:CH2:STD \
           ALSPSD:PICOSCALE15:CH2:PK2PK
caget -S ALSPSD:PICOSCALE15:HDF5:FULL_FILE_NAME_RBV
caget -# 10 -f 6 ALSPSD:PICOSCALE15:CH2:WAVEFORM
```

#### B. Plain Async Python (`aioca`) Without Bluesky
```python
import asyncio
from aioca import caput, caget

P = "ALSPSD:PICOSCALE15:"

async def capture_burst():
    await caput(f"{P}STREAM:RATE_HZ", 39062.5, wait=True)
    await caput(f"{P}STREAM:NUM_SAMPLES", 40000, wait=True)

    # Non-blocking async put-callback wait while IOC acquires 40,000 frames at 39.0625 kHz:
    # Meanwhile, other coroutines can freely caget live positions or move stages!
    acq_task = asyncio.create_task(caput(f"{P}STREAM:ACQUIRE", 1, wait=True, timeout=10.0))

    await asyncio.sleep(0.3)
    live_pos = await caget(f"{P}CH2:POS")
    print(f"Mid-burst live CH2 position: {live_pos:.6f} um")

    await acq_task
    wf_ch2, t_s, rate_hz = await asyncio.gather(
        caget(f"{P}CH2:WAVEFORM"),
        caget(f"{P}STREAM:TIME_ARRAY"),
        caget(f"{P}STREAM:RATE_RBV"),
    )
    print(f"Done! Acquired {len(wf_ch2)} samples at {rate_hz} Hz (mean={wf_ch2.mean():.6f} um)")

asyncio.run(capture_burst())
```

---

### 2. Bluesky + `ophyd-async`

Install the included Python package into your Bluesky environment:

```bash
pip install -e ./python
```

#### A. High-Rate (`>10 kHz`) Async Burst Acquisition in Bluesky Plans
When `stream_on_trigger=True`, `pico.trigger()` awaits `STREAM:ACQUIRE` (`busy` record completion), and `pico.read()` returns per-burst statistics (`mean`, `std`, `pk2pk`) plus full 1D numpy waveforms (`ch1/2/3.waveform` and `stream.time_array`) when `include_waveforms=True`:

```python
from bluesky import RunEngine
import bluesky.plans as bp
import bluesky.plan_stubs as bps
from ophyd_async.core import init_devices
from picoscale_ophyd_async import PicoScaleAsync, PicoScaleTrigMode

RE = RunEngine({})

with init_devices():
    pico = PicoScaleAsync(
        "ALSPSD:PICOSCALE15:",
        stream_on_trigger=True,
        include_waveforms=True,
        name="pico",
    )

# Configure 39.0625 kHz burst (20,000 samples = 0.512 s per trigger):
RE(bps.wait_for([
    lambda: pico.configure_burst(
        rate_hz=39062.5,
        num_samples=20000,
        chunk_size=2000,
        trig_mode=PicoScaleTrigMode.INTERNAL,
        # Optional direct C++ HDF5 streaming for multi-million-sample runs:
        # hdf5_path="/tmp/pico_scans",
        # hdf5_name="scan01",
    )
]))

# Acquire 3 consecutive high-speed bursts inside a standard Bluesky plan:
RE(bp.count([pico], num=3))
```

#### B. Fast Single-Position Step Scans (`stream_on_trigger=False`)
If you also want a lightweight `ophyd-async` readable that simply reads the instantaneous `CH1..3:POS` (`um`) scalars during conventional motor step scans (without starting a stream burst):

```python
with init_devices():
    pico_pos = PicoScaleAsync(
        "ALSPSD:PICOSCALE15:",
        stream_on_trigger=False,
        include_waveforms=False,
        name="pico_pos",
    )

# Reads instantaneous pico_pos-ch1-pos, pico_pos-ch2-pos, pico_pos-ch3-pos at each motor step:
# RE(bp.scan([pico_pos], stage_motor, -1.0, 1.0, 51))
```

---

## Complete PV Reference (`P = ALSPSD:PICOSCALE15:`)

### Device Status & Idle Polling
| PV | Type | Description |
| :--- | :--- | :--- |
| `$(P)CONNECTED` | `bi` | `Connected` / `Disconnected` (`TCP 55555`) |
| `$(P)LASER_STABLE` | `bi` | PICOSCALE reference laser stability (`Stable` / `Unstable`) |
| `$(P)SERIAL_NUMBER` | `stringin` | Device serial number (e.g. `PSC-00000210`) |
| `$(P)FIRMWARE_VER` | `stringin` | Firmware version string (e.g. `2.3.1`) |
| `$(P)POLL_PERIOD_MS` | `ao` | Idle single-position poll period (`ms`, default `20.0`) |
| `$(P)POLL_TIME_MS` | `ai` | Measured 3-channel poll roundtrip (`~1 ms`) |
| `$(P)LAST_ERROR` | `waveform` (`CHAR`) | Last driver / SDK status message (`OK` when healthy) |

### Per-Channel Position, Statistics & Waveforms (`CH = 1, 2, 3`)
| PV | Type | Description |
| :--- | :--- | :--- |
| `$(P)CH{1..3}:POS` (`POS_UM`) | `ai` | Live position in **`um`** (`float64`, updated idle & mid-stream) |
| `$(P)CH{1..3}:POS_MM` / `POS_M` | `ai` | Live position in `mm` / `m` |
| `$(P)CH{1..3}:POS_PM` | `int64in` | Exact 64-bit signed position in **`pm`** |
| `$(P)CH{1..3}:ENABLED` / `VALID` | `bi` | Channel enabled & interferometer signal validity |
| `$(P)CH{1..3}:MEAN`, `STD`, `MIN`, `MAX`, `PK2PK` | `ai` | Per-burst statistics in `um` (computed in C++ over all samples) |
| `$(P)CH{1..3}:WAVEFORM` | `waveform` (`DOUBLE`) | Full-burst position array in `um` (`.NORD` = samples acquired) |
| `$(P)CH{1..3}:WAVEFORM_PM` | `waveform` (`INT64`) | Full-burst exact 64-bit position array in `pm` |
| `$(P)CH{1..3}:CHUNK` | `waveform` (`DOUBLE`) | Live per-chunk array (`um`), updated continuously during streaming |

### High-Speed Stream Engine & HDF5 Writer
| PV | Type | Description |
| :--- | :--- | :--- |
| `$(P)STREAM:ACQUIRE` / `ACQUIRE_RBV` | `busy` / `bi` | Start (`1`) / Stop (`0`) stream with async put-callback completion |
| `$(P)STREAM:STATE_RBV` | `mbbi` | `Idle`, `Armed`, `Acquiring`, `Stopping`, `Error` |
| `$(P)STREAM:MODE` | `mbbo` | `Finite` (`NUM_SAMPLES` burst) or `Continuous` |
| `$(P)STREAM:TRIG_MODE` | `mbbo` | `Internal` (software) or `External` (hardware trigger input) |
| `$(P)STREAM:RATE_HZ` / `RATE_RBV` | `ao` / `ai` | Requested vs. actual FPGA frame rate (`Hz`) |
| `$(P)STREAM:FILTER_HZ` / `FILTER_RBV` | `ao` / `ai` | Digital low-pass filter rate (`0 = Auto` match `RATE_HZ`) |
| `$(P)STREAM:NUM_SAMPLES` | `longout` | Target samples per channel in `Finite` mode |
| `$(P)STREAM:CHUNK_SIZE` | `longout` | Frames aggregated per stream buffer chunk (`32..65536`) |
| `$(P)STREAM:SAMPLES_ACQUIRED` | `int64in` | Total frames acquired in current/last run |
| `$(P)STREAM:CHUNK_COUNTER` | `int64in` | Stream chunks received |
| `$(P)STREAM:ELAPSED_S` / `EFFECTIVE_RATE_HZ` | `ai` | Wall-clock burst duration (`s`) and effective throughput (`Hz`) |
| `$(P)STREAM:INCOMPLETE_BUFFERS` | `longin` | Count of incomplete/overflow buffers (`0` = lossless) |
| `$(P)STREAM:TIME_ARRAY` | `waveform` (`DOUBLE`) | Sample timestamps `0, dt, 2*dt, ...` (`s`) |
| `$(P)HDF5:ENABLE` | `bo` | Enable direct C++ HDF5 streaming (`Disable` / `Enable`) |
| `$(P)HDF5:FILE_PATH` / `FILE_NAME` | `waveform` (`CHAR`) | Output directory and base filename |
| `$(P)HDF5:FILE_NUMBER` / `AUTO_INCREMENT` | `longout` / `bo` | Sequence number & auto-increment toggle |
| `$(P)HDF5:FULL_FILE_NAME_RBV` | `waveform` (`CHAR`) | Full path of written `.h5` file (`/ch{1..3}_pos_um`, `/ch{1..3}_pos_pm`) |
| `$(P)HDF5:CAPTURED_SAMPLES` | `int64in` | Total samples flushed to HDF5 |
