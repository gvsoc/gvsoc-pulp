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

import gvsoc.systree
from gvsoc.signature import IoV2Beat
from config_tree import Config, cfg_field


class CollPageRemapConfig(Config):
    """Configuration of the remap of the collective page."""

    width: int = cfg_field(default=4, desc="Width of the beats in bytes")

    page_base: int = cfg_field(default=0, fmt="hex", desc=(
        "Base of the collective page of the tile"
    ))

    page_size: int = cfg_field(default=0, fmt="hex", desc=(
        "Size of the collective page"
    ))

    l1_base: int = cfg_field(default=0, fmt="hex", desc=(
        "Where the page lands: the top of the L1 of the tile, in its window"
    ))


class CollPageRemap(gvsoc.systree.Component):
    """Remap of the collective page of a MAGIA tile, on the narrow port from
    the NoC (``coll_page_remap.cpp``, i_coll_page_modify_address of
    magia_isle.sv, an axi_modify_address).

    A write to the page of the tile lands in the top of its L1: its address
    moves by ``l1_base - page_base``. The reads and every other write go
    through unchanged, all in the cycle of the request, as the RTL, which is
    combinational.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, width: int,
            page_base: int, page_size: int, l1_base: int):
        super().__init__(parent, name, config=CollPageRemapConfig(width=width,
            page_base=page_base, page_size=page_size, l1_base=l1_base))

        self.add_sources(['pulp/chips/magia_v4/coll_page_remap/coll_page_remap.cpp'])
        self.width = width

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2Beat(self.width))

    def o_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('output', itf, signature=IoV2Beat(self.width))
