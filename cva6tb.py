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

"""CVA6 standalone testbench board.

The SoC of the pulp-platform/cva6 standalone testbench (test/hw/cva6tb_soc.sv, pulp-v3),
around the io_v2 CVA6 core of the cva6_v2 board, so that the same ELF runs on both:

    0x0204_0000  CLINT (mtime at the 1 MHz RTC of a 1 GHz core)
    0x0C00_0000  PLIC
    0x1000_0000  platform control registers (boot mode, end of computation, IRQ lines, marker)
    0x1000_1000  simulation console
    0x2000_0000  SPM, 1 MB
    0x4000_0000  DRAM uncached alias, 256 MB
    0x8000_0000  DRAM, 256 MB

The RTL boots through a boot ROM that jumps to the DRAM; this board starts the core at the
DRAM directly. The RTC timer and the CLIC are not modelled.

Three configurations of the core, each a target: cva6tb, the one of cv64a6_imafdc_sv39
(write-through D$, WtDcache), cva6tb_cheshire (cva6tb_cheshire.py), the CVA6 of Cheshire,
cv64a6_imafdchsclic_sv39_wb (write-back D$, StdDcache), and cva6tb_hpdcache
(cva6tb_hpdcache.py), the same core with the HPDcache, cv64a6_imafdchsclic_sv39_hpdcache_wb.
"""

try:
    from typing import override  # Python 3.12+
except ImportError:
    from typing_extensions import override  # Python 3.10–3.11

import gvrun.target
import gvsoc.runner as gvsoc
import gvsoc.systree as st
from pulp.cpu.iss.cva6_v2 import Cva6V2
from pulp.cpu.iss.cva6_v2_config import Cva6V2Config
from pulp.cva6tb.cva6tb_regs import Cva6tbRegs
from pulp.cva6tb.cva6tb_console import Cva6tbConsole
import memory.memory_v3 as memory_v3
from memory.memory_v3 import MemoryV3Config
from vp.clock_domain import Clock_domain
import interco.router_v2 as router_v2
from interco.router_v2 import RouterConfig, RouterMapping, KIND_BANDWIDTH
from cache.wt_dcache import WtDcache, WtDcacheConfig, WtDcacheRegion
from cache.std_dcache import StdDcache, StdDcacheConfig, StdDcacheRegion
from cache.hpd_dcache import HpdDcache, HpdDcacheConfig, HpdDcacheRegion
from cache.cache_v4 import Cache, CacheConfig
import cpu.clint_v2
import cpu.plic_v2
import utils.loader.loader_v2 as loader_v2
from gvrun.parameter import TargetParameter


DRAM_BASE = 0x80000000
DRAM_ALIAS_BASE = 0x40000000
DRAM_SIZE = 0x10000000
CORE_FREQUENCY = 1000000000
RTC_FREQUENCY = 1000000
SPM_BASE = 0x20000000
SPM_SIZE = 0x100000

# Latency of the data accesses, from the D$ to the memory and back, at the testbench's
# default MemDelay 10 (each AXI channel of the DRAM delayer takes 12 cycles). The SPM is
# directly on the crossbar, with nothing more than the path every access takes (the atomics
# to it, 48 cycles shorter than to the DRAM, two accesses each), the peripherals behind the
# regbus bridge.
DRAM_LATENCY = 24
SPM_LATENCY = 0
PERIPH_LATENCY = 2
# The I$ (cva6_icache): size, and the cycles a refill adds on top of the memory latency
ICACHE_SIZE = 16384
ICACHE_REFILL_LATENCY = 10
# The same through the AXI wrapper of std_cache_subsystem (cva6_icache_axi_wrapper, Cheshire);
# the HPDcache subsystem (its AXI arbiter) takes ICACHE_REFILL_LATENCY, like wt_cache_subsystem
ICACHE_REFILL_LATENCY_STD = 8
# Cycles of a flush (fence.i): one set invalidated per cycle
ICACHE_FLUSH_CYCLES = 256


