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

    tile_base: int = cfg_field(default=0, fmt="hex", desc=(
        "Base of the mesh window of the tile"
    ))

    mesh_base: int = cfg_field(default=0, fmt="hex", desc=(
        "Base of the mesh window of tile 0"
    ))

    window_size: int = cfg_field(default=0, fmt="hex", desc=(
        "Size of the mesh window of a tile, a power of two"
    ))

    nb_tiles: int = cfg_field(default=0, desc=(
        "Number of tiles of the mesh"
    ))

    page_offset: int = cfg_field(default=0, fmt="hex", desc=(
        "Offset of the collective page in a mesh window"
    ))

    page_size: int = cfg_field(default=0, fmt="hex", desc=(
        "Size of the collective page, a power of two"
    ))

    l2_base: int = cfg_field(default=0, fmt="hex", desc=(
        "Base of the L2, which goes up to the end of the 32-bit address space"
    ))


class CollectiveGen(gvsoc.systree.Component):
    """Collective generator of a MAGIA tile (collective_gen.sv), on the narrow
    AXI port of the tile towards the NoC.

    A write to the collective page of any tile is a collective: it leaves at
    an unchanged address with the AXI user bits {collective_mask,
    collective_op} of the tile's collective registers (COLL_MASK, COLL_OP of
    tile_ctrl); with COLL_OP 0 (unicast) it is an error. The other requests
    go through unchanged, with user bits 0, if they go to the L2 or to the
    window of another tile; the rest (a read of a page, the own window, an
    unmapped address) is answered with an error (axi_err_gate). All in the
    cycle of the request, as the RTL, which is combinational.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, width: int,
            user_width: int, op_bits: int, tile_base: int, mesh_base: int,
            window_size: int, nb_tiles: int, page_offset: int, page_size: int,
            l2_base: int):
        super().__init__(parent, name, config=CollectiveGenConfig(width=width,
            user_width=user_width, op_bits=op_bits, tile_base=tile_base,
            mesh_base=mesh_base, window_size=window_size, nb_tiles=nb_tiles,
            page_offset=page_offset, page_size=page_size, l2_base=l2_base))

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
