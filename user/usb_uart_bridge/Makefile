.DEFAULT_GOAL := all
SUPPORTED_MCUS := CH570 CH32X033
SUPPORTED_MODES := uart rs485
ifeq ($(OS),Windows_NT)
ifneq ($(shell where riscv-none-embed-gcc 2>nul),)
PREFIX ?= riscv-none-embed
endif
endif

ifndef SINGLE_MCU_BUILD
.PHONY: all build clean flash $(SUPPORTED_MCUS) $(SUPPORTED_MODES)
all: $(SUPPORTED_MCUS)
$(SUPPORTED_MCUS):
	$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=$@ MODE=uart build
	$(if $(filter CH570,$@),$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=$@ MODE=rs485 build)
$(SUPPORTED_MODES):
	$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=CH570 MODE=$@ build
ifdef TARGET_MCU
build:
ifdef MODE
	$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=$(TARGET_MCU) MODE=$(MODE) build
else
	$(MAKE) $(TARGET_MCU)
endif
else
build: all
endif
flash:
ifndef TARGET_MCU
	$(error Specify TARGET_MCU=CH570 or CH32X033 and MODE=uart (rs485 is CH570 only))
else
ifndef MODE
	$(error Specify MODE=uart or rs485)
else
	$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=$(TARGET_MCU) MODE=$(MODE) flash
endif
endif
clean:
	$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=CH570 MODE=uart clean
	$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=CH570 MODE=rs485 clean
	$(MAKE) SINGLE_MCU_BUILD=1 TARGET_MCU=CH32X033 MODE=uart clean
else
ifeq ($(filter $(TARGET_MCU),$(SUPPORTED_MCUS)),)
$(error Unsupported TARGET_MCU '$(TARGET_MCU)')
endif
ifeq ($(filter $(MODE),$(SUPPORTED_MODES)),)
$(error Unsupported MODE '$(MODE)')
endif
OUTPUT_DIR := build/$(TARGET_MCU)/$(MODE)
TARGET := $(OUTPUT_DIR)/usb_$(MODE)
ENABLE_FPU := 0
LINKER_SCRIPT := app.ld
ADDITIONAL_C_FILES := ../../extralibs/fsusb.c uart.c usb_identity.c
override GENERATED_LD_FILE := $(OUTPUT_DIR)/generated_$(TARGET_MCU).ld
override FILES_TO_COMPILE := ../../ch32fun/ch32fun.c usb_uart_bridge.c $(ADDITIONAL_C_FILES)
EXTRA_ELF_DEPENDENCIES := uart.h ring.h board.h usb_identity.h usb_config.h funconfig.h app.ld Makefile
EXTRA_CFLAGS += -D$(TARGET_MCU) -DBRIDGE_RS485=$(if $(filter rs485,$(MODE)),1,0)
ifeq ($(TARGET_MCU),CH32X033)
ifneq ($(MODE),uart)
$(error CH32X033 supports MODE=uart)
endif
TARGET_MCU_PACKAGE ?= CH32X033F8P6
LDFLAGS += -Wl,--defsym=APP_FLASH_END=0xF800,--defsym=APP_RAM_SIZE=20464,--defsym=APP_VECTOR_OFFSET=0x100,--defsym=APP_VECTOR_TAG=0xF033BDA9
else
LDFLAGS += -Wl,--defsym=APP_FLASH_END=0x3C000,--defsym=APP_RAM_SIZE=12288,--defsym=APP_VECTOR_OFFSET=0x14,--defsym=APP_VECTOR_TAG=0xF3F9BDA9
endif
BRIDGE_PROGRAMMER = $(MINICHLINK)/minichlink$(if $(filter Windows_NT,$(OS)),.exe)
FLASH_COMMAND = "$(BRIDGE_PROGRAMMER)" -C b003boot -w "$(TARGET).bin" 0x1000 -b
include ../../ch32fun/ch32fun.mk
$(GENERATED_LD_FILE) $(TARGET).elf: | $(OUTPUT_DIR)
$(OUTPUT_DIR):
ifeq ($(OS),Windows_NT)
	cmd /c "if not exist $(subst /,\,$@) mkdir $(subst /,\,$@)"
else
	mkdir -p "$@"
endif
.PHONY: all flash clean
all: build
flash: $(TARGET).bin
	$(MAKE) -C "$(MINICHLINK)" $(notdir $(BRIDGE_PROGRAMMER))
	$(FLASH_COMMAND)
clean: cv_clean
endif
