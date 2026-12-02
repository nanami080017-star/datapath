ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
NATIVE := $(ROOT)/build/native_share/native_share.so
PLUGIN := $(ROOT)/build/block_region/block_region.so

.PHONY: all
all: $(PLUGIN)

$(PLUGIN): region.cpp recipe.h Makefile ../../current/liberty_cover.h $(NATIVE) $(CONFIG)
	@mkdir -p "$(@D)"
	"$(CONFIG)" --exec --cxx -I"$(ROOT)/tools/local/share/yosys/include" --cxxflags -O2 --linkflags -shared -o "$@.tmp" "$<" "$(NATIVE)" --libs
	mv "$@.tmp" "$@"
