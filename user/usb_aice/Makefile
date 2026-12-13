.DEFAULT_GOAL := all
TARGET_MCU ?= CH570
ifeq ($(filter $(TARGET_MCU),CH570 CH32X033),)
$(error Use TARGET_MCU=CH570 or CH32X033)
endif
ifeq ($(OS),Windows_NT)
ifneq ($(shell where riscv-none-embed-gcc 2>nul),)
PREFIX ?= riscv-none-embed
endif
endif
AICE_DIAGNOSTICS ?= 0
AICE_PROFILE ?= 0
OUTPUT_DIR := build/$(TARGET_MCU)
ifeq ($(TARGET_MCU),CH32X033)
AICE_USE_PIOC ?= 1
ifeq ($(AICE_USE_PIOC),0)
OUTPUT_DIR := $(OUTPUT_DIR)-gpio
else ifneq ($(AICE_USE_PIOC),1)
$(error AICE_USE_PIOC must be 0 or 1)
endif
endif
ifeq ($(AICE_DIAGNOSTICS),1)
OUTPUT_DIR := $(OUTPUT_DIR)-diagnostics
endif
ifeq ($(AICE_PROFILE),1)
OUTPUT_DIR := $(OUTPUT_DIR)-profile
endif
TARGET := $(OUTPUT_DIR)/usb_aice
ENABLE_FPU := 0
LINKER_SCRIPT := app.ld
override GENERATED_LD_FILE := $(OUTPUT_DIR)/generated_$(TARGET_MCU).ld
override FILES_TO_COMPILE := ../../ch32fun/ch32fun.c ../../extralibs/fsusb.c \
                            main.c usb_aice.c aice_protocol.c sdp.c
EXTRA_CFLAGS += -D$(TARGET_MCU) -DAICE_ENABLE_DIAGNOSTICS=$(AICE_DIAGNOSTICS) -DAICE_PROFILE=$(AICE_PROFILE)
EXTRA_ELF_DEPENDENCIES := usb_config.h funconfig.h usb_aice.h aice_protocol.h sdp.h \
                         sdp_dim_profiles.h sdp_gpio.h ../usb_bootloader/boot_config.h Makefile
ifeq ($(TARGET_MCU),CH32X033)
TARGET_MCU_PACKAGE ?= CH32X033F8P6
EXTRA_CFLAGS += -DAICE_USE_PIOC=$(AICE_USE_PIOC)
APP_RAM_SIZE := $(if $(filter 1,$(AICE_USE_PIOC)),16384,20464)
LDFLAGS += -Wl,--defsym=APP_FLASH_END=0xF800,--defsym=APP_RAM_SIZE=$(APP_RAM_SIZE),--defsym=APP_VECTOR_OFFSET=0x100,--defsym=APP_VECTOR_TAG=0xF033BDA9
else
LDFLAGS += -Wl,--defsym=APP_FLASH_END=0x3C000,--defsym=APP_RAM_SIZE=12288,--defsym=APP_VECTOR_OFFSET=0x14,--defsym=APP_VECTOR_TAG=0xF3F9BDA9
endif
include ../../ch32fun/ch32fun.mk
$(GENERATED_LD_FILE) $(TARGET).elf: | $(OUTPUT_DIR)
$(OUTPUT_DIR):
ifeq ($(OS),Windows_NT)
	cmd /c "if not exist $(subst /,\,$@) mkdir $(subst /,\,$@)"
else
	mkdir -p "$@"
endif
.PHONY: all CH570 CH32X033 clean
all: build
CH570 CH32X033:
	$(MAKE) TARGET_MCU=$@ build
clean: cv_clean
