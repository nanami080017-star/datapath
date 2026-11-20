ROOT ?= $(abspath ../..)
YOSYS_CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD_DIR ?= $(ROOT)/build/$(notdir $(CURDIR))
BUILD_DIR := $(abspath $(BUILD_DIR))
PLUGIN := $(BUILD_DIR)/xls_share.so
OBJECTS := $(SOURCES:%.cpp=$(BUILD_DIR)/%.cpp.o)
SOURCE_FILES := $(SOURCES) $(wildcard *.h *.py *.tcl) Makefile ../plugin.mk

.PHONY: all
all: $(PLUGIN)

$(PLUGIN): $(OBJECTS) $(SOURCE_FILES)
	"$(YOSYS_CONFIG)" --exec --cxx --linkflags -shared -o "$@" $(OBJECTS) --libs
	cd "$(ROOT)" && sha256sum $(patsubst $(ROOT)/%,%,$(abspath $(SOURCE_FILES))) > "$@.sources.sha256"

$(BUILD_DIR)/%.cpp.o: %.cpp Makefile ../plugin.mk | $(BUILD_DIR)
	"$(YOSYS_CONFIG)" --exec --cxx --cxxflags -O2 -MMD -MP -I"$(ROOT)/tools/local/share/yosys/include" -c "$<" -o "$@"

$(BUILD_DIR):
	mkdir -p "$@"

-include $(OBJECTS:.o=.d)
