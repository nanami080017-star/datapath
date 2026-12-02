ROOT := $(abspath ../../..)
SNAPSHOT := $(ROOT)/baselines/array16/snapshot
BUILD := $(ROOT)/build/auto_adder_protect_defined
PLUGIN := $(BUILD)/adder_protect_defined.so
CONFIG := $(ROOT)/tools/local/bin/yosys-config
NATIVE := $(SNAPSHOT)/build/native_share/native_share.so
SOURCE := $(ROOT)/src/sixth_plugins/adder_protection.cpp
HEADERS := $(ROOT)/src/sixth_plugins/compressor_endpoints.h $(ROOT)/src/current/liberty_cover.h

$(PLUGIN): $(SOURCE) $(HEADERS) $(NATIVE) $(CONFIG) Makefile | $(BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DADDER_PROTECT_DEFINED_XNOR \
		-I"$(ROOT)/tools/local/share/yosys/include" -I"$(ROOT)/tools/yosys" -I"$(ROOT)/src/current" "$(SOURCE)" "$(NATIVE)"
	mv "$@.tmp" "$@"

$(BUILD):
	mkdir -p "$@"
