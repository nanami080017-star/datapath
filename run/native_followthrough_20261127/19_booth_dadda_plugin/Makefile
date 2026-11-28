ROOT := $(abspath ../../..)
YOSYS := $(ROOT)/tools/local/bin/yosys
YOSYS_CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := build
S32 := ../09_radix8_3505/booth32.v
U32 := ../15_unsigned_booth_0470/booth32.v
S33 := ../16_signed33_booth_3641/booth33.v
FORMS := s32 u32 s33
PPG := $(addsuffix /booth.il,$(addprefix $(BUILD)/,$(FORMS)))

.PHONY: all
all: $(BUILD)/booth_dadda.so

$(BUILD)/s32/booth.il: $(S32)
$(BUILD)/u32/booth.il: $(U32)
$(BUILD)/s33/booth.il: $(S33)
$(PPG): $(YOSYS) Makefile
	mkdir -p "$(@D)"
	cp "$(filter %.v,$^)" "$(@D)/"
	cd "$(@D)" && "$(YOSYS)" -QT -p 'read_verilog $(notdir $(filter %.v,$^)); hierarchy -check -top $(basename $(notdir $(filter %.v,$^))); proc; opt; wreduce; alumacc; opt; check -assert; write_rtlil booth.il' > ppg.log
	cmp "$(filter %.v,$^)" "$(@D)/$(notdir $(filter %.v,$^))"

$(BUILD)/booth_kernels.h: $(PPG) Makefile
	{ for form in $(FORMS); do \
	    printf 'static constexpr char %s[] = R"booth(\n' "$$form"; \
	    cat "$(BUILD)/$$form/booth.il"; \
	    printf ')booth";\n'; \
	  done; } > "$@.tmp"
	mv "$@.tmp" "$@"

$(BUILD)/booth_dadda.so: booth_dadda.cpp $(BUILD)/booth_kernels.h $(YOSYS_CONFIG) Makefile
	"$(YOSYS_CONFIG)" --exec --cxx --cxxflags -O2 -shared -I"$(BUILD)" -I"$(ROOT)/tools/local/share/yosys/include" -o "$@" booth_dadda.cpp --linkflags --libs
