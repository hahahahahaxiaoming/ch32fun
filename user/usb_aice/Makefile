.DEFAULT_GOAL := all
TARGET_MCU ?= CH570
ifneq ($(TARGET_MCU),CH570)
$(error usb_aice supports CH570 only)
endif
ifeq ($(OS),Windows_NT)
ifneq ($(shell where riscv-none-embed-gcc 2>nul),)
PREFIX ?= riscv-none-embed
endif
endif
AICE_DIAGNOSTICS ?= 0
OUTPUT_DIR := build/CH570
ifeq ($(AICE_DIAGNOSTICS),1)
OUTPUT_DIR := build/CH570-diagnostics
endif
TARGET := $(OUTPUT_DIR)/usb_aice
ENABLE_FPU := 0
LINKER_SCRIPT := app.ld
override GENERATED_LD_FILE := $(OUTPUT_DIR)/generated_CH570.ld
override FILES_TO_COMPILE := ../../ch32fun/ch32fun.c ../../extralibs/fsusb.c \
                            main.c usb_aice.c aice_protocol.c sdp.c
EXTRA_CFLAGS += -DCH570 -DAICE_ENABLE_DIAGNOSTICS=$(AICE_DIAGNOSTICS)
EXTRA_ELF_DEPENDENCIES := usb_config.h funconfig.h usb_aice.h aice_protocol.h sdp.h \
                         sdp_dim_profiles.h ../usb_bootloader/boot_config.h Makefile
LDFLAGS += -Wl,--defsym=APP_FLASH_END=0x3C000,--defsym=APP_RAM_SIZE=12288,--defsym=APP_VECTOR_TAG=0xF3F9BDA9
include ../../ch32fun/ch32fun.mk
$(GENERATED_LD_FILE) $(TARGET).elf: | $(OUTPUT_DIR)
$(OUTPUT_DIR):
ifeq ($(OS),Windows_NT)
	cmd /c "if not exist $(subst /,\,$@) mkdir $(subst /,\,$@)"
else
	mkdir -p "$@"
endif
.PHONY: all CH570 clean
all: build
CH570: build
clean: cv_clean
