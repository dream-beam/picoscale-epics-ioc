TOP=../..

include $(TOP)/configure/CONFIG
#----------------------------------------
PROD_IOC = picoscale
DBD += picoscale.dbd

# Bundled SmarAct Sensor Interface (SA_SI) SDK headers & libraries
USR_INCLUDES += -I$(TOP)/vendor/include
USR_LDFLAGS_Linux += -L$(TOP)/vendor/lib/$(T_A) -Wl,--disable-new-dtags -Wl,-rpath,$(abspath $(TOP)/vendor/lib/$(T_A))

# Optional HDF5 C library support (ADSupport or system libhdf5-dev, auto-detected by ./install.sh)
ifeq ($(WITH_HDF5),YES)
  USR_CXXFLAGS += -DPICOSCALE_WITH_HDF5=1
  ifdef HDF5_INCLUDE
    USR_INCLUDES += $(HDF5_INCLUDE)
  endif
  ifdef HDF5_LDFLAGS
    USR_LDFLAGS_Linux += $(HDF5_LDFLAGS)
  endif
  ifdef ADSUPPORT
    USR_INCLUDES += -I$(ADSUPPORT)/include/os/Linux -I$(ADSUPPORT)/include
    USR_LDFLAGS_Linux += -L$(ADSUPPORT)/lib/$(T_A) -Wl,-rpath,$(ADSUPPORT)/lib/$(T_A)
    picoscale_LIBS += hdf5 szip zlib
  else
    picoscale_SYS_LIBS += $(HDF5_SYS_LIBS)
  endif
else
  USR_CXXFLAGS += -DPICOSCALE_WITH_HDF5=0
endif

picoscale_DBD += base.dbd
picoscale_DBD += qsrv.dbd
picoscale_DBD += PVAServerRegister.dbd
picoscale_DBD += asyn.dbd
picoscale_DBD += PicoScaleSupport.dbd
ifdef AUTOSAVE
  picoscale_DBD += asSupport.dbd
endif
ifdef DEVIOCSTATS
  picoscale_DBD += devIocStats.dbd
endif
ifdef CALC
  picoscale_DBD += calcSupport.dbd
endif
picoscale_DBD += busySupport.dbd

picoscale_SRCS += PicoScaleDriver.cpp
picoscale_SRCS += picoscale_registerRecordDeviceDriver.cpp
picoscale_SRCS_DEFAULT += picoscaleMain.cpp
picoscale_SRCS_vxWorks += -nil-

picoscale_SYS_LIBS += smaractsi smaractio
picoscale_LIBS += asyn
ifdef AUTOSAVE
  picoscale_LIBS += autosave
endif
ifdef DEVIOCSTATS
  picoscale_LIBS += devIocStats
endif
ifdef CALC
  picoscale_LIBS += calc
endif
picoscale_LIBS += busy
picoscale_LIBS += qsrv
picoscale_LIBS += $(EPICS_BASE_PVA_CORE_LIBS)
picoscale_LIBS += $(EPICS_BASE_IOC_LIBS)

include $(TOP)/configure/RULES
