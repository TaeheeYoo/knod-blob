# SPDX-License-Identifier: GPL-2.0-or-later
#
# Assembles the map routines once per ISA and packs each into the blob the
# knod BPF JIT loads.  Install the results as /lib/firmware/knod/<name>.

LLVM_MC		?= llvm-mc
LLVM_OBJCOPY	?= llvm-objcopy
# Not CPP: make defines that as $(CC) -E, which cannot preprocess assembly.
ASM_CPP		?= clang -x assembler-with-cpp -E

# One container per feature, because the core has to bring up a queue before
# any feature module is loaded and so cannot read the BPF JIT's blob.
FEATURES	:= core
# The core's: what a queue comes up with, and the GDA engine's receive kernel,
# which runs the NIC's rings with no feature's code in them.
SRC_core	:= src/gda_rx.S src/gda_engine.S src/gda_engine_crypto.S \
		   src/gda_engine_claim.S \
		   src/gda_engine_pool.S
SRC_bpf-persistent := $(filter-out $(SRC_core),$(wildcard src/*.S))
# The routines a program calls are every C function but the engines' own,
# which src/gda_engine*.S put inside themselves.
ENGINE_FNS	:= $(shell grep -oh 'CFN_BODY_[a-z_0-9]*' src/gda_engine*.S | \
		     sed 's/CFN_BODY_//' | sort -u | paste -sd, -)

ABI_HDR		:= include/uapi/linux/knod_blob.h
UAPI_HDRS	:= $(wildcard include/uapi/linux/*.h)
CLANG		?= clang
# The llc of the same LLVM, for the routines' IR.
LLC		?= $(shell $(CLANG) -print-prog-name=llc)
JIT_VREG	:= $(shell sed -n 's/^\#define KNOD_BLOB_JIT_VREG[[:space:]]*//p' \
		     include/uapi/linux/knod_blob.h)
# The crypto kernel's function is called from its own entry, not a JIT
# program, so the VGPRs from KNOD_BLOB_JIT_VREG up are its too, below the
# GDA descriptor's KNOD_GDA_VGPR_COUNT it is dispatched with.
NUM_VGPR_crypto	:= 128
CSRC		:= $(wildcard csrc/*.c)
BUILD		:= build
# The preprocessor flags decide what goes in - a probe, or no probe - and they
# are in no file, so nothing about the sources says a build made with one is
# not the build being asked for with another.  Keep them in a stamp every
# object depends on, and changing them becomes a reason to build again.
FLAGS_STAMP	:= $(BUILD)/.cppflags
# What the last build used, when nothing is given.  A configuration set once
# then survives the `make install` that follows, which would otherwise build
# with no flags and install the opposite of what was asked for.  Give EXTRA_CPPFLAGS on the command line to change it, empty to clear.
EXTRA_CPPFLAGS	?= $(shell cat $(FLAGS_STAMP) 2>/dev/null)
# Every source, not just the ones that name themselves .S: the .inc files the
# .S files include are sources too.
DEPS		:= $(wildcard src/*.S) $(wildcard src/*.inc) \
		   $(ABI_HDR) $(FLAGS_STAMP) $(UAPI_HDRS)
FIRMWARE_DIR	?= /lib/firmware/knod
comma		:= ,

# Persistent-shader KNOD supports RDNA generations in Wave64 mode.
ISAS		:= 10 11 12
DEPS		+= $(foreach i,$(ISAS),$(BUILD)/cfn.$(i).inc) tools/sgpr_wait.py
CPU_10		:= gfx1030
CPU_11		:= gfx1100
CPU_12		:= gfx1200
ATTR_10		:= --mattr=+wavefrontsize64
ATTR_11		:= --mattr=+wavefrontsize64
ATTR_12		:= --mattr=+wavefrontsize64
# CU mode, as the kernel launches every GDA shader: a workgroup's waves share
# one CU's L0, so what one writes another reads without invalidating it.
# A call's stack is reached through FLAT_SCRATCH, which the engine sets on
# gfx10 and the hardware on gfx11, rather than a buffer descriptor.
CFN_ATTR_10	:= -Xclang -target-feature -Xclang +enable-flat-scratch

BLOBS		:= $(foreach f,$(FEATURES),\
		     $(foreach i,$(ISAS),$(BUILD)/knod-$(f)-gfx$(i).bin)) \
		     $(foreach i,$(ISAS),$(BUILD)/knod-bpf-persistent-gfx$(i).bin)

all: $(BLOBS)

# Rewritten only when it would change, so an unchanged flag set is not itself
# a reason to rebuild.
.PHONY: FORCE
$(FLAGS_STAMP): FORCE | $(BUILD)
	@printf '%s' "$(EXTRA_CPPFLAGS)" > $@.new
	@cmp -s $@.new $@ || { mv $@.new $@; echo "flags: [$(EXTRA_CPPFLAGS)]"; }
	@rm -f $@.new

# One set of rules per feature and ISA.  A pattern rule cannot express this
# because the cpu and attributes are looked up by the ISA number, not the stem.
define isa_rules
$(BUILD)/$(1).$(2).s: $(DEPS) $(if $(filter bpf-persistent,$(1)),$(BUILD)/routines.$(2).S) | $(BUILD)
	cat $(SRC_$(1)) > $(BUILD)/$(1).$(2).cat.S
	$(if $(filter bpf-persistent,$(1)),{ echo .set __sgpr_wait_off$(comma) 1; \
		cat $(BUILD)/routines.$(2).S; } >> $(BUILD)/$(1).$(2).cat.S)
	$(ASM_CPP) -Isrc -I$(BUILD) -Iinclude/uapi -Werror=undef \
		-include $(BUILD)/cfn.$(2).inc \
		-Werror=macro-redefined \
		$(EXTRA_CPPFLAGS) \
		-D__ASSEMBLY__ \
		-DKNOD_ISA=$(2) $(BUILD)/$(1).$(2).cat.S -o $$@.cpp
	python3 tools/sgpr_wait.py --isa $(2) $$@.cpp > $$@

$(BUILD)/$(1).$(2).o: $(BUILD)/$(1).$(2).s
	$(LLVM_MC) -triple=amdgcn-amd-amdhsa -mcpu=$(CPU_$(2)) $(ATTR_$(2)) \
		-filetype=obj $$< -o $$@

$(BUILD)/$(1).$(2).text: $(BUILD)/$(1).$(2).o
	$(LLVM_OBJCOPY) -O binary --only-section=.text $$< $$@

$(BUILD)/knod-$(1)-gfx$(2).bin: $(BUILD)/$(1).$(2).text $(BUILD)/$(1).$(2).o \
				tools/pack.py $(ABI_HDR)
	python3 tools/pack.py --isa $(2) --wave 64 --persistent-shader \
		--text $$< --obj $(BUILD)/$(1).$(2).o -o $$@

dis-$(1)-$(2): $(BUILD)/$(1).$(2).o
	llvm-objdump -d --mcpu=$(CPU_$(2)) $(ATTR_$(2)) $$<
.PHONY: dis-$(1)-$(2)
endef

$(foreach f,$(FEATURES),\
  $(foreach i,$(ISAS),$(eval $(call isa_rules,$(f),$(i)))))
$(foreach i,$(ISAS),$(eval $(call isa_rules,bpf-persistent,$(i))))

# Routines written in C: compiled to assembly, then turned by cfn.py into
# macros the engine in src/ puts inside itself, and the routines a program
# calls.
define cfn_rules
#
# Through the IR, to give every function amdgpu-num-vgpr, which clang takes
# for kernels only: a function that may not touch the VGPRs from
# KNOD_BLOB_JIT_VREG up has to be allocated below them, or a compiler that
# would rather not save the callee-saved ones under them goes past them.
$(BUILD)/%.$(1).s: csrc/%.c $(wildcard csrc/*.h) $(UAPI_HDRS) $(FLAGS_STAMP) \
		| $(BUILD)
	$(CLANG) -target amdgcn-amd-amdhsa -mcpu=$(CPU_$(1)) -mwavefrontsize64 \
		-mcumode $(CFN_ATTR_$(1)) -O2 -nogpulib -ffreestanding -fno-builtin \
		-Wall -Werror -Iinclude/uapi $(EXTRA_CPPFLAGS) -S -emit-llvm $$< \
		-o $$@.ll
	sed -E 's/^(attributes #[0-9]+ = \{)/\1 "amdgpu-num-vgpr"="$$(or $$(NUM_VGPR_$$*),$(JIT_VREG))"/' \
		$$@.ll > $$@.vgpr.ll
	$(LLC) -O2 $$@.vgpr.ll -o $$@

$(BUILD)/cfn.$(1).inc $(BUILD)/routines.$(1).S &: \
		$(patsubst csrc/%.c,$(BUILD)/%.$(1).s,$(CSRC)) \
		tools/cfn.py $(ABI_HDR) $(wildcard src/gda_engine*.S)
	python3 tools/cfn.py $(BUILD)/cfn.$(1).inc $$(filter %.s,$$^) \
		--routines $(BUILD)/routines.$(1).S --engine "$(ENGINE_FNS)"
endef

$(foreach i,$(ISAS),$(eval $(call cfn_rules,$(i))))

$(BUILD):
	mkdir -p $@

install: $(BLOBS)
	@echo "install: flags [$(EXTRA_CPPFLAGS)]"
	install -d $(DESTDIR)$(FIRMWARE_DIR)
	install -m 0644 $(BLOBS) $(DESTDIR)$(FIRMWARE_DIR)

uninstall:
	rm -f $(addprefix $(DESTDIR)$(FIRMWARE_DIR)/,$(notdir $(BLOBS)))

clean:
	rm -rf $(BUILD)

# Back to a blob with nothing extra in it.
plain:
	$(MAKE) EXTRA_CPPFLAGS=

.PHONY: all install uninstall clean plain
