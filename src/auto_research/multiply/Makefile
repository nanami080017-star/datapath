ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := $(ROOT)/build/auto_multiply
PLUGIN := $(BUILD)/auto_multiply.so
SOURCES := auto_multiply.cpp ../../current/visibility.cpp
HEADERS := mixed_rows.h ../../current/area_model.h ../../current/visibility.h ../../product_arithmetic/dadda_plan.h \
           ../../product_arithmetic/product_shape.h ../../sixth_plugins/compressor_endpoints.h

.PHONY: all
all: $(PLUGIN)

$(PLUGIN): $(SOURCES) $(HEADERS) Makefile $(CONFIG)
	mkdir -p "$(@D)"
	"$(CONFIG)" --exec --cxx --cxxflags -O2 -I"$(ROOT)/tools/local/share/yosys/include" --linkflags -shared -o "$@.tmp" $(SOURCES) --libs
	mv "$@.tmp" "$@"

