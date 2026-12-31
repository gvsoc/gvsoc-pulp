GVSOC_ROOT ?= $(abspath ../../../..)
# Keep build/install outside component directories scanned by CMake installation.
GVSOC_WORKDIR ?= $(abspath $(GVSOC_ROOT)/build/mxcore_tb_v2)
RTL_VCD ?= $(abspath $(GVSOC_ROOT)/../MXCore/mxcore-rtl/sim/build/wave_timing.vcd)
RTL_COMPILE_TCL ?= $(abspath $(GVSOC_ROOT)/../MXCore/mxcore-rtl/sim/build/compile.tcl)
memory_file ?= input.hex
# An empty golden_file selects the matching result in pulp/mxcore/testdata/golden.
golden_file ?=
input ?= fp8
output ?= fp8
preload ?= 1
standalone ?= 0
standalone_input ?= fp32
no_stalls ?= 1
stall_probability ?= 0.1
stall_seed ?= 1
# Optional sparse replay: decimal absolute clock cycle, hex 16-bit grant mask.
# Bit i grants port i; omitted cycles grant all ports. no_stalls=1 overrides replay.
grant_file ?=
# Enable only the timing signals selected by the component's GTKWave overview.
vcd ?= 0
m ?= 128
k ?= 128
n ?= 128
vs ?= 32
input_block_bytes ?= 32
reuse ?= 64
npe ?= 32
OUTPUT_DIR := $(CURDIR)/output_tb_v2
RTL_REPORT_DIR ?= $(abspath $(GVSOC_ROOT)/../MXCore/mxcore-rtl/sim/build/report)
# A queue's manifest identifies the case even when it reuses a single job's inputs.
jobs_arg = $(filter --parameter=soc/testbench/jobs_file=%,$(runner_args))
case_id ?= $(if $(jobs_arg),$(patsubst benchmark_jobs_%,%,$(basename $(notdir $(jobs_arg)))),$(patsubst data_memory_%,%,$(basename $(notdir $(lastword $(memory_file))))))
# GNU make's abspath splits on spaces; each input here is a single file path.
mxcore_abspath = $(if $(filter /%,$(firstword $(1))),$(1),$(CURDIR)/$(1))

export PATH := $(GVSOC_WORKDIR)/install/bin:$(PATH)
# Resolve workspace components before older installed copies during rebuilds.
export GVRUN_TARGET_DIRS := $(GVSOC_ROOT)/pulp$(if $(GVRUN_TARGET_DIRS),:$(GVRUN_TARGET_DIRS))
export USE_GVRUN = 1
export USE_GVRUN2 = 1
export PYTHONDONTWRITEBYTECODE = 1

.PHONY: all build gvsoc run timing rtl-timing clean

all: run

build: gvsoc

gvsoc:
	$(MAKE) -C $(GVSOC_ROOT) TARGETS=my_system_v2 MODULES=$(CURDIR) BUILDDIR=$(GVSOC_WORKDIR)/build INSTALLDIR=$(GVSOC_WORKDIR)/install $(OPTIONS) build

# gvtest sets "build" to a per-test directory and runs "make build" first.
ifdef build
RUN_DIR := $(build)/work
else
RUN_DIR := $(OUTPUT_DIR)$(if $(filter A%,$(case_id)),/old)/benchmark_$(case_id)
run: gvsoc
endif
VCD_DIR ?= $(RUN_DIR)
VCD_FILE ?= $(VCD_DIR)/all.vcd

run:
	mkdir -p "$(RUN_DIR)"
	flock -n -o "$(RUN_DIR)/.run.lock" python3 "$(CURDIR)/report_timing.py" --case-dir "$(RUN_DIR)" \
		$(if $(filter 1,$(vcd)),--vcd "$(RUN_DIR)/all.vcd" --save-vcd "$(VCD_FILE)",--no-vcd) --run \
		"$(GVSOC_WORKDIR)/install/bin/gvrun" --target-dir="$(CURDIR)" --target=my_system_v2 --work-dir="$(RUN_DIR)" \
		--parameter="soc/m=$(m)" --parameter="soc/k=$(k)" --parameter="soc/n=$(n)" \
		--parameter="soc/vs=$(vs)" --parameter="soc/reuse=$(reuse)" --parameter="soc/npe=$(npe)" \
		--parameter="soc/input_block_bytes=$(input_block_bytes)" \
		--parameter="soc/testbench/memory_file=$(call mxcore_abspath,$(memory_file))" \
		--parameter="soc/testbench/golden_file=$(if $(golden_file),$(call mxcore_abspath,$(golden_file)),)" \
		--parameter="soc/testbench/input=$(input)" \
		--parameter="soc/testbench/output=$(output)" \
		--parameter="soc/testbench/preload=$(preload)" \
		--parameter="soc/testbench/standalone=$(standalone)" \
		--parameter="soc/testbench/standalone_input=$(standalone_input)" \
		--parameter="soc/testbench/no_stalls=$(no_stalls)" \
		--parameter="soc/testbench/stall_probability=$(stall_probability)" \
		--parameter="soc/testbench/stall_seed=$(stall_seed)" \
		--parameter="soc/testbench/grant_file=$(if $(grant_file),$(call mxcore_abspath,$(grant_file)),)" \
		--parameter="soc/testbench/output_file=$(RUN_DIR)/output.txt" \
		$(if $(filter 1,$(vcd)),--vcd --event-format=vcd,) run $(runner_args)

timing:
	python3 "$(CURDIR)/report_timing.py" --vcd "$(VCD_FILE)"

# Compatibility target for commands that read an existing RTL waveform.
# rtl-timing:
# 	python3 -B ../../../../../MXCore/mxcore-rtl/sim/report_rtl_timing.py --vcd "$(RTL_VCD)" \
# 		--compile-tcl "$(RTL_COMPILE_TCL)" --report-dir "$(RTL_REPORT_DIR)"

clean:
	$(MAKE) -C $(GVSOC_ROOT) TARGETS=my_system_v2 MODULES=$(CURDIR) BUILDDIR=$(GVSOC_WORKDIR)/build INSTALLDIR=$(GVSOC_WORKDIR)/install clean
