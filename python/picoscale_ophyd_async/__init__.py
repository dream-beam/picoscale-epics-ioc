"""
picoscale_ophyd_async — ophyd-async device support for the SmarAct PICOSCALE EPICS IOC.
"""

from __future__ import annotations

import numpy as np

from bluesky.protocols import Triggerable
from ophyd_async.core import (
    Array1D,
    AsyncStatus,
    Device,
    StandardReadable,
    StandardReadableFormat as Fmt,
    StrictEnum,
)
from ophyd_async.epics.core import epics_signal_r, epics_signal_rw

__all__ = [
    "PicoScaleAsync",
    "PicoScaleChannel",
    "PicoScaleHdf5IO",
    "PicoScaleStreamIO",
    "PicoScaleStreamMode",
    "PicoScaleTrigMode",
]


class PicoScaleStreamMode(StrictEnum):
    FINITE = "Finite"
    CONTINUOUS = "Continuous"


class PicoScaleTrigMode(StrictEnum):
    INTERNAL = "Internal"
    EXTERNAL = "External"


class PicoScaleChannel(StandardReadable):
    """Single interferometer channel (CH1, CH2, or CH3)."""

    def __init__(
        self,
        prefix: str,
        *,
        include_waveforms: bool = False,
        stream_stats_hinted: bool = False,
        name: str = "",
    ) -> None:
        with self.add_children_as_readables(
            Fmt.UNCACHED_SIGNAL if stream_stats_hinted else Fmt.HINTED_UNCACHED_SIGNAL
        ):
            self.pos = epics_signal_r(float, f"{prefix}POS")

        with self.add_children_as_readables(
            Fmt.HINTED_SIGNAL if stream_stats_hinted else Fmt.UNCACHED_SIGNAL
        ):
            self.mean = epics_signal_r(float, f"{prefix}MEAN")

        with self.add_children_as_readables(Fmt.UNCACHED_SIGNAL):
            self.std = epics_signal_r(float, f"{prefix}STD")
            self.pk2pk = epics_signal_r(float, f"{prefix}PK2PK")

        with self.add_children_as_readables(Fmt.CONFIG_SIGNAL):
            self.enabled = epics_signal_r(bool, f"{prefix}ENABLED")
            self.valid = epics_signal_r(bool, f"{prefix}VALID")

        self.pos_pm = epics_signal_r(int, f"{prefix}POS_PM")
        self.min = epics_signal_r(float, f"{prefix}MIN")
        self.max = epics_signal_r(float, f"{prefix}MAX")

        if include_waveforms:
            with self.add_children_as_readables(Fmt.UNCACHED_SIGNAL):
                self.waveform = epics_signal_r(Array1D[np.float64], f"{prefix}WAVEFORM")
        else:
            self.waveform = epics_signal_r(Array1D[np.float64], f"{prefix}WAVEFORM")

        self.waveform_pm = epics_signal_r(Array1D[np.float64], f"{prefix}WAVEFORM_PM")
        self.chunk = epics_signal_r(Array1D[np.float64], f"{prefix}CHUNK")

        super().__init__(name=name)


class PicoScaleStreamIO(StandardReadable):
    """High-speed (>10 kHz - 312.5+ kHz) streaming engine signals."""

    def __init__(self, prefix: str, *, include_waveforms: bool = False, name: str = "") -> None:
        self.acquire = epics_signal_rw(bool, f"{prefix}ACQUIRE")
        self.acquire_rbv = epics_signal_r(bool, f"{prefix}ACQUIRE_RBV")
        self.state_rbv = epics_signal_r(str, f"{prefix}STATE_RBV")
        self.mode = epics_signal_rw(PicoScaleStreamMode, f"{prefix}MODE")
        self.trig_mode = epics_signal_rw(PicoScaleTrigMode, f"{prefix}TRIG_MODE")
        self.rate_hz = epics_signal_rw(float, f"{prefix}RATE_HZ")
        self.filter_hz = epics_signal_rw(float, f"{prefix}FILTER_HZ")
        self.num_samples = epics_signal_rw(int, f"{prefix}NUM_SAMPLES")
        self.chunk_size = epics_signal_rw(int, f"{prefix}CHUNK_SIZE")

        with self.add_children_as_readables(Fmt.CONFIG_SIGNAL):
            self.rate_rbv = epics_signal_r(float, f"{prefix}RATE_RBV")
            self.filter_rbv = epics_signal_r(float, f"{prefix}FILTER_RBV")

        with self.add_children_as_readables(Fmt.UNCACHED_SIGNAL):
            self.samples_acquired = epics_signal_r(int, f"{prefix}SAMPLES_ACQUIRED")
            self.chunk_counter = epics_signal_r(int, f"{prefix}CHUNK_COUNTER")
            self.elapsed_s = epics_signal_r(float, f"{prefix}ELAPSED_S")
            self.effective_rate_hz = epics_signal_r(float, f"{prefix}EFFECTIVE_RATE_HZ")
            self.incomplete_buffers = epics_signal_r(int, f"{prefix}INCOMPLETE_BUFFERS")

        if include_waveforms:
            with self.add_children_as_readables(Fmt.UNCACHED_SIGNAL):
                self.time_array = epics_signal_r(Array1D[np.float64], f"{prefix}TIME_ARRAY")
        else:
            self.time_array = epics_signal_r(Array1D[np.float64], f"{prefix}TIME_ARRAY")

        super().__init__(name=name)


