ROOT := $(abspath ../..)
BUILD := $(ROOT)/build/sixth_plugins
CONFIG := $(ROOT)/tools/local/bin/yosys-config
YOSYS := $(ROOT)/tools/local/bin/yosys
NATIVE := $(ROOT)/build/native_share/native_share.so
CURRENT := $(ROOT)/src/current
COMPILE = "$(CONFIG)" --exec --cxx --cxxflags -O2 -MMD -MP -I"$(ROOT)/tools/local/share/yosys/include" -I"$(ROOT)/src" -I"$(CURRENT)" -I"$(BUILD)"
LINK = "$(CONFIG)" --exec --cxx --linkflags -shared
NETWORK := mux_network_trial output_network macc_matching selector_lifting rewrite
FORMS := s32 u32 s33
PPG := $(foreach form,$(FORMS),$(BUILD)/$(form)/booth.il)
vpath %.cpp $(CURRENT)

.PHONY: all kernels
all: kernels $(BUILD)/mux_network_trial.so $(BUILD)/mux_route_share.so $(BUILD)/adder_protection.so $(BUILD)/word_rewrite.so
kernels: $(BUILD)/booth_dadda.so $(BUILD)/narrow_booth.so

$(BUILD)/s32/booth.il: s32/booth32.v
$(BUILD)/u32/booth.il: u32/booth32.v
$(BUILD)/s33/booth.il: s33/booth33.v
$(PPG): $(YOSYS) Makefile
	mkdir -p "$(@D)"
	cp "$(filter %.v,$^)" "$(@D)/"
	cd "$(@D)" && "$(YOSYS)" -QT -p 'read_verilog $(notdir $(filter %.v,$^)); hierarchy -check -top $(basename $(notdir $(filter %.v,$^))); proc; opt; wreduce; alumacc; opt; check -assert; write_rtlil booth.il' > ppg.log

$(BUILD)/booth_kernels.h: $(PPG) Makefile
	{ for form in $(FORMS); do printf 'static constexpr char %s[] = R"booth(\n' "$$form"; cat "$(BUILD)/$$form/booth.il"; printf ')booth";\n'; done; } > "$@.tmp"
	mv "$@.tmp" "$@"

$(BUILD)/adder_protection.o: COMPILE += -I"$(ROOT)/tools/yosys"
$(BUILD)/booth_dadda.o: $(BUILD)/booth_kernels.h
$(BUILD)/mux_network_trial.so: $(addprefix $(BUILD)/,$(addsuffix .o,$(NETWORK))) $(NATIVE)
	$(LINK) -o "$@" $^ --libs
$(BUILD)/mux_route_share.so: $(BUILD)/mux_route_share.o $(NATIVE)
	$(LINK) -o "$@" $^ --libs
$(BUILD)/adder_protection.so: $(BUILD)/adder_protection.o $(NATIVE)
	$(LINK) -o "$@" $^ --libs
$(BUILD)/%.so: $(BUILD)/%.o
	$(LINK) -o "$@" $< --libs
$(BUILD)/%.o: %.cpp Makefile $(CONFIG) | $(BUILD)
	$(COMPILE) -c "$<" -o "$@"
$(BUILD):
	mkdir -p "$@"

.SECONDARY:
-include $(wildcard $(BUILD)/*.d)
