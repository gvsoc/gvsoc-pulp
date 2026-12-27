#
# Copyright (C) 2026 Fondazione Chips-IT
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

# Authors: Lorenzo Zuolo, Chips-IT (lorenzo.zuolo@chips.it)

import gvsoc.systree
from gvsoc.signature import IoV2SingleReq
from config_tree import Config, cfg_field


class TileCtrlConfig(Config):
    """Configuration of the MAGIA tile controller."""

    nb_cluster_cores: int = cfg_field(default=0, desc=(
        "Number of cores of the cluster"
    ))


class TileCtrl(gvsoc.systree.Component):
    """Control registers of a MAGIA v4 tile (``tile_ctrl.cpp``).

    Three of the RTL units behind the control demux, each on an input of its
    own, at the base of its window: Spatz (obi_slave_ctrl_spatz), the PULP
    cluster (obi_slave_ctrl_cluster) and the collectives
    (obi_slave_ctrl_coll). Accesses are answered inline.

    Parameters
    ----------
    parent : gvsoc.systree.Component
        Parent component.
    name : str
        Local name within ``parent``.
    nb_cluster_cores : int
        Cores of the PULP cluster, the count CLUSTER_READY waits for.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, nb_cluster_cores: int):
        super().__init__(parent, name, config=TileCtrlConfig(nb_cluster_cores=nb_cluster_cores))

        self.add_sources(['pulp/chips/magia_v4/tile_ctrl/tile_ctrl.cpp'])

    def i_SPATZ_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Registers of Spatz, offsets from the base of their window."""
        return gvsoc.systree.SlaveItf(self, 'spatz', signature=IoV2SingleReq())

    def i_CLUSTER_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Registers of the PULP cluster, offsets from the base of their window."""
        return gvsoc.systree.SlaveItf(self, 'cluster', signature=IoV2SingleReq())

    def i_COLL_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Registers of the collectives, offsets from the base of their window."""
        return gvsoc.systree.SlaveItf(self, 'coll', signature=IoV2SingleReq())

    def o_SPATZ_CLK_EN(self, itf: gvsoc.systree.SlaveItf):
        """Fetch enable of Spatz (SPATZ_CLK_EN)."""
        self.itf_bind('spatz_clock_en', itf, signature='wire<bool>')

    def o_SPATZ_START(self, itf: gvsoc.systree.SlaveItf):
        """Start of Spatz, a level (SPATZ_START)."""
        self.itf_bind('spatz_start', itf, signature='wire<bool>')

    def o_SPATZ_DONE(self, itf: gvsoc.systree.SlaveItf):
        """One-cycle pulse on a SPATZ_DONE write."""
        self.itf_bind('spatz_done', itf, signature='wire<bool>')

    def o_CLUSTER_FETCHEN(self, itf: gvsoc.systree.SlaveItf):
        """Fetch enable of the cluster cores (CLUSTER_FETCH_EN)."""
        self.itf_bind('cluster_fetchen', itf, signature='wire<bool>')

    def o_CLUSTER_ENTRY(self, itf: gvsoc.systree.SlaveItf):
        """Boot address of the cluster cores (CLUSTER_BINARY)."""
        self.itf_bind('cluster_entry', itf, signature='wire<uint64_t>')

    def o_CLUSTER_DONE(self, itf: gvsoc.systree.SlaveItf):
        """One-cycle pulse on a CLUSTER_DONE write."""
        self.itf_bind('cluster_done', itf, signature='wire<bool>')

    def o_CLUSTER_START(self, itf: gvsoc.systree.SlaveItf):
        """One-cycle pulse on a non-zero CLUSTER_START write."""
        self.itf_bind('cluster_start', itf, signature='wire<bool>')

    def o_COLL_MASK(self, itf: gvsoc.systree.SlaveItf):
        """Binds the collective mask (COLL_MASK) to the collective generator."""
        self.itf_bind('coll_mask', itf, signature='wire<uint32_t>')

    def o_COLL_OP(self, itf: gvsoc.systree.SlaveItf):
        """Binds the collective op (COLL_OP) to the collective generator."""
        self.itf_bind('coll_op', itf, signature='wire<uint32_t>')
