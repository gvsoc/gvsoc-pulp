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


class MailboxV2Config(Config):
    """Configuration of the io_v2 mailbox unit."""

    nb_mailboxes: int = cfg_field(default=1, desc=(
        "Number of mailboxes (RTL NumMbox), one 0x100-byte window each"
    ))


class MailboxV2(gvsoc.systree.Component):
    """Mailbox unit of pulp-platform/mailbox_unit (axi_lite_mailbox_unit,
    v1.1.0), on io_v2 (``mailbox_v2.cpp``).

    Mailbox ``i`` takes the 0x100 bytes at offset ``i * 0x100`` (address
    bits 15:8 select it): two 32-bit letters and, for each direction (send
    and receive), a status bit with its set, clear and enable registers. The
    interrupt of a direction is its status AND its enable, from a register:
    it follows a write one cycle later.

    Parameters
    ----------
    parent : gvsoc.systree.Component
        Parent component.
    name : str
        Local name within ``parent``.
    nb_mailboxes : int
        Number of mailboxes.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, nb_mailboxes: int=1):
        super().__init__(parent, name, config=MailboxV2Config(nb_mailboxes=nb_mailboxes))

        self.add_sources(['ips/pulp/mailbox/mailbox_v2.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Registers, offsets from the base of the unit."""
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2SingleReq())

    def o_SND_IRQ(self, id: int, itf: gvsoc.systree.SlaveItf):
        """Send interrupt of mailbox ``id`` (RTL snd_irq_o[id])."""
        self.itf_bind(f'snd_irq_{id}', itf, signature='wire<bool>')

    def o_RCV_IRQ(self, id: int, itf: gvsoc.systree.SlaveItf):
        """Receive interrupt of mailbox ``id`` (RTL rcv_irq_o[id])."""
        self.itf_bind(f'rcv_irq_{id}', itf, signature='wire<bool>')
