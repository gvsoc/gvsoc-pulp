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

The Cheshire SoC (pulp-platform/cheshire 6c6dd5e, its default configuration, DefaultCfg,
the one of its simulation testbench) on the io_v2 protocol, around the io_v2 CVA6 core
(``Cva6V2``) with its I$ and its D$, the HPDcache, and its LLC (axi_llc v0.3.0):

    0x0000_0000  debug ROM, 256 KB
    0x0100_0000  iDMA 0.6.4 (register front-end idma_reg64_2d, behind a 32-bit register bus)
    0x0200_0000  boot ROM, 256 KB (hw/bootrom/cheshire_bootrom.sv of the RTL)
    0x0204_0000  CLINT, on the 32768 Hz RTC
    0x0300_0000  Cheshire SoC registers (SCRATCH_2 bit 0 ends the simulation)
    0x0300_1000  LLC configuration registers
    0x0300_2000  UART (ns16550, 32-bit registers, byte accesses, no scratch register)
    0x0400_0000  PLIC
    0x1000_0000  SPM, 128 KB: the ways of the LLC configured as SPM (all, as the boot ROM sets
                 them), cached; uncached alias at 0x1400_0000
    0x8000_0000  DRAM, 2 GB, cached, behind the LLC

The loader starts the core of hart 0 at the entry point of the binary, as on the cva6tb
board: hart 0 does not run the boot ROM (its PLATFORM_ROM path cannot reach the DRAM, its
32-bit value being sign-extended, and its passive boot waits for SCRATCH_2, which also ends
the simulation). PLATFORM_ROM reads as the entry point.

Cores: soc/nb_cores, an attribute (cheshire_v2:attr.soc/nb_cores=<n>, or the targets
cheshire_v2_dual and cheshire_v2_quad), is NumCores: 1, 2 or 4. Each core has its own D$ and
I$ and its ports on the crossbar; the CLINT and the PLIC have the registers of 4 harts, as
on the RTL, generated for up to 4. The harts other than 0 start in the boot ROM, which parks
them in wfi until their msip, then sends them to SCRATCH[4..5] (its smp_resume). Nothing
keeps the D$ coherent, as on the RTL with the HPDcache: the software shares data through
atomics, done at the memory (the LR/SC reservations are per core, and a write of any
initiator ends those of its word), and through the cbo.* of Zicbom.

Its PulpOS port is pulpos.cheshire_v2 (the rv64 CVA6 port of pulpos/core: UART console,
SCRATCH_2 exit, events, threads and time on the CLINT): a PulpOS program runs the same on
GVSoC and on the RTL.

With --platform rtl, the binary runs instead on the Cheshire RTL with its simulation testbench,
compiled by hdlsim v3 under $CHESHIRE_RTL_HOME (pulp/chips/cheshire_v2/cheshire_v2_rtl.py):
Cheshire main with its CVA6 at the head of pulp-v3, in its default configuration (the
HPDcache, cv64a6_imafdchxhclic_sv39_hpdcache_wb). The testbench loads the binary through
JTAG; soc/rtl_config selects its configuration (0 default, 1 AXI-RT, 2 CLIC, 3 vCLIC), and
with 2 or 4 cores, the configurations 4 and 5 (tests/cheshire/rtl/patches/0004).

What the model leaves out of the RTL:
- of the LLC, its data: the model (ips.pulp.axi_llc) has its tags, its registers, its SPM
  ways and its flushes, while the DRAM and the SPM memories keep the data, which is always
  current (unlike on the RTL, an SPM way turned cache and back keeps its content);
- the I2C, SPI host, GPIO, serial link, VGA, USB and bus-error units, absent from
  HW_FEATURES;
- of the CVA6 of Cheshire (cv64a6_imafdchxhclic_sv39_hpdcache_wb): the H, Zcb, Zicond and CLIC
  extensions and its PMP.

