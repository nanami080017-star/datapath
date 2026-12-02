ROOT := $(abspath ../..)
YOSYS_CONFIG := $(ROOT)/tools/local/bin/yosys-config
TRIALS := source factor joint
libs_joint := $(ROOT)/build/native_share/native_share.so
headers_joint := ../current/liberty_cover.h
target = $(ROOT)/build/mux_$(1)_trial/mux_$(1)_trial.so

.PHONY: all $(TRIALS)
all: $(TRIALS)

define build_trial
$(1): $(call target,$(1))
$(call target,$(1)): $(1).cpp $(headers_$(1)) $(libs_$(1))
	@mkdir -p $$(@D)
	"$(YOSYS_CONFIG)" --exec --cxx -I"$(ROOT)/tools/local/share/yosys/include" --cxxflags -O2 --linkflags -shared -o $$@ $$< $(libs_$(1)) --libs
endef
$(foreach trial,$(TRIALS),$(eval $(call build_trial,$(trial))))
