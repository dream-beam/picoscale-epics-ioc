TOP = .
include $(TOP)/configure/CONFIG
DIRS := $(DIRS) configure
DIRS := $(DIRS) picoscaleApp
DIRS := $(DIRS) iocBoot
picoscaleApp_DEPEND_DIRS = configure
iocBoot_DEPEND_DIRS = picoscaleApp
include $(TOP)/configure/RULES_TOP
