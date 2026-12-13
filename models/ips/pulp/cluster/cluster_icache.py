# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)
#
# PULP cluster hierarchical instruction cache (io_v2).
#
# Mirrors the legacy gvsoc Hierarchical_cache wiring (per-core private L0
# caches feeding a shared L1.5) on the io_v2 protocol, using the io_v2
# cache_v4 model. The hardware (fe/ips/hier-icache) has, per cluster:
#   - 9 private L0 caches: 512 B, 4-way, 16-byte lines
#   - a shared L1.5 of 2 banks x 2 KB (4 KB total), 4-way, 16-byte lines
# With l1_nb_banks = 1 the shared banks are collapsed into a single shared
# cache, whose refill table may still be split per bank (l1_refill_banks).
# With l1_nb_banks > 1 the L1.5 is built as the hardware: an interleaver on
# the line address (icache_intc) in front of one cache per bank
# (share_icache), each with its own refill port. The shared-cache refills
# exit through ``o_REFILL`` to the off-cluster path (cluster code lives in
# L2).

from __future__ import annotations

from config_tree import Config, cfg_field
from gvsoc.systree import Component, SlaveItf
from gvsoc.signature import IoV2SingleReq, IoV2Sync
from cache.cache_v4 import Cache, CacheConfig
from ips.pulp.cluster.cluster_icache_ctrl import ClusterIcacheCtrl, ClusterIcacheCtrlConfig
from interco.router_v2 import Router, RouterConfig, RouterMapping, KIND_UNTIMED
from interco.demux_v2 import Demux, DemuxConfig


class ClusterIcacheConfig(Config):
    """Configuration for the PULP cluster hierarchical instruction cache."""

    nb_cores:       int = cfg_field(default=9,   desc="Number of cores (one private L0 cache each)")
    line_size:      int = cfg_field(default=16,  desc="Cache line size in bytes (refill granularity)")
    l0_size:        int = cfg_field(default=512, desc="Per-core private L0 cache size in bytes")
    l0_ways:        int = cfg_field(default=4,   desc="L0 associativity")
    l1_size:        int = cfg_field(default=4096, desc="Shared L1.5 cache size in bytes")
    l1_ways:        int = cfg_field(default=4,   desc="L1.5 associativity")
    refill_latency: int = cfg_field(default=2,   desc="Latency in cycles added to a synchronous refill")
    l1_nb_banks:    int = cfg_field(default=1, desc=(
        "Number of L1.5 banks built as caches of their own (a power of two), behind an "
        "interleaver on the line address, each of l1_size / l1_nb_banks bytes with its "
        "own refill port (o_REFILL(itf, bank)), as the hardware (icache_intc and a "
        "share_icache per bank). 1: a single shared cache"))
    l1_max_refills: int = cfg_field(default=1, desc=(
        "Number of L1.5 refills in flight per refill bank (1: a miss blocks the L1.5)"))
    l1_refill_banks: int = cfg_field(default=1, desc=(
        "Number of L1.5 banks with their own refill tracker (used with l1_max_refills > 1)"))
    l1_bank_pipeline: bool = cfg_field(default=False, desc=(
        "True if each L1.5 refill bank is a pipeline taking one request per cycle, "
        "stopped by its misses and refills (cache_v4 bank_pipeline, the hardware bank "
        "controller); False: the L1.5 serves any number of requests per cycle"))
    l1_refill_resp_latency: int = cfg_field(default=0, desc=(
        "With l1_max_refills > 1, cycles from the last beat of an L1.5 refill to the "
        "line reaching the core (cache_v4 refill_resp_latency)"))
    refill_free_way_first: bool = cfg_field(default=False, desc=(
        "True if a refill fills a free way of the set first (the hardware), False if it "
        "always evicts a pseudo-random way"))
    enabled:        bool = cfg_field(default=False, desc=(
        "True if the caches are enabled at reset. The hardware resets the "
        "enable register of hier_icache_ctrl_unit to 0, which bypasses every "
        "L0 and disables the L1.5, so the default is False and software has "
        "to write CL_ICACHE_CTRL.ENABLE (the PulpOS cluster driver does it at "
        "pi_cluster_open, before releasing fetch enable)."))


