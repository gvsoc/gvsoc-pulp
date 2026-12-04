# Copyright (C) 2026 Fondazione Chips-IT

# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at

#     http://www.apache.org/licenses/LICENSE-2.0

# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.



# Authors: Lorenzo Zuolo, Chips-IT (lorenzo.zuolo@chips.it)

"""magia_v4 tile, described with io_v2 models.

The tile of the MAGIA RTL branch lb/Collectives-Parametrize-Magiav4, in its
homogeneous configuration (RedMulE, Spatz and the PULP cluster in every
tile), with the NoC collectives. What changes from magia_v3:

- the control core and each cluster core have a data demux (RTL
  core_data_demux): the L1 of the tile, the reserved area and the stack go
  straight to a TCDM port of their own, their event unit window to its direct
  link, the rest to the OBI x-bar;
- the PULP cluster has its own event unit; the cores sleep on it with cv.elw
  and core 0 is started by an event (CLUSTER_START), no interrupts;
- the peripherals around the two event units are one window of the OBI
  x-bar, with a demux to RedMulE, the iDMA and FractalSync controllers and
  the control registers (tile_ctrl);
- the Spatz boot ROM and the Spatz instruction refills are on the AXI x-bar.

As in magia_v3, an io_v2 slave port binds exactly one master, so every
fan-in is explicit, and off-tile traffic leaves through one catch-all mapping
per x-bar.
"""

import math
from typing import List
import gvsoc.systree
import gdbserver.gdbserver

from memory.memory_v3 import Memory, MemoryV3Config
from interco.router_v2 import Router, RouterConfig, RouterMapping, KIND_BEAT, KIND_UNTIMED
from gvsoc.signature import IoV2Beat, IoV2SingleReq
from utils.io_v2_shared_clock_bridge import IoV2SharedClockBridge

from pulp.cpu.iss.spatz import Spatz
from pulp.cpu.iss.spatz_config import SpatzConfig
from pulp.light_redmule.light_redmule_v2 import LightRedmule
from ips.pulp.idma_v3.reg_dma import RegDmaV3
from ips.pulp.idma_v3.reg_dma_config import RegDmaV3Config
from ips.pulp.idma_v3.protocol_config import (IdmaPortConfig, IdmaObiConfig, IdmaAxiConfig,
    PROTOCOL_AXI, PROTOCOL_OBI)
from pulp.chips.magia_common.stdout_probe.stdout_probe import StdoutProbe
from pulp.chips.magia_common.event_unit.event_unit import MagiaEventUnit

from pulp.chips.magia_v4.arch import *
from pulp.chips.magia_common.icache import MagiaIcache
from pulp.chips.magia_common.ctrl_core.core import CV32CtrlCore
from pulp.chips.magia_common.pulp_core.core import CV32PulpCore
from pulp.chips.magia_common.fractal_sync_mm_ctrl.fractal_sync_mm_ctrl import (FSync_mm_ctrl,
    fsync_widths)
from pulp.chips.magia_common.idma_mm_ctrl.idma_mm_ctrl import iDMA_mm_ctrl
from pulp.chips.magia_common.obi_cut.obi_cut import ObiCut
from pulp.chips.magia_common.tcdm_interco.tcdm_interco import (MagiaTcdmInterco,
                                                          MagiaTcdmIntercoConfig)
from pulp.chips.magia_v4.tile_ctrl.tile_ctrl import TileCtrl
from pulp.chips.magia_v4.collective_gen.collective_gen import CollectiveGen


class MagiaTileTcdm(gvsoc.systree.Component):
    """Tile TCDM: the banks behind a single io_v2 crossbar.

    The crossbar is ``MagiaTcdmInterco``, the hci_interconnect of the RTL
    (local_interconnect.sv): a word-interleaved crossbar with round-robin
    arbitration, one master per bank per cycle, and wide masters which
    reserve every bank their access spans and take priority over the narrow
    ones. A denied master re-issues from its retry callback.

    The banks receive the address decoded by the crossbar, whose upper bits
    still hold the tile offset; the banks truncate it, since the bank size is
    a power of two and the tile offset falls above the bank depth.

    Narrow inputs, as the HCI core ports of the RTL: the OBI x-bar, the Spatz
    VLSU ports, the cluster cores and the control core (the last one). Wide
    inputs: the NoC wide channel, the OBI ports of the two iDMA channels and
    RedMulE.
    """

    # Narrow ports
    NARROW_OBI       = 0
    NARROW_SPATZ     = 1
    NB_SPATZ_VLSU    = 4

    # Wide ports
    WIDE_NOC          = 0
    WIDE_IDMA_AXI2OBI = 1
    WIDE_IDMA_OBI2AXI = 2
    WIDE_REDMULE      = 3
    NB_WIDE           = 4

    def __init__(self, parent, name, nb_cluster_cores: int):
        super().__init__(parent, name)

        self.nb_cluster_cores = nb_cluster_cores
        nb_narrow = self.narrow_ctrl() + 1

        nb_banks = MagiaArch.N_MEM_BANKS
        bank_size = MagiaArch.N_WORDS_BANK * MagiaArch.BYTES_PER_WORD

        ico = MagiaTcdmInterco(self, 'ico', config=MagiaTcdmIntercoConfig(
            nb_masters=nb_narrow,
            nb_slaves=nb_banks,
            interleaving_width=int(math.log2(MagiaArch.BYTES_PER_WORD)),
            nb_wide_masters=self.NB_WIDE))

        for i in range(nb_banks):
            bank = Memory(self, f'bank_{i}', config=MemoryV3Config(
                size=bank_size, atomics=True, latency=MagiaDSE.TILE_TCDM_LATENCY))
            ico.o_OUTPUT(i, bank.i_INPUT())

        for i in range(nb_narrow):
            self.bind(self, f'narrow_input_{i}', ico, f'input_{i}')

        for i in range(self.NB_WIDE):
            self.bind(self, f'wide_input_{i}', ico, f'wide_input_{i}')

    def narrow_cluster(self, core: int) -> int:
        """Narrow port of cluster core ``core``."""
        return self.NARROW_SPATZ + self.NB_SPATZ_VLSU + core

    def narrow_ctrl(self) -> int:
        """Narrow port of the control core, the last one."""
        return self.NARROW_SPATZ + self.NB_SPATZ_VLSU + self.nb_cluster_cores

    def i_INPUT(self, id: int) -> gvsoc.systree.SlaveItf:
        """Narrow port ``id``."""
        return gvsoc.systree.SlaveItf(self, f'narrow_input_{id}', signature=IoV2SingleReq())

    def i_SNITCH_SPATZ(self, id: int) -> gvsoc.systree.SlaveItf:
        """Spatz VLSU port ``id``."""
        return self.i_INPUT(self.NARROW_SPATZ + id)

    def i_WIDE_INPUT(self, id: int) -> gvsoc.systree.SlaveItf:
        """Wide (bank-spanning) port ``id``."""
        return gvsoc.systree.SlaveItf(self, f'wide_input_{id}', signature=IoV2SingleReq())


