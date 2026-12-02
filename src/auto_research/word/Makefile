ROOT := $(abspath ../../..)
BUILD := $(ROOT)/build/auto_word
YOSYS_CONFIG := $(ROOT)/tools/local/bin/yosys-config

.PHONY: all
all: $(BUILD)/auto_word.so

$(BUILD)/auto_word.so: auto_word.cpp Makefile $(wildcard ../../matrix_decomp/*.h)
	mkdir -p "$(BUILD)"
	"$(YOSYS_CONFIG)" --exec --cxx --cxxflags --linkflags -O2 -shared -I"$(ROOT)/tools/local/share/yosys/include" -o "$@" auto_word.cpp --libs
