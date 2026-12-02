ROOT ?= $(abspath ../..)
YOSYS_CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD_DIR ?= $(ROOT)/build/$(notdir $(CURDIR))
BUILD_DIR := $(abspath $(BUILD_DIR))
PLUGIN_NAME ?= xls_share
PLUGIN := $(BUILD_DIR)/$(PLUGIN_NAME).so
MANIFEST := $(PLUGIN).sources.sha256
OBJECTS := $(addprefix $(BUILD_DIR)/,$(notdir $(SOURCES:%.cpp=%.cpp.o)))
SOURCE_FILES := $(SOURCES) $(wildcard *.h *.py *.tcl) Makefile ../plugin.mk $(YOSYS_CONFIG)

.PHONY: all
all: $(PLUGIN) $(MANIFEST)

$(PLUGIN): $(OBJECTS) $(SOURCE_FILES)
	"$(YOSYS_CONFIG)" --exec --cxx --linkflags -shared -o "$@" $(OBJECTS) --libs

$(MANIFEST): $(PLUGIN)
	{ printf '%s\n' $(SOURCE_FILES); \
	  awk '{ sub(/^[^ ]+:/, ""); for (i=1; i<=NF; i++) if ($$i != "\\") print $$i }' $(OBJECTS:.o=.d); } \
	  | xargs realpath -s --relative-to="$(ROOT)" | LC_ALL=C sort -u \
	  | (cd "$(ROOT)" && xargs sha256sum) > "$@"

$(BUILD_DIR)/%.cpp.o: %.cpp Makefile ../plugin.mk $(YOSYS_CONFIG) | $(BUILD_DIR)
	"$(YOSYS_CONFIG)" --exec --cxx --cxxflags -O2 -MMD -MP -I"$(ROOT)/tools/local/share/yosys/include" -c "$<" -o "$@"

$(BUILD_DIR):
	mkdir -p "$@"

-include $(OBJECTS:.o=.d)