class MagiaV4Tile(gvsoc.systree.Component):
    def __init__(self, parent, name, tree, parser, tid: int=0):
        super().__init__(parent, name)
        self.tid_name = f'tile-{tid}'

        l1_base = MagiaArch.L1_ADDR_START + tid * MagiaArch.L1_TILE_OFFSET
        nb_cluster_cores = tree.nb_pulp_cores

        #
        # Cores and instruction caches
        #

        # Control core
        core_cv32 = CV32CtrlCore(self, f'tile-{tid}-cv32-core', core_id=tid,
            mtvec_addr=MagiaArch.BOOT_ADDR)

        # Instruction cache of the control core (magia_tile_icache_wrap with
        # the magia_tile_pkg i$ parameters): fully associative 32 x 128-bit
        # L0, 32 sets x 32 ways x 128-bit L1, serial lookup, 4 refills in
        # flight
        cv32_i_cache = MagiaIcache(self, f'tile-{tid}-cv32-icache', nb_cores=1,
            l0_line_count=32, l1_line_count=32, l1_way_count=32, line_width=128,
            serial_lookup=True, num_axi_outstanding=4)

        # Spatz boot ROM (spatz_bootrom.sv: 4 instructions which jump to
        # SPATZ_TASKBIN), behind the AXI x-bar
        snitch_spatz_rom = Memory(self, 'snitch-spatz-rom', config=MemoryV3Config(
            size=MagiaArch.SPATZ_BOOTROM_SIZE, latency=0,
            # No romfile: an empty ROM (get_file_path('') is a directory)
            stim_file=self.get_file_path(tree.romfile) if tree.romfile else ''))

        # Snitch Spatz core. It waits for its fetch enable (SPATZ_CLK_EN) and
        # boots from the ROM; its hart id is the one of the control core.
        config = SpatzConfig(isa="rv32imfdcav", fetch_enable=False,
            boot_addr=MagiaArch.SPATZ_BOOTROM_ADDR, hart_id=tid,
            htif=False, nb_lanes=MagiaTileTcdm.NB_SPATZ_VLSU, lane_width=4, vlsu_v2=True,
            vlen=tree.spatz_vlen, nb_ipus=1)

        snitch_spatz = Spatz(self, f'tile-{tid}-snitch-spatz', config=config)

        # Instruction cache of Spatz (i_spatz_cc_icache): fully associative
        # 8 x 256-bit L0, 32 sets x 2 ways x 256-bit L1, parallel lookup,
        # 2 refills in flight. Its L0 selects the line on the tag bits below
        # the page (L0_EARLY_TAG_WIDTH = PAGE_SHIFT - log2(32 bytes)), unlike
        # the other caches of the tile (magia_tile_icache_wrap), which compare
        # the whole tag. Only the code region is cacheable (the PMA of Spatz,
        # SPATZ_SNITCH_PMA_CFG: INSTRRAM_ADDR_START, mask 0xFFFF8000), so the
        # boot ROM fetches bypass it, and do not move its eviction LFSR
        snitch_spatz_i_cache = MagiaIcache(self, f'tile-{tid}-snitch-spatz-icache',
            nb_cores=1, l0_line_count=8, l1_line_count=32, l1_way_count=2,
            line_width=256, serial_lookup=False, num_axi_outstanding=2,
            l0_early_tag_width=12 - 5, cacheable_base=MagiaArch.SPATZ_CODE_BASE,
            cacheable_size=MagiaArch.SPATZ_CODE_SIZE)

        # PULP cluster cores: hart ids after the control cores and Spatz of
        # all the tiles
        pulp_cores:List[CV32PulpCore] = []
        for pulp_id in range(0, nb_cluster_cores):
            pulp_cores.append(CV32PulpCore(self, f'tile-{tid}-pulp-cv32-core-{pulp_id}',
                core_id=tree.instance_count*2 + tid*nb_cluster_cores + pulp_id))

        # Instruction cache of the cluster (MagiaClusterDefaultCfg): per core
        # a fully associative L0 of 512 B, a shared L1 of 4 KiB with 4 ways,
        # 256-bit lines, serial lookup, 4 refills in flight
        pulp_i_cache = MagiaIcache(self, f'tile-{tid}-pulp-icache',
            nb_cores=nb_cluster_cores, l0_line_count=16, l1_line_count=32,
            l1_way_count=4, line_width=256, serial_lookup=True, num_axi_outstanding=4)

        # Control registers of Spatz, of the cluster and of the collectives
        tile_ctrl = TileCtrl(self, f'tile-{tid}-tile-ctrl', nb_cluster_cores=nb_cluster_cores)

        #
        # Memories and interconnects
        #

        # Data scratchpad
        l1_tcdm = MagiaTileTcdm(self, f'tile-{tid}-tcdm', nb_cluster_cores=nb_cluster_cores)

        # AXI and OBI x-bars. They stream beats at the narrow width, one beat
        # per cycle per channel, with round-robin arbitration between inputs
        # and a bounded number of outstanding bursts per input. As in the RTL
        # (axi_xbar, obi_xbar) they are combinational, and their registers are
        # the cuts around them, modelled as register slices (see cut()):
        #
        # - axi_xbar: LatencyMode CUT_ALL_PORTS, a cut on every slave and every
        #   master port;
        # - obi_xbar: an obi_cut on every master port and on the EXT (from the
        #   AXI x-bar) and Spatz slave ports, none on the core ones.
        tile_xbar = Router(self, f'tile-{tid}-axi-xbar', config=RouterConfig(
            kind=KIND_BEAT, width=MagiaArch.BYTES_PER_WORD, combinational=True,
            max_pending_bursts_per_input=MagiaDSE.TILE_AXI_XBAR_MAX_BURSTS))
        obi_xbar = Router(self, f'tile-{tid}-obi-xbar', config=RouterConfig(
            kind=KIND_BEAT, width=MagiaArch.BYTES_PER_WORD, combinational=True,
            max_pending_bursts_per_input=MagiaDSE.TILE_OBI_XBAR_MAX_BURSTS))
        narrow = IoV2Beat(MagiaArch.BYTES_PER_WORD)

        # The two iDMA channels share the wide channel of the NoC (see
        # magia_v3): this beat router only joins them onto the single NoC
        # input, keeping the read and write channels independent.
        wide_xbar = Router(self, f'tile-{tid}-wide-xbar', config=RouterConfig(
            kind=KIND_BEAT, width=MagiaArch.TILE_WIDE_WIDTH, combinational=True,
            max_pending_bursts_per_input=MagiaDSE.TILE_WIDE_XBAR_MAX_BURSTS))

        # Peripheral window of the OBI x-bar (RTL ctrl_demux): RedMulE, the
        # iDMA and FractalSync controllers and tile_ctrl
        ctrl_demux = Router(self, f'tile-{tid}-ctrl-demux', config=RouterConfig(
            kind=KIND_UNTIMED))

        #
        # Accelerators and peripherals
        #

        # iDMA controller: decodes the windows of the two channels
        idma_mm_ctrl = iDMA_mm_ctrl(self, f'tile-{tid}-idma-ctrl-mm')

        # iDMA channels (idma_axi_obi_transfer_ch): L2 to L1 and L1 to L2
        idma_axi2obi = RegDmaV3(self, f'tile-{tid}-idma-axi2obi',
            config=self.idma_config(axi_to_obi=True))
        idma_obi2axi = RegDmaV3(self, f'tile-{tid}-idma-obi2axi',
            config=self.idma_config(axi_to_obi=False))

        # Redmule. The TCDM port is ARRAY_HEIGHT * (PIPE_REGS + 1) FP16
        # elements wide, as in the RTL (DATA_W).
        redmule_elem_size = 2 # max number of bytes per element (FP16)
        redmule_port_bytes = tree.redmule_h * (MagiaDSE.REDMULE_PIPE + 1) * redmule_elem_size
        redmule = LightRedmule(self, f'tile-{tid}-redmule',
                                    tcdm_bank_width     = MagiaArch.BYTES_PER_WORD,
                                    tcdm_bank_number    = redmule_port_bytes // MagiaArch.BYTES_PER_WORD,
                                    elem_size           = redmule_elem_size,
                                    ce_height           = tree.redmule_h,
                                    ce_width            = tree.redmule_w,
                                    ce_pipe             = MagiaDSE.REDMULE_PIPE,
                                    queue_depth         = 1)

        # Fsync mm controller
        fsync_mm_ctrl = FSync_mm_ctrl(self, f'tile-{tid}-fs-ctrl-mm',
            **fsync_widths(tree.n_tiles_x, tree.n_tiles_y, tree.instance_count))

        # Print monitor of the testbench on the port towards the NoC: the
        # characters are written to the L2 (STDOUT_ADDR is in its window)
        stdout = StdoutProbe(self, f'tile-{tid}-stdout', width=MagiaArch.BYTES_PER_WORD,
            addr=MagiaArch.STDOUT_ADDR)

        # Collective generator on the same port (collective_gen, TileCfg
        # EnCollective): the writes to the 0xB collective window leave with
        # the collective registers of tile_ctrl in their user bits
        collective_gen = CollectiveGen(self, f'tile-{tid}-collective-gen',
            width=MagiaArch.BYTES_PER_WORD, user_width=MagiaArch.COLLECTIVE_USER_WIDTH,
            op_bits=MagiaArch.COLLECTIVE_OP_BITS)

        # Event unit of the control core (magia_isle: NB_CORES 1, NB_SW_EVT
        # 1, NB_BARR 2, NB_HW_MUT 1, DISP_FIFO_DEPTH 1, SOC_FIFO_DEPTH 8), with
        # the control-core map of cluster_event_map: barriers, mutex and SoC
        # FIFO on bit 0, dispatch on bit 1, SW event 0 on bit 6. Its interrupt
        # request is not connected in the RTL: the core sleeps on cv.elw.
        event_unit = MagiaEventUnit(self, f'tile-{tid}-event-unit', nb_core=1,
            nb_mutexes=1, nb_barriers=2, dispatch_size=1, nb_fifo_events=8,
            fifo_event=0, dispatch_event=1, mutex_event=0, barrier_event=0,
            wakeup_req_latency=1, sw_event_base=6)

        # Event unit of the cluster (magia_cluster_wrap: NB_SW_EVT 8, one
        # barrier per core, NB_HW_MUT 1, DISP_FIFO_DEPTH 8), with the cluster
        # map of cluster_event_map: SW events 11:4, barrier 16, mutex 17,
        # dispatch 18; no SoC events reach it (bit 1, reserved).
        cluster_event_unit = MagiaEventUnit(self, f'tile-{tid}-cluster-event-unit',
            nb_core=nb_cluster_cores, nb_mutexes=1, nb_barriers=nb_cluster_cores,
            dispatch_size=8, nb_fifo_events=8, fifo_event=1, dispatch_event=18,
            mutex_event=17, barrier_event=16, wakeup_req_latency=1, sw_event_base=4)

        #
        # Input ports of the x-bars
        #

        OBI_IN_LOADER       = 0
        OBI_IN_CV32_DATA    = 1
        OBI_IN_AXI          = 2
        OBI_IN_SPATZ_DATA   = 3
        OBI_IN_PULP_DATA    = 4     # one per cluster core

        AXI_IN_CV32_REFILL  = 0
        AXI_IN_OBI          = 1
        AXI_IN_NOC          = 2
        AXI_IN_SPATZ_REFILL = 3
        AXI_IN_PULP_REFILL  = 4

        WIDE_IN_IDMA_AXI2OBI = 0
        WIDE_IN_IDMA_OBI2AXI = 1

        #
        # Bindings
        #

        # Loader -> obi interconnect
        self.__o_LOADER(obi_xbar.i_INPUT(OBI_IN_LOADER))

        # Control core data: L1, reserved area and stack straight to its TCDM
        # port, its event unit on the direct link (no cut), the rest to the
        # OBI x-bar (RTL core_data_demux)
        core_cv32_demux = Router(self, f'tile-{tid}-core-demux', config=RouterConfig(
            kind=KIND_UNTIMED))
        core_cv32.o_DATA(core_cv32_demux.i_INPUT())
        self.map_l1(core_cv32_demux, l1_tcdm.i_INPUT(l1_tcdm.narrow_ctrl()), tid, 'core-l1')
        core_cv32_demux.o_MAP(event_unit.i_DEMUX_INPUT(0), RouterMapping(
            base=MagiaArch.CTRL_EU_ADDR_START, size=MagiaArch.CTRL_EU_SIZE, remove_base=True),
            name='event-unit-direct')
        core_cv32_demux.o_MAP_DEFAULT(obi_xbar.i_INPUT(OBI_IN_CV32_DATA), name='obi')

        # Control core -> icache -> AXI x-bar
        core_cv32.o_FETCH(cv32_i_cache.i_INPUT(0))
        core_cv32.o_FLUSH_CACHE(cv32_i_cache.i_FLUSH())
        cv32_i_cache.o_FLUSH_ACK(core_cv32.i_FLUSH_CACHE_ACK())
        cv32_i_cache.o_REFILL(self.cut('axi-slv-cut-cv32-icache', tile_xbar.i_INPUT(AXI_IN_CV32_REFILL), narrow))

        # Control core enable ports -> matching composite ports
        self.__o_ENTRY(core_cv32.i_ENTRY())
        self.__o_FETCHEN(core_cv32.i_FETCHEN())

        # Spatz: data through a cut to the OBI x-bar, fetch through its
        # icache (refill on the AXI x-bar), VLSU ports on the TCDM
        snitch_spatz.o_DATA(self.cut('obi-sbr-cut-spatz', obi_xbar.i_INPUT(OBI_IN_SPATZ_DATA), narrow))
        snitch_spatz.o_FETCH(snitch_spatz_i_cache.i_INPUT(0))
        snitch_spatz.o_FLUSH_CACHE(snitch_spatz_i_cache.i_FLUSH())
        snitch_spatz_i_cache.o_FLUSH_ACK(snitch_spatz.i_FLUSH_CACHE_ACK())
        snitch_spatz_i_cache.o_REFILL(self.cut('axi-slv-cut-spatz-icache',
            tile_xbar.i_INPUT(AXI_IN_SPATZ_REFILL), narrow))
        for port in range(0, MagiaTileTcdm.NB_SPATZ_VLSU):
            snitch_spatz.o_VLSU(port, l1_tcdm.i_SNITCH_SPATZ(port))
        tile_ctrl.o_SPATZ_CLK_EN(snitch_spatz.i_FETCHEN())
        tile_ctrl.o_SPATZ_START(snitch_spatz.i_IRQ(11))

        # Cluster cores: a data demux each (L1, reserved area and stack to a
        # TCDM port, the cluster event unit on its direct link, the rest to
        # the OBI x-bar), started by tile_ctrl, woken by their event unit
        for pulp_id in range(0, nb_cluster_cores):
            demux = Router(self, f'tile-{tid}-pulp-demux-{pulp_id}', config=RouterConfig(
                kind=KIND_UNTIMED))
            pulp_cores[pulp_id].o_DATA(demux.i_INPUT())
            self.map_l1(demux, l1_tcdm.i_INPUT(l1_tcdm.narrow_cluster(pulp_id)), tid,
                f'pulp-{pulp_id}-l1')
            demux.o_MAP(cluster_event_unit.i_DEMUX_INPUT(pulp_id), RouterMapping(
                base=MagiaArch.CLUSTER_EU_DIRECT_START, size=MagiaArch.CLUSTER_EU_DIRECT_SIZE,
                remove_base=True), name='event-unit-direct')
            demux.o_MAP_DEFAULT(obi_xbar.i_INPUT(OBI_IN_PULP_DATA + pulp_id), name='obi')

            pulp_cores[pulp_id].o_FETCH(pulp_i_cache.i_INPUT(pulp_id))
            pulp_cores[pulp_id].o_FLUSH_CACHE(pulp_i_cache.i_FLUSH())
            pulp_i_cache.o_FLUSH_ACK(pulp_cores[pulp_id].i_FLUSH_CACHE_ACK())

            tile_ctrl.o_CLUSTER_ENTRY(pulp_cores[pulp_id].i_ENTRY())
            tile_ctrl.o_CLUSTER_FETCHEN(pulp_cores[pulp_id].i_FETCHEN())

        pulp_i_cache.o_REFILL(self.cut('axi-slv-cut-pulp-icache', tile_xbar.i_INPUT(AXI_IN_PULP_REFILL), narrow))
        tile_ctrl.o_CLUSTER_START(cluster_event_unit.i_EVENT(0, 13))

        # Obi xbar -> L1: the L1 of the tile, the reserved area and the stack,
        # to TCDM port 0
        self.map_l1(obi_xbar, l1_tcdm.i_INPUT(MagiaTileTcdm.NARROW_OBI), tid, 'obi-mgr-l1',
            cut=True)

        # Obi xbar -> event unit of the control core (the view of the other
        # masters)
        obi_xbar.o_MAP(self.cut('obi-mgr-cut-event-unit', event_unit.i_INPUT(), narrow), RouterMapping(
            base=MagiaArch.CTRL_EU_ADDR_START, size=MagiaArch.CTRL_EU_SIZE, remove_base=True),
            name='event-unit')

        # Obi xbar -> cluster event unit (the view of the other masters)
        obi_xbar.o_MAP(self.cut('obi-mgr-cut-cluster-event-unit', cluster_event_unit.i_INPUT(), narrow),
            RouterMapping(base=MagiaArch.CLUSTER_EU_ADDR_START, size=MagiaArch.CLUSTER_EU_SIZE,
            remove_base=True), name='cluster-event-unit')

        # Obi xbar -> peripheral window, below and above the control event
        # unit up to the cluster one, to the control demux. The RTL has one
        # x-bar port and one cut for both windows; here each window has its
        # cut, on an input of the demux of its own. The slaves answer one
        # cycle after the request (registered rvalid).
        obi_xbar.o_MAP(self.reg_cut('obi-mgr-cut-ctrl', ctrl_demux.i_INPUT(0), resp_latency=1),
            RouterMapping(base=0, size=MagiaArch.CTRL_EU_ADDR_START, remove_base=False),
            name='ctrl')
        obi_xbar.o_MAP(self.reg_cut('obi-mgr-cut-ctrl-hi', ctrl_demux.i_INPUT(1), resp_latency=1),
            RouterMapping(base=MagiaArch.TILE_CTRL_ADDR_START,
            size=MagiaArch.CLUSTER_EU_ADDR_START - MagiaArch.TILE_CTRL_ADDR_START,
            remove_base=False), name='ctrl-hi')
        ctrl_demux.o_MAP(redmule.i_INPUT_V2(), RouterMapping(
            base=MagiaArch.REDMULE_CTRL_ADDR_START, size=MagiaArch.REDMULE_CTRL_SIZE,
            remove_base=True), name='redmule')
        ctrl_demux.o_MAP(idma_mm_ctrl.i_INPUT(), RouterMapping(
            base=MagiaArch.IDMA_CTRL_ADDR_START, size=MagiaArch.IDMA_CTRL_SIZE,
            remove_base=True), name='idma')
        ctrl_demux.o_MAP(fsync_mm_ctrl.i_INPUT(), RouterMapping(
            base=MagiaArch.FSYNC_CTRL_ADDR_START, size=MagiaArch.FSYNC_CTRL_SIZE,
            remove_base=True), name='fsync')
        ctrl_demux.o_MAP(tile_ctrl.i_INPUT(), RouterMapping(
            base=MagiaArch.TILE_CTRL_ADDR_START, size=MagiaArch.TILE_CTRL_SIZE,
            remove_base=True), name='tile-ctrl')

        # Tile xbar -> obi xbar, for the local L1
        tile_xbar.o_MAP(self.cut('axi-mst-cut-obi', self.cut('obi-sbr-cut-ext',
            obi_xbar.i_INPUT(OBI_IN_AXI), narrow), narrow), RouterMapping(
            base=l1_base, size=MagiaArch.L1_SIZE, remove_base=False),
            name="axi-to-obi-l1-mem")

        # Tile xbar -> Spatz boot ROM
        tile_xbar.o_MAP(self.cut('axi-mst-cut-spatz-bootrom', snitch_spatz_rom.i_INPUT(), narrow),
            RouterMapping(base=MagiaArch.SPATZ_BOOTROM_ADDR, size=MagiaArch.SPATZ_BOOTROM_SIZE,
            remove_base=True), name="snitch-spatz-bootrom")

        # Obi xbar -> kill module
        obi_xbar.o_MAP(self.cut(f'obi-mgr-cut-kill', self.__i_KILLER_OUTPUT(), narrow), RouterMapping(
            base=MagiaArch.TEST_END_ADDR_START,
            size=MagiaArch.TEST_END_SIZE, remove_base=False),
            name="Kill-sim-mem")

        # Everything that is not local goes to the tile xbar: remote tiles' L1
        # and the off-tile L2
        obi_xbar.o_MAP_DEFAULT(self.cut('obi-mgr-cut-l2', self.cut('axi-slv-cut-core-data',
            tile_xbar.i_INPUT(AXI_IN_OBI), narrow), narrow), name="obi2axi-off-tile")

        # Same on the AXI side: everything but the local L1 and the Spatz
        # boot ROM leaves the tile on the narrow NoC channel
        tile_xbar.o_MAP_DEFAULT(stdout.i_INPUT(), name="axi-to-off-tile")
        stdout.o_OUTPUT(collective_gen.i_INPUT())
        collective_gen.o_OUTPUT(self.cut('axi-mst-cut-noc', self.__i_NARROW_OUTPUT(), narrow))
        tile_ctrl.o_COLL_MASK(collective_gen.i_COLL_MASK())
        tile_ctrl.o_COLL_OP(collective_gen.i_COLL_OP())

        # NoC narrow channel -> tile xbar
        self.__o_NARROW_INPUT(self.cut('axi-slv-cut-noc', tile_xbar.i_INPUT(AXI_IN_NOC), narrow))

        # NoC wide channel -> local L1
        self.__o_WIDE_INPUT(l1_tcdm.i_WIDE_INPUT(MagiaTileTcdm.WIDE_NOC))

        # iDMA channels: registers, AXI side towards the NoC wide channel, OBI
        # side towards the TCDM
        idma_mm_ctrl.o_AXI2OBI(idma_axi2obi.i_INPUT())
        idma_mm_ctrl.o_OBI2AXI(idma_obi2axi.i_INPUT())
        idma_axi2obi.o_AXI_READ(wide_xbar.i_INPUT(WIDE_IN_IDMA_AXI2OBI))
        idma_obi2axi.o_AXI_WRITE(wide_xbar.i_INPUT(WIDE_IN_IDMA_OBI2AXI))
        idma_axi2obi.o_OBI_WRITE(0, l1_tcdm.i_WIDE_INPUT(MagiaTileTcdm.WIDE_IDMA_AXI2OBI))
        idma_obi2axi.o_OBI_READ(0, l1_tcdm.i_WIDE_INPUT(MagiaTileTcdm.WIDE_IDMA_OBI2AXI))
        wide_xbar.o_MAP_DEFAULT(self.__i_WIDE_OUTPUT(), name="wide-off-tile")

        # Redmule -> local L1
        redmule.o_TCDM(l1_tcdm.i_WIDE_INPUT(MagiaTileTcdm.WIDE_REDMULE))

        # Events of the control-core event unit (magia_tile_pkg EU_*): iDMA
        # done 2 / 3, Spatz done 8, RedMulE 10, cluster done 12, FractalSync
        # done 24
        idma_axi2obi.o_IRQ(event_unit.i_EVENT(0, 2))
        idma_obi2axi.o_IRQ(event_unit.i_EVENT(0, 3))
        tile_ctrl.o_SPATZ_DONE(event_unit.i_EVENT(0, 8))
        redmule.o_IRQ(event_unit.i_EVENT(0, 10))
        tile_ctrl.o_CLUSTER_DONE(event_unit.i_EVENT(0, 12))
        self.bind(fsync_mm_ctrl, 'fsync_done_irq', event_unit, 'in_event_24_pe_0')

        # Fractal sync ports
        fsync_mm_ctrl.o_XIF_2_FRACTAL_EAST_WEST(self.__o_SLAVE_EAST_WEST_FRACTAL())
        self.__i_SLAVE_EAST_WEST_FRACTAL(fsync_mm_ctrl.i_FRACTAL_2_XIF_EAST_WEST())

        fsync_mm_ctrl.o_XIF_2_FRACTAL_NORD_SUD(self.__o_SLAVE_NORD_SUD_FRACTAL())
        self.__i_SLAVE_NORD_SUD_FRACTAL(fsync_mm_ctrl.i_FRACTAL_2_XIF_NORD_SUD())

        fsync_mm_ctrl.o_XIF_2_NEIGHBOUR_FRACTAL_EAST_WEST(self.__o_SLAVE_EAST_WEST_NEIGHBOUR_FRACTAL())
        self.__i_SLAVE_EAST_WEST_NEIGHBOUR_FRACTAL(fsync_mm_ctrl.i_NEIGHBOUR_FRACTAL_2_XIF_EAST_WEST())

        fsync_mm_ctrl.o_XIF_2_NEIGHBOUR_FRACTAL_NORD_SUD(self.__o_SLAVE_NORD_SUD_NEIGHBOUR_FRACTAL())
        self.__i_SLAVE_NORD_SUD_NEIGHBOUR_FRACTAL(fsync_mm_ctrl.i_NEIGHBOUR_FRACTAL_2_XIF_NORD_SUD())

        # Enable debug
        gdbserver.gdbserver.Gdbserver(self, 'gdbserver')

    def map_l1(self, router: Router, itf: gvsoc.systree.SlaveItf, tid: int, name: str,
            cut: bool=False):
        """Maps the reserved area, the stack and the L1 of tile ``tid`` of
        ``router`` to the TCDM port ``itf`` (the TCDM rules of the RTL), the
        addresses unchanged but the tile offset of the L1.

        A router output binds one slave, so the two windows (the reserved
        area and the stack are contiguous) join on a router in front of
        ``itf``. With ``cut``, each window has a cut of its own, for a port
        of the OBI x-bar."""
        join = Router(self, f'{self.tid_name}-{name}-join', config=RouterConfig(
            kind=KIND_UNTIMED))
        join.o_MAP_DEFAULT(itf, name='l1')
        local = join.i_INPUT(0)
        l1 = join.i_INPUT(1)
        if cut:
            narrow = IoV2Beat(MagiaArch.BYTES_PER_WORD)
            local = self.cut(f'{name}-local-cut', local, narrow)
            l1 = self.cut(f'{name}-cut', l1, narrow)
        router.o_MAP(local, RouterMapping(base=MagiaArch.RESERVED_ADDR_START,
            size=MagiaArch.STACK_ADDR_END + 1 - MagiaArch.RESERVED_ADDR_START,
            remove_base=False), name=f'{name}-local')
        router.o_MAP(l1, RouterMapping(
            base=MagiaArch.L1_ADDR_START + tid * MagiaArch.L1_TILE_OFFSET,
            size=MagiaArch.L1_SIZE, remove_base=False,
            remove_offset=tid * MagiaArch.L1_TILE_OFFSET), name=name)

    def cut(self, name: str, itf: gvsoc.systree.SlaveItf, signature) -> gvsoc.systree.SlaveItf:
        """Register slice in front of ``itf``, for a cut of the RTL (axi_cut,
        obi_cut): one cycle in each
        direction, one request or response per channel and per cycle. Returns
        its input.

        The slice must be on the beat plane (``signature`` an IoV2Beat): it
        acknowledges writes with io_v2_write_ack(), which rewrites a request
        owned by its master in place (data pointer cleared). A core LSU reuses
        its request objects, so it has to reach the slice through the
        framework's single-request-to-beat adapter, which sends pool beats."""
        cut = IoV2SharedClockBridge(self, f'{self.tid_name}-{name}', signature=signature)
        cut.o_OUTPUT(itf)
        return cut.i_INPUT()

    def reg_cut(self, name: str, itf: gvsoc.systree.SlaveItf,
            resp_latency: int=0) -> gvsoc.systree.SlaveItf:
        """obi_cut of the RTL in front of the register slave ``itf``, for a
        master port of the OBI crossbar. Unlike cut() followed by the
        framework beat-to-single-req adapter, a slave answering inline costs
        the two cycles of the cut only (see ObiCut). Returns its input."""
        cut = ObiCut(self, f'{self.tid_name}-{name}', width=MagiaArch.BYTES_PER_WORD,
            resp_latency=resp_latency)
        cut.o_OUTPUT(itf)
        return cut.i_INPUT()

    @staticmethod
    def idma_config(axi_to_obi: bool) -> RegDmaV3Config:
        """Configuration of an iDMA channel (magia_tile_pkg.sv): a wide data
        path, one OBI port of the same width towards the TCDM, and the
        idma_reg32_3d register file of iDMA v0.6.4. ``axi_to_obi`` reads the
        L2 on AXI and writes the TCDM on OBI, otherwise the other way round.

        The register file is the one of the iDMA fork of MAGIA, with the
        user registers (MULTICAST_MASK and COLLECTIVE_SEL of the SDK): the
        AXI writes of the OBI to AXI channel carry them in their user bits,
        {collective_mask, collective_op}, the wide collectives."""
        axi = IdmaPortConfig(protocol=PROTOCOL_AXI,
            axi=IdmaAxiConfig(user_width=MagiaArch.COLLECTIVE_USER_WIDTH))
        obi = IdmaPortConfig(protocol=PROTOCOL_OBI,
            obi=IdmaObiConfig(port_width=MagiaArch.TILE_WIDE_WIDTH))
        return RegDmaV3Config(
            data_width=MagiaArch.TILE_WIDE_WIDTH,
            num_ax_in_flight=MagiaDSE.TILE_IDMA_NUM_AX_IN_FLIGHT,
            buffer_depth=MagiaDSE.TILE_IDMA_BUFFER_DEPTH,
            req_fifo_depth=MagiaDSE.TILE_IDMA_JOB_FIFO_DEPTH,
            nb_dims=3,
            max_num_streams=16,
            magia_user_regs=True, user_low_width=MagiaArch.COLLECTIVE_OP_BITS,
            read=axi if axi_to_obi else obi,
            write=obi if axi_to_obi else axi)

    # east west port to fractalsync
    def __o_SLAVE_EAST_WEST_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'xif_2_east_west_fractal', signature='wire<PortReq<uint32_t>*>')

    def o_SLAVE_EAST_WEST_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('xif_2_east_west_fractal', itf, signature='wire<PortReq<uint32_t>*>')

    def __i_SLAVE_EAST_WEST_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('east_west_fractal_2_xif', itf, signature='wire<PortResp<uint32_t>*>',composite_bind=True)

    def i_SLAVE_EAST_WEST_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'east_west_fractal_2_xif', signature='wire<PortResp<uint32_t>*>')

    # nord sud to fractalsync
    def __o_SLAVE_NORD_SUD_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'xif_2_nord_sud_fractal', signature='wire<PortReq<uint32_t>*>')

    def o_SLAVE_NORD_SUD_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('xif_2_nord_sud_fractal', itf, signature='wire<PortReq<uint32_t>*>')

    def __i_SLAVE_NORD_SUD_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('nord_sud_fractal_2_xif', itf, signature='wire<PortResp<uint32_t>*>',composite_bind=True)

    def i_SLAVE_NORD_SUD_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'nord_sud_fractal_2_xif', signature='wire<PortResp<uint32_t>*>')
    
    # east west port to neighbour fractalsync
    def __o_SLAVE_EAST_WEST_NEIGHBOUR_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'xif_2_east_west_neighbour_fractal', signature='wire<PortReq<uint32_t>*>')

    def o_SLAVE_EAST_WEST_NEIGHBOUR_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('xif_2_east_west_neighbour_fractal', itf, signature='wire<PortReq<uint32_t>*>')

    def __i_SLAVE_EAST_WEST_NEIGHBOUR_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('east_west_neighbour_fractal_2_xif', itf, signature='wire<PortResp<uint32_t>*>',composite_bind=True)

    def i_SLAVE_EAST_WEST_NEIGHBOUR_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'east_west_neighbour_fractal_2_xif', signature='wire<PortResp<uint32_t>*>')
    
    # nord sud to neighbour fractalsync
    def __o_SLAVE_NORD_SUD_NEIGHBOUR_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'xif_2_nord_sud_neighbour_fractal', signature='wire<PortReq<uint32_t>*>')

    def o_SLAVE_NORD_SUD_NEIGHBOUR_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('xif_2_nord_sud_neighbour_fractal', itf, signature='wire<PortReq<uint32_t>*>')

    def __i_SLAVE_NORD_SUD_NEIGHBOUR_FRACTAL(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('nord_sud_neighbour_fractal_2_xif', itf, signature='wire<PortResp<uint32_t>*>',composite_bind=True)

    def i_SLAVE_NORD_SUD_NEIGHBOUR_FRACTAL(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'nord_sud_neighbour_fractal_2_xif', signature='wire<PortResp<uint32_t>*>')


    # Narrow NoC channel. It is beat-native at the narrow width, so the
    # composite ports carry the beat signature.
    def o_NARROW_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('narrow_output', itf, signature=IoV2Beat(MagiaArch.BYTES_PER_WORD))

    def __i_NARROW_OUTPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'narrow_output',
            signature=IoV2Beat(MagiaArch.BYTES_PER_WORD))

    def i_NARROW_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'narrow_input',
            signature=IoV2Beat(MagiaArch.BYTES_PER_WORD))

    def __o_NARROW_INPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('narrow_input', itf, signature=IoV2Beat(MagiaArch.BYTES_PER_WORD),
            composite_bind=True)

    # Wide NoC channel
    def o_WIDE_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('wide_output', itf, signature=IoV2Beat(MagiaArch.TILE_WIDE_WIDTH))

    def __i_WIDE_OUTPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'wide_output',
            signature=IoV2Beat(MagiaArch.TILE_WIDE_WIDTH))

    def i_WIDE_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'wide_input',
            signature=IoV2Beat(MagiaArch.TILE_WIDE_WIDTH))

    def __o_WIDE_INPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('wide_input', itf, signature=IoV2Beat(MagiaArch.TILE_WIDE_WIDTH),
            composite_bind=True)

    # Input port for the loader. The loader writes chunks of up to 64 KiB and
    # declares no width, while the OBI x-bar behind this port streams word-wide
    # beats and rejects a wider write beat. Declaring the word width here makes
    # the framework insert the width adapter that splits the chunks into
    # word-aligned accesses.
    def i_LOADER(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'loader',
            signature=IoV2SingleReq(width=MagiaArch.BYTES_PER_WORD))

    def __o_LOADER(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('loader', itf,
            signature=IoV2SingleReq(width=MagiaArch.BYTES_PER_WORD),
            composite_bind=True)

    def i_FETCHEN(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'fetchen', signature='wire<bool>')

    def __o_FETCHEN(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('fetchen', itf, signature='wire<bool>', composite_bind=True)

    def i_ENTRY(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'entry', signature='wire<uint64_t>')

    def __o_ENTRY(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('entry', itf, signature='wire<uint64_t>', composite_bind=True)

    # Killer port
    def o_KILLER_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('killer_output', itf, signature=IoV2SingleReq())

    def __i_KILLER_OUTPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'killer_output', signature=IoV2SingleReq())

