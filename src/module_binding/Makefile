ROOT ?= $(abspath ../..)
YOSYS_CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD_DIR ?= $(ROOT)/build/module_binding
BUILD_DIR := $(abspath $(BUILD_DIR))
NATIVE := $(abspath $(ROOT)/build/native_share/native_share.so)
PLUGIN := $(BUILD_DIR)/module_binding.so
OBJECTS := $(BUILD_DIR)/pass.cpp.o $(BUILD_DIR)/rewrite.cpp.o

.PHONY: all
all: $(PLUGIN) $(BUILD_DIR)/whole_cost.so

$(PLUGIN): $(OBJECTS) $(NATIVE)
	"$(YOSYS_CONFIG)" --exec --cxx --linkflags -shared -o "$@" $(OBJECTS) "$(NATIVE)" --libs

$(BUILD_DIR)/whole_cost.so: whole_cost.cpp ../current/liberty_cover.h Makefile $(NATIVE) | $(BUILD_DIR)
	"$(YOSYS_CONFIG)" --exec --cxx --cxxflags -O2 -I"$(ROOT)/tools/local/share/yosys/include" --linkflags -shared -o "$@" "$<" "$(NATIVE)" --libs

$(BUILD_DIR)/pass.cpp.o: pass.cpp Makefile $(YOSYS_CONFIG) | $(BUILD_DIR)
	"$(YOSYS_CONFIG)" --exec --cxx --cxxflags -O2 -MMD -MP -I"$(ROOT)/tools/local/share/yosys/include" -c "$<" -o "$@"

$(BUILD_DIR)/rewrite.cpp.o: ../current/rewrite.cpp Makefile $(YOSYS_CONFIG) | $(BUILD_DIR)
	"$(YOSYS_CONFIG)" --exec --cxx --cxxflags -O2 -MMD -MP -I"$(ROOT)/tools/local/share/yosys/include" -c "$<" -o "$@"

$(BUILD_DIR):
	mkdir -p "$@"

-include $(OBJECTS:.o=.d)
