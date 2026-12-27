# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
# SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com), spatz_tcdm_interco
#          Lorenzo Zuolo, Fondazione Chips-IT (lorenzo.zuolo@chips.it), MAGIA version

"""HCI interconnect of the MAGIA tile (``magia_hci_interconnect``).

Generator for ``hci_interconnect.cpp``. The narrow ports arbitrate
round-robin per bank, as in :mod:`tcdm_interco`. The wide ports go through
the arbiter tree of the RTL, then one more arbiter puts the wide side
against the narrow one. Every arbiter takes its policy from an ARB_CTRL
register of :class:`HciCtrl`.
"""

from __future__ import annotations

from config_tree import Config, cfg_field
from gvsoc.systree import Component, SlaveItf
from gvsoc.signature import IoV2Sync, IoV2SingleReq


class MagiaHciInterconnectConfig(Config):
    """Configuration of the MAGIA HCI interconnect."""

    nb_masters: int = cfg_field(default=0, dump=True, desc=(
        "Number of narrow ports (RTL NumCore)"
    ))
    nb_slaves: int = cfg_field(default=0, dump=True, desc=(
        "Number of banks (RTL NumMem)"
    ))
    interleaving_width: int = cfg_field(default=0, dump=True, desc=(
        "Number of low-order address bits kept local to a bank (granule size = 1 << interleaving_width)"
    ))
    redmule: bool = cfg_field(default=True, dump=True, desc=(
        "RedMulE leaf of the wide tree (RTL NumHwpe 1). Without it the tree has "
        "the 4 DMA leaves only"
    ))
    hwpe_banks: int = cfg_field(default=0, dump=True, desc=(
        "Width of the RedMulE port in banks. Every RedMulE access takes this many "
        "banks from the bank of its address, as the HCI router does with the full "
        "port width (one more bank with RedMulE MisalignedAccess). 0: the banks "
        "the access spans"
    ))
    qos_num: int = cfg_field(default=1, dump=True, desc=(
        "Default numerator of every arbiter, used while its ARB_CTRL "
        "denominator is 0 (magia_tile_pkg HCI_QOS_NUM)"
    ))
    qos_den: int = cfg_field(default=2, dump=True, desc=(
        "Default denominator of every arbiter (magia_tile_pkg HCI_QOS_DEN)"
    ))


class MagiaHciInterconnect(Component):
    """HCI interconnect of the MAGIA tile, on io_v2.

    Wide ports and the leaves of the RTL tree (``magia_hci_arbiter_tree``):

    - ``WIDE_IDMA_READ``: the iDMA reads the L1 (leaf DMA0, OUT_CH_READ);
    - ``WIDE_IDMA_WRITE``: the iDMA writes the L1 (leaf DMA1, OUT_CH_WRITE);
    - ``WIDE_NOC``: the wide NoC input, reads on leaf DMA2 (IN_CH_READ),
      writes on leaf DMA3 (IN_CH_WRITE);
    - ``WIDE_REDMULE``: RedMulE (leaf HWPE), with ``redmule``.

    Arbiters, numbered as the ARB_CTRL registers: 0 puts the wide side
    (high) against the narrow one (low); 1 is DMA0 against DMA1, 2 is DMA2
    against DMA3, 3 is the winner of 1 against the winner of 2, 4 is the
    winner of 3 against RedMulE.

    The banks must be :class:`IoV2Sync` slaves, such as
    ``memory.memory_v3.Memory``.

    Parameters
    ----------
    parent : Component
        Parent component.
    name : str
        Local name of the interconnect.
    config : MagiaHciInterconnectConfig
        Interconnect parameters.
    """

    WIDE_IDMA_READ  = 0
    WIDE_IDMA_WRITE = 1
    WIDE_NOC        = 2
    WIDE_REDMULE    = 3

    def __init__(self, parent: Component, name: str, config: MagiaHciInterconnectConfig):
        super().__init__(parent, name, config=config)
        self.add_sources(['pulp/chips/magia_common/hci_interconnect/hci_interconnect.cpp'])
        self.nb_slaves = config.nb_slaves

    @staticmethod
    def nb_arbiters(redmule: bool) -> int:
        """Number of arbiters (RTL NumArb): the root and the tree nodes."""
        return 5 if redmule else 4

    def gen_gui(self, parent_signal):
        """Surface the per-bank accesses served by the interconnect in the GUI."""
        import gvsoc.gui
        top = gvsoc.gui.Signal(self, parent_signal, name=self.name,
            path="active", groups=['regmap', 'active'],
            display=gvsoc.gui.DisplayLogicBox('ACTIVE'))
        for i in range(self.nb_slaves):
            gvsoc.gui.Signal(self, top, f"output_{i}", path=f"output_{i}/addr",
                groups=['regmap', 'active'])

    def i_WIDE_INPUT(self, id: int) -> SlaveItf:
        """Slave port ``wide_input_<id>``, one of the ``WIDE_*`` ports.

        Atomics are not supported on this path.
        """
        return SlaveItf(self, f'wide_input_{id}', signature=IoV2SingleReq())

    def i_INPUT(self, id: int) -> SlaveItf:
        """Slave port ``input_<id>`` of narrow master ``id``.

        The master must implement the DENY/retry handshake and re-issue
        inside its retry callback.
        """
        return SlaveItf(self, f'input_{id}', signature=IoV2SingleReq())

    def i_ARB_CTRL(self, arbiter: int) -> SlaveItf:
        """ARB_CTRL value of arbiter ``arbiter``."""
        return SlaveItf(self, f'arb_ctrl_{arbiter}', signature='wire<uint32_t>')

    def o_OUTPUT(self, id: int, itf: SlaveItf):
        """Binds bank ``output_<id>`` to ``itf``, an :class:`IoV2Sync` slave."""
        self.itf_bind(f'output_{id}', itf, signature=IoV2Sync())
