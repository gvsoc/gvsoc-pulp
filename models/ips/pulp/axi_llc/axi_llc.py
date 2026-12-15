#
# Copyright (C) 2026 ETH Zurich and University of Bologna
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# Authors: Germain Haugou (germain.haugou@gmail.com)
#

"""PULP axi_llc (v0.3.0), the last-level cache of Cheshire, on io_v2.

A timing model of its tags: the data stays in the memories behind it, the DRAM (``o_DRAM``)
and the SPM (``o_SPM``), so that whatever the configuration, they always hold the current
data. As on the RTL, its inputs take absolute addresses, the cached region
(``cached_base``) on ``i_INPUT`` and the SPM region (``spm_base``) on ``i_SPM``; the memories
behind get offsets from these bases. Each way is either cache or SPM (CfgSpm, one bit per
way, SPM way i at spm_base + i * lines * line_size); an access to the SPM of a cache way gets
an error. The backdoor debug accesses (semihosting, gdb) go to the memories behind.

Timing, all fitted on the Cheshire RTL (tests/calibration/targets/cheshire, llc test):

- the bypass: once every way is flushed (all SPM), the DRAM accesses go around the cache and
  the LLC adds nothing;
- a hit adds ``read_hit_latency`` / ``write_hit_latency``; a miss, read or write (the LLC
  allocates on writes too), adds ``miss_latency`` for the refill of the whole line, plus
  ``evict_latency`` when the victim is dirty;
- the cached accesses are served in order: an access to a line still being refilled
  (``fill_cycles`` from its miss) waits for it, and the ones after it with it. This shows
  with several misses in flight (the HPDcache);
- the way a miss fills is the one the eviction box points to, a one-hot pointer rotating every
  cycle: a free cache way if there is one, else any cache way. With few cache ways, a miss
  waits for the pointer to come round (``axi_llc_evict_box.sv``);
- a commit (COMMIT_CFG) flushes the ways ``(CfgFlush | CfgSpm) & ~Flushed``, one after the
  other from way 0, after ``commit_cycles``: each takes ``flush_way_cycles`` for its walk of the
  lines, and a dirty line keeps the eviction unit busy ``flush_dirty_cycles``, the walk
  waiting for it at the next dirty line: dirty lines close together cost their eviction, far
  apart nothing. During it, the port is isolated: accesses wait for its end. Once done,
  CfgFlush is clear and Flushed equals CfgSpm (``axi_llc_config.sv``);
- the AMOs go through the atomics unit of Cheshire in front of the LLC
  (``axi_riscv_atomics``), one at a time: an AMO waits until the unit is free, the unit is
  then busy ``amo_occupancy`` cycles, and the AMO takes ``amo_latency`` more. Their time is
  reported as the duration of the request, which a cache counting the next level twice for
  an AMO (its read and its write) counts once. LR and SC do not wait for it.
"""

from __future__ import annotations

import gvsoc.systree
from config_tree import Config, cfg_field
from gvsoc.signature import IoV2Sync


class AxiLlcConfig(Config):
    """Configuration of the axi_llc model, defaults those of Cheshire."""
    ways: int = cfg_field(default=8, dump=True, desc=(
        "Ways (SetAssociativity), at most 32"
    ))
    lines: int = cfg_field(default=256, dump=True, desc=(
        "Lines per way (NumLines), a power of 2"
    ))
    line_size: int = cfg_field(default=64, dump=True, desc=(
        "Bytes per line (NumBlocks * BlockSize / 8), a power of 2"
    ))
    cached_base: int = cfg_field(default=0x80000000, fmt="hex", dump=True, desc=(
        "Base of the cached region (CachedRegionStart), the address 0 of the DRAM port"
    ))
    cached_size: int = cfg_field(default=0x80000000, fmt="hex", dump=True, desc=(
        "Size of the cached region"
    ))
    spm_base: int = cfg_field(default=0x10000000, fmt="hex", dump=True, desc=(
        "Base of the SPM region (SpmRegionStart), the address 0 of the SPM port; its size is "
        "the one of the cache, ways * lines * line_size"
    ))
    reset_spm: int = cfg_field(default=0xff, fmt="hex", dump=True, desc=(
        "CfgSpm and Flushed out of reset. The RTL starts all cache (its BIST passing), then "
        "the Cheshire boot ROM sets all the ways SPM; the model starts as the boot ROM leaves "
        "it, as the boot ROM is not run"
    ))
    read_hit_latency: int = cfg_field(default=4, dump=True, desc=(
        "Cycles a read hitting the cache takes more than through the bypass"
    ))
    write_hit_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a write hitting the cache takes more than through the bypass"
    ))
    miss_latency: int = cfg_field(default=11, dump=True, desc=(
        "Cycles a miss takes more than a hit: the refill of the whole line from the DRAM"
    ))
    evict_latency: int = cfg_field(default=8, dump=True, desc=(
        "Cycles a miss takes more when its victim is dirty: the write-back of the line"
    ))
    fill_cycles: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from a miss reaching the LLC to its line being usable by the next accesses: "
        "an access to a line being refilled waits for it, and the accesses after it too (the "
        "LLC serves them in order). 0: the line is usable at once"
    ))
    commit_cycles: int = cfg_field(default=4, dump=True, desc=(
        "Cycles from the write of COMMIT_CFG to the first flush"
    ))
    flush_way_cycles: int = cfg_field(default=780, dump=True, desc=(
        "Cycles the flush of a way takes, a descriptor per line through the tag lookup"
    ))
    flush_dirty_cycles: int = cfg_field(default=8, dump=True, desc=(
        "Cycles the eviction unit is busy with a dirty line a flush writes back: the next "
        "dirty line, and the walk of the way with it, wait for them"
    ))
    amo_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles the atomics unit in front of the LLC adds to an AMO"
    ))
    amo_occupancy: int = cfg_field(default=0, dump=True, desc=(
        "Cycles the atomics unit is busy with an AMO, during which the next one waits. "
        "0: no wait"
    ))
    version: int = cfg_field(default=0x7630302E30332E30, fmt="hex", dump=True, desc=(
        "Value of VERSION, \"v00.03.0\""
    ))


class AxiLlc(gvsoc.systree.Component):
    """axi_llc (v0.3.0) tag and timing model.

    Interfaces
    ----------

    ``i_INPUT()``: the cached region (the DRAM), absolute addresses.
    ``i_SPM()``: the SPM region, absolute addresses.
    ``i_REGS()``: the configuration registers.
    ``o_DRAM()`` / ``o_SPM()``: the memories behind, which hold the data.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, config: AxiLlcConfig = None):
        if config is None:
            config = AxiLlcConfig()
        super().__init__(parent, name, config=config)

        self.add_sources(['ips/pulp/axi_llc/axi_llc.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2Sync())

    def i_SPM(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'spm_input', signature=IoV2Sync())

    def i_REGS(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'regs', signature=IoV2Sync())

    def o_DRAM(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('dram', itf, signature=IoV2Sync())

    def o_SPM(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('spm', itf, signature=IoV2Sync())
