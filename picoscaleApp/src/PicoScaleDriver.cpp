/*
 * PicoScaleDriver.cpp
 *
 * High-Speed Async Streaming & Single-Position EPICS Driver for the
 * SmarAct PICOSCALE Interferometer (TCP port 55555).
 *
 * Key Features:
 *   1. True 48-bit -> 64-bit signed picometer path (SA_SI_INT48_DTYPE unpacked
 *      with SA_SI_NO_COMPRESSION_MODE into native int64_t picometers and
 *      53-bit-significand IEEE-754 double micrometers — zero 32-bit +/-2.147 mm
 *      wraparound or delta-compression reference loss).
 *   2. Dual-mode non-blocking architecture over PICOSCALE's single TCP session:
 *      - Idle mode: single-packet 3-channel reads (~1 ms roundtrip) for caget/camonitor.
 *      - High-speed streaming mode (>10 kHz up to 312.5+ kHz x 3 channels):
 *        dedicated C++ thread acquires contiguous int64_t buffers and updates
 *        scalar CH1..3:POS PVs at ~50 Hz from live stream frames so caget never stalls.
 *   3. Native ophyd-async / Bluesky compatibility:
 *      - EPICS busy-record completion on STREAM:ACQUIRE.
 *      - Full-burst waveforms, live chunk waveforms, on-the-fly Welford statistics,
 *        Internal or External hardware triggering, and optional C++ HDF5 streaming.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <ctime>
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>

#include <epicsEvent.h>
#include <epicsExit.h>
#include <epicsMutex.h>
#include <epicsString.h>
#include <epicsThread.h>
#include <epicsTime.h>
#include <epicsTypes.h>
#include <iocsh.h>
#include <asynPortDriver.h>
#include <epicsExport.h>

#ifndef PICOSCALE_WITH_HDF5
#define PICOSCALE_WITH_HDF5 1
#endif

#if PICOSCALE_WITH_HDF5
#include <hdf5.h>
#endif

#include "SmarActSI.h"
#include "SmarActSIConstants.h"
#include "SmarActSIConstants_PS.h"

#define NUM_PS_CHANNELS 3

// Device-level parameters (addr 0)
#define PSConnectedString          "PS_CONNECTED"
#define PSLaserStableString        "PS_LASER_STABLE"
#define PSSerialNumberString       "PS_SERIAL_NUMBER"
#define PSFirmwareVerString        "PS_FIRMWARE_VER"
#define PSPollPeriodMSString       "PS_POLL_PERIOD_MS"
#define PSPollTimeMSString         "PS_POLL_TIME_MS"
#define PSLastErrorString          "PS_LAST_ERROR"

// Per-channel scalar + burst statistics + array parameters (addr 0..2 -> CH1..3)
#define PSChEnabledString          "PS_CH_ENABLED"
#define PSChValidString            "PS_CH_VALID"
#define PSChPosPMString            "PS_CH_POS_PM"
#define PSChPosUMString            "PS_CH_POS_UM"
#define PSChPosMMString            "PS_CH_POS_MM"
#define PSChPosMString             "PS_CH_POS_M"
#define PSChMeanUMString           "PS_CH_MEAN_UM"
#define PSChStdUMString            "PS_CH_STD_UM"
#define PSChMinUMString            "PS_CH_MIN_UM"
#define PSChMaxUMString            "PS_CH_MAX_UM"
#define PSChPk2PkUMString          "PS_CH_PK2PK_UM"
#define PSChWaveformUMString       "PS_CH_WAVEFORM_UM"
#define PSChWaveformPMString       "PS_CH_WAVEFORM_PM"
#define PSChChunkUMString          "PS_CH_CHUNK_UM"

// High-speed streaming engine parameters (addr 0)
#define PSStreamAcquireString      "PS_STREAM_ACQUIRE"
#define PSStreamStateString        "PS_STREAM_STATE"
#define PSStreamModeString         "PS_STREAM_MODE"
#define PSStreamTrigModeString     "PS_STREAM_TRIG_MODE"
#define PSStreamRateHzString       "PS_STREAM_RATE_HZ"
#define PSStreamRateRbvString      "PS_STREAM_RATE_RBV"
#define PSStreamFilterHzString     "PS_STREAM_FILTER_HZ"
#define PSStreamFilterRbvString    "PS_STREAM_FILTER_RBV"
#define PSStreamNumSamplesString   "PS_STREAM_NUM_SAMPLES"
#define PSStreamChunkSizeString    "PS_STREAM_CHUNK_SIZE"
#define PSStreamSamplesAcqString   "PS_STREAM_SAMPLES_ACQ"
#define PSStreamChunkCountString   "PS_STREAM_CHUNK_COUNT"
#define PSStreamElapsedSString     "PS_STREAM_ELAPSED_S"
#define PSStreamEffRateHzString    "PS_STREAM_EFF_RATE_HZ"
#define PSStreamIncompleteString   "PS_STREAM_INCOMPLETE"
#define PSStreamTimeArrayString    "PS_STREAM_TIME_ARRAY"

// Built-in C++ HDF5 stream writer parameters (addr 0)
#define PSHdf5EnableString         "PS_HDF5_ENABLE"
#define PSHdf5FilePathString       "PS_HDF5_FILE_PATH"
#define PSHdf5FileNameString       "PS_HDF5_FILE_NAME"
#define PSHdf5FileNumberString     "PS_HDF5_FILE_NUMBER"
#define PSHdf5AutoIncString        "PS_HDF5_AUTO_INC"
#define PSHdf5FullNameString       "PS_HDF5_FULL_NAME"
#define PSHdf5CapturedString       "PS_HDF5_CAPTURED"

enum StreamState {
    STREAM_IDLE      = 0,
    STREAM_ARMED     = 1,
    STREAM_ACQUIRING = 2,
    STREAM_STOPPING  = 3,
    STREAM_ERROR     = 4
};

enum StreamMode {
    MODE_FINITE     = 0,
    MODE_CONTINUOUS = 1
};

enum TrigMode {
    TRIG_INTERNAL = 0,
    TRIG_EXTERNAL = 1
};

struct Hdf5StreamContext {
    uint64_t writtenSamples = 0;
    std::string fullPath;

#if PICOSCALE_WITH_HDF5
    hid_t fileId   = -1;
    hid_t dsetUm[NUM_PS_CHANNELS] = {-1, -1, -1};
    hid_t dsetPm[NUM_PS_CHANNELS] = {-1, -1, -1};

    bool open(const std::string &path, double sampleRateHz, double filterRateHz,
              const std::string &serial, const std::string &fw, int trigMode, size_t chunkLen) {
        close();
        fullPath = path;
        fileId = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, H5P_DEFAULT);
        if (fileId < 0) return false;

        hsize_t initDims[1]  = {0};
        hsize_t maxDims[1]   = {H5S_UNLIMITED};
        hsize_t chunkDims[1] = {std::max<hsize_t>(1024, chunkLen)};

        for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
            hid_t space = H5Screate_simple(1, initDims, maxDims);
            hid_t cparms = H5Pcreate(H5P_DATASET_CREATE);
            H5Pset_chunk(cparms, 1, chunkDims);

            char nameUm[32], namePm[32];
            snprintf(nameUm, sizeof(nameUm), "ch%d_pos_um", ch + 1);
            snprintf(namePm, sizeof(namePm), "ch%d_pos_pm", ch + 1);

            dsetUm[ch] = H5Dcreate2(fileId, nameUm, H5T_NATIVE_DOUBLE, space, H5P_DEFAULT, cparms, H5P_DEFAULT);
            dsetPm[ch] = H5Dcreate2(fileId, namePm, H5T_NATIVE_INT64,  space, H5P_DEFAULT, cparms, H5P_DEFAULT);

            H5Pclose(cparms);
            H5Sclose(space);
            if (dsetUm[ch] < 0 || dsetPm[ch] < 0) {
                close();
                return false;
            }
        }

        auto writeScalarF64Attr = [&](const char *attrName, double val) {
            hid_t aspace = H5Screate(H5S_SCALAR);
            hid_t attr = H5Acreate2(fileId, attrName, H5T_NATIVE_DOUBLE, aspace, H5P_DEFAULT, H5P_DEFAULT);
            if (attr >= 0) { H5Awrite(attr, H5T_NATIVE_DOUBLE, &val); H5Aclose(attr); }
            H5Sclose(aspace);
        };
        auto writeStrAttr = [&](const char *attrName, const std::string &val) {
            hid_t aspace = H5Screate(H5S_SCALAR);
            hid_t atype = H5Tcopy(H5T_C_S1);
            H5Tset_size(atype, std::max<size_t>(1, val.size() + 1));
            hid_t attr = H5Acreate2(fileId, attrName, atype, aspace, H5P_DEFAULT, H5P_DEFAULT);
            if (attr >= 0) { H5Awrite(attr, atype, val.c_str()); H5Aclose(attr); }
            H5Tclose(atype);
            H5Sclose(aspace);
        };

        epicsTimeStamp nowTs;
        epicsTimeGetCurrent(&nowTs);
        double unixEpoch = static_cast<double>(nowTs.secPastEpoch) + 631152000.0 + nowTs.nsec * 1e-9;

        writeScalarF64Attr("sample_rate_hz", sampleRateHz);
        writeScalarF64Attr("filter_rate_hz", filterRateHz);
        writeScalarF64Attr("start_timestamp_unix", unixEpoch);
        writeStrAttr("serial_number", serial);
        writeStrAttr("firmware_version", fw);
        writeStrAttr("trigger_mode", trigMode == TRIG_EXTERNAL ? "External" : "Internal");
        writeStrAttr("units_um", "micrometer (1e-6 m)");
        writeStrAttr("units_pm", "picometer (1e-12 m, native 48-bit signed)");
        return true;
    }

    bool appendChunk(const double * const umCols[NUM_PS_CHANNELS],
                     const int64_t * const pmCols[NUM_PS_CHANNELS],
                     size_t nFrames) {
        if (fileId < 0 || nFrames == 0) return false;
        hsize_t newSize[1] = {static_cast<hsize_t>(writtenSamples) + static_cast<hsize_t>(nFrames)};
        hsize_t offset[1]  = {static_cast<hsize_t>(writtenSamples)};
        hsize_t count[1]   = {static_cast<hsize_t>(nFrames)};
        hid_t memSpace = H5Screate_simple(1, count, nullptr);

        for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
            H5Dset_extent(dsetUm[ch], newSize);
            hid_t fspaceUm = H5Dget_space(dsetUm[ch]);
            H5Sselect_hyperslab(fspaceUm, H5S_SELECT_SET, offset, nullptr, count, nullptr);
            H5Dwrite(dsetUm[ch], H5T_NATIVE_DOUBLE, memSpace, fspaceUm, H5P_DEFAULT, umCols[ch]);
            H5Sclose(fspaceUm);

            H5Dset_extent(dsetPm[ch], newSize);
            hid_t fspacePm = H5Dget_space(dsetPm[ch]);
            H5Sselect_hyperslab(fspacePm, H5S_SELECT_SET, offset, nullptr, count, nullptr);
            H5Dwrite(dsetPm[ch], H5T_NATIVE_INT64, memSpace, fspacePm, H5P_DEFAULT, pmCols[ch]);
            H5Sclose(fspacePm);
        }

        H5Sclose(memSpace);
        writtenSamples = static_cast<uint64_t>(newSize[0]);
        return true;
    }

    void close() {
        for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
            if (dsetUm[ch] >= 0) { H5Dclose(dsetUm[ch]); dsetUm[ch] = -1; }
            if (dsetPm[ch] >= 0) { H5Dclose(dsetPm[ch]); dsetPm[ch] = -1; }
        }
        if (fileId >= 0) {
            H5Fflush(fileId, H5F_SCOPE_GLOBAL);
            H5Fclose(fileId);
            fileId = -1;
        }
        writtenSamples = 0;
    }
#else
    bool open(const std::string &, double, double, const std::string &, const std::string &, int, size_t) {
        return false;
    }
    bool appendChunk(const double * const [NUM_PS_CHANNELS], const int64_t * const [NUM_PS_CHANNELS], size_t) {
        return false;
    }
    void close() {}
#endif
};

class PicoScaleDriver : public asynPortDriver {
public:
    PicoScaleDriver(const char *portName, const char *ipAddr, int tcpPort,
                    double pollPeriodMs, int maxWaveformSamples);
    ~PicoScaleDriver() override;

    asynStatus writeInt32(asynUser *pasynUser, epicsInt32 value) override;
    asynStatus writeFloat64(asynUser *pasynUser, epicsFloat64 value) override;
    asynStatus readFloat64Array(asynUser *pasynUser, epicsFloat64 *value, size_t nElements, size_t *nIn) override;
    asynStatus readInt64Array(asynUser *pasynUser, epicsInt64 *value, size_t nElements, size_t *nIn) override;

    void monitorTask();
    void streamTask();
    void shutdown();

private:
    bool connectDeviceLocked();
    void disconnectDeviceLocked();
    void recordErrorLocked(unsigned int code, const char *context);
    void applyRatePreview();

    std::string locator_;
    size_t maxWaveformSamples_;
    epicsMutex ioMutex_;
    epicsEvent startStreamEvent_;

    SA_SI_Handle handle_;
    bool connected_;
    bool fullAccess_;
    std::atomic<bool> shuttingDown_;
    std::atomic<bool> streamingActive_;
    std::atomic<bool> stopRequested_;

    std::string serialStr_;
    std::string fwStr_;

    std::vector<epicsFloat64> wfUm_[NUM_PS_CHANNELS];
    std::vector<epicsInt64>   wfPm_[NUM_PS_CHANNELS];
    std::vector<epicsFloat64> wfTime_;
    size_t validWfLen_;

    std::vector<epicsFloat64> chunkUm_[NUM_PS_CHANNELS];
    size_t validChunkLen_;

    int pConnected_, pLaserStable_, pSerialNumber_, pFirmwareVer_;
    int pPollPeriodMS_, pPollTimeMS_, pLastError_;

    int pChEnabled_, pChValid_, pChPosPM_, pChPosUM_, pChPosMM_, pChPosM_;
    int pChMeanUM_, pChStdUM_, pChMinUM_, pChMaxUM_, pChPk2PkUM_;
    int pChWaveformUM_, pChWaveformPM_, pChChunkUM_;

    int pStreamAcquire_, pStreamState_, pStreamMode_, pStreamTrigMode_;
    int pStreamRateHz_, pStreamRateRbv_, pStreamFilterHz_, pStreamFilterRbv_;
    int pStreamNumSamples_, pStreamChunkSize_;
    int pStreamSamplesAcq_, pStreamChunkCount_, pStreamElapsedS_, pStreamEffRateHz_, pStreamIncomplete_;
    int pStreamTimeArray_;

    int pHdf5Enable_, pHdf5FilePath_, pHdf5FileName_, pHdf5FileNumber_, pHdf5AutoInc_, pHdf5FullName_, pHdf5Captured_;
};

static const char *driverName = "PicoScaleDriver";

static void monitorThreadC(void *drvPvt) {
    static_cast<PicoScaleDriver *>(drvPvt)->monitorTask();
}

static void streamThreadC(void *drvPvt) {
    static_cast<PicoScaleDriver *>(drvPvt)->streamTask();
}

static void exitHandlerC(void *drvPvt) {
    static_cast<PicoScaleDriver *>(drvPvt)->shutdown();
}

PicoScaleDriver::PicoScaleDriver(const char *portName, const char *ipAddr, int tcpPort,
                                 double pollPeriodMs, int maxWaveformSamples)
    : asynPortDriver(
          portName,
          NUM_PS_CHANNELS,
          asynInt32Mask | asynInt64Mask | asynFloat64Mask | asynOctetMask |
              asynFloat64ArrayMask | asynInt64ArrayMask | asynDrvUserMask,
          asynInt32Mask | asynInt64Mask | asynFloat64Mask | asynOctetMask |
              asynFloat64ArrayMask | asynInt64ArrayMask,
          ASYN_MULTIDEVICE | ASYN_CANBLOCK,
          1, 0, 0),
      maxWaveformSamples_(maxWaveformSamples > 1024 ? static_cast<size_t>(maxWaveformSamples) : 1000000),
      handle_(0),
      connected_(false),
      fullAccess_(false),
      shuttingDown_(false),
      streamingActive_(false),
      stopRequested_(false),
      validWfLen_(0),
      validChunkLen_(0)
{
    char locBuf[256];
    snprintf(locBuf, sizeof(locBuf), "network:%s:%d", ipAddr, tcpPort > 0 ? tcpPort : 55555);
    locator_ = locBuf;

    for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
        wfUm_[ch].reserve(std::min<size_t>(maxWaveformSamples_, 131072));
        wfPm_[ch].reserve(std::min<size_t>(maxWaveformSamples_, 131072));
        chunkUm_[ch].resize(65536, 0.0);
    }
    wfTime_.reserve(std::min<size_t>(maxWaveformSamples_, 131072));

    createParam(PSConnectedString,        asynParamInt32,        &pConnected_);
    createParam(PSLaserStableString,      asynParamInt32,        &pLaserStable_);
    createParam(PSSerialNumberString,     asynParamOctet,        &pSerialNumber_);
    createParam(PSFirmwareVerString,      asynParamOctet,        &pFirmwareVer_);
    createParam(PSPollPeriodMSString,     asynParamFloat64,      &pPollPeriodMS_);
    createParam(PSPollTimeMSString,       asynParamFloat64,      &pPollTimeMS_);
    createParam(PSLastErrorString,        asynParamOctet,        &pLastError_);

    createParam(PSChEnabledString,        asynParamInt32,        &pChEnabled_);
    createParam(PSChValidString,          asynParamInt32,        &pChValid_);
    createParam(PSChPosPMString,          asynParamInt64,        &pChPosPM_);
    createParam(PSChPosUMString,          asynParamFloat64,      &pChPosUM_);
    createParam(PSChPosMMString,          asynParamFloat64,      &pChPosMM_);
    createParam(PSChPosMString,           asynParamFloat64,      &pChPosM_);
    createParam(PSChMeanUMString,         asynParamFloat64,      &pChMeanUM_);
    createParam(PSChStdUMString,          asynParamFloat64,      &pChStdUM_);
    createParam(PSChMinUMString,          asynParamFloat64,      &pChMinUM_);
    createParam(PSChMaxUMString,          asynParamFloat64,      &pChMaxUM_);
    createParam(PSChPk2PkUMString,        asynParamFloat64,      &pChPk2PkUM_);
    createParam(PSChWaveformUMString,     asynParamFloat64Array, &pChWaveformUM_);
    createParam(PSChWaveformPMString,     asynParamInt64Array,   &pChWaveformPM_);
    createParam(PSChChunkUMString,        asynParamFloat64Array, &pChChunkUM_);

    createParam(PSStreamAcquireString,    asynParamInt32,        &pStreamAcquire_);
    createParam(PSStreamStateString,      asynParamInt32,        &pStreamState_);
    createParam(PSStreamModeString,       asynParamInt32,        &pStreamMode_);
    createParam(PSStreamTrigModeString,   asynParamInt32,        &pStreamTrigMode_);
    createParam(PSStreamRateHzString,     asynParamFloat64,      &pStreamRateHz_);
    createParam(PSStreamRateRbvString,    asynParamFloat64,      &pStreamRateRbv_);
    createParam(PSStreamFilterHzString,   asynParamFloat64,      &pStreamFilterHz_);
    createParam(PSStreamFilterRbvString,  asynParamFloat64,      &pStreamFilterRbv_);
    createParam(PSStreamNumSamplesString, asynParamInt32,        &pStreamNumSamples_);
    createParam(PSStreamChunkSizeString,  asynParamInt32,        &pStreamChunkSize_);
    createParam(PSStreamSamplesAcqString, asynParamInt64,        &pStreamSamplesAcq_);
    createParam(PSStreamChunkCountString, asynParamInt64,        &pStreamChunkCount_);
    createParam(PSStreamElapsedSString,   asynParamFloat64,      &pStreamElapsedS_);
    createParam(PSStreamEffRateHzString,  asynParamFloat64,      &pStreamEffRateHz_);
    createParam(PSStreamIncompleteString, asynParamInt32,        &pStreamIncomplete_);
    createParam(PSStreamTimeArrayString,  asynParamFloat64Array, &pStreamTimeArray_);

    createParam(PSHdf5EnableString,       asynParamInt32,        &pHdf5Enable_);
    createParam(PSHdf5FilePathString,     asynParamOctet,        &pHdf5FilePath_);
    createParam(PSHdf5FileNameString,     asynParamOctet,        &pHdf5FileName_);
    createParam(PSHdf5FileNumberString,   asynParamInt32,        &pHdf5FileNumber_);
    createParam(PSHdf5AutoIncString,      asynParamInt32,        &pHdf5AutoInc_);
    createParam(PSHdf5FullNameString,     asynParamOctet,        &pHdf5FullName_);
    createParam(PSHdf5CapturedString,     asynParamInt64,        &pHdf5Captured_);

    if (pollPeriodMs < 2.0) pollPeriodMs = 20.0;
    setDoubleParam(0, pPollPeriodMS_, pollPeriodMs);
    setDoubleParam(0, pPollTimeMS_, 0.0);
    setIntegerParam(0, pConnected_, 0);
    setIntegerParam(0, pLaserStable_, 0);
    setStringParam(0, pSerialNumber_, "");
    setStringParam(0, pFirmwareVer_, "");
    setStringParam(0, pLastError_, "OK");

    setIntegerParam(0, pStreamAcquire_,    0);
    setIntegerParam(0, pStreamState_,      STREAM_IDLE);
    setIntegerParam(0, pStreamMode_,       MODE_FINITE);
    setIntegerParam(0, pStreamTrigMode_,   TRIG_INTERNAL);
    setDoubleParam(0,  pStreamRateHz_,     39062.5);
    setDoubleParam(0,  pStreamRateRbv_,    39062.5);
    setDoubleParam(0,  pStreamFilterHz_,   0.0);
    setDoubleParam(0,  pStreamFilterRbv_,  39062.5);
    setIntegerParam(0, pStreamNumSamples_, 40000);
    setIntegerParam(0, pStreamChunkSize_,  2000);
    setInteger64Param(0, pStreamSamplesAcq_, 0);
    setInteger64Param(0, pStreamChunkCount_, 0);
    setDoubleParam(0,  pStreamElapsedS_,   0.0);
    setDoubleParam(0,  pStreamEffRateHz_,  0.0);
    setIntegerParam(0, pStreamIncomplete_, 0);

    setIntegerParam(0, pHdf5Enable_,     0);
    setStringParam(0,  pHdf5FilePath_,   "/tmp");
    setStringParam(0,  pHdf5FileName_,   "picoscale");
    setIntegerParam(0, pHdf5FileNumber_, 1);
    setIntegerParam(0, pHdf5AutoInc_,    1);
    setStringParam(0,  pHdf5FullName_,   "");
    setInteger64Param(0, pHdf5Captured_, 0);

    for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
        setIntegerParam(ch, pChEnabled_, 0);
        setIntegerParam(ch, pChValid_,   0);
        setInteger64Param(ch, pChPosPM_, 0);
        setDoubleParam(ch, pChPosUM_,    0.0);
        setDoubleParam(ch, pChPosMM_,    0.0);
        setDoubleParam(ch, pChPosM_,     0.0);
        setDoubleParam(ch, pChMeanUM_,   0.0);
        setDoubleParam(ch, pChStdUM_,    0.0);
        setDoubleParam(ch, pChMinUM_,    0.0);
        setDoubleParam(ch, pChMaxUM_,    0.0);
        setDoubleParam(ch, pChPk2PkUM_,  0.0);
    }

    ioMutex_.lock();
    connectDeviceLocked();
    ioMutex_.unlock();

    for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
        callParamCallbacks(ch);
    }

    epicsAtExit(exitHandlerC, this);

    epicsThreadCreate("PicoScaleStreamer",
                      epicsThreadPriorityHigh,
                      epicsThreadGetStackSize(epicsThreadStackBig),
                      streamThreadC, this);

    epicsThreadCreate("PicoScaleMonitor",
                      epicsThreadPriorityMedium,
                      epicsThreadGetStackSize(epicsThreadStackMedium),
                      monitorThreadC, this);
}

PicoScaleDriver::~PicoScaleDriver() {
    shutdown();
}

void PicoScaleDriver::shutdown() {
    if (shuttingDown_.exchange(true)) return;
    stopRequested_.store(true);
    startStreamEvent_.signal();

    ioMutex_.lock();
    if (connected_ && handle_ != 0) {
        SA_SI_Cancel(handle_);
        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_ACTIVE_PROP, 0, 0), SA_SI_DISABLED);
    }
    disconnectDeviceLocked();
    ioMutex_.unlock();
}

void PicoScaleDriver::recordErrorLocked(unsigned int code, const char *context) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s (SA_SI=0x%04x)", context, code);
    lock();
    setStringParam(0, pLastError_, msg);
    callParamCallbacks(0);
    unlock();
    asynPrint(pasynUserSelf, ASYN_TRACE_ERROR, "%s: %s\n", driverName, msg);
}

bool PicoScaleDriver::connectDeviceLocked() {
    if (connected_) return true;

    SA_SI_Handle newHandle = 0;
    unsigned int st = SA_SI_Open(&newHandle, locator_.c_str(), "");
    if (st != SA_SI_OK) {
        lock();
        setIntegerParam(0, pConnected_, 0);
        unlock();
        recordErrorLocked(st, "SA_SI_Open failed");
        return false;
    }

    handle_ = newHandle;
    connected_ = true;

    fullAccess_ = (SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_SYS_FULL_ACCESS_CONNECTION_PROP, 0, 0), SA_SI_ENABLED) == SA_SI_OK);
    SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_ACTIVE_PROP, 0, 0), SA_SI_DISABLED);

    char sBuf[128] = {0};
    unsigned int sLen = sizeof(sBuf);
    if (SA_SI_GetProperty_s(handle_, SA_SI_EPK(SA_SI_DEVICE_SERIAL_NUMBER_PROP, 0, 0), sBuf, &sLen) == SA_SI_OK) {
        serialStr_ = sBuf;
    }
    memset(sBuf, 0, sizeof(sBuf));
    sLen = sizeof(sBuf);
    if (SA_SI_GetProperty_s(handle_, SA_SI_EPK(SA_PS_SYS_PRODUCT_VERSION_STRING_PROP, 0, 0), sBuf, &sLen) == SA_SI_OK) {
        fwStr_ = sBuf;
    }

    int32_t stable = 0;
    SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_PS_SYS_IS_STABLE_PROP, 0, 0), &stable, nullptr);

    int32_t chEn[NUM_PS_CHANNELS] = {0}, chVal[NUM_PS_CHANNELS] = {0};
    int64_t posPm[NUM_PS_CHANNELS] = {0};
    for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
        SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_PS_CH_ENABLED_PROP, ch, 0), &chEn[ch], nullptr);
        SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_PS_CH_IS_VALID_PROP, ch, 0), &chVal[ch], nullptr);
        SA_SI_GetValue_i64(handle_, ch, 0, &posPm[ch]);
    }

    lock();
    setIntegerParam(0, pConnected_, 1);
    setStringParam(0,  pLastError_, "OK");
    setStringParam(0,  pSerialNumber_, serialStr_.c_str());
    setStringParam(0,  pFirmwareVer_,  fwStr_.c_str());
    setIntegerParam(0, pLaserStable_,  stable ? 1 : 0);
    for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
        setIntegerParam(ch, pChEnabled_, chEn[ch] ? 1 : 0);
        setIntegerParam(ch, pChValid_,   chVal[ch] ? 1 : 0);
        setInteger64Param(ch, pChPosPM_, static_cast<epicsInt64>(posPm[ch]));
        setDoubleParam(ch, pChPosUM_,    static_cast<double>(posPm[ch]) * 1e-6);
        setDoubleParam(ch, pChPosMM_,    static_cast<double>(posPm[ch]) * 1e-9);
        setDoubleParam(ch, pChPosM_,     static_cast<double>(posPm[ch]) * 1e-12);
    }
    unlock();
    return true;
}

void PicoScaleDriver::disconnectDeviceLocked() {
    if (connected_) {
        if (fullAccess_) {
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_SYS_FULL_ACCESS_CONNECTION_PROP, 0, 0), SA_SI_DISABLED);
            fullAccess_ = false;
        }
        SA_SI_Close(handle_);
        handle_ = 0;
        connected_ = false;
        lock();
        setIntegerParam(0, pConnected_, 0);
        callParamCallbacks(0);
        unlock();
    }
}

void PicoScaleDriver::applyRatePreview() {
    if (streamingActive_.load()) return;
    double reqRate = 39062.5, reqFilter = 0.0;
    getDoubleParam(0, pStreamRateHz_, &reqRate);
    getDoubleParam(0, pStreamFilterHz_, &reqFilter);
    unlock();

    ioMutex_.lock();
    double actualRate = reqRate, actualFilter = reqFilter > 0.0 ? reqFilter : reqRate;
    if (connected_ && fullAccess_) {
        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_FRAME_RATE_PROP, 0, 0),
                              static_cast<int32_t>(std::clamp(reqRate, 1.0, 10000000.0)));
        SA_SI_SetProperty_f64(handle_, SA_SI_EPK(SA_PS_SYS_FILTER_RATE_PROP, 0, 0),
                              reqFilter > 0.0 ? reqFilter : reqRate);
        SA_SI_GetProperty_f64(handle_, SA_SI_EPK(SA_SI_PRECISE_FRAME_RATE_PROP, 0, 0), &actualRate, nullptr);
        SA_SI_GetProperty_f64(handle_, SA_SI_EPK(SA_PS_SYS_FILTER_RATE_PROP, 0, 0), &actualFilter, nullptr);
    }
    ioMutex_.unlock();

    lock();
    setDoubleParam(0, pStreamRateRbv_,   actualRate);
    setDoubleParam(0, pStreamFilterRbv_, actualFilter);
}

asynStatus PicoScaleDriver::writeInt32(asynUser *pasynUser, epicsInt32 value) {
    int function = pasynUser->reason;

    if (function == pStreamAcquire_) {
        if (value != 0) {
            if (!streamingActive_.load()) {
                stopRequested_.store(false);
                streamingActive_.store(true);
                setIntegerParam(0, pStreamAcquire_, 1);
                setIntegerParam(0, pStreamState_,   STREAM_ACQUIRING);
                callParamCallbacks(0);
                startStreamEvent_.signal();
            }
            return asynSuccess;
        } else {
            stopRequested_.store(true);
            if (streamingActive_.load()) {
                setIntegerParam(0, pStreamState_, STREAM_STOPPING);
                callParamCallbacks(0);
                SA_SI_Handle h = handle_;
                if (h != 0) SA_SI_Cancel(h);
            } else {
                setIntegerParam(0, pStreamAcquire_, 0);
                setIntegerParam(0, pStreamState_,   STREAM_IDLE);
                callParamCallbacks(0);
            }
            return asynSuccess;
        }
    } else if (function == pStreamNumSamples_) {
        if (value < 1) value = 1;
    } else if (function == pStreamChunkSize_) {
        if (value < 32) value = 32;
        if (value > 65536) value = 65536;
    }

    return asynPortDriver::writeInt32(pasynUser, value);
}

asynStatus PicoScaleDriver::writeFloat64(asynUser *pasynUser, epicsFloat64 value) {
    int function = pasynUser->reason;
    if (function == pPollPeriodMS_) {
        value = std::clamp(value, 2.0, 10000.0);
    } else if (function == pStreamRateHz_) {
        value = std::clamp(value, 1.0, 10000000.0);
        asynStatus st = asynPortDriver::writeFloat64(pasynUser, value);
        applyRatePreview();
        callParamCallbacks(0);
        return st;
    } else if (function == pStreamFilterHz_) {
        value = std::clamp(value, 0.0, 10000000.0);
        asynStatus st = asynPortDriver::writeFloat64(pasynUser, value);
        applyRatePreview();
        callParamCallbacks(0);
        return st;
    }
    return asynPortDriver::writeFloat64(pasynUser, value);
}

asynStatus PicoScaleDriver::readFloat64Array(asynUser *pasynUser, epicsFloat64 *value,
                                             size_t nElements, size_t *nIn) {
    int function = pasynUser->reason;
    int addr = 0;
    getAddress(pasynUser, &addr);
    if (addr < 0 || addr >= NUM_PS_CHANNELS) addr = 0;

    if (function == pChWaveformUM_) {
        size_t n = std::min(nElements, validWfLen_);
        if (n > 0) memcpy(value, wfUm_[addr].data(), n * sizeof(epicsFloat64));
        *nIn = n;
        return asynSuccess;
    } else if (function == pStreamTimeArray_) {
        size_t n = std::min(nElements, validWfLen_);
        if (n > 0) memcpy(value, wfTime_.data(), n * sizeof(epicsFloat64));
        *nIn = n;
        return asynSuccess;
    } else if (function == pChChunkUM_) {
        size_t n = std::min(nElements, validChunkLen_);
        if (n > 0) memcpy(value, chunkUm_[addr].data(), n * sizeof(epicsFloat64));
        *nIn = n;
        return asynSuccess;
    }
    *nIn = 0;
    return asynError;
}

asynStatus PicoScaleDriver::readInt64Array(asynUser *pasynUser, epicsInt64 *value,
                                           size_t nElements, size_t *nIn) {
    int function = pasynUser->reason;
    int addr = 0;
    getAddress(pasynUser, &addr);
    if (addr < 0 || addr >= NUM_PS_CHANNELS) addr = 0;

    if (function == pChWaveformPM_) {
        size_t n = std::min(nElements, validWfLen_);
        if (n > 0) memcpy(value, wfPm_[addr].data(), n * sizeof(epicsInt64));
        *nIn = n;
        return asynSuccess;
    }
    *nIn = 0;
    return asynError;
}

void PicoScaleDriver::monitorTask() {
    unsigned int cycleCount = 0;

    while (!shuttingDown_.load()) {
        double sleepMs = 20.0;
        lock();
        getDoubleParam(0, pPollPeriodMS_, &sleepMs);
        unlock();

        if (streamingActive_.load()) {
            epicsThreadSleep(0.02);
            continue;
        }

        ioMutex_.lock();
        if (streamingActive_.load() || shuttingDown_.load()) {
            ioMutex_.unlock();
            continue;
        }

        if (!connected_) {
            connectDeviceLocked();
            ioMutex_.unlock();
            lock();
            for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) callParamCallbacks(ch);
            unlock();
            epicsThreadSleep(1.0);
            continue;
        }

        epicsTimeStamp t0, t1;
        epicsTimeGetCurrent(&t0);

        int64_t posPm[4] = {0, 0, 0, 0};
        unsigned int arrCnt = 4;
        unsigned int st = SA_SI_OTHER_ERROR;
        bool commFailed = false;

        if (fullAccess_) {
            st = SA_SI_GetProperty_i64(handle_, SA_SI_EPK(SA_PS_SYS_POSITION_ALL_CH_PROP, 0, 0), posPm, &arrCnt);
        }
        if (st != SA_SI_OK) {
            for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
                st = SA_SI_GetValue_i64(handle_, ch, 0, &posPm[ch]);
                if (st == SA_SI_COMMUNICATION_ERROR || st == SA_SI_INVALID_HANDLE_ERROR || st == SA_SI_TIMEOUT_ERROR) {
                    commFailed = true;
                    break;
                }
            }
        }

        bool refreshStatus = ((cycleCount++ % 50) == 0);
        int32_t laserStable = 0;
        int32_t chEn[NUM_PS_CHANNELS] = {0}, chVal[NUM_PS_CHANNELS] = {0};
        if (!commFailed && refreshStatus) {
            SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_PS_SYS_IS_STABLE_PROP, 0, 0), &laserStable, nullptr);
            for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
                SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_PS_CH_ENABLED_PROP, ch, 0), &chEn[ch], nullptr);
                SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_PS_CH_IS_VALID_PROP, ch, 0), &chVal[ch], nullptr);
            }
        }

        epicsTimeGetCurrent(&t1);
        double elapsedMs = epicsTimeDiffInSeconds(&t1, &t0) * 1000.0;

        if (commFailed) {
            recordErrorLocked(st, "Poll communication lost; reconnecting");
            disconnectDeviceLocked();
            ioMutex_.unlock();
            continue;
        }
        ioMutex_.unlock();

        lock();
        setDoubleParam(0, pPollTimeMS_, elapsedMs);
        if (refreshStatus) {
            setIntegerParam(0, pLaserStable_, laserStable ? 1 : 0);
        }
        for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
            if (refreshStatus) {
                setIntegerParam(ch, pChEnabled_, chEn[ch] ? 1 : 0);
                setIntegerParam(ch, pChValid_,   chVal[ch] ? 1 : 0);
            }
            setInteger64Param(ch, pChPosPM_, static_cast<epicsInt64>(posPm[ch]));
            setDoubleParam(ch, pChPosUM_,    static_cast<double>(posPm[ch]) * 1e-6);
            setDoubleParam(ch, pChPosMM_,    static_cast<double>(posPm[ch]) * 1e-9);
            setDoubleParam(ch, pChPosM_,     static_cast<double>(posPm[ch]) * 1e-12);
            callParamCallbacks(ch);
        }
        unlock();

        epicsThreadSleep(std::max(2.0, sleepMs) / 1000.0);
    }
}

void PicoScaleDriver::streamTask() {
    while (!shuttingDown_.load()) {
        startStreamEvent_.wait();
        if (shuttingDown_.load()) break;
        if (!streamingActive_.load()) continue;

        int mode = MODE_FINITE, trigMode = TRIG_INTERNAL;
        int numSamplesReq = 40000, chunkSizeReq = 2000;
        double rateReq = 39062.5, filterReq = 0.0;
        int hdf5Enable = 0, hdf5FileNum = 1, hdf5AutoInc = 1;
        char filePathBuf[256] = {0}, fileNameBuf[256] = {0};

        lock();
        getIntegerParam(0, pStreamMode_,       &mode);
        getIntegerParam(0, pStreamTrigMode_,   &trigMode);
        getIntegerParam(0, pStreamNumSamples_, &numSamplesReq);
        getIntegerParam(0, pStreamChunkSize_,  &chunkSizeReq);
        getDoubleParam(0,  pStreamRateHz_,     &rateReq);
        getDoubleParam(0,  pStreamFilterHz_,   &filterReq);
        getIntegerParam(0, pHdf5Enable_,       &hdf5Enable);
        getStringParam(0,  pHdf5FilePath_,     sizeof(filePathBuf), filePathBuf);
        getStringParam(0,  pHdf5FileName_,     sizeof(fileNameBuf), fileNameBuf);
        getIntegerParam(0, pHdf5FileNumber_,   &hdf5FileNum);
        getIntegerParam(0, pHdf5AutoInc_,      &hdf5AutoInc);
        unlock();

        int64_t targetSamples = std::max<int64_t>(1, numSamplesReq);
        size_t chunkSize = static_cast<size_t>(std::clamp(chunkSizeReq, 32, 65536));
        if (mode == MODE_FINITE && static_cast<size_t>(targetSamples) < chunkSize) {
            chunkSize = std::max<size_t>(32, static_cast<size_t>(targetSamples));
        }

        size_t wfTargetLen = (mode == MODE_FINITE)
            ? std::min<size_t>(static_cast<size_t>(targetSamples), maxWaveformSamples_)
            : std::min<size_t>(chunkSize, maxWaveformSamples_);

        for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
            wfUm_[ch].resize(wfTargetLen);
            wfPm_[ch].resize(wfTargetLen);
            if (chunkUm_[ch].size() < chunkSize) chunkUm_[ch].resize(chunkSize);
        }
        wfTime_.resize(wfTargetLen);

        ioMutex_.lock();
        if (!connected_ && !connectDeviceLocked()) {
            ioMutex_.unlock();
            lock();
            setIntegerParam(0, pStreamState_,   STREAM_ERROR);
            setIntegerParam(0, pStreamAcquire_, 0);
            callParamCallbacks(0);
            unlock();
            streamingActive_.store(false);
            continue;
        }

        if (!fullAccess_) {
            fullAccess_ = (SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_SYS_FULL_ACCESS_CONNECTION_PROP, 0, 0), SA_SI_ENABLED) == SA_SI_OK);
        }

        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_ACTIVE_PROP, 0, 0), SA_SI_DISABLED);
        SA_SI_ResetStreamingConfiguration(handle_);

        for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_COMPRESSION_MODE_PROP, ch, 0), SA_SI_NO_COMPRESSION_MODE);
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMBUFFER_DATA_TYPE_PROP, ch, 0), SA_SI_INT64_DTYPE);
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_ENABLED_PROP, ch, 0), SA_SI_ENABLED);
        }

        int32_t maxFrameAgg = 200;
        SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_SI_MAX_FRAME_AGGREGATION_PROP, 0, 0), &maxFrameAgg, nullptr);
        int32_t frameAgg = std::clamp<int32_t>(static_cast<int32_t>(chunkSize / 4), 1, std::max<int32_t>(1, maxFrameAgg));

        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMBUFFERS_INTERLEAVED_PROP, 0, 0), SA_SI_DISABLED);
        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_NUMBER_OF_STREAMBUFFERS_PROP, 0, 0), 64);
        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_FRAME_AGGREGATION_PROP, 0, 0), frameAgg);
        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMBUFFER_AGGREGATION_PROP, 0, 0), static_cast<int32_t>(chunkSize));

        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_FRAME_RATE_PROP, 0, 0), static_cast<int32_t>(rateReq));
        SA_SI_SetProperty_f64(handle_, SA_SI_EPK(SA_PS_SYS_FILTER_RATE_PROP, 0, 0),
                              filterReq > 0.0 ? filterReq : rateReq);

        double actualRate = rateReq, actualFilter = rateReq;
        SA_SI_GetProperty_f64(handle_, SA_SI_EPK(SA_SI_PRECISE_FRAME_RATE_PROP, 0, 0), &actualRate, nullptr);
        SA_SI_GetProperty_f64(handle_, SA_SI_EPK(SA_PS_SYS_FILTER_RATE_PROP, 0, 0), &actualFilter, nullptr);

        if (trigMode == TRIG_EXTERNAL) {
            int32_t advTrig = 0;
            SA_SI_GetProperty_i32(handle_, SA_SI_EPK(SA_PS_SYS_FEATURE_TIME_PROP, 0, 0), &advTrig, nullptr);
            if (advTrig) {
                SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_TRIGGER_SOURCE_EVENT_PROP, 0, 0), SA_PS_TRIG_EVENT_EXTERNAL_TRIGGER);
                SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_TRIGGER_SOURCE_INDEX0_PROP, 0, 0), 0);
                SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_TRIGGER_SOURCE_CONDITION_PROP, 0, 0), SA_PS_TRIG_CONDITION_RISING);
                SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_TRIGGER_OR_MASK_PROP, 0, 0), 0x01);
                SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_TRIGGER_LOGIC_OPERATION_PROP, 0, 0), SA_PS_LOGIC_OP_OR);
            }
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_SG_TRIGGER_START_INDEX_PROP, 0, 0), 0);
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_SG_TRIGGER_STOP_INDEX_PROP, 0, 0), 0);
            int32_t postCnt = static_cast<int32_t>(std::min<int64_t>(targetSamples, 0x7fffffffLL));
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_SG_TRIGGER_POST_FRAME_COUNT_PROP, 0, 0), postCnt);
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_PS_TRIGGER_SOURCE_RESET_PROP, 0, 0), 1);
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_MODE_PROP, 0, 0), SA_SI_TRIGGERED_STREAMING);
        } else {
            SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_MODE_PROP, 0, 0), SA_SI_DIRECT_STREAMING);
        }

        Hdf5StreamContext hdf5Ctx;
        bool hdf5Ok = false;
        if (hdf5Enable) {
#if PICOSCALE_WITH_HDF5
            mkdir(filePathBuf, 0775);
            char fullH5[600];
            snprintf(fullH5, sizeof(fullH5), "%s/%s_%04d.h5", filePathBuf, fileNameBuf, hdf5FileNum);
            hdf5Ok = hdf5Ctx.open(fullH5, actualRate, actualFilter, serialStr_, fwStr_, trigMode, chunkSize);
            if (!hdf5Ok) {
                recordErrorLocked(0xffff, "Failed to create HDF5 stream file");
            }
#else
            recordErrorLocked(0x7ffe, "HDF5 support disabled at compile time (install libhdf5-dev)");
#endif
        }

        lock();
        setDoubleParam(0,  pStreamRateRbv_,    actualRate);
        setDoubleParam(0,  pStreamFilterRbv_,  actualFilter);
        setInteger64Param(0, pStreamSamplesAcq_, 0);
        setInteger64Param(0, pStreamChunkCount_, 0);
        setIntegerParam(0, pStreamIncomplete_, 0);
        setStringParam(0,  pLastError_,        "OK");
        setIntegerParam(0, pStreamState_,      trigMode == TRIG_EXTERNAL ? STREAM_ARMED : STREAM_ACQUIRING);
        if (hdf5Ok) {
            setStringParam(0, pHdf5FullName_, hdf5Ctx.fullPath.c_str());
            setInteger64Param(0, pHdf5Captured_, 0);
        }
        callParamCallbacks(0);
        unlock();

        epicsTimeStamp tStart, tLastScalar, tNow;
        epicsTimeGetCurrent(&tStart);
        tLastScalar = tStart;

        unsigned int stStart = SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_ACTIVE_PROP, 0, 0), SA_SI_ENABLED);
        if (stStart != SA_SI_OK) {
            hdf5Ctx.close();
            recordErrorLocked(stStart, "Failed to start PICOSCALE stream");
            ioMutex_.unlock();
            lock();
            setIntegerParam(0, pStreamState_,   STREAM_ERROR);
            setIntegerParam(0, pStreamAcquire_, 0);
            callParamCallbacks(0);
            unlock();
            streamingActive_.store(false);
            continue;
        }

        int64_t totalAcquired = 0;
        int64_t chunkCounter  = 0;
        int32_t incompleteCnt = 0;
        size_t wfCursor = 0;

        double meanW[NUM_PS_CHANNELS] = {0.0, 0.0, 0.0};
        double m2W[NUM_PS_CHANNELS]   = {0.0, 0.0, 0.0};
        double minUm[NUM_PS_CHANNELS] = {1e30, 1e30, 1e30};
        double maxUm[NUM_PS_CHANNELS] = {-1e30, -1e30, -1e30};

        std::vector<double> tmpH5Um[NUM_PS_CHANNELS];
        if (hdf5Ok) {
            for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) tmpH5Um[ch].resize(chunkSize);
        }

        bool streamEndedOnDevice = false;

        while (!stopRequested_.load() && !shuttingDown_.load()) {
            if (mode == MODE_FINITE && totalAcquired >= targetSamples) {
                break;
            }

            SA_SI_Event ev;
            memset(&ev, 0, sizeof(ev));
            unsigned int wrc = SA_SI_WaitForEvent(handle_, &ev, 250);
            if (wrc == SA_SI_TIMEOUT_ERROR || wrc == SA_SI_CANCELED_ERROR) {
                continue;
            }
            if (wrc != SA_SI_OK) {
                recordErrorLocked(wrc, "SA_SI_WaitForEvent failed during stream");
                break;
            }

            if (ev.type == SA_SI_STREAMBUFFER_READY_EVENT) {
                const SA_SI_DataBuffer *pBuf = nullptr;
                if (SA_SI_AcquireBuffer(handle_, ev.bufferId, &pBuf) != SA_SI_OK || !pBuf) {
                    continue;
                }

                uint32_t nFramesRaw = pBuf->info.numberOfFrames;
                uint32_t flags      = pBuf->info.flags;
                uint32_t nSources   = pBuf->info.numberOfSources;

                if (flags & (SA_SI_STREAM_INCOMPLETE_FLAG | SA_SI_REFERENCE_LOST_FLAG)) {
                    incompleteCnt++;
                }

                size_t nTake = nFramesRaw;
                if (mode == MODE_FINITE) {
                    int64_t rem = targetSamples - totalAcquired;
                    if (rem <= 0) nTake = 0;
                    else if (static_cast<int64_t>(nTake) > rem) nTake = static_cast<size_t>(rem);
                }

                if (nTake > 0 && nSources >= NUM_PS_CHANNELS) {
                    const int64_t *rawPm[NUM_PS_CHANNELS] = {
                        reinterpret_cast<const int64_t *>(pBuf->data[0]),
                        reinterpret_cast<const int64_t *>(pBuf->data[1]),
                        reinterpret_cast<const int64_t *>(pBuf->data[2])
                    };

                    size_t chunkCopy = std::min(nTake, chunkUm_[0].size());
                    if (hdf5Ok && tmpH5Um[0].size() < nTake) {
                        for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) tmpH5Um[ch].resize(nTake);
                    }

                    for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
                        const int64_t *src = rawPm[ch];
                        double *chkDst = chunkUm_[ch].data();
                        double *h5Dst  = hdf5Ok ? tmpH5Um[ch].data() : nullptr;

                        for (size_t i = 0; i < nTake; ++i) {
                            int64_t pm = src[i];
                            double um  = static_cast<double>(pm) * 1e-6;

                            if (i < chunkCopy) chkDst[i] = um;
                            if (h5Dst) h5Dst[i] = um;

                            if (mode == MODE_FINITE && (wfCursor + i) < wfTargetLen) {
                                wfPm_[ch][wfCursor + i] = static_cast<epicsInt64>(pm);
                                wfUm_[ch][wfCursor + i] = um;
                            } else if (mode == MODE_CONTINUOUS && i < wfTargetLen) {
                                wfPm_[ch][i] = static_cast<epicsInt64>(pm);
                                wfUm_[ch][i] = um;
                            }

                            if (um < minUm[ch]) minUm[ch] = um;
                            if (um > maxUm[ch]) maxUm[ch] = um;

                            double nSample = static_cast<double>(totalAcquired + static_cast<int64_t>(i) + 1);
                            double delta = um - meanW[ch];
                            meanW[ch] += delta / nSample;
                            m2W[ch]   += delta * (um - meanW[ch]);
                        }
                    }

                    if (hdf5Ok) {
                        const double *umPtrs[NUM_PS_CHANNELS] = {
                            tmpH5Um[0].data(), tmpH5Um[1].data(), tmpH5Um[2].data()
                        };
                        hdf5Ctx.appendChunk(umPtrs, rawPm, nTake);
                    }

                    int64_t latestPm[NUM_PS_CHANNELS] = {
                        rawPm[0][nTake - 1], rawPm[1][nTake - 1], rawPm[2][nTake - 1]
                    };

                    if (mode == MODE_FINITE) {
                        wfCursor = std::min(wfTargetLen, wfCursor + nTake);
                    } else {
                        wfCursor = std::min(wfTargetLen, nTake);
                    }
                    validChunkLen_ = chunkCopy;
                    totalAcquired += static_cast<int64_t>(nTake);
                    chunkCounter++;

                    SA_SI_ReleaseBuffer(handle_, ev.bufferId);

                    epicsTimeGetCurrent(&tNow);
                    bool updateScalars = (epicsTimeDiffInSeconds(&tNow, &tLastScalar) >= 0.02);
                    if (updateScalars) tLastScalar = tNow;

                    lock();
                    if (trigMode == TRIG_EXTERNAL) {
                        setIntegerParam(0, pStreamState_, STREAM_ACQUIRING);
                    }
                    setInteger64Param(0, pStreamSamplesAcq_, totalAcquired);
                    setInteger64Param(0, pStreamChunkCount_, chunkCounter);
                    setIntegerParam(0,   pStreamIncomplete_, incompleteCnt);
                    if (hdf5Ok) {
                        setInteger64Param(0, pHdf5Captured_, static_cast<epicsInt64>(hdf5Ctx.writtenSamples));
                    }
                    for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
                        if (updateScalars) {
                            setInteger64Param(ch, pChPosPM_, static_cast<epicsInt64>(latestPm[ch]));
                            setDoubleParam(ch, pChPosUM_,    static_cast<double>(latestPm[ch]) * 1e-6);
                            setDoubleParam(ch, pChPosMM_,    static_cast<double>(latestPm[ch]) * 1e-9);
                            setDoubleParam(ch, pChPosM_,     static_cast<double>(latestPm[ch]) * 1e-12);
                        }
                        callParamCallbacks(ch);
                        doCallbacksFloat64Array(chunkUm_[ch].data(), validChunkLen_, pChChunkUM_, ch);
                    }
                    unlock();
                } else {
                    SA_SI_ReleaseBuffer(handle_, ev.bufferId);
                }

                if (flags & SA_SI_STREAM_END_FLAG) {
                    streamEndedOnDevice = true;
                    break;
                }
            } else if (ev.type == SA_SI_STREAM_STOPPED_EVENT || ev.type == SA_SI_STREAM_ABORTED_EVENT) {
                streamEndedOnDevice = true;
                if (ev.devEventParameter == SA_SI_STOPPED_BY_BUFFER_OVERFLOW) {
                    incompleteCnt++;
                    recordErrorLocked(SA_SI_BUFFER_OVERFLOW_ERROR, "PICOSCALE stream buffer overflow");
                }
                break;
            }
        }

        SA_SI_SetProperty_i32(handle_, SA_SI_EPK(SA_SI_STREAMING_ACTIVE_PROP, 0, 0), SA_SI_DISABLED);
        if (!streamEndedOnDevice) {
            for (int drain = 0; drain < 128; ++drain) {
                SA_SI_Event ev;
                if (SA_SI_WaitForEvent(handle_, &ev, 50) != SA_SI_OK) break;
                if (ev.type == SA_SI_STREAMBUFFER_READY_EVENT) {
                    const SA_SI_DataBuffer *pBuf = nullptr;
                    if (SA_SI_AcquireBuffer(handle_, ev.bufferId, &pBuf) == SA_SI_OK) {
                        SA_SI_ReleaseBuffer(handle_, ev.bufferId);
                    }
                } else if (ev.type == SA_SI_STREAM_STOPPED_EVENT) {
                    break;
                }
            }
        }
        ioMutex_.unlock();

        epicsTimeStamp tEnd;
        epicsTimeGetCurrent(&tEnd);
        double elapsedS = std::max(1e-9, epicsTimeDiffInSeconds(&tEnd, &tStart));
        double effRate  = static_cast<double>(totalAcquired) / elapsedS;

        if (hdf5Ok) {
            hdf5Ctx.close();
        }

        validWfLen_ = wfCursor;
        double dtSample = (actualRate > 0.0) ? (1.0 / actualRate) : 0.0;
        for (size_t i = 0; i < validWfLen_; ++i) {
            wfTime_[i] = static_cast<double>(i) * dtSample;
        }

        lock();
        setInteger64Param(0, pStreamSamplesAcq_, totalAcquired);
        setDoubleParam(0,    pStreamElapsedS_,   elapsedS);
        setDoubleParam(0,    pStreamEffRateHz_,  effRate);
        setIntegerParam(0,   pStreamIncomplete_, incompleteCnt);

        if (hdf5Ok && hdf5AutoInc) {
            setIntegerParam(0, pHdf5FileNumber_, hdf5FileNum + 1);
        }

        if (totalAcquired > 0) {
            for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
                double meanVal = meanW[ch];
                double stdVal  = (totalAcquired > 1) ? std::sqrt(m2W[ch] / static_cast<double>(totalAcquired - 1)) : 0.0;
                double pk2pk   = maxUm[ch] - minUm[ch];
                setDoubleParam(ch, pChMeanUM_,  meanVal);
                setDoubleParam(ch, pChStdUM_,   stdVal);
                setDoubleParam(ch, pChMinUM_,   minUm[ch]);
                setDoubleParam(ch, pChMaxUM_,   maxUm[ch]);
                setDoubleParam(ch, pChPk2PkUM_, pk2pk);

                if (validWfLen_ > 0) {
                    size_t lastIdx = validWfLen_ - 1;
                    setInteger64Param(ch, pChPosPM_, wfPm_[ch][lastIdx]);
                    setDoubleParam(ch,    pChPosUM_, wfUm_[ch][lastIdx]);
                    setDoubleParam(ch,    pChPosMM_, wfUm_[ch][lastIdx] * 1e-3);
                    setDoubleParam(ch,    pChPosM_,  wfUm_[ch][lastIdx] * 1e-6);
                }
                callParamCallbacks(ch);
            }
        }

        if (validWfLen_ > 0) {
            for (int ch = 0; ch < NUM_PS_CHANNELS; ++ch) {
                doCallbacksFloat64Array(wfUm_[ch].data(), validWfLen_, pChWaveformUM_, ch);
                doCallbacksInt64Array(wfPm_[ch].data(),   validWfLen_, pChWaveformPM_, ch);
            }
            doCallbacksFloat64Array(wfTime_.data(), validWfLen_, pStreamTimeArray_, 0);
        }

        streamingActive_.store(false);
        setIntegerParam(0, pStreamState_,   STREAM_IDLE);
        setIntegerParam(0, pStreamAcquire_, 0);
        callParamCallbacks(0);
        unlock();
    }
}

extern "C" {

int PicoScaleConfig(const char *portName, const char *ipAddr, int tcpPort,
                    double pollPeriodMs, int maxWaveformSamples) {
    new PicoScaleDriver(portName, ipAddr, tcpPort, pollPeriodMs,
                        maxWaveformSamples > 0 ? maxWaveformSamples : 1000000);
    return asynSuccess;
}

static const iocshArg cfgArg0 = {"portName",           iocshArgString};
static const iocshArg cfgArg1 = {"ipAddress",          iocshArgString};
static const iocshArg cfgArg2 = {"tcpPort",            iocshArgInt};
static const iocshArg cfgArg3 = {"pollPeriodMs",       iocshArgDouble};
static const iocshArg cfgArg4 = {"maxWaveformSamples", iocshArgInt};
static const iocshArg * const cfgArgs[] = {&cfgArg0, &cfgArg1, &cfgArg2, &cfgArg3, &cfgArg4};
static const iocshFuncDef cfgFuncDef = {"PicoScaleConfig", 5, cfgArgs};

static void cfgCallFunc(const iocshArgBuf *args) {
    PicoScaleConfig(args[0].sval, args[1].sval, args[2].ival, args[3].dval, args[4].ival);
}

static void PicoScaleDriverRegister(void) {
    iocshRegister(&cfgFuncDef, cfgCallFunc);
}

epicsExportRegistrar(PicoScaleDriverRegister);

} // extern "C"
