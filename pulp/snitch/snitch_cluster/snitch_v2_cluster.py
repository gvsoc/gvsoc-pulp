#
# Copyright (C) 2020 ETH Zurich and University of Bologna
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

"""Snitch cluster on the io_v2 stack, with the iss_v2 Snitch core.

Model of the RTL ``snitch_cluster`` (default configuration):

- 8 compute cores and 1 DMA core (the last one), each an iss_v2
  :class:`SnitchV2` with its FP subsystem, FREP and 3 SSRs.
- L1 TCDM: 128 KiB in 32 word-interleaved banks of 64 bits (``memory_v3``,
  1-cycle latency) behind a deny/retry crossbar (``SpatzTcdmInterco``). Its
  26 narrow inputs are the RTL ones: per compute core, port 0 shared by the
  core data port, the FP LSU and SSR 0 (a per-core demux, which also sends
  everything outside the TCDM to the narrow AXI), and one port per SSR 1 and
  2; the DMA core data port; the narrow AXI.
- The data port of each core has a register on its request and one on its
  response, its FP subsystem one on its request (RTL RegisterCoreReq,
  RegisterCoreRsp, RegisterFPUReq), a cycle each on every data access.
- The cores reach the narrow AXI through one shared converter, as the RTL
  ``reqrsp_mux`` + ``reqrsp_to_axi``: 2 accesses in flight for all the cores
  (the mux response FIFO), at most 3 reads or 3 writes, and no read while
  writes are in flight nor the opposite (one AXI ID). The DMA enters on the wide
  input, with priority over the cores.
- Fabric: ``router_v2`` beat routers, wide 512-bit and narrow 64-bit, with
  4 outstanding transactions per input.
- Integer multiplier and divider (``SnitchIpu``), shared by the cores.
- iDMA: ``SnitchDmaV3`` (xdma front-end, ND mid-end, AXI read/write
  managers, DMOPC compute engine) offloaded from the DMA core.
- Instruction caches: per-core L0 (8 lines of 64 B) and a shared L1 (16 KiB,
  2 ways) refilling on the wide AXI.
- Peripherals: Snitch cluster registers (CLINT, barrier), zero memory.
"""

import math

import gvsoc.systree
from gvsoc.signature import IoV2Beat, IoV2SingleReq
from pulp.cpu.iss.snitch_v2 import SnitchV2, SnitchV2Config
import memory.memory_v3 as memory_v3
from memory.memory_v3 import MemoryV3Config
import interco.router_v2 as router_v2
from interco.fifo_v2 import Fifo, FifoConfig
from interco.rw_splitter_v2 import RwSplitter, RwSplitterConfig
from interco.splitter_v2 import Splitter, SplitterConfig
from interco.router_v2 import RouterConfig, RouterMapping, KIND_UNTIMED, KIND_BEAT
from pulp.snitch.snitch_cluster.spatz.spatz_tcdm_interco import (
    SpatzTcdmInterco, SpatzTcdmIntercoConfig)
from pulp.snitch.snitch_icache import SnitchIcacheL0, SnitchIcacheL1
from pulp.snitch.snitch_ipu import SnitchIpu, SnitchIpuConfig
from pulp.snitch.zero_mem_v2 import ZeroMem
from pulp.snitch.snitch_cluster.cluster_registers_v2 import (ClusterRegisters,
    ClusterRegistersConfig)
from ips.pulp.idma_v3.snitch_dma import SnitchDmaV3
from ips.pulp.idma_v3.snitch_dma_config import SnitchDmaV3Config

from gvrun.attribute import Tree, Area, Value