class Soc(st.Component):

    def __init__(self, parent, name, parser, cheshire=False, hpdcache=False):
        super().__init__(parent, name)

        _ = TargetParameter(
            self, name='binary', value=None, description='Binary to be loaded and started',
            cast=str
        )
        _ = TargetParameter(
            self, name='isa', value='rv64imafdc_zicbom' if hpdcache else 'rv64imafdc',
            description='RISC-V ISA string',
            cast=str
        )

        isa = self.get_parameter('isa')

        dram = memory_v3.Memory(self, 'dram', config=MemoryV3Config(size=DRAM_SIZE,
            atomics=True, latency=0))
        spm = memory_v3.Memory(self, 'spm', config=MemoryV3Config(size=SPM_SIZE,
            atomics=True, latency=0))
        regs = Cva6tbRegs(self, 'regs')
        console = Cva6tbConsole(self, 'console')
        clint = cpu.clint_v2.ClintV2(self, 'clint', frequency=RTC_FREQUENCY)
        plic = cpu.plic_v2.PlicV2(self, 'plic', ndev=1)

        # Requests are handled inline, like with the synchronous v1 router
        ico = router_v2.Router(self, 'ico', config=RouterConfig(kind=KIND_BANDWIDTH))
        # The DRAM has one input: its cached and uncached windows reach it through this
        dram_ico = router_v2.Router(self, 'dram_ico', config=RouterConfig(kind=KIND_BANDWIDTH))

        ico.o_MAP(clint.i_INPUT(), RouterMapping(base=0x02040000, size=0x40000), name='clint')
        ico.o_MAP(plic.i_INPUT(), RouterMapping(base=0x0C000000, size=0x4000000), name='plic')
        ico.o_MAP(regs.i_INPUT(), RouterMapping(base=0x10000000, size=0x1000), name='regs')
        ico.o_MAP(console.i_INPUT(), RouterMapping(base=0x10001000, size=0x1000),
            name='console')
        ico.o_MAP(spm.i_INPUT(), RouterMapping(base=0x20000000, size=0x100000), name='spm')
        ico.o_MAP(dram_ico.i_INPUT(0), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE,
            remove_base=True), name='dram')
        ico.o_MAP(dram_ico.i_INPUT(1), RouterMapping(base=DRAM_ALIAS_BASE, size=DRAM_SIZE,
            remove_base=True), name='dram_alias')
        dram_ico.o_MAP(dram.i_INPUT(), RouterMapping(base=0, size=DRAM_SIZE), name='dram')

        # The data side: the D$ of the core and the latency of the memories behind it
        if hpdcache:
            dcache = self.hpd_dcache()
        else:
            dcache = self.std_dcache() if cheshire else self.wt_dcache()
        dbus = router_v2.Router(self, 'dbus', config=RouterConfig(kind=KIND_BANDWIDTH))
        dbus.o_MAP(dram_ico.i_INPUT(2), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE,
            remove_base=True, latency=DRAM_LATENCY), name='dram')
        dbus.o_MAP(dram_ico.i_INPUT(3), RouterMapping(base=DRAM_ALIAS_BASE, size=DRAM_SIZE,
            remove_base=True, latency=DRAM_LATENCY), name='dram_alias')
        # The rest goes to the main crossbar, with its addresses unchanged
        dbus.o_MAP(ico.i_INPUT(3), RouterMapping(base=SPM_BASE, size=SPM_SIZE,
            remove_base=False, latency=SPM_LATENCY), name='spm')
        dbus.o_MAP(ico.i_INPUT(4), RouterMapping(remove_base=False, latency=PERIPH_LATENCY),
            name='periph')
        dcache.o_OUTPUT(dbus.i_INPUT(0))

        # The LSU of pulp-v3: 2 loads in flight (NrLoadBufEntries, 8 with the HPDcache) among
        # the accesses, a store stalls the core for the latency the D$ gives it (store buffer
        # full), a fence waits for the stores and flushes the pipeline, no write-after-write
        # stall. The I$ of std_cache_subsystem (Cheshire) leaves a killed miss outstanding.
        host = Cva6V2(self, 'host', config=Cva6V2Config(isa=isa, boot_addr=DRAM_BASE,
            htif=False, lsu_outstanding=8 if hpdcache else 4,
            lsu_outstanding_loads=8 if hpdcache else 2,
            lsu_store_stall_on_latency=True, lsu_fence_stall=6, scoreboard_waw_no_stall=True,
            lsu_dcache_csr=0x7C1, icache_outstanding_kill=cheshire))

        loader = loader_v2.ElfLoader(self, 'loader', binary=None)

        # io_v2 slaves have a single master, so each master has its own router input
        host.o_DATA(dcache.i_INPUT())
        host.o_DCACHE_CTRL(dcache.i_CTRL())
        # The instruction side: the I$ of the core (cva6_icache: 16 KB, 4 ways, 16-byte
        # lines, random replacement once the set is full), refilled from the memories with
        # their latency, flushed by fence.i
        icache = Cache(self, 'icache', config=CacheConfig(size=ICACHE_SIZE, line_size=16,
            ways=4, refill_latency=ICACHE_REFILL_LATENCY_STD if cheshire and not hpdcache else
            ICACHE_REFILL_LATENCY, refill_free_way_first=True,
            flush_cycles=ICACHE_FLUSH_CYCLES))
        ibus = router_v2.Router(self, 'ibus', config=RouterConfig(kind=KIND_BANDWIDTH))
        ibus.o_MAP(dram_ico.i_INPUT(4), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE,
            remove_base=True, latency=DRAM_LATENCY), name='dram')
        ibus.o_MAP(ico.i_INPUT(5), RouterMapping(remove_base=False, latency=PERIPH_LATENCY),
            name='periph')
        host.o_FETCH(icache.i_INPUT())
        host.o_FETCH_PROBE(icache.i_PROBE())
        host.o_FETCH_FILL(icache.i_FILL())
        icache.o_REFILL(ibus.i_INPUT(0))
        host.o_FLUSH_CACHE(icache.i_FLUSH())
        icache.o_FLUSH_ACK(host.i_FLUSH_CACHE_ACK())
        loader.o_OUT(ico.i_INPUT(2))
        self.bind(host, 'time', clint, 'time')
        loader.o_START(host.i_FETCHEN())

        self.bind(clint, 'sw_irq_0', host, 'msi')
        self.bind(clint, 'timer_irq_0', host, 'mti')
        # The testbench ORs these lines with the PLIC ones; no PLIC source is used here, so
        # the register lines drive the core alone
        self.bind(regs, 'irq_m', host, 'mei')
        self.bind(regs, 'irq_s', host, 'sei')

        self.loader = loader
        self.register_binary_handler(self.handle_binary)

    def wt_dcache(self):
        """The D$ of pulp-v3 cv64a6_imafdc_sv39: wt_dcache, with the store buffer of the LSU"""
        return WtDcache(self, 'dcache', config=WtDcacheConfig(
            cached_regions=[WtDcacheRegion(base=DRAM_BASE, size=0x40000000),
                WtDcacheRegion(base=SPM_BASE, size=SPM_SIZE)],
            ni_regions=[WtDcacheRegion(base=0, size=0x20000000)],
            # Calibrated against the RTL (tests/calibration/targets/cva6, groups dcache,
            # dmiss, mem, lsu, system): with DRAM_LATENCY, a miss is 35 cycles to its user,
            # 4 writes in flight take 35 cycles, an atomic 70-85; a write carries one aligned
            # chunk of the dirty bytes of its word (Embench statemate). An atomic goes through
            # the atomics filter in front of the memory: an AMO reads then writes the word,
            # two accesses (amo_accesses), an lr or an sc one; it answers an sc without a
            # reservation itself (sc_fail_latency).
            refill_latency=8, uncached_latency=7, ni_load_delay=2, store_commit_delay=3,
            alias_delay=2, write_latency=9, write_tx_turnaround=2, amo_latency=17,
            amo_accesses=2, lrsc_latency=13, sc_fail_latency=14, write_chunks=True,
            ni_write_latency=6))

    def std_dcache(self, **overrides):
        """The D$ of cv64a6_imafdchsclic_sv39_wb, the CVA6 of Cheshire: std_nbdcache
        (write-back, write-allocate, flushed by every fence, fence.i and atomic, which also
        invalidates it), with the store buffer of the LSU"""
        return StdDcache(self, 'dcache', config=StdDcacheConfig(
            cached_regions=[StdDcacheRegion(base=DRAM_BASE, size=0x40000000),
                StdDcacheRegion(base=SPM_BASE, size=SPM_SIZE)],
            ni_regions=[StdDcacheRegion(base=0, size=0x20000000)],
            # Calibrated against the RTL (tests/calibration/targets/cva6, cva6tb_cheshire,
            # groups dcache, dmiss, wbdcache, mem, lsu, atomics, system, irq): with
            # DRAM_LATENCY, a clean miss is 35 cycles to its user like on wt_dcache, a dirty
            # victim adds its write round trip, a store hit takes 3 cycles in the store port,
            # a flush 2 cycles per set and 7 per dirty line, an atomic the flush then 66; a store
            # which waited for the MSHR replays a cycle after its release (store2_mshr, and
            # the sequential stores of the Cheshire calibration); an uncached load waits for
            # the response of the uncached writes before it (ext_irq_during_unc_ld, and
            # soc_wr_rd of the Cheshire calibration)
            refill_latency=6, refill_save=2, miss_load_free_delay=2, writeback_latency=8, uncached_latency=6,
            ni_load_delay=2, store_commit_delay=3, alias_delay=2, flush_writeback_cycles=5, store_mshr_replay=1,
            uncached_store_cycles=5, uncached_write_delay=1, uncached_load_wait_write=True,
            uncached_write_resp=1, amo_latency=17, amo_accesses=2,
            lrsc_latency=13, sc_fail_latency=14, **overrides))

    def hpd_dcache(self):
        """The D$ of cv64a6_imafdchsclic_sv39_hpdcache_wb: the HPDcache, write-back, which a
        fence does not flush (DcacheFlushOnFence = 0), a fence.i writes back without
        invalidating it (DcacheInvalidateOnFlush = 0), and the cbo.* instructions (Zicbom)
        manage line by line; 8 misses in flight (NrLoadBufEntries), 7 write-backs
        (WtDcacheWbufDepth), with the store buffer of the LSU"""
        return HpdDcache(self, 'dcache', config=HpdDcacheConfig(
            cached_regions=[HpdDcacheRegion(base=DRAM_BASE, size=0x40000000),
                HpdDcacheRegion(base=SPM_BASE, size=SPM_SIZE)],
            ni_regions=[HpdDcacheRegion(base=0, size=0x20000000)],
            # The pipeline costs come from the waves of the RTL; with DRAM_LATENCY, a refill
            # read takes 31 cycles to its last beat, a write-back 32 to its response
            refill_latency=7, refill_rsp_delay=2, rtab_replay_delay=0, fence_refill_wait=2,
            cmo_cycles=2, cmo_update_cycles=3, writeback_latency=8, uncached_latency=6,
            uncached_rsp_delay=1, ni_load_delay=2, store_commit_delay=3, alias_delay=2,
            uncached_write_resp=8, uncached_write_delay=1,
            amo_latency=17, amo_accesses=2, amo_dirty_cycles=3, amo_hit_cycles=3,
            lrsc_latency=13, sc_hit_cycles=5, sc_fail_latency=7))

    @override
    def configure(self) -> None:
        binary = self.get_parameter('binary')
        if binary is not None:
            self.loader.set_binary(binary)

    def handle_binary(self, binary: str):
        self.set_parameter('binary', binary)


