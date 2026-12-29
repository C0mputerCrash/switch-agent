ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment.")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET      := sys-agent
TITLE_ID    := 420000000000007A
BUILD       := build
SOURCES     := source
INCLUDES    := source

ARCH        := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS      := -g -Wall -Wextra -O2 -ffunction-sections -fdata-sections $(ARCH) $(DEFINES)
CFLAGS      += $(INCLUDE) -D__SWITCH__
LDFLAGS     := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map) -Wl,--gc-sections
LIBS        := -lnx
LIBDIRS     := $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)

CFILES      := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export OFILES   := $(CFILES:.c=.o)
export INCLUDE  := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) -I$(LIBNX)/include
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
	@mkdir -p out/atmosphere/contents/$(TITLE_ID)/flags
	@cp $(TARGET).nsp out/atmosphere/contents/$(TITLE_ID)/exefs.nsp
	@cp toolbox.json out/atmosphere/contents/$(TITLE_ID)/toolbox.json
	@touch out/atmosphere/contents/$(TITLE_ID)/flags/boot2.flag
	@echo "[DONE] sys-agent built into out/atmosphere/contents/$(TITLE_ID)/"

clean:
	@rm -rf $(BUILD) out $(TARGET).elf $(TARGET).nso $(TARGET).npdm $(TARGET).nsp $(TARGET).map

else

DEPENDS := $(OFILES:.o=.d)

$(OUTPUT).nsp: $(OUTPUT).nso $(OUTPUT).npdm
	@mkdir -p exefs_tmp
	@cp $(OUTPUT).nso exefs_tmp/main
	@cp $(OUTPUT).npdm exefs_tmp/main.npdm
	@build_pfs0 exefs_tmp $@
	@rm -rf exefs_tmp

$(OUTPUT).nso: $(OUTPUT).elf
	@elf2nso $< $@

$(OUTPUT).npdm: $(TOPDIR)/sys-agent.json
	@npdmtool $< $@

$(OUTPUT).elf: $(OFILES)
	@echo linking $(notdir $@)
	@$(CC) $(LDFLAGS) $(OFILES) $(LIBPATHS) $(LIBS) -o $@

-include $(DEPENDS)

endif
