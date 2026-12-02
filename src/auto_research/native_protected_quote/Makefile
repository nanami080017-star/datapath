ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
INCLUDE := $(ROOT)/tools/local/share/yosys/include
SOURCE := $(ROOT)/src
BUILD := $(ROOT)/build/auto_native_protected_quote
PLUGIN := $(BUILD)/auto_native_protected_quote.so
NAMES := pass binding lifting plan product_extract sum_extract visibility eligibility macc_sharing gate_cost area liberty_cover
OBJECTS := $(addprefix $(BUILD)/,$(addsuffix .o,$(NAMES)))
VPATH := $(SOURCE)/native_share:$(SOURCE)/current

.PHONY: all
all: $(PLUGIN)

$(PLUGIN): $(OBJECTS)
	"$(CONFIG)" --exec --cxx --linkflags -shared -Wl,-Bsymbolic -o "$@.tmp" $(OBJECTS) --libs
	mv "$@.tmp" "$@"

$(BUILD)/%.o: %.cpp Makefile | $(BUILD)
	"$(CONFIG)" --exec --cxx --cxxflags -O2 -MMD -MP -I"$(INCLUDE)" -DAUTO_NATIVE_PROTECTED_QUOTE -c "$<" -o "$@"

$(BUILD):
	mkdir -p "$@"

-include $(OBJECTS:.o=.d)
