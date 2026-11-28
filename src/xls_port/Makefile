ROOT := $(abspath ../..)
BUILD_DIR ?= $(ROOT)/build/xls_port
BUILD_DIR := $(abspath $(BUILD_DIR))
XLS := $(ROOT)/tools/local/xls/sharing-6081a2ae
XLS_SOURCE := $(XLS)/source
BAZEL_USER_ROOT ?= /tmp/$(shell id -un)-xls-build-1743b6a7df
BAZEL_JOBS ?= 24
BAZEL_STARTUP_FLAGS ?=
# Compile XLS with its Clang and link against the Yosys host's libstdc++.
XLS_CLANG ?= $(firstword $(wildcard $(BAZEL_USER_ROOT)/*/external/llvm++llvm_toolchain_minimal+llvm-toolchain-minimal-linux-amd64/bin/clang))
GCC_ROOT := $(abspath $(shell which gcc)/../..)
BAZEL_TOOLCHAIN := @@rules_cc++cc_configure_extension+local_config_cc_toolchains//:cc-toolchain-k8
PACKAGE := $(BUILD_DIR)/native
TARGET := xls/tools/datapath_yosys
SOURCES := pass.cpp rtlil_bridge.cpp rtlil_bridge.h BUILD.bazel Makefile
PATCHES := $(sort $(wildcard $(CURDIR)/upstream/patches/*.patch))

.PHONY: all
all:
	mkdir -p "$(PACKAGE)"
	for source in $(SOURCES); do ln -sfn "$(CURDIR)/$$source" "$(PACKAGE)/$$source"; done
	ln -sfn "$(ROOT)/tools/local/share/yosys/include" "$(PACKAGE)/yosys_include"
	ln -sfn "$(PACKAGE)" "$(XLS_SOURCE)/$(TARGET)"
	cd "$(XLS_SOURCE)" && "$(XLS)/bazel" --output_user_root="$(BAZEL_USER_ROOT)" $(BAZEL_STARTUP_FLAGS) build -c opt --jobs="$(BAZEL_JOBS)" \
		--extra_toolchains="$(BAZEL_TOOLCHAIN)" --repo_env=CC="$(XLS_CLANG)" \
		--repo_env=BAZEL_CXXOPTS="-std=c++20:--gcc-toolchain=$(GCC_ROOT)" \
		--linkopt=--gcc-toolchain="$(GCC_ROOT)" --host_linkopt=--gcc-toolchain="$(GCC_ROOT)" \
		--action_env=LD_LIBRARY_PATH --host_action_env=LD_LIBRARY_PATH "//$(TARGET):xls_share.so"
	install -m 755 "$(XLS_SOURCE)/bazel-bin/$(TARGET)/xls_share.so" "$(BUILD_DIR)/xls_share.so"
	cd "$(ROOT)" && sha256sum $(patsubst $(ROOT)/%,%,$(abspath $(SOURCES) $(PATCHES))) > "$(BUILD_DIR)/xls_share.so.sources.sha256"