class ClusterArch(Tree):
    """Architectural description of the Snitch cluster."""

    def __init__(self, parent, name, base, first_hartid, auto_fetch=False,
            boot_addr=0x0000_1000, nb_core_per_cluster=9, isa='rv32imfdca',
            peripheral_offset=0x0002_1000, old_periph_regmap=False, alias_base=None,
            cacheable_base=0x8000_0000, cacheable_size=0x8000_0000):
        super().__init__(parent, name)

        self.nb_core = nb_core_per_cluster
        self.base = base
        self.first_hartid = first_hartid

        self.boot_addr = boot_addr
        self.auto_fetch = auto_fetch
        self.barrier_irq = 19
        # FP32 cluster (snitch_cluster FondazioneChipsIT snitch_FP32): cores
        # without the D extension (FLEN 32) and a 32-bit data width
        # (cfg data_width: 32), which is the width of the TCDM banks, of the
        # narrow path and of the core data ports and SSRs. The 64-bit cluster
        # otherwise.
        self.fp32 = Value(self, 'fp32', 0, cast=int,
            description='FP32 cluster (FLEN 32, 32-bit data width), 0 or 1')
        if self.fp32:
            isa = isa.replace('d', '')
        self.data_width = 4 if self.fp32 else 8
        # Timing of the FP32_xdiv.json of the PULP-SNITCH-SPATZ comparison
        # (snitch_FP32 ce53383): 16 TCDM banks, FP32 FMA with one pipeline
        # register (lat_comp_fp32 1), an 8 KiB L1 icache. The default
        # configuration otherwise (32 banks, lat_comp_fp32 2, 16 KiB).
        self.paper = Value(self, 'paper', 0, cast=int,
            description='Timing of the PULP-SNITCH-SPATZ comparison cluster '
                '(16 banks, 1-cycle FP32 FMA pipeline, 8 KiB icache), 0 or 1')
        # (with FP64, the FMA is as deep for FP32)
        self.fma_latency_fp32 = 1 if self.paper else 2 if self.fp32 else 3
        self.icache_size = 8 * 1024 if self.paper else 16 * 1024
        self.isa = isa
        # The last core is the DMA core, it has no SSR
        self.dma_core = self.nb_core - 1
        self.nb_ssrs = 3

        # The TCDM gets an input more, narrow and wide, for the cluster alias.
        # Its wide inputs: the DMA reads, the DMA writes (the axi_to_mem_split
        # of the RTL gives them a TCDM port each), then the alias.
        nb_masters = (self.nb_core - 1) * self.nb_ssrs + 1 + 1
        # The narrow crossbar is 64-bit: on a 32-bit data width, its accesses
        # to the TCDM (and its alias) go through a 64-to-32 bit bridge, whose
        # upper lane gets an input more, after the others.
        nb_narrow = 1 + (1 if alias_base is not None else 0)
        nb_upper = nb_narrow if self.data_width < 8 else 0
        self.tcdm          = ClusterArch.Tcdm(self, 'tcdm', base,
            nb_masters + nb_narrow - 1 + nb_upper,
            3 if alias_base is not None else 2, bank_width=self.data_width,
            nb_banks=16 if self.paper else 32)
        self.tcdm.narrow_port = nb_masters - 1
        # Upper lane inputs of the TCDM and alias narrow paths, if any
        self.tcdm.narrow_upper_ports = [nb_masters + nb_narrow - 1 + i
            for i in range(0, nb_upper)]
        # Cluster alias of the current RTL (AliasRegionBase): the TCDM is also
        # at this address, on the narrow and the wide crossbars. The RTL
        # crossbars decode it to the same TCDM port; the model has a TCDM
        # input for it on each. The aliases of the peripherals and zero memory
        # are not modeled.
        self.alias = None
        if alias_base is not None:
            self.alias = Area(self, 'alias', alias_base, 0x0002_0000, 'TCDM alias range')
        # RTL map: a 4 KiB cluster bootrom window at 0x2_0000 (not modeled,
        # the boot ROM is on the SoC), then the peripherals up to the zero
        # memory. Older clusters (Occamy) have no bootrom window and their
        # peripherals at 0x2_0000.
        self.peripheral    = Area(self, 'peripheral', base + peripheral_offset,
            0x0003_0000 - peripheral_offset, 'peripheral range')
        # Register map of the peripherals: the one of the current RTL, or the
        # older one of these clusters (CL_CLINT_SET/CLEAR at 0x180/0x188)
        self.old_periph_regmap = old_periph_regmap
        self.zero_mem      = Area(self, 'zero_mem', base + 0x0003_0000, 0x0001_0000, 'zero mem range')
        # The only region the PMA marks cacheable for the icaches, the DRAM by
        # default
        self.cacheable     = Area(self, 'cacheable', cacheable_base, cacheable_size,
            'icache cacheable range')
        # SERIAL_LOOKUP of the shared L1 icache, 0 in the Snitch cluster
        self.icache_serial_lookup = Value(self, 'icache_serial_lookup', 0, cast=int,
            description='L1 icache serial lookup (SERIAL_LOOKUP), 0 or 1')

    class Tcdm(Tree):
        def __init__(self, parent, name, base, nb_masters, nb_wide_masters=1, bank_width=8,
                nb_banks=32):
            super().__init__(parent, name)
            self.area = Area(self, 'tcdm', base + 0x0000_0000, 0x0002_0000, 'TCDM range')
            # RTL: 32 banks (16 in the comparison's cluster) of the cluster
            # data width (64 bits, 32 on FP32)
            self.nb_banks = nb_banks
            self.bank_width = bank_width
            self.bank_size = self.area.size // self.nb_banks
            self.latency = 1
            self.nb_masters = nb_masters
            self.nb_wide_masters = nb_wide_masters


