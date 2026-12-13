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

"""Cheshire SoC, io_v2.

The Cheshire SoC of the ``cheshire`` target, on the io_v2 protocol around the io_v2 CVA6
core (``Cva6V2``) with its I$ and D$, as on the ``cva6tb`` board:

    0x0000_0000  debug ROM, 256 KB
    0x0100_0000  iDMA (register front-end idma_reg64_2d)
    0x0200_0000  boot ROM, 256 KB (the Cheshire one: jumps to PLATFORM_ROM)
    0x0204_0000  CLINT
    0x0300_0000  Cheshire SoC registers (SCRATCH_2 bit 0 ends the simulation)
    0x0300_1000  LLC configuration registers (a plain memory: the LLC is not modelled)
    0x0300_2000  UART (ns16550, 32-bit registers)
    0x0400_0000  PLIC
    0x1000_0000  SPM, 128 KB, cached; uncached alias at 0x1400_0000
    0x8000_0000  DRAM, 2 GB, cached

The loader starts the core at the entry point of the binary, as on the cva6tb board: the
boot ROM, mapped, is not run (its PLATFORM_ROM path cannot reach the DRAM, its 32-bit value
being sign-extended, and its passive boot waits for SCRATCH_2, which also ends the
simulation). PLATFORM_ROM reads as the entry point. The LLC is not modelled: HW_FEATURES does
not announce it and the SPM is a plain memory. The latencies and the caches
are those of the cva6tb board, calibrated against the pulp-v3 CVA6 RTL, not yet against the
Cheshire RTL.
"""

try:
    from typing import override  # Python 3.12+
except ImportError:
    from typing_extensions import override  # Python 3.10–3.11

import gvsoc.runner
import gvsoc.systree as st
from gvsoc.signature import IoV2Beat
from pulp.cpu.iss.cva6_v2 import Cva6V2
from pulp.cpu.iss.cva6_v2_config import Cva6V2Config
from pulp.chips.chimera_v2.cheshire_regs import CheshireRegs, CheshireRegsConfig
from ips.pulp.idma_v2.cheshire_dma import CheshireDmaV2
import memory.memory_v3 as memory_v3
from memory.memory_v3 import MemoryV3Config
from vp.clock_domain import Clock_domain
import interco.router_v2 as router_v2
from interco.router_v2 import RouterConfig, RouterMapping, KIND_BANDWIDTH
from cache.wt_dcache import WtDcache, WtDcacheConfig, WtDcacheRegion
from cache.cache_v4 import Cache, CacheConfig
import devices.uart.ns16550_v2 as ns16550_v2
import cpu.clint_v2
import cpu.plic_v2
import utils.loader.loader_v2 as loader_v2
from gvrun.parameter import TargetParameter


CORE_FREQUENCY = 10000000
RTC_FREQUENCY = 1000000

DEBUG_ROM_BASE = 0x00000000
IDMA_BASE = 0x01000000
BOOTROM_BASE = 0x02000000
ROM_SIZE = 0x40000
CLINT_BASE = 0x02040000
REGS_BASE = 0x03000000
LLC_REGS_BASE = 0x03001000
UART_BASE = 0x03002000
PLIC_BASE = 0x04000000
SPM_BASE = 0x10000000
SPM_UNCACHED_BASE = 0x14000000
SPM_SIZE = 0x20000
DRAM_BASE = 0x80000000
DRAM_SIZE = 0x80000000

# HW_FEATURES of the SoC registers: boot ROM, UART and DMA (bits 0, 2 and 6), no LLC
HW_FEATURES = (1 << 0) | (1 << 2) | (1 << 6)

# Latency of the accesses, from the caches to the memory and back, and of the peripherals,
# as on the cva6tb board
MEM_LATENCY = 24
PERIPH_LATENCY = 2
# The I$ (cva6_icache): size, and the cycles a refill adds on top of the memory latency
ICACHE_SIZE = 16384
ICACHE_REFILL_LATENCY = 10
# Cycles of a flush (fence.i): one set invalidated per cycle
ICACHE_FLUSH_CYCLES = 256


