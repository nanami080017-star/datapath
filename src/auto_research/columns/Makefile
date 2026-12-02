ROOT := $(abspath ../../..)
CONFIG := $(ROOT)/tools/local/bin/yosys-config
BUILD := $(ROOT)/build/auto_columns
PLUGIN := $(BUILD)/auto_columns.so
INCLUDE := $(ROOT)/tools/local/share/yosys/include
SOURCES := auto_columns.cpp ../../current/visibility.cpp
HEADERS := ../../current/visibility.h ../../sixth_plugins/compressor_endpoints.h

$(PLUGIN): $(SOURCES) $(HEADERS) Makefile $(CONFIG) | $(BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -I"$(INCLUDE)" $(SOURCES)
	mv "$@.tmp" "$@"

$(BUILD):
	mkdir -p "$@"

DEFINED_BUILD := $(ROOT)/build/auto_columns_defined
DEFINED_PLUGIN := $(DEFINED_BUILD)/auto_columns_defined.so

.PHONY: defined
defined: $(DEFINED_PLUGIN)

$(DEFINED_PLUGIN): $(SOURCES) $(HEADERS) defined_inputs.h Makefile $(CONFIG) | $(DEFINED_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_COLUMNS_DEFINED -I"$(INCLUDE)" $(SOURCES)
	mv "$@.tmp" "$@"

$(DEFINED_BUILD):
	mkdir -p "$@"

SIGNED_BUILD := $(ROOT)/build/auto_columns_signed
SIGNED_PLUGIN := $(SIGNED_BUILD)/auto_columns_signed.so

.PHONY: signed
signed: $(SIGNED_PLUGIN)

$(SIGNED_PLUGIN): $(SOURCES) $(HEADERS) signed_columns.h Makefile $(CONFIG) | $(SIGNED_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_COLUMNS_SIGNED -I"$(INCLUDE)" $(SOURCES)
	mv "$@.tmp" "$@"

$(SIGNED_BUILD):
	mkdir -p "$@"

BOTH_BUILD := $(ROOT)/build/auto_columns_signed_defined
BOTH_PLUGIN := $(BOTH_BUILD)/auto_columns_signed_defined.so

.PHONY: signed-defined
signed-defined: $(BOTH_PLUGIN)

$(BOTH_PLUGIN): $(SOURCES) $(HEADERS) signed_columns.h defined_inputs.h Makefile $(CONFIG) | $(BOTH_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_COLUMNS_SIGNED -DAUTO_COLUMNS_DEFINED -I"$(INCLUDE)" $(SOURCES)
	mv "$@.tmp" "$@"

$(BOTH_BUILD):
	mkdir -p "$@"

CHOICES_BUILD := $(ROOT)/build/auto_columns_choices
CHOICES_PLUGIN := $(CHOICES_BUILD)/auto_columns_choices.so
CHOICES_SOURCES := $(SOURCES) ../../current/liberty_cover.cpp

.PHONY: choices
choices: $(CHOICES_PLUGIN)

$(CHOICES_PLUGIN): $(CHOICES_SOURCES) $(HEADERS) choices.h signed_columns.h defined_inputs.h ../../current/liberty_cover.h Makefile $(CONFIG) | $(CHOICES_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_COLUMNS_CHOICES -DAUTO_COLUMNS_SIGNED -DAUTO_COLUMNS_DEFINED -I"$(INCLUDE)" $(CHOICES_SOURCES)
	mv "$@.tmp" "$@"

$(CHOICES_BUILD):
	mkdir -p "$@"

CUT_BUILD := $(ROOT)/build/auto_columns_cut
CUT_PLUGIN := $(CUT_BUILD)/auto_columns_cut.so

.PHONY: cut
cut: $(CUT_PLUGIN)

$(CUT_PLUGIN): $(CHOICES_SOURCES) $(HEADERS) choices.h cut.h signed_columns.h defined_inputs.h ../../current/liberty_cover.h Makefile $(CONFIG) | $(CUT_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_COLUMNS_CUT -DAUTO_COLUMNS_CHOICES -DAUTO_COLUMNS_SIGNED -DAUTO_COLUMNS_DEFINED -I"$(INCLUDE)" $(CHOICES_SOURCES)
	mv "$@.tmp" "$@"

$(CUT_BUILD):
	mkdir -p "$@"

GUARDS_BUILD := $(ROOT)/build/auto_matrix_guards
GUARDS_PLUGIN := $(GUARDS_BUILD)/auto_matrix_guards.so

.PHONY: matrix-guards
matrix-guards: $(GUARDS_PLUGIN)

$(GUARDS_PLUGIN): $(SOURCES) $(HEADERS) signed_columns.h defined_inputs.h ../../matrix_decomp/guards.h Makefile $(CONFIG) | $(GUARDS_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_MATRIX_GUARDS -DAUTO_COLUMNS_SIGNED -DAUTO_COLUMNS_DEFINED -I"$(INCLUDE)" $(SOURCES)
	mv "$@.tmp" "$@"

$(GUARDS_BUILD):
	mkdir -p "$@"


RECODED_BUILD := $(ROOT)/build/auto_recoded_columns
RECODED_PLUGIN := $(RECODED_BUILD)/auto_recoded_columns.so
RECODED_HEADERS := $(HEADERS) choices.h signed_columns.h defined_inputs.h recoded_columns.h \
                   ../../current/area_model.h ../../current/liberty_cover.h ../../matrix_decomp/guards.h \
                   ../multiply/mixed_rows.h ../../product_arithmetic/dadda_plan.h

.PHONY: recoded
recoded: $(RECODED_PLUGIN)

$(RECODED_PLUGIN): $(CHOICES_SOURCES) $(RECODED_HEADERS) Makefile $(CONFIG) | $(RECODED_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_RECODED_COLUMNS -DAUTO_MATRIX_GUARDS -DAUTO_COLUMNS_CHOICES -DAUTO_COLUMNS_SIGNED -DAUTO_COLUMNS_DEFINED -I"$(INCLUDE)" $(CHOICES_SOURCES)
	mv "$@.tmp" "$@"

$(RECODED_BUILD):
	mkdir -p "$@"

DIGITS_BUILD := $(ROOT)/build/auto_signed_digits
DIGITS_PLUGIN := $(DIGITS_BUILD)/auto_signed_digits.so

.PHONY: signed-digits
signed-digits: $(DIGITS_PLUGIN)

$(DIGITS_PLUGIN): $(CHOICES_SOURCES) $(HEADERS) choices.h signed_columns.h signed_digits.h defined_inputs.h ../../current/liberty_cover.h ../../matrix_decomp/guards.h Makefile $(CONFIG) | $(DIGITS_BUILD)
	"$(CONFIG)" --build "$@.tmp" -O2 -DAUTO_SIGNED_DIGITS -DAUTO_MATRIX_GUARDS -DAUTO_COLUMNS_SIGNED -DAUTO_COLUMNS_DEFINED -I"$(INCLUDE)" $(CHOICES_SOURCES)
	mv "$@.tmp" "$@"

$(DIGITS_BUILD):
	mkdir -p "$@"
