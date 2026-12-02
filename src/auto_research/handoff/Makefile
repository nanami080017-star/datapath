ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
PLUGIN := $(ROOT)/build/auto_handoff/auto_handoff.so
$(PLUGIN): handoff.cpp emit_alu.h Makefile
	@mkdir -p "$(@D)"
	"$(CONFIG)" --exec --cxx -I"$(ROOT)/tools/local/share/yosys/include" -I"$(ROOT)/tools/yosys" --cxxflags -O2 --linkflags -shared -o "$@.tmp" "$<" --libs
	mv "$@.tmp" "$@"