class ClusterIcache(Component):
    """Hierarchical cluster instruction cache: per-core L0 + shared L1.5.

    Each core fetch port binds to its own private L0 cache (``i_FETCH(i)``).
    L0 misses are merged through an untimed router into the shared L1.5
    cache; L1.5 misses exit through ``o_REFILL`` to the off-cluster memory
    path.

    Like the hardware, the caches boot BYPASSED: ``hier_icache_ctrl_unit``
    resets its enable register to 0, which raises ``L1_icache_bypass_req`` for
    every private L0 and leaves the L1.5 disabled, so until software writes
    ``CL_ICACHE_CTRL.ENABLE`` the cluster fetches every instruction line from
    the L2. The PulpOS cluster driver writes it at ``pi_cluster_open``, just
    before releasing fetch enable.
    """

    def __init__(self, parent: Component, name: str, config: ClusterIcacheConfig):
        super().__init__(parent, name, config=config)

        nb_cores = config.nb_cores

        # Private per-core L0 caches.
        self.l0 = [
            Cache(self, f'l0_core{i}', config=CacheConfig(
                size=config.l0_size, line_size=config.line_size, ways=config.l0_ways,
                refill_latency=config.refill_latency, enabled=config.enabled,
                refill_free_way_first=config.refill_free_way_first))
            for i in range(nb_cores)
        ]

        nb_banks = config.l1_nb_banks
        if nb_banks & (nb_banks - 1) or nb_banks < 1:
            raise ValueError(f'l1_nb_banks must be a power of two, got {nb_banks}')
        bank_bits = nb_banks.bit_length() - 1
        if nb_banks == 1:
            # Shared L1.5 cache, the hardware banks collapsed into one.
            self.l1_banks = [Cache(self, 'l1', config=CacheConfig(
                size=config.l1_size, line_size=config.line_size, ways=config.l1_ways,
                refill_latency=config.refill_latency, enabled=config.enabled,
                max_refills=config.l1_max_refills, refill_banks=config.l1_refill_banks,
                bank_pipeline=config.l1_bank_pipeline,
                refill_resp_latency=config.l1_refill_resp_latency,
                refill_free_way_first=config.refill_free_way_first))]
        else:
            # One cache per L1.5 bank, each holding the lines of its bank: its
            # set index skips the bank bits of the line address.
            self.l1_banks = [Cache(self, f'l1_bank{i}', config=CacheConfig(
                size=config.l1_size // nb_banks, line_size=config.line_size,
                ways=config.l1_ways, set_index_shift=bank_bits,
                refill_latency=config.refill_latency, enabled=config.enabled,
                max_refills=config.l1_max_refills,
                bank_pipeline=config.l1_bank_pipeline,
                refill_resp_latency=config.l1_refill_resp_latency,
                refill_free_way_first=config.refill_free_way_first))
                for i in range(nb_banks)]

        # Memory-mapped control block (CL_ICACHE_CTRL). Placed here so it can
        # drive the caches directly; reached from the cluster peripheral router
        # through the 'ctrl' boundary port.
        self.ctrl = ClusterIcacheCtrl(self, 'ctrl',
            config=ClusterIcacheCtrlConfig(nb_l0=nb_cores))

        # Untimed router merging the L0 refill ports into the shared L1 input.
        self.l0_to_l1 = Router(self, 'l0_to_l1', config=RouterConfig(kind=KIND_UNTIMED))

        for i in range(nb_cores):
            # Expose each core's fetch entry as a composite boundary port that
            # forwards to the private L0 cache input.
            self.bind(self, f'fetch_{i}', self.l0[i], 'input')
            self.l0[i].o_REFILL(self.l0_to_l1.i_INPUT(i))
        if nb_banks == 1:
            self.l0_to_l1.o_MAP_DEFAULT(self.l1_banks[0].i_INPUT(), name='l1')
        else:
            # The interleaver in front of the banks (icache_intc): the bank is
            # given by the low bits of the line address.
            self.l1_intc = Demux(self, 'l1_intc', config=DemuxConfig(
                offset=config.line_size.bit_length() - 1, width=bank_bits),
                signature=IoV2SingleReq())
            self.l0_to_l1.o_MAP_DEFAULT(self.l1_intc.i_INPUT(), name='l1')
            for i, bank in enumerate(self.l1_banks):
                self.l1_intc.o_OUTPUT(i, bank.i_INPUT())

        # Control registers enter through the 'ctrl' composite boundary port.
        self.bind(self, 'ctrl_input', self.ctrl, 'input')

        # Control wires fan out to every cache: enable and the global flush hit
        # the whole hierarchy, L0_FLUSH only the private caches.
        for cache in self.l0 + self.l1_banks:
            self.ctrl.o_ENABLE(cache.i_ENABLE())
            self.ctrl.o_FLUSH(cache.i_FLUSH())
            self.ctrl.o_FLUSH_LINE(cache.i_FLUSH_LINE())
            self.ctrl.o_FLUSH_LINE_ADDR(cache.i_FLUSH_LINE_ADDR())
        for cache in self.l0:
            self.ctrl.o_L0_FLUSH(cache.i_FLUSH())

        # Shared L1.5 refill exits through the composite 'refill' boundary port
        # (wired externally by o_REFILL), one per bank with l1_nb_banks > 1
        for bank, cache in enumerate(self.l1_banks):
            cache.o_REFILL(SlaveItf(self, self.__refill_port(bank),
                                    signature=IoV2SingleReq()))

    def i_CTRL(self) -> SlaveItf:
        """Return the slave interface of the memory-mapped control block."""
        return SlaveItf(self, 'ctrl_input', signature=IoV2Sync())

    def i_FETCH(self, core_id: int) -> SlaveItf:
        """Return the fetch slave interface for core ``core_id`` (its L0 input)."""
        return SlaveItf(self, f'fetch_{core_id}', signature=IoV2SingleReq())

    @staticmethod
    def __refill_port(bank: int) -> str:
        return 'refill' if bank == 0 else f'refill_{bank}'

    def o_REFILL(self, itf: SlaveItf, bank: int = 0):
        """Bind the shared L1.5 refill master to the off-cluster memory path.

        With l1_nb_banks > 1, ``bank`` selects the refill port of an L1.5
        bank.

        Single-req master: declaring IoV2SingleReq lets the framework insert
        the single-req-to-beat adapter when the refill path goes to a beat
        slave (the cluster soc_ico), so the cache never sees the beat stream.
        """
        self.itf_bind(self.__refill_port(bank), itf, signature=IoV2SingleReq())