class Soc(st.Component):

    def __init__(self, parent, name, parser):
        super().__init__(parent, name)

        _ = TargetParameter(
            self, name='binary', value=None, description='Binary to be loaded and started',
            cast=str
        )

        debug_rom = memory_v3.Memory(self, 'debug_rom', config=MemoryV3Config(size=ROM_SIZE,
            latency=0, stim_file=self.get_file_path('pulp/chips/pulp/debug_rom.bin')))
        bootrom = memory_v3.Memory(self, 'bootrom', config=MemoryV3Config(size=ROM_SIZE,
            latency=0, stim_file=self.get_file_path('pulp/chips/chimera/bootrom.bin')))
        spm = memory_v3.Memory(self, 'spm', config=MemoryV3Config(size=SPM_SIZE,
            atomics=True, latency=0))
        dram = memory_v3.Memory(self, 'dram', config=MemoryV3Config(size=DRAM_SIZE,
            atomics=True, latency=0))
        llc_regs = memory_v3.Memory(self, 'llc_regs', config=MemoryV3Config(size=0x1000,
            latency=0))
        regs = CheshireRegs(self, 'regs', config=CheshireRegsConfig(rtc_freq=RTC_FREQUENCY,
            hw_features=HW_FEATURES))
        uart = ns16550_v2.Ns16550V2(self, 'uart', offset_shift=2)
        clint = cpu.clint_v2.ClintV2(self, 'clint', frequency=RTC_FREQUENCY)
        plic = cpu.plic_v2.PlicV2(self, 'plic', ndev=1)
        idma = CheshireDmaV2(self, 'idma', transfer_queue_size=8, burst_queue_size=8,
            axi_width=8)

        # The crossbar. Requests are handled inline; the latencies are on the paths of the
        # caches.
        ico = router_v2.Router(self, 'ico', config=RouterConfig(kind=KIND_BANDWIDTH))
        # The SPM has one input: its cached and uncached windows reach it through this
        spm_ico = router_v2.Router(self, 'spm_ico', config=RouterConfig(kind=KIND_BANDWIDTH))

        ico.o_MAP(debug_rom.i_INPUT(), RouterMapping(base=DEBUG_ROM_BASE, size=ROM_SIZE),
            name='debug_rom')
        ico.o_MAP(idma.i_INPUT(), RouterMapping(base=IDMA_BASE, size=0x10000), name='idma')
        ico.o_MAP(bootrom.i_INPUT(), RouterMapping(base=BOOTROM_BASE, size=ROM_SIZE),
            name='bootrom')
        ico.o_MAP(clint.i_INPUT(), RouterMapping(base=CLINT_BASE, size=0x40000), name='clint')
        ico.o_MAP(regs.i_INPUT(), RouterMapping(base=REGS_BASE, size=0x1000), name='regs')
        ico.o_MAP(llc_regs.i_INPUT(), RouterMapping(base=LLC_REGS_BASE, size=0x1000),
            name='llc_regs')
        ico.o_MAP(uart.i_INPUT(), RouterMapping(base=UART_BASE, size=0x1000), name='uart')
        ico.o_MAP(plic.i_INPUT(), RouterMapping(base=PLIC_BASE, size=0x4000000), name='plic')
        ico.o_MAP(spm_ico.i_INPUT(0), RouterMapping(base=SPM_BASE, size=SPM_SIZE), name='spm')
        ico.o_MAP(spm_ico.i_INPUT(1), RouterMapping(base=SPM_UNCACHED_BASE, size=SPM_SIZE),
            name='spm_uncached')
        ico.o_MAP(dram.i_INPUT(), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE), name='dram')
        spm_ico.o_MAP(spm.i_INPUT(), RouterMapping(base=0, size=SPM_SIZE), name='spm')

        # The LSU of pulp-v3, as on the cva6tb board: 2 loads in flight among the accesses,
        # a store stalls the core for the latency the D$ gives it, a fence waits for the
        # stores and flushes the pipeline, no write-after-write stall
        host = Cva6V2(self, 'host', config=Cva6V2Config(isa='rv64imafdc',
            boot_addr=BOOTROM_BASE, htif=False, lsu_outstanding=4, lsu_outstanding_loads=2,
            lsu_store_stall_on_latency=True, lsu_fence_stall=6, scoreboard_waw_no_stall=True,
            lsu_dcache_csr=0x7C1))

        # The data side: the D$ (wt_dcache, with the parameters of the cva6tb board). The
        # SPM and the DRAM are cached, the uncached SPM window is not, the rest is
        # non-idempotent.
        dcache = WtDcache(self, 'dcache', config=WtDcacheConfig(
            cached_regions=[WtDcacheRegion(base=SPM_BASE, size=SPM_SIZE),
                WtDcacheRegion(base=DRAM_BASE, size=DRAM_SIZE)],
            ni_regions=[WtDcacheRegion(base=0, size=SPM_BASE)],
            refill_latency=8, uncached_latency=7, ni_load_delay=2, store_commit_delay=3,
            alias_delay=2, write_latency=9, write_tx_turnaround=2, amo_latency=17,
            amo_accesses=2, lrsc_latency=13, sc_fail_latency=14, write_chunks=True,
            ni_write_latency=6))
        dbus = router_v2.Router(self, 'dbus', config=RouterConfig(kind=KIND_BANDWIDTH))
        dbus.o_MAP(ico.i_INPUT(0), RouterMapping(base=SPM_BASE, size=DRAM_BASE - SPM_BASE,
            remove_base=False, latency=MEM_LATENCY), name='mem')
        dbus.o_MAP(ico.i_INPUT(1), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE,
            remove_base=False, latency=MEM_LATENCY), name='dram')
        dbus.o_MAP(ico.i_INPUT(2), RouterMapping(remove_base=False, latency=PERIPH_LATENCY),
            name='periph')
        host.o_DATA(dcache.i_INPUT())
        host.o_DCACHE_CTRL(dcache.i_CTRL())
        dcache.o_OUTPUT(dbus.i_INPUT(0))

        # The instruction side: the I$ (cva6_icache: 16 KB, 4 ways, 16-byte lines), flushed
        # by fence.i
        icache = Cache(self, 'icache', config=CacheConfig(size=ICACHE_SIZE, line_size=16,
            ways=4, refill_latency=ICACHE_REFILL_LATENCY, refill_free_way_first=True,
            flush_cycles=ICACHE_FLUSH_CYCLES))
        ibus = router_v2.Router(self, 'ibus', config=RouterConfig(kind=KIND_BANDWIDTH))
        ibus.o_MAP(ico.i_INPUT(3), RouterMapping(base=SPM_BASE, size=DRAM_BASE - SPM_BASE,
            remove_base=False, latency=MEM_LATENCY), name='mem')
        ibus.o_MAP(ico.i_INPUT(4), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE,
            remove_base=False, latency=MEM_LATENCY), name='dram')
        ibus.o_MAP(ico.i_INPUT(5), RouterMapping(remove_base=False, latency=PERIPH_LATENCY),
            name='periph')
        host.o_FETCH(icache.i_INPUT())
        host.o_FETCH_PROBE(icache.i_PROBE())
        host.o_FETCH_FILL(icache.i_FILL())
        icache.o_REFILL(ibus.i_INPUT(0))
        host.o_FLUSH_CACHE(icache.i_FLUSH())
        icache.o_FLUSH_ACK(host.i_FLUSH_CACHE_ACK())

        # The iDMA, on the crossbar: its accesses bypass the D$, which is write-through
        idma.itf_bind('axi_read', ico.i_INPUT(6), signature=IoV2Beat(8))
        idma.itf_bind('axi_write', ico.i_INPUT(7), signature=IoV2Beat(8))

        # The loader writes the binary through the crossbar and starts the core at its entry
        # point, also given to the SoC registers (PLATFORM_ROM)
        loader = loader_v2.ElfLoader(self, 'loader', binary=None)
        loader.o_OUT(ico.i_INPUT(8))
        loader.o_ENTRY(host.i_ENTRY())
        loader.o_ENTRY(regs.i_ENTRY())
        loader.o_START(host.i_FETCHEN())

        self.bind(host, 'time', clint, 'time')
        self.bind(clint, 'sw_irq_0', host, 'msi')
        self.bind(clint, 'timer_irq_0', host, 'mti')
        uart.o_IRQ(plic.i_IRQ(0))
        self.bind(plic, 's_irq_0', host, 'sei')
        self.bind(plic, 'm_irq_0', host, 'mei')

        self.loader = loader
        self.register_binary_handler(self.handle_binary)

    @override
    def configure(self) -> None:
        binary = self.get_parameter('binary')
        if binary is not None:
            self.loader.set_binary(binary)

    def handle_binary(self, binary: str):
        self.set_parameter('binary', binary)


class CheshireChip(st.Component):

    def __init__(self, parent, name, parser, options):

        super().__init__(parent, name, options=options)

        clock = Clock_domain(self, 'clock', frequency=CORE_FREQUENCY)

        soc = Soc(self, 'soc', parser)

        self.bind(clock, 'out', soc, 'clock')


class Target(gvsoc.runner.Target):
    # Every component is configured from the compiled platform tree
    json_config = False

    gapy_description = "Cheshire virtual board, io_v2"
    model = CheshireChip
    name = "cheshire_v2"

    def __init__(self, parser, options=None, name=None):
        super().__init__(parser, options, model=CheshireChip, name=name)
