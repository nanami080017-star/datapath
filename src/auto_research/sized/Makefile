ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := $(ROOT)/build/auto_sized
PLUGIN := $(BUILD)/auto_sized.so
INCLUDE := $(ROOT)/tools/local/share/yosys/include

$(PLUGIN): auto_sized.cpp ../handoff/emit_alu.h Makefile $(CONFIG) | $(BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -I"$(INCLUDE)" -MMD -MP -MT "$@" -MF "$(BUILD)/auto_sized.d" "$<"
	mv "$@.tmp" "$@"

$(BUILD):
	mkdir -p "$@"

-include $(BUILD)/auto_sized.d
