#-------------------------------------------------------------------------------
# FoxSearch – 3DS Homebrew Browser
#-------------------------------------------------------------------------------
.SUFFIXES:
ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment.")
endif

TOPDIR      ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

APP_TITLE   := FoxSearch
APP_AUTHOR  := FoxSearch
APP_DESC    := Better 3DS Browser with JS

TARGET      := FoxSearch
BUILD       := build
SOURCES     := source source/quickjs
INCLUDES    := source source/quickjs
ROMFS       := romfs

ARCH        := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

CFLAGS      := -Wall -O2 -mword-relocations -ffunction-sections \
               $(ARCH) $(INCLUDE) -D__3DS__ \
               -D_GNU_SOURCE \
               -DCONFIG_BIGNUM=0 \
               -DCONFIG_WORKER=0 \
               -DCONFIG_VERSION='"2024-01-01"' \
               -Wno-sign-compare -Wno-unused-parameter \
               -Wno-missing-field-initializers \
               -Wno-implicit-function-declaration \
               -Wno-unused-but-set-variable \
               -Wno-type-limits

CXXFLAGS    := $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS     := -g $(ARCH)
LDFLAGS     := -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS        := -lcitro2d -lcitro3d -lctru -lm

LIBDIRS     := $(CTRULIB) $(PORTLIBS)

#-------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))

# Plain `make` must build, not run the `setup` rule that happens to be first.
.DEFAULT_GOAL := all

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)

export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                   $(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)

# quickjs-libc.c pulls in termios/sys/wait/dlfcn which don't exist on the 3DS,
# and js_engine.c provides its own console/timers, so only the core is built.
QJS_SKIP    := quickjs-libc.c qjs.c qjsc.c run_test262.c unicode_gen.c
CFILES      := $(filter-out $(QJS_SKIP),$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c))))
CPPFILES    := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES      := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES    := $(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

ifeq ($(strip $(CPPFILES)),)
    export LD := $(CC)
else
    export LD := $(CXX)
endif

export OFILES_SOURCES := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES_BIN     := $(addsuffix .o,$(BINFILES))
export OFILES         := $(OFILES_BIN) $(OFILES_SOURCES)
export HFILES         := $(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE  := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                   $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                   -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

# Use the generated icon when present, otherwise libctru's default one so a
# plain 3dsx build works without the (optional) cia_assets tooling.
ifneq ($(wildcard $(TOPDIR)/cia_assets/icon.png),)
    export APP_ICON := $(TOPDIR)/cia_assets/icon.png
else
    export APP_ICON := $(DEVKITPRO)/libctru/default_icon.png
endif

ifeq ($(strip $(NO_SMDH)),)
    export _3DSXFLAGS += --smdh=$(CURDIR)/$(TARGET).smdh
    export _3DSXDEPS  += $(OUTPUT).smdh
endif

ifneq ($(ROMFS),)
    export _3DSXFLAGS += --romfs=$(CURDIR)/$(ROMFS)
endif

.PHONY: all clean cia setup

setup:
	@echo "Creating project directories..."
	@mkdir -p source/quickjs cia_assets romfs
	@if [ -f source/quickjs/quickjs.c ]; then echo "QuickJS already present."; \
	 else echo "Cloning QuickJS..."; \
	      git clone --depth 1 https://github.com/bellard/quickjs.git source/quickjs; fi
	@if [ -f cia_assets/gen_assets.py ]; then echo "Generating assets..."; python3 cia_assets/gen_assets.py; \
	 else echo "cia_assets/gen_assets.py not found - skipping icon/banner (only needed for 'make cia')."; fi
	@echo "Done. Run 'make' for a .3dsx or 'make cia' for a CIA."

cia_assets/icon.png cia_assets/banner.png &:
	@[ -f cia_assets/gen_assets.py ] || { echo "cia_assets/gen_assets.py is missing"; exit 1; }
	@python3 cia_assets/gen_assets.py

all:
	@[ -d $(BUILD) ] || mkdir -p $(BUILD)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo "Cleaning..."
	@rm -rf $(BUILD) $(TARGET).3dsx $(TARGET).smdh $(TARGET).elf
	@# generated assets are only removed when they can be regenerated
	@if [ -f cia_assets/gen_assets.py ]; then \
	   rm -f cia_assets/icon.png cia_assets/banner.png cia_assets/icon.bin cia_assets/banner.bin; fi

cia: cia_assets/icon.png cia_assets/banner.png
	@[ -f cia_assets/build_cia.sh ] || { echo "cia_assets/build_cia.sh is missing (it is not part of this source tree)"; exit 1; }
	@[ -d $(BUILD) ] || mkdir -p $(BUILD)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
	@echo "Packing CIA..."
	@bash cia_assets/build_cia.sh

else

DEPENDS := $(OFILES:.o=.d)

$(OUTPUT).3dsx : $(OUTPUT).elf $(_3DSXDEPS)
$(OUTPUT).elf  : $(OFILES)

%.bin.o %_bin.h : %.bin
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

endif