class Cva6tbChip(st.Component):

    # The configuration of the core: cv64a6_imafdc_sv39, or the CVA6 of Cheshire, with its
    # std_nbdcache or with the HPDcache
    cheshire = False
    hpdcache = False

    def __init__(self, parent, name, parser, options):

        super().__init__(parent, name, options=options)

        # The PulpOS port of the board (pulpos.cva6tb)
        self.set_target_name('cva6tb')

        clock = Clock_domain(self, 'clock', frequency=CORE_FREQUENCY)

        soc = Soc(self, 'soc', parser, cheshire=self.cheshire, hpdcache=self.hpdcache)

        self.bind(clock, 'out', soc, 'clock')


def _is_rtl(args) -> bool:
    return args is not None and getattr(args, 'platform', None) == 'rtl'


class Target(gvsoc.Target):
    # Every component is configured from the compiled platform tree
    json_config = False


    gapy_description = "CVA6 standalone testbench board (pulp-platform/cva6 test/)"
    model = Cva6tbChip
    name = "cva6tb"
    # The configuration the RTL testbench is built with (CVA6_CONFIG of its Makefile), None
    # for its default one
    rtl_config = None

    def __init__(self, parser, options=None, name=None):
        super().__init__(parser, options, model=type(self).model, name=name)

        if _is_rtl(self.args):
            from pulp.cva6tb.cva6tb_rtl import Cva6tbRtlRunner
            self.register_runner('rtl', Cva6tbRtlRunner(self, type(self).rtl_config))

    # With --platform rtl, the simulation is the testbench of the RTL, an
    # external process (pulp/cva6tb/cva6tb_rtl.py): commands go to the
    # registered runner rather than to the GVSoC engine.

    def run(self, args=None):
        if _is_rtl(args if args is not None else getattr(self, 'args', None)):
            return gvrun.target.Target.run(self, args)
        if args is None:
            return super().run()
        return super().run(args)

    def generate_all(self, path):
        # (what the GVSoC engine reads)
        if not _is_rtl(getattr(self, 'args', None)):
            super().generate_all(path)

    def handle_command(self, command, args=None):
        if _is_rtl(args if args is not None else getattr(self, 'args', None)):
            return gvrun.target.Target.handle_command(self, command, args)
        if args is None:
            return super().handle_command(command)
        return super().handle_command(command, args)