Timing: the core, its D$ (the HPDcache, cache/hpd_dcache: write-back, a fence does not
flush it, the software writes back or invalidates the lines it shares with the iDMA with the
cbo.* of Zicbom) and its I$ are those of the cva6tb_hpdcache board, calibrated against the
same CVA6 on its standalone testbench (tests/calibration/targets/cva6); the latencies of the
SoC (DRAM through the bypass of the LLC, SPM, peripherals, their writes answered earlier
than their reads), the I$ refills and the timing of the LLC in each of its configurations
(its in-order service of the misses in flight of the HPDcache, its write hits, the
evictions of its flushes) are fitted on the Cheshire RTL (tests/calibration/targets/cheshire).
"""

try:
    from typing import override  # Python 3.12+
except ImportError:
    from typing_extensions import override  # Python 3.10–3.11

import gvrun.target
import gvsoc.runner
import gvsoc.systree as st
from pulp.cpu.iss.cva6_v2 import Cva6V2
from pulp.cpu.iss.cva6_v2_config import Cva6V2Config
from pulp.chips.chimera_v2.cheshire_regs import CheshireRegs, CheshireRegsConfig
from ips.pulp.idma_v3.reg_dma import RegDmaV3
from ips.pulp.idma_v3.reg_dma_config import RegDmaV3Config
import memory.memory_v3 as memory_v3
from memory.memory_v3 import MemoryV3Config
from vp.clock_domain import Clock_domain
import interco.router_v2 as router_v2
from interco.router_v2 import RouterConfig, RouterMapping, KIND_BANDWIDTH
from ips.pulp.axi_llc.axi_llc import AxiLlc, AxiLlcConfig
from cache.hpd_dcache import HpdDcache, HpdDcacheConfig, HpdDcacheRegion
from cache.cache_v4 import Cache, CacheConfig
import devices.uart.ns16550_v2 as ns16550_v2
import cpu.clint_v2
import cpu.plic_v2
import utils.loader.loader_v2 as loader_v2
from gvrun.parameter import TargetParameter
from config_tree import Config, cfg_field


# The clocks of the RTL testbench (ClkPeriodSys 5 ns, ClkPeriodRtc 30518 ns)
CORE_FREQUENCY = 200000000
RTC_FREQUENCY = 32768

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

# HW_FEATURES of the SoC registers: boot ROM, LLC, UART and DMA (bits 0, 1, 2 and 6), the
# modelled units of the default configuration
HW_FEATURES = (1 << 0) | (1 << 1) | (1 << 2) | (1 << 6)
# LLC_SIZE: 8 ways of 256 lines of 8 64-bit blocks, also the SPM size
LLC_SIZE = SPM_SIZE

# Latency of the accesses, from the caches to the memory and back, fitted on the Cheshire
# RTL (tests/calibration/targets/cheshire): the DRAM through the bypass of the LLC (all
# SPM), the SPM of the LLC (cached and uncached windows), the peripherals behind the AXI to
# register-bus bridge
DRAM_LATENCY = 6
SPM_LATENCY = 9
PERIPH_LATENCY = 10
# The write response of a peripheral comes back earlier than read data
PERIPH_WRITE_LATENCY = 8
# The SoC registers, the CLINT and the UART take longer than the other peripherals (LLC
# registers, PLIC, iDMA)
REGBUS_SLOW_LATENCY = 2
REGBUS_SLOW_WRITE_LATENCY = 1
# The I$ (cva6_icache): size, and the cycles a refill adds on top of the memory latency
# (through the AXI arbiter of the HPDcache subsystem)
ICACHE_SIZE = 16384
ICACHE_REFILL_LATENCY = 10
# The LLC: cycles from a miss to its line being usable by the next accesses, cycles a write
# hit takes more than through the bypass
LLC_FILL_CYCLES = 37
LLC_WRITE_HIT_LATENCY = 4
# Cycles the eviction unit of the LLC takes with a dirty line it flushes
LLC_FLUSH_DIRTY_CYCLES = 12
# The atomics unit in front of the LLC (axi_riscv_atomics): the cycles it adds to an AMO and
# those it is busy with it, the next AMO of any core waiting (smp test, 2 and 4 cores)
LLC_AMO_LATENCY = 3
LLC_AMO_OCCUPANCY = 11
# Cycles of a flush (fence.i): one set invalidated per cycle
ICACHE_FLUSH_CYCLES = 256
# The harts the CLINT and the PLIC are built for (CLINT_CORES of the RTL), the most cores
MAX_HARTS = 4
# The inputs of the crossbar each core takes: its D$ to the memories, the DRAM and the
# peripherals, then its I$ to the same
CORE_PORTS = 6


class CheshireV2SocConfig(Config):
    """The structure of the SoC, set with an attr qualifier of the target:
    cheshire_v2:attr.soc/nb_cores=2"""
    nb_cores: int = cfg_field(default=1, dump=True, desc=(
        "Number of CVA6 cores (NumCores): 1, 2 or 4. On the RTL platform, 2 and 4 are the "
        "testbench configurations 4 and 5"
    ))


class Soc(st.Component):

    def __init__(self, parent, name, parser, config: CheshireV2SocConfig):
        super().__init__(parent, name, config=config)

        _ = TargetParameter(
            self, name='binary', value=None, description='Binary to be loaded and started',
            cast=str
        )
        # The testbench configuration on the RTL platform (SelectedCfg of tb_cheshire_pkg:
        # 0 default, 1 AXI-RT, 2 CLIC, 3 vCLIC); not used by the model
        _ = TargetParameter(
            self, name='rtl_config', value=0, description='Testbench configuration of the RTL '
            'platform (0 default, 1 AXI-RT, 2 CLIC, 3 vCLIC)', cast=int
        )
        nb_cores = config.nb_cores
        if nb_cores not in (1, 2, 4):
            raise RuntimeError(f'cheshire_v2: soc/nb_cores must be 1, 2 or 4, not {nb_cores}')

        debug_rom = memory_v3.Memory(self, 'debug_rom', config=MemoryV3Config(size=ROM_SIZE,
            latency=0, stim_file=self.get_file_path('pulp/chips/pulp/debug_rom.bin')))
        bootrom = memory_v3.Memory(self, 'bootrom', config=MemoryV3Config(size=ROM_SIZE,
            latency=0, stim_file=self.get_file_path('pulp/chips/cheshire_v2/bootrom.bin')))
        spm = memory_v3.Memory(self, 'spm', config=MemoryV3Config(size=SPM_SIZE,
            atomics=True, latency=0))
        dram = memory_v3.Memory(self, 'dram', config=MemoryV3Config(size=DRAM_SIZE,
            atomics=True, latency=0))
        # The LLC, in front of the DRAM and the SPM (its ways), which hold the data; all SPM
        # as the boot ROM leaves it
        # The timing of the LLC is fitted on the Cheshire RTL (llc test): with the misses in
        # flight of the HPDcache, an access to a line being refilled waits for it
        llc = AxiLlc(self, 'llc', config=AxiLlcConfig(cached_base=DRAM_BASE, cached_size=DRAM_SIZE,
            spm_base=SPM_BASE, fill_cycles=LLC_FILL_CYCLES, write_hit_latency=LLC_WRITE_HIT_LATENCY,
            flush_dirty_cycles=LLC_FLUSH_DIRTY_CYCLES, amo_latency=LLC_AMO_LATENCY,
            amo_occupancy=LLC_AMO_OCCUPANCY))
        llc.o_DRAM(dram.i_INPUT())
        llc.o_SPM(spm.i_INPUT())
        regs = CheshireRegs(self, 'regs', config=CheshireRegsConfig(rtc_freq=RTC_FREQUENCY,
            hw_features=HW_FEATURES, llc_size=LLC_SIZE, num_int_harts=nb_cores))
        # obi_uart (behind apb_uart): no scratch register
        uart = ns16550_v2.Ns16550V2(self, 'uart', offset_shift=2, scratch=False)
        # Both for MAX_HARTS harts, as on the RTL (the harts without a core have their
        # registers)
        clint = cpu.clint_v2.ClintV2(self, 'clint', nb_cores=MAX_HARTS, frequency=RTC_FREQUENCY)
        plic = cpu.plic_v2.PlicV2(self, 'plic', ndev=1, nb_harts=MAX_HARTS)
        # The iDMA of cheshire_idma_wrap: 2D, 64-bit AXI, 16 bursts in flight, MemSysDepth 8,
        # a job FIFO of 2, the read/write coupler
        idma = RegDmaV3(self, 'idma', config=RegDmaV3Config(data_width=8, num_ax_in_flight=16,
            buffer_depth=3, meta_fifo_depth=3 + 16 + 8, raw_coupling=True, req_fifo_depth=2,
            nb_dims=2, max_num_streams=16, reg64=True))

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
        ico.o_MAP(clint.i_INPUT(), RouterMapping(base=CLINT_BASE, size=0x40000,
            latency=REGBUS_SLOW_LATENCY,
            write_latency=REGBUS_SLOW_WRITE_LATENCY), name='clint')
        ico.o_MAP(regs.i_INPUT(), RouterMapping(base=REGS_BASE, size=0x1000,
            latency=REGBUS_SLOW_LATENCY,
            write_latency=REGBUS_SLOW_WRITE_LATENCY), name='regs')
        ico.o_MAP(llc.i_REGS(), RouterMapping(base=LLC_REGS_BASE, size=0x1000),
            name='llc_regs')
        ico.o_MAP(uart.i_INPUT(), RouterMapping(base=UART_BASE, size=0x1000,
            latency=REGBUS_SLOW_LATENCY,
            write_latency=REGBUS_SLOW_WRITE_LATENCY), name='uart')
        ico.o_MAP(plic.i_INPUT(), RouterMapping(base=PLIC_BASE, size=0x4000000), name='plic')
        ico.o_MAP(spm_ico.i_INPUT(0), RouterMapping(base=SPM_BASE, size=SPM_SIZE), name='spm')
        ico.o_MAP(spm_ico.i_INPUT(1), RouterMapping(base=SPM_UNCACHED_BASE, size=SPM_SIZE),
            name='spm_uncached')
        # The LLC takes absolute addresses, as on the RTL
        ico.o_MAP(llc.i_INPUT(), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE, remove_base=False),
            name='dram')
        spm_ico.o_MAP(llc.i_SPM(), RouterMapping(base=0, size=SPM_SIZE, add_offset=SPM_BASE),
            name='spm')

        # The cores, each with its caches and its two ports on the crossbar
        hosts = [self.__add_core(ico, hart) for hart in range(nb_cores)]
        host = hosts[0]

        # The iDMA, on the crossbar: its accesses bypass the D$, whose lines the software
        # writes back and invalidates (cbo.flush) before handing it buffers
        idma.o_AXI_READ(ico.i_INPUT(CORE_PORTS * nb_cores))
        idma.o_AXI_WRITE(ico.i_INPUT(CORE_PORTS * nb_cores + 1))

        # The loader writes the binary through the crossbar and starts the core of hart 0 at
        # its entry point, also given to the SoC registers (PLATFORM_ROM), as the testbench
        # does through JTAG; the other harts wait in the boot ROM
        loader = loader_v2.ElfLoader(self, 'loader', binary=None)
        loader.o_OUT(ico.i_INPUT(CORE_PORTS * nb_cores + 2))
        loader.o_ENTRY(host.i_ENTRY())
        loader.o_ENTRY(regs.i_ENTRY())
        loader.o_START(host.i_FETCHEN())

        for hart, core in enumerate(hosts):
            self.bind(core, 'time', clint, 'time')
            self.bind(clint, f'sw_irq_{hart}', core, 'msi')
            self.bind(clint, f'timer_irq_{hart}', core, 'mti')
            self.bind(plic, f's_irq_{hart}', core, 'sei')
            self.bind(plic, f'm_irq_{hart}', core, 'mei')
        uart.o_IRQ(plic.i_IRQ(0))

        self.loader = loader
        self.register_binary_handler(self.handle_binary)

    def __add_core(self, ico, hart: int):
        """The core of a hart with its D$ and its I$, on the CORE_PORTS inputs of the crossbar
        from CORE_PORTS * hart. Hart 0 is started by the loader, the others start in the boot
        ROM."""

        # Hart 0 keeps the names of the single-core SoC
        def name(base: str) -> str:
            return base if hart == 0 else f'{base}{hart}'

        base = CORE_PORTS * hart

        # The LSU of pulp-v3, as on the cva6tb_hpdcache board: 8 loads in flight
        # (NrLoadBufEntries), a store stalls the core for the latency the D$ gives it, a fence
        # waits for the stores and flushes the pipeline, no write-after-write stall; Zicbom.
        # The I$ leaves a killed miss outstanding.
        host = Cva6V2(self, name('host'), config=Cva6V2Config(isa='rv64imafdc_zicbom',
            boot_addr=BOOTROM_BASE, hart_id=hart, fetch_enable=hart != 0, htif=False,
            lsu_outstanding=8, lsu_outstanding_loads=8,
            lsu_store_stall_on_latency=True, lsu_fence_stall=6, scoreboard_waw_no_stall=True,
            lsu_dcache_csr=0x7C1, icache_outstanding_kill=True))

        # The data side: the D$ of the CVA6 of Cheshire, the HPDcache (write-back,
        # write-allocate; a fence does not flush it, a fence.i writes it back without
        # invalidating it, the cbo.* of Zicbom write back or invalidate one line), with the
        # parameters calibrated on the cva6tb_hpdcache board. The SPM and the DRAM are cached,
        # the uncached SPM window is not, the rest is non-idempotent.
        dcache = HpdDcache(self, name('dcache'), config=HpdDcacheConfig(
            cached_regions=[HpdDcacheRegion(base=SPM_BASE, size=SPM_SIZE),
                HpdDcacheRegion(base=DRAM_BASE, size=DRAM_SIZE)],
            ni_regions=[HpdDcacheRegion(base=0, size=SPM_BASE)],
            refill_latency=7, refill_rsp_delay=2, rtab_replay_delay=0, fence_refill_wait=2,
            cmo_cycles=2, cmo_update_cycles=3, writeback_latency=8, uncached_latency=6,
            uncached_rsp_delay=1, ni_load_delay=2, store_commit_delay=3, alias_delay=2,
            uncached_write_resp=8, uncached_write_delay=1,
            amo_latency=17, amo_accesses=2, amo_dirty_cycles=3, amo_hit_cycles=3,
            lrsc_latency=13, sc_hit_cycles=5, sc_fail_latency=7))
        dbus = router_v2.Router(self, name('dbus'), config=RouterConfig(kind=KIND_BANDWIDTH))
        dbus.o_MAP(ico.i_INPUT(base + 0), RouterMapping(base=SPM_BASE, size=DRAM_BASE - SPM_BASE,
            remove_base=False, latency=SPM_LATENCY), name='mem')
        dbus.o_MAP(ico.i_INPUT(base + 1), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE,
            remove_base=False, latency=DRAM_LATENCY), name='dram')
        dbus.o_MAP(ico.i_INPUT(base + 2), RouterMapping(remove_base=False, latency=PERIPH_LATENCY,
            write_latency=PERIPH_WRITE_LATENCY),
            name='periph')
        host.o_DATA(dcache.i_INPUT())
        host.o_DCACHE_CTRL(dcache.i_CTRL())
        dcache.o_OUTPUT(dbus.i_INPUT(0))

        # The instruction side: the I$ (cva6_icache: 16 KB, 4 ways, 16-byte lines), flushed
        # by fence.i
        icache = Cache(self, name('icache'), config=CacheConfig(size=ICACHE_SIZE, line_size=16,
            ways=4, refill_latency=ICACHE_REFILL_LATENCY, refill_free_way_first=True,
            flush_cycles=ICACHE_FLUSH_CYCLES))
        ibus = router_v2.Router(self, name('ibus'), config=RouterConfig(kind=KIND_BANDWIDTH))
        ibus.o_MAP(ico.i_INPUT(base + 3), RouterMapping(base=SPM_BASE, size=DRAM_BASE - SPM_BASE,
            remove_base=False, latency=SPM_LATENCY), name='mem')
        ibus.o_MAP(ico.i_INPUT(base + 4), RouterMapping(base=DRAM_BASE, size=DRAM_SIZE,
            remove_base=False, latency=DRAM_LATENCY), name='dram')
        ibus.o_MAP(ico.i_INPUT(base + 5), RouterMapping(remove_base=False, latency=PERIPH_LATENCY),
            name='periph')
        host.o_FETCH(icache.i_INPUT())
        host.o_FETCH_PROBE(icache.i_PROBE())
        host.o_FETCH_FILL(icache.i_FILL())
        icache.o_REFILL(ibus.i_INPUT(0))
        host.o_FLUSH_CACHE(icache.i_FLUSH())
        icache.o_FLUSH_ACK(host.i_FLUSH_CACHE_ACK())

        return host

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

        # The PulpOS port of the SoC (pulpos.cheshire_v2)
        self.set_target_name('cheshire_v2')

        clock = Clock_domain(self, 'clock', frequency=CORE_FREQUENCY)

        soc = Soc(self, 'soc', parser, config=CheshireV2SocConfig())
        # (for the RTL platform: the testbench configuration of the number of cores)
        self.nb_cores = soc.get_attributes().nb_cores

        self.bind(clock, 'out', soc, 'clock')


def _is_rtl(args) -> bool:
    return args is not None and getattr(args, 'platform', None) == 'rtl'


class Target(gvsoc.runner.Target):
    # Every component is configured from the compiled platform tree
    json_config = False

    gapy_description = "Cheshire virtual board, io_v2"
    model = CheshireChip
    name = "cheshire_v2"

    def __init__(self, parser, options=None, name=None):
        super().__init__(parser, options, model=CheshireChip, name=name)

        if _is_rtl(self.args):
            from pulp.chips.cheshire_v2.cheshire_v2_rtl import CheshireV2RtlRunner
            self.register_runner('rtl', CheshireV2RtlRunner(self))

    # With --platform rtl, the simulation is the testbench of the RTL, an
    # external process (pulp/chips/cheshire_v2/cheshire_v2_rtl.py): commands go
    # to the registered runner rather than to the GVSoC engine.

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
