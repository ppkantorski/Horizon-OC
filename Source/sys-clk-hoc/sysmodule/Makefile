#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET		:=	sys-clk
CONFIG_DIR	:=	sys-clk
BUILD		:=	build
OUTDIR		:=	out
RESOURCES	:=	res

# SD-card layout staging dir + release archive.
#   make clean; make -j10 sdout
# Produces $(SDOUT)/ mirroring the SD root, then zips its contents into
# $(ZIPFILE) ready to drag onto a GitHub release.
SDOUT		:=	sdout
ZIPFILE		:=	sys-clk-hoc.zip
TITLE_ID	:=	00FF0000636C6BFF
SD_CONTENTS	:=	$(SDOUT)/atmosphere/contents/$(TITLE_ID)
SOURCES		:=	src src/nx/ipc ../common/src src/board
DATA		:=	data
INCLUDES	:=	../common/include
EXEFS_SRC	:=	exefs_src
LIBNAMES	:=	minIni nxExt

# Append "-hoc" so the sys-clk overlay detects HOC mode correctly via version string
TARGET_VERSION	:= 2.6.1.1-hoc

DEFINES	:=	-DDISABLE_IPC -DTARGET="\"$(TARGET)\"" -DTARGET_VERSION="\"$(TARGET_VERSION)\"" -DCONFIG_DIR="\"$(CONFIG_DIR)\""

# Logging support — off by default.  Build a debug/logging version with:
#   make ENABLE_LOGGING=1
# When off, every fileUtils::LogLine call (and its format strings) compiles
# out entirely (see file_utils.hpp), shrinking .text/.rodata.  log.flag has
# no effect on non-logging builds.
ENABLE_LOGGING ?= 0
ifeq ($(ENABLE_LOGGING),1)
DEFINES	+=	-DENABLE_LOGGING
endif

ARCH	:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS	:=	-g -Wall -Os \
            -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables \
            -flto -fuse-linker-plugin \
            -fvisibility=hidden -fmerge-all-constants \
            $(ARCH) $(DEFINES)

CFLAGS	+=	$(INCLUDE) -D__SWITCH__

CXXFLAGS    := $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++20

ASFLAGS	:=	-g $(ARCH)
LDFLAGS    =    -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map) -Wl,-wrap,__cxa_throw -Wl,-wrap,_Unwind_Resume -Wl,-wrap,__gxx_personality_v0 -flto -fuse-linker-plugin

LIBS	:= $(foreach lib,$(LIBNAMES),-l$(lib)) -lnx

LIBDIRS	:= $(PORTLIBS) $(LIBNX) $(foreach lib,$(LIBNAMES),$(TOPDIR)/lib/$(lib))

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(OUTDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

ifeq ($(strip $(CPPFILES)),)
	export LD	:=	$(CC)
else
	export LD	:=	$(CXX)
endif

export OFILES	:=	$(addsuffix .o,$(BINFILES)) \
			$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

export BUILD_EXEFS_SRC := $(TOPDIR)/$(EXEFS_SRC)

export APP_JSON := $(TOPDIR)/perms.json

.PHONY: $(BUILD) clean clean-libs clean-build clean-sdout all libs sdout

all: $(BUILD)

libs:
	@$(foreach lib,$(LIBNAMES),$(MAKE) --no-print-directory -C $(TOPDIR)/lib/$(lib) && ) true

$(LIBNAMES):
	@echo $@

$(BUILD): libs
	@[ -d $@ ] || mkdir -p $@
	@[ -d $(OUTDIR) ] || mkdir -p $(OUTDIR)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

#---------------------------------------------------------------------------------
# Stage the SD-card layout and pack it into $(ZIPFILE).
#
# Depends on $(BUILD) so `make -j10 sdout` builds first, then stages — the
# recipe never runs against a stale or missing out/$(TARGET).nsp.
#
# Archive layout (paths relative, no leading slash, matching 2.4.2):
#   atmosphere/contents/$(TITLE_ID)/exefs.nsp
#   atmosphere/contents/$(TITLE_ID)/toolbox.json
#   atmosphere/contents/$(TITLE_ID)/flags/boot2.flag
#   config/sys-clk/log.flag (only with ENABLE_LOGGING=1)
#---------------------------------------------------------------------------------
sdout: $(BUILD)
	@echo staging $(SDOUT) ...
	@rm -fr $(SDOUT) $(ZIPFILE)
	@mkdir -p $(SD_CONTENTS)/flags
	@cp $(OUTDIR)/$(TARGET).nsp $(SD_CONTENTS)/exefs.nsp
	@cp $(TOPDIR)/toolbox.json $(SD_CONTENTS)/toolbox.json
	@touch $(SD_CONTENTS)/flags/boot2.flag
	@if [ "$(ENABLE_LOGGING)" = "1" ]; then mkdir -p $(SDOUT)/config/sys-clk && touch $(SDOUT)/config/sys-clk/log.flag; fi
	@echo packing $(ZIPFILE) ...
	@cd $(SDOUT) && zip -r -q -X ../$(ZIPFILE) atmosphere $$( [ -d config ] && echo config )
	@echo "$(ZIPFILE) ready:"
	@unzip -l $(ZIPFILE)

clean-libs:
	@echo clean libs $(LIBNAMES) ...
	@$(foreach lib,$(LIBNAMES),$(MAKE) -C $(TOPDIR)/lib/$(lib) clean && ) true

clean-build:
	@echo clean build ...
	@rm -fr $(BUILD) $(TARGET).kip $(TARGET).nsp $(TARGET).npdm $(TARGET).nso $(TARGET).elf $(OUTDIR)

clean-sdout:
	@echo clean sdout ...
	@rm -fr $(SDOUT) $(ZIPFILE)

clean: clean-libs clean-build clean-sdout

else
.PHONY:	all $(LIBFILES)

LIBFILES	:= $(foreach lib,$(LIBNAMES),$(TOPDIR)/lib/$(lib)/lib/lib$(lib).a)
DEPENDS		:=	$(OFILES:.o=.d)

all: $(OUTPUT).nsp

$(OUTPUT).nsp: $(OUTPUT).nso $(OUTPUT).npdm

$(OUTPUT).elf: $(OFILES) $(LIBFILES)

%.bin.o	:	%.bin
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

endif
