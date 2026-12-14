# SoftHier thermal demonstration

This directory owns the SoftHier domain mapping, floorplan and
[single-die stack](logic.stk.in). The common adapter and installation
instructions are in `engine/plugins/3dice` in the GVSoC checkout.

## Run

Follow the [target build instructions](../power_models/README.md) and
install the optional 3D-ICE plugin. Use the same `SOFTHIER_ARCH_FILE`, ELF
and target variant as the build. From the GVSoC root run

```sh
source sourceme.sh
TARGET=pulp.chips.soft_hier_old.flex_cluster:power_profile=temperature_aware
CONFIG="$PWD/pulp/pulp/chips/soft_hier_old/thermal/config.json"
gvsoc --target="$TARGET" --binary="$ELF" --work-dir=work/off run
gvsoc --target="$TARGET" --binary="$ELF" --work-dir=work/ice \
    --thermal=3dice --thermal-config="$CONFIG" --thermal-interval-ps=5000000 run
```

The [configuration](config.json) asks the board to generate solver inputs
from its resolved architecture. Each run writes `mapping.json`, `clusters.flp`
and `logic.stk` to `work/ice/3dice-*/` alongside `temperatures.csv` and
`solver.log`. To experiment with a different layout, copy those three
inputs to a new directory, edit them together and pass the copied
`mapping.json` as `--thermal-config`. Keep the stack slot and the requested
interval equal.

## Modeling assumptions

The [generator](__init__.py) places clusters in row-major order, with
one-based mesh coordinates for routers and network interfaces. Each
cluster has a square footprint. Recursive cuts divide that area among
the domains in the [power model inventory](../power_models/__init__.py).
Logic uses estimated gate counts and 66% utilization. SRAM uses capacity
and approximate bit-cell area. The stack places a thermal interface and
copper spreader above a single silicon source layer at an initial 300 K.

These choices illustrate how to connect a target. They are estimates
for a fast-core demonstration. The example excludes HBM energy and
stacked DRAM. A 4×4 configuration with three scalar cores and one DMA per
cluster has 208 regions. Five cores, four attached vector units and one
DMA per cluster give 304 regions.
