ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := $(ROOT)/build/block_cover
PLUGIN := $(BUILD)/block_cover.so

.PHONY: all
all: $(PLUGIN)

$(PLUGIN): block_cover.cpp Makefile $(CONFIG)
	mkdir -p "$(BUILD)"
	"$(CONFIG)" --exec --cxx --cxxflags -O2 -I"$(ROOT)/tools/local/share/yosys/include" -I"$(ROOT)/tools/yosys" --linkflags -shared -o "$@" "$<" --libs
