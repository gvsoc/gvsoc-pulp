# SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

import gvsoc.systree
from gvsoc.signature import IoV2Beat
from config_tree import Config, cfg_field


class CollectiveGenConfig(Config):
    """Configuration of the collective generator."""

    width: int = cfg_field(default=4, desc="Width of the beats in bytes")

    user_width: int = cfg_field(default=5, desc=(
        "Bytes of AXI user bits of the output, {collective_mask, collective_op}"
    ))

    op_bits: int = cfg_field(default=4, desc=(
        "Bits of the collective op, under the mask in the user bits"
    ))

    window: int = cfg_field(default=0xB, fmt="hex", desc=(
        "Address bits 31:28 of the writes which are collectives"
    ))


class CollectiveGen(gvsoc.systree.Component):
    """Collective generator of a MAGIA tile (collective_gen.sv), on the narrow
    AXI port of the tile towards the NoC.

    A write to the collective window (address bits 31:28 = 0xB) is a
    collective: it leaves with the window cleared from its address and with
    the AXI user bits {collective_mask, collective_op} of the tile's
    collective registers (COLL_MASK, COLL_OP of tile_ctrl). Every other
    request goes through unchanged, with user bits 0, all in the same cycle,
    as the RTL, which is combinational.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, width: int,
            user_width: int, op_bits: int=4):
        super().__init__(parent, name, config=CollectiveGenConfig(width=width,
            user_width=user_width, op_bits=op_bits))

        self.add_sources(['pulp/chips/magia_v4/collective_gen/collective_gen.cpp'])
        self.width = width
        self.user_width = user_width

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2Beat(self.width))

    def i_COLL_MASK(self) -> gvsoc.systree.SlaveItf:
        """The collective mask (tile_ctrl COLL_MASK)."""
        return gvsoc.systree.SlaveItf(self, 'coll_mask', signature='wire<uint32_t>')

    def i_COLL_OP(self) -> gvsoc.systree.SlaveItf:
        """The collective op (tile_ctrl COLL_OP)."""
        return gvsoc.systree.SlaveItf(self, 'coll_op', signature='wire<uint32_t>')

    def o_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('output', itf, signature=IoV2Beat(self.width, user_width=self.user_width))
