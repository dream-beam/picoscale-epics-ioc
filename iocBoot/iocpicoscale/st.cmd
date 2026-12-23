#!../../bin/linux-x86_64/picoscale
errlogInit(20000)

< envPaths

# All connection & PV parameters can be overridden via environment variables
# or iocBoot/iocpicoscale/config.local.env without recompiling!
epicsEnvSet("P",              "$(PICOSCALE_PREFIX=ALSPSD:PICOSCALE15:)")
epicsEnvSet("IOC_PV",         "$(PICOSCALE_IOC_PV=ALSPSD:PICOSCALE15)")
epicsEnvSet("PORT",           "$(PICOSCALE_ASYN_PORT=PS0)")
epicsEnvSet("PICOSCALE_IP",   "$(PICOSCALE_IP=192.168.10.15)")
epicsEnvSet("PICOSCALE_TCP",  "$(PICOSCALE_TCP=55555)")
epicsEnvSet("POLL_MS",        "$(PICOSCALE_POLL_MS=20.0)")
epicsEnvSet("MAX_WF_SAMPLES", "$(PICOSCALE_MAX_SAMPLES=1000000)")
epicsEnvSet("EPICS_CA_MAX_ARRAY_BYTES", "$(EPICS_CA_MAX_ARRAY_BYTES=50000000)")

cd "${TOP}"

dbLoadDatabase("dbd/picoscale.dbd")
picoscale_registerRecordDeviceDriver(pdbbase)

# PicoScaleConfig(portName, ipAddress, tcpPort, pollPeriodMs, maxWaveformSamples)
PicoScaleConfig("$(PORT)", "$(PICOSCALE_IP)", $(PICOSCALE_TCP), $(POLL_MS), $(MAX_WF_SAMPLES))

# Load device, high-speed streaming/HDF5, and 3 interferometer channel databases
dbLoadRecords("db/picoscale_device.db",       "P=$(P),PORT=$(PORT)")
dbLoadRecords("db/picoscale_stream.db",       "P=$(P),PORT=$(PORT),NELM=$(MAX_WF_SAMPLES)")
dbLoadRecords("db/picoscale_channel.template","P=$(P),PORT=$(PORT),CH=1,ADDR=0,NELM=$(MAX_WF_SAMPLES)")
dbLoadRecords("db/picoscale_channel.template","P=$(P),PORT=$(PORT),CH=2,ADDR=1,NELM=$(MAX_WF_SAMPLES)")
dbLoadRecords("db/picoscale_channel.template","P=$(P),PORT=$(PORT),CH=3,ADDR=2,NELM=$(MAX_WF_SAMPLES)")

cd "${TOP}/iocBoot/${IOC}"

# Optional devIocStats & Autosave (loaded automatically when configured in RELEASE.local)
dbLoadRecords("$(DEVIOCSTATS)/db/iocAdminSoft.db", "IOC=$(IOC_PV)")

set_requestfile_path("${TOP}/iocBoot/${IOC}")
set_requestfile_path("$(AUTOSAVE)/db")
set_savefile_path("${TOP}/iocBoot/${IOC}/autosave")

set_pass0_restoreFile("auto_settings.sav")
set_pass1_restoreFile("auto_settings.sav")

save_restoreSet_status_prefix("$(P)")
dbLoadRecords("$(AUTOSAVE)/db/save_restoreStatus.db", "P=$(P)")

iocInit()

create_monitor_set("auto_settings.req", 30, "P=$(P)")
