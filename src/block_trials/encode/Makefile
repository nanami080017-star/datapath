ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := $(ROOT)/build/block_encode
PLUGIN := $(BUILD)/block_encode.so

.PHONY: all
all: $(PLUGIN) $(PLUGIN).sources.sha256

$(PLUGIN): block_encode.cpp truth.h ../../current/area_model.h Makefile $(CONFIG)
	mkdir -p "$(@D)"
	"$(CONFIG)" --exec --cxx --cxxflags -O2 -I"$(ROOT)/tools/local/share/yosys/include" --linkflags -shared -o "$@" "$<" --libs

$(PLUGIN).sources.sha256: $(PLUGIN)
	cd "$(ROOT)" && sha256sum src/block_trials/encode/Makefile src/block_trials/encode/block_encode.cpp src/block_trials/encode/truth.h src/current/area_model.h tools/local/bin/yosys-config > "$@"