class PicoScaleHdf5IO(Device):
    """Built-in C++ HDF5 stream writer signals."""

    def __init__(self, prefix: str, name: str = "") -> None:
        self.enable = epics_signal_rw(bool, f"{prefix}ENABLE")
        self.file_path = epics_signal_rw(str, f"{prefix}FILE_PATH")
        self.file_name = epics_signal_rw(str, f"{prefix}FILE_NAME")
        self.file_number = epics_signal_rw(int, f"{prefix}FILE_NUMBER")
        self.auto_increment = epics_signal_rw(bool, f"{prefix}AUTO_INCREMENT")
        self.full_file_name_rbv = epics_signal_r(str, f"{prefix}FULL_FILE_NAME_RBV")
        self.captured_samples = epics_signal_r(int, f"{prefix}CAPTURED_SAMPLES")
        super().__init__(name=name)


class PicoScaleAsync(StandardReadable, Triggerable):
    """
    ophyd-async SmarAct PICOSCALE 3-Channel Interferometer.

    Parameters
    ----------
    prefix : str
        EPICS PV prefix, e.g. ``"ALSPSD:PICOSCALE15:"``.
    stream_on_trigger : bool, default True
        When True, ``trigger()`` executes a high-speed hardware-timed burst
        (`STREAM:ACQUIRE` busy-record completion). When False, ``read()``
        simply reads the instantaneous scalar positions.
    include_waveforms : bool, default False
        Include full 1D burst waveforms (`CH1..3:WAVEFORM` + `STREAM:TIME_ARRAY`)
        in ``read()`` output. (For multi-million-sample scans, prefer HDF5 mode.)
    """

    def __init__(
        self,
        prefix: str = "ALSPSD:PICOSCALE15:",
        *,
        stream_on_trigger: bool = True,
        include_waveforms: bool = False,
        name: str = "",
    ) -> None:
        self._stream_on_trigger = stream_on_trigger

        with self.add_children_as_readables(Fmt.CHILD):
            self.ch1 = PicoScaleChannel(
                f"{prefix}CH1:",
                include_waveforms=include_waveforms,
                stream_stats_hinted=stream_on_trigger,
            )
            self.ch2 = PicoScaleChannel(
                f"{prefix}CH2:",
                include_waveforms=include_waveforms,
                stream_stats_hinted=stream_on_trigger,
            )
            self.ch3 = PicoScaleChannel(
                f"{prefix}CH3:",
                include_waveforms=include_waveforms,
                stream_stats_hinted=stream_on_trigger,
            )
            self.stream = PicoScaleStreamIO(
                f"{prefix}STREAM:",
                include_waveforms=include_waveforms,
            )

        self.hdf5 = PicoScaleHdf5IO(f"{prefix}HDF5:")

        with self.add_children_as_readables(Fmt.CONFIG_SIGNAL):
            self.serial_number = epics_signal_r(str, f"{prefix}SERIAL_NUMBER")
            self.firmware_ver = epics_signal_r(str, f"{prefix}FIRMWARE_VER")

        super().__init__(name=name)

    async def configure_burst(
        self,
        *,
        rate_hz: float = 39062.5,
        num_samples: int = 40000,
        chunk_size: int = 2000,
        trig_mode: PicoScaleTrigMode = PicoScaleTrigMode.INTERNAL,
        filter_hz: float = 0.0,
        hdf5_path: str | None = None,
        hdf5_name: str = "picoscale",
    ) -> float:
        """Configure high-speed burst parameters and return actual FPGA rate (Hz)."""
        await self.stream.mode.set(PicoScaleStreamMode.FINITE)
        await self.stream.trig_mode.set(trig_mode)
        await self.stream.num_samples.set(num_samples)
        await self.stream.chunk_size.set(chunk_size)
        await self.stream.filter_hz.set(filter_hz)
        await self.stream.rate_hz.set(rate_hz)

        if hdf5_path is not None:
            await self.hdf5.file_path.set(hdf5_path)
            await self.hdf5.file_name.set(hdf5_name)
            await self.hdf5.enable.set(True)
        else:
            await self.hdf5.enable.set(False)

        return await self.stream.rate_rbv.get_value()

    @AsyncStatus.wrap
    async def trigger(self) -> None:
        if not self._stream_on_trigger:
            return
        await self.stream.acquire.set(True, wait=True, timeout=None)
