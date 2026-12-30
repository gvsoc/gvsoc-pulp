# SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Lorenzo Zuolo, Fondazione Chips-IT (lorenzo.zuolo@chips.it)

"""Ordering part of the MAGIA ``core_data_demux`` of a core data port."""

import gvsoc.systree
from gvsoc.signature import IoV2SingleReq
from config_tree import Config, cfg_field


class CoreDataDemuxConfig(Config):
    """Configuration of the core data demux."""

    tcdm0_base: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "First TCDM range (BypassSlv of the RTL): base"
    ))
    tcdm0_size: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "First TCDM range: size"
    ))
    tcdm1_base: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "Second TCDM range: base"
    ))
    tcdm1_size: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "Second TCDM range: size"
    ))
    serial_base: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "Range whose accesses block the later ones until answered (SerialSlv of "
        "the RTL, the event unit): base"
    ))
    serial_size: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "Serializing range: size"
    ))


class CoreDataDemux(gvsoc.systree.Component):
    """Ordering rules of the RTL core_data_demux, in front of the router that
    decodes the addresses.

    The atomics leave on the OBI output, to the x-bar where the AMO resolver
    is, once the earlier accesses are answered. The first TCDM access after
    an atomic also takes the OBI output, behind it (the resolver answers an
    AMO before its write-back). Atomics, these accesses and the accesses to
    the serializing range hold the later accesses until they are answered.
    Everything else goes to the router.

    Parameters
    ----------
    parent : Component
        Parent component.
    name : str
        Local name.
    tcdm : list of (base, size)
        The TCDM ranges (one or two).
    serial : (base, size)
        The serializing range.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, tcdm: list, serial: tuple):
        ranges = list(tcdm) + [(0, 0)] * (2 - len(tcdm))
        super().__init__(parent, name, config=CoreDataDemuxConfig(
            tcdm0_base=ranges[0][0], tcdm0_size=ranges[0][1],
            tcdm1_base=ranges[1][0], tcdm1_size=ranges[1][1],
            serial_base=serial[0], serial_size=serial[1]))
        self.add_sources(['pulp/chips/magia_common/core_data_demux/core_data_demux.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Data port of the core."""
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2SingleReq())

    def o_DEMUX(self, itf: gvsoc.systree.SlaveItf):
        """Binds the address decoder to ``itf``."""
        self.itf_bind('demux', itf, signature=IoV2SingleReq())

    def o_OBI(self, itf: gvsoc.systree.SlaveItf):
        """Binds the OBI output, towards the x-bar, to ``itf``."""
        self.itf_bind('obi', itf, signature=IoV2SingleReq())
