# Verilator model of soc_top plus the C++ harness (docs/spec.md 7).
#
#   make                    build/sim/soc_sim         BTB + 2-bit BHT, 16-byte NPU DMA port
#   make BP_MODE=0          build/sim/soc_sim_bp0     static not-taken prediction
#   make NPU_DMA_BYTES=4    build/sim/soc_sim_dma4    4- (or 8-) byte NPU DMA port
#   make RANDRESET=1        build/sim/soc_sim_randreset
#                           unreset state starts random (seed 1, or
#                           +verilator+seed+N) instead of zero
#   make SERIAL_UART=1      build/sim/soc_sim_uart
#                           the real UART (SIM = 0, UART_DIV clocks per bit,
#                           default 5; soc_sim_uart9 for UART_DIV=9);
#                           stdout is decoded from uart_txd
#
#   make HEX_BOOT=1         build/sim/soc_sim_hex
#                           IMEM and DMEM start from the tools/elf2hex.py
#                           images in soc_sim_hex.images/ (imem.hex,
#                           dmem<b>.hex), like the block RAMs of the FPGA
#                           build, not from the ELF on the command line
#
# The knobs combine (BP_MODE=0 NPU_DMA_BYTES=4 builds soc_sim_bp0_dma4).
#
# Tracing is compiled in but only enabled at run time by --vcd, so normal
# runs pay almost nothing for it.

include ../mk/toolchain.mk

BP_MODE       ?= 1
NPU_DMA_BYTES ?= 16
RANDRESET     ?= 0
SERIAL_UART   ?= 0
UART_DIV      ?= 5
HEX_BOOT      ?= 0

VARIANT := $(if $(filter 1,$(BP_MODE)),,_bp$(BP_MODE))$(if $(filter 16,$(NPU_DMA_BYTES)),,_dma$(NPU_DMA_BYTES))$(if $(filter 1,$(RANDRESET)),_randreset)$(if $(filter 1,$(SERIAL_UART)),_uart$(filter-out 5,$(UART_DIV)))$(if $(filter 1,$(HEX_BOOT)),_hex)

SIM_DIR := $(BUILD_DIR)/sim
SIM_BIN := $(SIM_DIR)/soc_sim$(VARIANT)
OBJ_DIR := $(SIM_DIR)/obj$(VARIANT)

# The fast settings let Verilator zero what is not reset; the randomized
# build makes every such value (and every X assignment) random instead, so
# a missing reset or an X dependence shows up as a failing test.
ifeq ($(RANDRESET),1)
  X_FLAGS  := --x-assign unique --x-initial unique
  CPP_DEFS := -DSOC_SIM_RANDOM_INIT
else
  X_FLAGS  := --x-assign fast --x-initial fast
  CPP_DEFS :=
endif

ifeq ($(SERIAL_UART),1)
  SOC_PARAMS := -GSIM=0 -GUART_DIV=$(UART_DIV)
  CPP_DEFS   += -DSOC_SIM_SERIAL_UART -DSOC_SIM_UART_DIV=$(UART_DIV)
else
  SOC_PARAMS := -GSIM=1
endif

# The model reads the files when it starts, so one build runs any program.
ifeq ($(HEX_BOOT),1)
  SOC_PARAMS += '-GIMEM_INIT="$(SIM_BIN).images/imem.hex"' '-GDMEM_INIT="$(SIM_BIN).images/dmem"'
endif

RTL_DIR  := $(REPO_ROOT)/rtl
RTL_SRCS := $(wildcard $(RTL_DIR)/*/*.sv $(RTL_DIR)/*/*.f)
CPP_SRCS := $(CURDIR)/soc_sim.cpp $(CURDIR)/elf_loader.cpp
CPP_DEPS := $(CPP_SRCS) $(CURDIR)/elf_loader.h

CXX_OPT := -O3

VFLAGS := --cc --exe --build -j 0 --trace \
          -O3 $(X_FLAGS) \
          --top-module soc_top -GBP_MODE=$(BP_MODE) -GNPU_DMA_BYTES=$(NPU_DMA_BYTES) $(SOC_PARAMS) \
          --Mdir $(OBJ_DIR) -o $(SIM_BIN) \
          -CFLAGS "$(CXX_OPT) -std=c++17 $(CPP_DEFS)" \
          -MAKEFLAGS "OPT_FAST=$(CXX_OPT) OPT_SLOW=$(CXX_OPT) OPT_GLOBAL=$(CXX_OPT)"

.PHONY: all clean
all: $(SIM_BIN)

$(SIM_BIN): $(RTL_SRCS) $(CPP_DEPS) sim.vlt Makefile
	@mkdir -p $(SIM_DIR)
	$(VERILATOR) $(VFLAGS) sim.vlt -F $(RTL_DIR)/soc/soc.f $(CPP_SRCS)

clean:
	rm -rf $(SIM_DIR)/obj $(SIM_DIR)/obj_* $(SIM_DIR)/soc_sim $(SIM_DIR)/soc_sim_*
