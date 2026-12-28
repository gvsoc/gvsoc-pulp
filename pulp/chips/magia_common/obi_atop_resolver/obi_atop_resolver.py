# SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Lorenzo Zuolo, Fondazione Chips-IT (lorenzo.zuolo@chips.it)

"""Atomics resolver of an OBI port (pulp-platform/obi ``obi_atop_resolver``)."""

import gvsoc.systree
from gvsoc.signature import IoV2SingleReq
from config_tree import Config, cfg_field


class ObiAtopResolverConfig(Config):
    """Configuration of the atomics resolver."""

    register_amo: bool = cfg_field(default=True, dump=True, desc=(
        "RTL RegisterAmo: the result of an AMO is registered and written back "
        "one cycle after the read data"
    ))


class ObiAtopResolver(gvsoc.systree.Component):
    """RTL obi_atop_resolver in front of a memory port without atomics.

    An AMO becomes a read, whose data goes back to the master, then a write
    of the result; no other request is taken meanwhile. LR and SC go through
    as a read and a write (or a read for a failed SC), with one reservation
    for the whole port (LrScEnable). Reads and writes go through as they are.

    Parameters
    ----------
    parent : Component
        Parent component.
    name : str
        Local name.
    register_amo : bool
        RTL RegisterAmo.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, register_amo: bool=True):
        super().__init__(parent, name, config=ObiAtopResolverConfig(register_amo=register_amo))
        self.add_sources(['pulp/chips/magia_common/obi_atop_resolver/obi_atop_resolver.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Port of the masters (RTL sbr_port)."""
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2SingleReq())

    def o_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        """Binds the memory side (RTL mgr_port) to ``itf``."""
        self.itf_bind('output', itf, signature=IoV2SingleReq())
