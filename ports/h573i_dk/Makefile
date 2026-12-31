# DeckOS firmware for the STM32H573I-DK.
#   make            build build/deckos.elf, .hex and .bin
#   make flash      program over the ST-LINK with STM32CubeProgrammer
#   make size       show flash and RAM use
# Needs arm-none-eabi-gcc ST's STM32CubeH5 drivers and lwIP (run tools/fetch_vendor.sh).

ROOT     := ../..
CUBE_H5  ?= $(ROOT)/third_party/STM32CubeH5
BUILD    := build
TARGET   := deckos

PREFIX   ?= arm-none-eabi-
CC       := $(PREFIX)gcc
OBJCOPY  := $(PREFIX)objcopy
SIZE     := $(PREFIX)size

# STM32CubeProgrammer CLI. Default: the copy bundled with STM32CubeIDE on macOS.
CUBEPROG ?= $(firstword $(wildcard /Applications/STM32CubeIDE.app/Contents/Eclipse/plugins/com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.*/tools/bin/STM32_Programmer_CLI) STM32_Programmer_CLI)

HAL_DIR  := $(CUBE_H5)/Drivers/STM32H5xx_HAL_Driver
BSP_DIR  := $(CUBE_H5)/Drivers/BSP/STM32H573I-DK

HAL_SRCS := $(addprefix $(HAL_DIR)/Src/stm32h5xx_hal, .c _cortex.c _rcc.c _rcc_ex.c _gpio.c \
              _pwr.c _pwr_ex.c _flash.c _flash_ex.c _uart.c _uart_ex.c _icache.c \
              _dma.c _dma_ex.c _exti.c _eth.c _eth_ex.c _sai.c _sai_ex.c _sram.c _rng.c _rng_ex.c) \
            $(HAL_DIR)/Src/stm32h5xx_ll_fmc.c
ST7789   := $(CUBE_H5)/Drivers/BSP/Components/st7789h2
BSP_SRCS := $(BSP_DIR)/stm32h573i_discovery.c $(BSP_DIR)/stm32h573i_discovery_lcd.c \
            $(ST7789)/st7789h2.c $(ST7789)/st7789h2_reg.c

DECK_SRCS := $(addprefix $(ROOT)/core/src/, deck_event.c deck_app.c deck_console.c \
               deck_shell.c deck_telemetry.c deck_main.c deck_link.c deck_power.c deck_intent.c deck_time.c deck_log.c deck_panel.c deck_crypto.c) \
             $(addprefix $(ROOT)/apps/, apps.c launcher.c sysinfo.c ledlab.c)

# The outside network: DeckOS's own code on lwIP.
LWIP     := $(ROOT)/third_party/lwip/src
NET_SRCS := $(ROOT)/net/deck_net.c $(addprefix $(LWIP)/core/, init.c def.c dns.c inet_chksum.c ip.c mem.c memp.c \
              netif.c pbuf.c raw.c timeouts.c udp.c ipv4/dhcp.c ipv4/etharp.c ipv4/icmp.c ipv4/ip4.c ipv4/ip4_addr.c) \
            $(LWIP)/netif/ethernet.c

PORT_SRCS := Src/main.c Src/port_h573.c Src/h573_screen.c Src/h573_link.c Src/h573_security.c Src/h573_eth.c Src/h573_mic.c Src/h573_power.c $(ROOT)/listen/deck_listen.c Src/stm32h5xx_it.c Src/system_stm32h5xx.c
ASM_SRCS  := Startup/startup_stm32h573iikxq.s

SRCS := $(PORT_SRCS) $(DECK_SRCS) $(NET_SRCS) $(HAL_SRCS) $(BSP_SRCS)
OBJS := $(addprefix $(BUILD)/obj/, $(notdir $(SRCS:.c=.o)) $(notdir $(ASM_SRCS:.s=.o)))
vpath %.c $(sort $(dir $(SRCS)))
vpath %.s $(sort $(dir $(ASM_SRCS)))

MCU     := -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard
DEFS    := -DUSE_HAL_DRIVER -DSTM32H573xx -DETH_RX_DESC_CNT=8U
INCS    := -IInc -I$(ROOT)/core/include -I$(HAL_DIR)/Inc -I$(BSP_DIR) \
           -I$(ROOT)/ports/k10/main -I$(ROOT)/net -I$(ROOT)/listen -isystem $(LWIP)/include \
           -I$(CUBE_H5)/Drivers/CMSIS/Device/ST/STM32H5xx/Include -I$(CUBE_H5)/Drivers/CMSIS/Include
CFLAGS  := $(MCU) $(DEFS) $(INCS) -std=gnu11 -Os -g3 -Wall -ffunction-sections -fdata-sections
LDFLAGS := $(MCU) -TSTM32H573IIKXQ_FLASH.ld --specs=nano.specs --specs=nosys.specs \
           -Wl,--gc-sections -Wl,-Map=$(BUILD)/$(TARGET).map -Wl,--no-warn-rwx-segments

.PHONY: all flash size clean check-vendor
all: check-vendor $(BUILD)/$(TARGET).hex $(BUILD)/$(TARGET).bin size

check-vendor:
	@test -d $(HAL_DIR)/Src -a -d $(ST7789) -a -d $(LWIP) || { echo "STM32CubeH5 or lwIP not found in third_party/. Run tools/fetch_vendor.sh from the repo root."; exit 1; }

$(BUILD)/obj/%.o: %.c | $(BUILD)/obj
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/obj/%.o: %.s | $(BUILD)/obj
	$(CC) $(MCU) -x assembler-with-cpp -c $< -o $@

$(BUILD)/$(TARGET).elf: $(OBJS)
	$(CC) $(OBJS) $(LDFLAGS) -lm -o $@

$(BUILD)/$(TARGET).hex: $(BUILD)/$(TARGET).elf
	$(OBJCOPY) -O ihex $< $@

$(BUILD)/$(TARGET).bin: $(BUILD)/$(TARGET).elf
	$(OBJCOPY) -O binary $< $@

$(BUILD)/obj:
	mkdir -p $@

size: $(BUILD)/$(TARGET).elf
	$(SIZE) $<

flash: all
	"$(CUBEPROG)" -c port=SWD mode=UR -w $(BUILD)/$(TARGET).hex -v -rst

clean:
	rm -rf $(BUILD)

# Runs 96 000 times a second while the microphone is on: speed before size.
$(BUILD)/%deck_listen.o: CFLAGS += -O3
