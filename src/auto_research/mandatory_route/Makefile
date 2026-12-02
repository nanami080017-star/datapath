ROOT := $(abspath ../../..)
SNAPSHOT := $(ROOT)/baselines/array16/snapshot
ORIGINAL := $(SNAPSHOT)/src/sixth_plugins/word_rewrite.cpp
CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := $(ROOT)/build/auto_mandatory_route
SOURCE := $(BUILD)/mandatory_route.cpp
PLUGIN := $(BUILD)/mandatory_route.so
HEADERS := $(SNAPSHOT)/src/current/area_model.h $(SNAPSHOT)/src/product_arithmetic/product_cost.h \
           $(SNAPSHOT)/src/product_arithmetic/product_shape.h

.PHONY: all
all: $(PLUGIN)

$(SOURCE): $(ORIGINAL) mandatory_route.patch Makefile
	mkdir -p "$(@D)"
	patch --fuzz=0 --no-backup-if-mismatch -o "$@.tmp" "$(ORIGINAL)" mandatory_route.patch
	mv "$@.tmp" "$@"

$(PLUGIN): $(SOURCE) $(HEADERS) $(CONFIG) Makefile
	"$(CONFIG)" --exec --cxx --cxxflags -O2 -I"$(ROOT)/tools/local/share/yosys/include" \
		-I"$(SNAPSHOT)/src" -I"$(SNAPSHOT)/src/current" --linkflags -shared -o "$@.tmp" "$<" --libs
	mv "$@.tmp" "$@"

