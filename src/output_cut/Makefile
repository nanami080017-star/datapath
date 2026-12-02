ROOT := $(abspath ../..)
SOLVER := $(ROOT)/build/output_cut/mincut

.PHONY: all
all: $(SOLVER)

$(SOLVER): mincut.cpp Makefile
	mkdir -p "$(dir $@)"
	$(CXX) -O3 -std=c++17 "$<" -o "$@"
