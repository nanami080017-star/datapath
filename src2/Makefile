PROJECT := $(abspath ..)
BUILD := $(PROJECT)/build/src2
YOSYS := $(PROJECT)/tools/local/bin/yosys
CONFIG := $(PROJECT)/tools/local/bin/yosys-config
INCLUDE := $(PROJECT)/tools/local/share/yosys/include
COMPILER = "$(CONFIG)" --exec --cxx --cxxflags -O2 -MMD -MP \
           -I"$(INCLUDE)" -I"$(CURDIR)" -I"$(CURDIR)/shared" -I"$(PROJECT)/tools/yosys" -I"$(BUILD)"
LINK = "$(CONFIG)" --exec --cxx --linkflags -shared

NATIVE := $(BUILD)/native_share.so
NATIVE_SOURCES := $(addprefix native_share/,pass.cpp binding.cpp lifting.cpp plan.cpp product_extract.cpp sum_extract.cpp) \
                  $(addprefix shared/,visibility.cpp eligibility.cpp macc_sharing.cpp gate_cost.cpp area.cpp liberty_cover.cpp)
PLUGINS := $(NATIVE) $(addprefix $(BUILD)/,word_rewrite.so mux_network_trial.so mux_route_share.so \
                        booth_dadda.so auto_matrix_guards.so auto_carry.so adder_protection.so)

.PHONY: all
all: $(PLUGINS)

$(NATIVE): $(addprefix $(BUILD)/,$(NATIVE_SOURCES:.cpp=.o))
$(BUILD)/word_rewrite.so: $(BUILD)/word/word_rewrite.o
$(BUILD)/mux_network_trial.so: $(BUILD)/mux/mux_network_trial.o $(BUILD)/mux/output_network.o $(NATIVE)
$(BUILD)/mux_route_share.so: $(BUILD)/mux/mux_route_share.o $(NATIVE)
$(BUILD)/booth_dadda.so: $(BUILD)/booth/booth_dadda.o
$(BUILD)/auto_matrix_guards.so: $(BUILD)/columns/auto_matrix_guards.o $(BUILD)/shared/visibility.o
$(BUILD)/auto_carry.so: $(BUILD)/carry/auto_carry.o
$(BUILD)/adder_protection.so: $(BUILD)/protection/adder_protection.o $(NATIVE)
$(PLUGINS):
	$(LINK) -o "$@.tmp" $^ --libs
	mv "$@.tmp" "$@"

$(BUILD)/%.o: %.cpp Makefile $(CONFIG)
	mkdir -p "$(@D)"
	$(COMPILER) -c "$<" -o "$@"

FORMS := s32 u32 s33
KERNELS := $(foreach form,$(FORMS),$(BUILD)/$(form)/booth.il)
$(BUILD)/s32/booth.il: booth/s32/booth32.v
$(BUILD)/u32/booth.il: booth/u32/booth32.v
$(BUILD)/s33/booth.il: booth/s33/booth33.v
$(KERNELS): $(YOSYS) Makefile
	mkdir -p "$(@D)"
	cp "$(filter %.v,$^)" "$(@D)/"
	cd "$(@D)" && "$(YOSYS)" -QT -p 'read_verilog $(notdir $(filter %.v,$^)); hierarchy -check -top $(basename $(notdir $(filter %.v,$^))); proc; opt; wreduce; alumacc; opt; check -assert; write_rtlil booth.il' > ppg.log

$(BUILD)/booth_kernels.h: $(KERNELS)
	{ for form in $(FORMS); do printf 'static constexpr char %s[] = R"booth(\n' "$$form"; cat "$(BUILD)/$$form/booth.il"; printf ')booth";\n'; done; } > "$@.tmp"
	mv "$@.tmp" "$@"

$(BUILD)/booth/booth_dadda.o: $(BUILD)/booth_kernels.h

-include $(wildcard $(BUILD)/*/*.d)