class SnitchClusterTcdm(gvsoc.systree.Component):
    """TCDM: deny/retry crossbar (one master per bank per cycle, round-robin,
    wide DMA input with priority) over memory_v3 banks. The banks keep
    absolute addresses (the TCDM base is size-aligned)."""

    def __init__(self, parent, name, arch):
        super().__init__(parent, name)

        ico = SpatzTcdmInterco(self, 'ico', config=SpatzTcdmIntercoConfig(
            nb_masters=arch.nb_masters,
            nb_slaves=arch.nb_banks,
            interleaving_width=int(math.log2(arch.bank_width)),
            nb_wide_masters=arch.nb_wide_masters, rr_tree=True,
            # axi_to_mem_split: the DMA reads and writes have a port each
            wide_split_read_write=True))

        # The banks start at zero like the RTL SRAMs (no simulation init, X
        # read as 0 by Verilator), some kernels leave parts of their output
        # unwritten
        for i in range(0, arch.nb_banks):
            bank = memory_v3.Memory(self, f'bank_{i}', config=MemoryV3Config(
                size=arch.bank_size, atomics=True, latency=arch.latency, init=False))
            ico.o_OUTPUT(i, bank.i_INPUT())

        for i in range(0, arch.nb_masters):
            self.bind(self, f'input_{i}', ico, f'input_{i}')
        for i in range(0, arch.nb_wide_masters):
            self.bind(self, f'wide_input_{i}', ico, f'wide_input_{i}')

    def i_INPUT(self, port: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'input_{port}', signature=IoV2SingleReq())

    def i_WIDE_INPUT(self, port: int=0) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'wide_input_{port}', signature=IoV2SingleReq())


