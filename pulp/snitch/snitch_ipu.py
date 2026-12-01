# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""Integer multiplier and divider of a Snitch cluster, shared by its cores
(RTL ``snitch_ipu``, in ``snitch_hive``): one request accepted per cycle,
round-robin, a pipelined multiplier and a serial divider."""

import gvsoc.systree
from config_tree import Config, cfg_field


class SnitchIpuConfig(Config):
    """Configuration of the shared integer unit."""

    nb_cores: int = cfg_field(default=1, dump=True, desc=(
        "Number of cores sharing the unit"
    ))


class SnitchIpu(gvsoc.systree.Component):

    def __init__(self, parent: gvsoc.systree.Component, name: str, config: SnitchIpuConfig):
        super().__init__(parent, name, config=config)
        self.add_sources(['pulp/snitch/snitch_ipu.cpp'])

    def i_REQ(self, core: int) -> gvsoc.systree.SlaveItf:
        """Requests of core ``core``."""
        return gvsoc.systree.SlaveItf(self, f'req_{core}', signature='wire<SnitchIpuReq *>')

    def o_RESP(self, core: int, itf: gvsoc.systree.SlaveItf):
        """Acceptance and results, to core ``core``."""
        self.itf_bind(f'resp_{core}', itf, signature='wire<SnitchIpuReq *>')
