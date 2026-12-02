ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
PLUGIN := $(ROOT)/build/auto_partition/auto_partition.so

$(PLUGIN): auto_partition.cpp Makefile
	@mkdir -p "$(@D)"
	"$(CONFIG)" --exec --cxx -I"$(ROOT)/tools/local/share/yosys/include" --cxxflags -O2 --linkflags -shared -o "$@.tmp" "$<" --libs
	mv "$@.tmp" "$@"
