ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := $(ROOT)/build/auto_carry
PLUGIN := $(BUILD)/auto_carry.so
INCLUDE := $(ROOT)/tools/local/share/yosys/include

$(PLUGIN): auto_carry.cpp Makefile $(CONFIG) | $(BUILD)
	"$(CONFIG)" --build "$@" -O2 -I"$(INCLUDE)" -MMD -MP -MF "$(BUILD)/auto_carry.d" "$<"

$(BUILD):
	mkdir -p "$@"

-include $(BUILD)/auto_carry.d
