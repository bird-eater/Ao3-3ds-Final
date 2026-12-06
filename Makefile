#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

#---------------------------------------------------------------------------------
# TARGET     name of the output
# BUILD      directory for object files & intermediate files
# SOURCES    directories containing source code (*.c, *.cpp, *.s)
# DATA       directories containing binary data files
# INCLUDES   directories containing header files
# GRAPHICS   directories containing *.t3s files (converted by tex3ds)
# ROMFS      RomFS directory packed into the .3dsx
# GFXBUILD   where the converted *.t3x files go (inside the RomFS, so the app
#            loads them as romfs:/gfx/<name>.t3x)
#---------------------------------------------------------------------------------
TARGET      := $(notdir $(CURDIR))
BUILD       := build
SOURCES     := source
DATA        := data
INCLUDES    := include source
GRAPHICS    := gfx
ROMFS       := romfs
GFXBUILD    := $(ROMFS)/gfx

# Metadata shown in the homebrew menu (.smdh)
APP_TITLE       := AO3 Reader
APP_DESCRIPTION := Archive of Our Own reader for 3DS
APP_AUTHOR      := AO3-3DS

# Icon search order: $(ICON) if set, cia/icon.png, icon.png, <TARGET>.png,
# then libctru's default icon (so the .smdh can always be built).
ICON        :=

#---------------------------------------------------------------------------------
# options for code generation
#---------------------------------------------------------------------------------
ARCH        := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

CFLAGS      := -g -Wall -O2 -mword-relocations \
               -ffunction-sections \
               $(ARCH)

CFLAGS      += $(INCLUDE) -D__3DS__ -D_GNU_SOURCE

CXXFLAGS    := $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++11

ASFLAGS     := -g $(ARCH)
LDFLAGS      = -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS        := -lmpg123 -lcurl -lmbedtls -lmbedx509 -lmbedcrypto \
               -lcitro2d -lcitro3d -lctru -lz -lm

#---------------------------------------------------------------------------------
# list of directories containing libraries, this must be the top level containing
# include and lib
#---------------------------------------------------------------------------------
LIBDIRS     := $(PORTLIBS) $(CTRULIB)

#---------------------------------------------------------------------------------
# no real need to edit anything past this point unless you need to add additional
# rules for different file extensions
#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)

export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                   $(foreach dir,$(GRAPHICS),$(CURDIR)/$(dir)) \
                   $(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR  := $(CURDIR)/$(BUILD)

CFILES      := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES    := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES      := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
GFXFILES    := $(foreach dir,$(GRAPHICS),$(notdir $(wildcard $(dir)/*.t3s)))
BINFILES    := $(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

#---------------------------------------------------------------------------------
# use CXX for linking C++ projects, CC for standard C
#---------------------------------------------------------------------------------
ifeq ($(strip $(CPPFILES)),)
    export LD   := $(CC)
else
    export LD   := $(CXX)
endif

#---------------------------------------------------------------------------------
# tex3ds: gfx/*.t3s -> $(ROMFS)/gfx/*.t3x (+ build/*.h)
# GFXOUT is ABSOLUTE: the second make runs inside build/, where a relative
# "romfs/gfx/..." path would not exist ("No rule to make target ...t3x").
#---------------------------------------------------------------------------------
export GFXOUT         := $(CURDIR)/$(GFXBUILD)
export ROMFS_T3XFILES := $(patsubst %.t3s, $(GFXOUT)/%.t3x, $(GFXFILES))
export T3XHFILES      := $(patsubst %.t3s, $(BUILD)/%.h, $(GFXFILES))

export OFILES_SOURCES := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES_BIN     := $(addsuffix .o,$(BINFILES)) \
                         $(PICAFILES:.v.pica=.shbin.o) $(SHLISTFILES:.shlist=.shbin.o)
export OFILES         := $(OFILES_BIN) $(OFILES_SOURCES)

export HFILES   := $(PICAFILES:.v.pica=_shbin.h) $(SHLISTFILES:.shlist=_shbin.h) \
                   $(addsuffix .h,$(subst .,_,$(BINFILES))) \
                   $(GFXFILES:.t3s=.h)

export INCLUDE  := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                   $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                   -I$(CURDIR)/$(BUILD)

export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

#---------------------------------------------------------------------------------
# icon for the .smdh
#---------------------------------------------------------------------------------
ifneq ($(strip $(ICON)),)
    export APP_ICON := $(TOPDIR)/$(ICON)
else ifneq ($(wildcard $(CURDIR)/cia/icon.png),)
    export APP_ICON := $(TOPDIR)/cia/icon.png
else ifneq ($(wildcard $(CURDIR)/icon.png),)
    export APP_ICON := $(TOPDIR)/icon.png
else ifneq ($(wildcard $(CURDIR)/$(TARGET).png),)
    export APP_ICON := $(TOPDIR)/$(TARGET).png
else
    export APP_ICON := $(CTRULIB)/default_icon.png
endif

export APP_TITLE APP_DESCRIPTION APP_AUTHOR

export _3DSXDEPS := $(OUTPUT).smdh
export _3DSXFLAGS += --smdh=$(OUTPUT).smdh
export _3DSXFLAGS += --romfs=$(CURDIR)/$(ROMFS)

.PHONY: all clean

#---------------------------------------------------------------------------------
all: $(BUILD) $(GFXOUT) $(ROMFS_T3XFILES) $(T3XHFILES)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

$(BUILD) $(GFXOUT):
	@mkdir -p $@

#---------------------------------------------------------------------------------
clean:
	@echo clean ...
	@rm -fr $(BUILD) $(GFXOUT) $(TARGET).3dsx $(TARGET).smdh $(TARGET).elf

#---------------------------------------------------------------------------------
$(GFXOUT)/%.t3x $(BUILD)/%.h : %.t3s | $(BUILD) $(GFXOUT)
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	@tex3ds -i $< -H $(BUILD)/$*.h -d $(BUILD)/$*.d -o $(GFXOUT)/$*.t3x

#---------------------------------------------------------------------------------
else
#---------------------------------------------------------------------------------

DEPENDS := $(OFILES:.o=.d)

#---------------------------------------------------------------------------------
# main targets
#---------------------------------------------------------------------------------
$(OUTPUT).3dsx : $(OFILES) $(ROMFS_T3XFILES) $(_3DSXDEPS)
$(OUTPUT).elf  : $(OFILES)

# explicit .smdh rule: guarantees the file exists before 3dsxtool reads it
$(OUTPUT).smdh : $(APP_ICON) $(MAKEFILE_LIST)
	@echo building smdh: $(notdir $@)
	@smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" "$(APP_ICON)" $@

#---------------------------------------------------------------------------------
# you need a rule like this for each extension you use as binary data
#---------------------------------------------------------------------------------
%.bin.o %_bin.h : %.bin
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	@$(bin2o)

#---------------------------------------------------------------------------------
.PRECIOUS: %.t3x
#---------------------------------------------------------------------------------

-include $(DEPENDS)

#---------------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------------