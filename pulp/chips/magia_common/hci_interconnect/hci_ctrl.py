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
from gvsoc.signature import IoV2SingleReq
from config_tree import Config, cfg_field


class HciCtrlConfig(Config):
    """Configuration of the control registers of the HCI arbiters."""

    nb_arbiters: int = cfg_field(default=1, desc=(
        "Number of arbiters (RTL NumArb): the wide-vs-narrow one, then the "
        "nodes of the wide tree"
    ))


class HciCtrl(gvsoc.systree.Component):
    """Control registers of the HCI arbiters of a MAGIA tile
    (obi_slave_ctrl_hci, ``hci_ctrl.cpp``): one ARB_CTRL register per
    arbiter, at offset 4 * arbiter. Each register drives its arbiter in
    :class:`MagiaHciInterconnect` through the wire ``arb_ctrl_<a>``.

    Parameters
    ----------
    parent : gvsoc.systree.Component
        Parent component.
    name : str
        Local name within ``parent``.
    nb_arbiters : int
        Number of arbiters.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, nb_arbiters: int):
        super().__init__(parent, name, config=HciCtrlConfig(nb_arbiters=nb_arbiters))

        self.add_sources(['pulp/chips/magia_common/hci_interconnect/hci_ctrl.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Registers, offsets from the base of their window."""
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2SingleReq())

    def o_ARB_CTRL(self, arbiter: int, itf: gvsoc.systree.SlaveItf):
        """ARB_CTRL of arbiter ``arbiter``, sent on every write."""
        self.itf_bind(f'arb_ctrl_{arbiter}', itf, signature='wire<uint32_t>')