class SnitchCluster(gvsoc.systree.Component):

    def __init__(self, parent, name, arch):
        super().__init__(parent, name)

        #
        # Components
        #

        # The iDMA uses a single AXI ID: as in the RTL crossbar, its bursts to
        # another slave wait for the ones in flight, so its reads come back in
        # order
        wide_axi = router_v2.Router(self, 'wide_axi', config=RouterConfig(
            kind=KIND_BEAT, width=64, max_pending_bursts_per_input=4,
            axi_id_ordering=True))
        narrow_axi = router_v2.Router(self, 'narrow_axi', config=RouterConfig(
            kind=KIND_BEAT, width=8, max_pending_bursts_per_input=4))

        tcdm = SnitchClusterTcdm(self, 'tcdm', arch.tcdm)

        zero_mem = ZeroMem(self, 'zero_mem', size=arch.zero_mem.size)

        # Instruction caches: per-core L0 (8 lines of 64 B) in front of the
        # shared L1 (16 KiB, 2 ways, 512-bit lines: the icache of the hive in
        # cfg/default.json). As in the RTL, the
        # prefetcher is in the L0s (next line or the target of the first
        # taken branch / JAL of the line, one refill pending at a time, demand
        # miss or prefetch), and the L1 serves the L0s through one
        # port each, one lookup per cycle round-robin, with 2 refills in
        # flight (NUM_AXI_OUTSTANDING).
        l0_caches = []
        for core_id in range(0, arch.nb_core):
            # L0_EARLY_TAG_WIDTH of snitch_hive.sv: PageShift - log2(line bytes)
            l0_caches.append(SnitchIcacheL0(self, f'l0_icache_{core_id}',
                line_count=8, line_width=512, cacheable_base=arch.cacheable.base,
                cacheable_size=arch.cacheable.size, early_tag_width=12 - 6))
        # 2 ways of 512-bit lines, icache_size in all
        l1_icache = SnitchIcacheL1(self, 'l1_icache', line_count=arch.icache_size // (2 * 64), way_count=2,
            line_width=512, nr_fetch_ports=arch.nb_core, num_axi_outstanding=2,
            serial_lookup=bool(arch.icache_serial_lookup), cacheable_base=arch.cacheable.base, cacheable_size=arch.cacheable.size)

        cores = []
        cores_demux = []
        for core_id in range(0, arch.nb_core):
            config = SnitchV2Config(isa=arch.isa, fetch_enable=arch.auto_fetch,
                boot_addr=arch.boot_addr, hart_id=arch.first_hartid + core_id, htif=True,
                nb_ssrs=arch.nb_ssrs, lsu_width=arch.data_width,
                ssr_data_width=arch.data_width, fma_latency_fp32=arch.fma_latency_fp32)
            cores.append(SnitchV2(self, f'pe{core_id}', config=config))
            # Per-core TCDM port 0, shared by the core data port, the FP LSU
            # and SSR 0. Everything outside the TCDM exits on the narrow AXI.
            cores_demux.append(router_v2.Router(self, f'pe{core_id}_demux',
                config=RouterConfig(kind=KIND_UNTIMED)))

        # All the cores go to the narrow AXI through the RTL reqrsp_mux, an
        # in-order request channel elected by a lock-in rr_arb_tree, without
        # registers, and reqrsp_to_axi (on the mapping to the narrow AXI)
        cores_mux = router_v2.Router(self, 'cores_mux', config=RouterConfig(
            kind=KIND_BEAT, width=8, combinational=True, ordered_channel=True,
            rr_arb_tree=True, lock_in=True, max_pending_bursts=64))

        cluster_registers = ClusterRegisters(self, 'cluster_registers',
            config=ClusterRegistersConfig(nb_cores=arch.nb_core),
            old_regmap=arch.old_periph_regmap)

        # The Snitch cluster default config: 24 bursts in flight
        # (dma_axi_req_fifo_depth) and an 8-entry request FIFO
        # (dma_req_fifo_depth). The write meta FIFO derives from them. The
        # offload request goes through a register (RegisterOffloadReq). The
        # on-the-fly compute engine is there (dma_enable_compute), with one
        # transpose tile bank (dma_compute_transpose_full_duplex: false).
        idma = SnitchDmaV3(self, 'idma', config=SnitchDmaV3Config(data_width=64,
            num_ax_in_flight=24, req_fifo_depth=8, meta_fifo_depth=0,
            offload_req_latency=1, enable_compute=True, transpose_full_duplex=False))

        #
        # Bindings
        #

        # Narrow crossbar: the cores through their mux + the SoC narrow input.
        # The mux holds 2 transactions in flight (its response FIFO, whose
        # full flag is a register), reqrsp_to_axi 3 reads or 3 writes
        # (MaxTrans 4), never both at once (a single AXI ID).
        cores_mux.o_MAP(narrow_axi.i_INPUT(0), RouterMapping(base=0, size=0,
            max_pending_bursts=2, full_registered=True, max_pending_per_dir=3,
            rw_exclusive=True), name='axi')
        self.o_NARROW_INPUT(narrow_axi.i_INPUT(1))
        # On a 32-bit data width, a 64-to-32 bit bridge between the narrow
        # crossbar and each of its TCDM inputs: an access is split into its
        # 32-bit halves, each on the TCDM input of its lane.
        def narrow_tcdm_input(index, name):
            port = tcdm.i_INPUT(arch.tcdm.narrow_port + index)
            if arch.data_width >= 8:
                return port
            bridge = Splitter(self, f'{name}_bridge', config=SplitterConfig(
                input_width=8, output_width=arch.data_width, lane_by_address=True))
            bridge.o_OUTPUT(0, port)
            bridge.o_OUTPUT(1, tcdm.i_INPUT(arch.tcdm.narrow_upper_ports[index]))
            return bridge.i_INPUT()

        narrow_axi.o_MAP(narrow_tcdm_input(0, 'narrow_tcdm'),
            RouterMapping(base=arch.tcdm.area.base, size=arch.tcdm.area.size,
                remove_base=False), name='tcdm')
        if arch.alias is not None:
            narrow_axi.o_MAP(narrow_tcdm_input(1, 'narrow_tcdm_alias'),
                RouterMapping(base=arch.alias.base, size=arch.alias.size,
                    remove_offset=arch.alias.base, add_offset=arch.tcdm.area.base),
                name='tcdm_alias')
        narrow_axi.o_MAP(cluster_registers.i_INPUT(),
            RouterMapping(base=arch.peripheral.base, size=arch.peripheral.size),
            name='periph')
        # As in the RTL, the narrow crossbar does not decode the zero memory,
        # only the DMA one does: the narrow accesses to its window leave the
        # cluster with everything else
        narrow_axi.o_MAP_DEFAULT(self.i_NARROW_SOC(), name='soc')

        # Wide crossbar: icache refills and DMA. The RTL crossbar registers
        # all its ports: 2 cycles through it each way, where the beat router
        # and its single-request adapter take 1. The cluster slaves get the
        # difference from a register stage (the testbench memory latency
        # already includes it for the SoC port).
        # As in the RTL (axi_to_mem_split), the reads and the writes into the
        # TCDM have a port each: a copy within the TCDM reads and writes a
        # beat in the same cycle.
        wide_tcdm_split = RwSplitter(self, 'wide_tcdm_split', config=RwSplitterConfig())
        wide_tcdm_rd_reg = Fifo(self, 'wide_tcdm_rd_reg', config=FifoConfig(
            depth=8, latency=1, resp_latency=1, max_outstanding=8,
            done_annotated_latency=True))
        wide_tcdm_wr_reg = Fifo(self, 'wide_tcdm_wr_reg', config=FifoConfig(
            depth=8, latency=1, resp_latency=1, max_outstanding=8,
            done_annotated_latency=True))
        wide_zero_mem_reg = Fifo(self, 'wide_zero_mem_reg', config=FifoConfig(
            depth=8, latency=1, resp_latency=1, max_outstanding=8,
            done_annotated_latency=True))
        wide_axi.o_MAP(wide_tcdm_split.i_INPUT(),
            RouterMapping(base=arch.tcdm.area.base, size=arch.tcdm.area.size,
                remove_base=False), name='tcdm')
        wide_tcdm_split.o_READ_OUTPUT(wide_tcdm_rd_reg.i_INPUT())
        wide_tcdm_split.o_WRITE_OUTPUT(wide_tcdm_wr_reg.i_INPUT())
        wide_tcdm_rd_reg.o_OUTPUT(tcdm.i_WIDE_INPUT(0))
        wide_tcdm_wr_reg.o_OUTPUT(tcdm.i_WIDE_INPUT(1))
        wide_axi.o_MAP(wide_zero_mem_reg.i_INPUT(),
            RouterMapping(base=arch.zero_mem.base, size=arch.zero_mem.size),
            name='zero_mem')
        wide_zero_mem_reg.o_OUTPUT(zero_mem.i_INPUT())
        if arch.alias is not None:
            wide_tcdm_alias_reg = Fifo(self, 'wide_tcdm_alias_reg', config=FifoConfig(
                depth=8, latency=1, resp_latency=1, max_outstanding=8,
                done_annotated_latency=True))
            wide_axi.o_MAP(wide_tcdm_alias_reg.i_INPUT(),
                RouterMapping(base=arch.alias.base, size=arch.alias.size,
                    remove_offset=arch.alias.base, add_offset=arch.tcdm.area.base),
                name='tcdm_alias')
            wide_tcdm_alias_reg.o_OUTPUT(tcdm.i_WIDE_INPUT(2))
        wide_axi.o_MAP_DEFAULT(self.i_WIDE_SOC(), name='soc')
        # Wide accesses from the SoC (other clusters' DMAs), left unbound on a
        # single-cluster SoC
        self.o_WIDE_INPUT(wide_axi.i_INPUT(4))

        # Icache hierarchy
        for core_id in range(0, arch.nb_core):
            cores[core_id].o_FETCH(l0_caches[core_id].i_INPUT())
            l0_caches[core_id].o_REFILL(l1_icache.i_INPUT(core_id))
            cluster_registers.o_ICACHE_PREFETCH_ENABLE(
                l0_caches[core_id].i_ENABLE_PREFETCHING())
            # fence.i flushes the core's own L0 and the whole shared L1, as
            # the RTL does (snitch_icache: flush_valid = |flush_valid_i)
            cores[core_id].o_FLUSH_CACHE(l0_caches[core_id].i_FLUSH())
            cores[core_id].o_FLUSH_CACHE(l1_icache.i_FLUSH())
            l0_caches[core_id].o_FLUSH_ACK(cores[core_id].i_FLUSH_CACHE_ACK())
        l1_icache.o_REFILL(wide_axi.i_INPUT(0))

        # Multiplications and divisions of all the cores (PrivateIpu is 0 for
        # all of them)
        ipu = SnitchIpu(self, 'ipu', config=SnitchIpuConfig(nb_cores=arch.nb_core))
        for core_id in range(0, arch.nb_core):
            cores[core_id].o_IPU_REQ(ipu.i_REQ(core_id))
            ipu.o_RESP(core_id, cores[core_id].i_IPU_RESP())

        # DMA offload from the DMA core
        cores[arch.dma_core].o_OFFLOAD(idma.i_OFFLOAD())
        idma.o_OFFLOAD_GRANT(cores[arch.dma_core].i_OFFLOAD_GRANT())
        idma.o_AXI_READ(wide_axi.i_INPUT(1))
        idma.o_AXI_WRITE(wide_axi.i_INPUT(2))
        # The performance counters, only in the current register map (not in
        # the one of Occamy)
        if not arch.old_periph_regmap:
            cluster_registers.o_DMA_PERF_EVENTS(idma.i_PERF_EVENTS())

        # Per-core memory ports
        tcdm_port = 0
        for core_id in range(0, arch.nb_core):
            demux = cores_demux[core_id]
            # The registers of the core and FP subsystem data ports, which
            # hold up to their 4 accesses in flight
            data_reg = Fifo(self, f'pe{core_id}_data_reg', config=FifoConfig(
                depth=4, latency=1, resp_latency=1, max_outstanding=4,
                done_annotated_latency=True))
            fp_data_reg = Fifo(self, f'pe{core_id}_fp_data_reg', config=FifoConfig(
                depth=4, latency=1, resp_latency=0, max_outstanding=4,
                done_annotated_latency=True))
            cores[core_id].o_DATA(data_reg.i_INPUT())
            data_reg.o_OUTPUT(demux.i_INPUT(0))
            cores[core_id].o_FP_DATA(fp_data_reg.i_INPUT())
            fp_data_reg.o_OUTPUT(demux.i_INPUT(1))
            demux.o_MAP(tcdm.i_INPUT(tcdm_port),
                RouterMapping(base=arch.tcdm.area.base, size=arch.tcdm.area.size,
                    remove_base=False), name='tcdm')
            demux.o_MAP_DEFAULT(cores_mux.i_INPUT(core_id), name='soc')
            tcdm_port += 1

            if core_id != arch.dma_core:
                cores[core_id].o_SSR(0, demux.i_INPUT(2))
                for ssr in range(1, arch.nb_ssrs):
                    cores[core_id].o_SSR(ssr, tcdm.i_INPUT(tcdm_port))
                    tcdm_port += 1

        # Fetch enable, barrier and IRQs
        for core_id in range(0, arch.nb_core):
            self.__o_FETCHEN(cores[core_id].i_FETCHEN())
            cores[core_id].o_BARRIER_REQ(cluster_registers.i_BARRIER_REQ(core_id))
            cluster_registers.o_BARRIER_ACK(cores[core_id].i_BARRIER_ACK())
            cluster_registers.o_EXTERNAL_IRQ(core_id, cores[core_id].i_IRQ(arch.barrier_irq))
            if not arch.old_periph_regmap:
                cluster_registers.o_CORE_PERF_EVENTS(core_id, cores[core_id].i_PERF_EVENTS())
            self.__o_MSIP(core_id, cores[core_id].i_IRQ(3))
            self.__o_MTIP(core_id, cores[core_id].i_IRQ(7))
            self.__o_MEIP(core_id, cores[core_id].i_IRQ(11))

        self.cores = cores

    def handle_executable(self, binary):
        for core in self.cores:
            core.handle_executable(binary)

    def i_MEIP(self, core: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'meip_{core}', signature='wire<bool>')

    def __o_MEIP(self, core: int, itf: gvsoc.systree.SlaveItf):
        self.itf_bind(f'meip_{core}', itf, signature='wire<bool>', composite_bind=True)

    def i_MTIP(self, core: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'mtip_{core}', signature='wire<bool>')

    def __o_MTIP(self, core: int, itf: gvsoc.systree.SlaveItf):
        self.itf_bind(f'mtip_{core}', itf, signature='wire<bool>', composite_bind=True)

    def i_MSIP(self, core: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'msip_{core}', signature='wire<bool>')

    def __o_MSIP(self, core: int, itf: gvsoc.systree.SlaveItf):
        self.itf_bind(f'msip_{core}', itf, signature='wire<bool>', composite_bind=True)

    def i_FETCHEN(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'fetchen', signature='wire<bool>')

    def __o_FETCHEN(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('fetchen', itf, signature='wire<bool>', composite_bind=True)

    # The narrow/wide SoC crossings are beat-native on both sides (same
    # widths), so the composite ports carry the beat signatures.

    def i_NARROW_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'narrow_input', signature=IoV2Beat(8))

    def o_NARROW_INPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('narrow_input', itf, signature=IoV2Beat(8), composite_bind=True)

    def i_NARROW_SOC(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'narrow_soc', signature=IoV2Beat(8))

    def o_NARROW_SOC(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('narrow_soc', itf, signature=IoV2Beat(8))

    def i_WIDE_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'wide_input', signature=IoV2Beat(64))

    def o_WIDE_INPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('wide_input', itf, signature=IoV2Beat(64), composite_bind=True)

    def i_WIDE_SOC(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'wide_soc', signature=IoV2Beat(64))

    def o_WIDE_SOC(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('wide_soc', itf, signature=IoV2Beat(64))
