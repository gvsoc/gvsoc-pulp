#
# Copyright (C) 2020 ETH Zurich and University of Bologna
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

#
# Authors: Germain Haugou (germain.haugou@gmail.com)
#

from typing_extensions import override
from gvsoc.gui import Signal, DisplayStringBox, DisplayPulse
from cpu.iss.isa_gen.isa_gen import Isa
from pulp.snitch.snitch_isa import Xdma
from cpu.iss.isa_gen.isa_smallfloats import Xf16, Xf16alt, Xf8, XfvecSnitch, Xfaux
import gvsoc.systree
from gvsoc.systree import Component
import pulp.ara.ara_v2
import cpu.iss.isa_gen.isa_riscv_gen
from cpu.iss_v2.riscv import (Arch, ExecInOrder, Regfile, PrefetchSingleLine, Offload, Irq,
    LsuV2)
from gvsoc.signature import IoV2SingleReq
from pulp.cpu.iss.cva6_v2_config import Cva6V2Config
from cpu.iss_v2.riscv import RiscvCommon, IssModule


class Cva6Frontend(IssModule):
    """CVA6 frontend timing (fetch bandwidth, BHT/BTB/RAS, instruction queue) on top of the
    single-line prefetcher."""
    def __init__(self, config: Cva6V2Config):
        self.config = config

    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_PREFETCH', 'Cva6Frontend')
        iss.isa.add_define('CONFIG_GVSOC_ISS_PREFETCH_SIZE', 16)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_BHT_ENTRIES', self.config.bht_entries)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_BTB_ENTRIES', self.config.btb_entries)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_RAS_DEPTH', self.config.ras_depth)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_QUEUE_DEPTH', self.config.fetch_queue_depth)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_QUEUE_CF_DEPTH', self.config.fetch_queue_cf_depth)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_QUEUE_RESTART', self.config.fetch_queue_restart)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_MISPREDICT_PENALTY', self.config.mispredict_penalty)
        iss.isa.add_include('<cpu/iss_v2/include/cores/cva6/frontend.hpp>')
        iss.add_sources([
            'cpu/iss_v2/src/prefetch/prefetch_single_line.cpp',
            'cpu/iss_v2/src/cores/cva6/frontend.cpp',
        ])


class Cva6Event(IssModule):
    """Events feeding the CVA6 frontend with the dispatched instructions."""
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_EVENT', 'Cva6Events')
        iss.isa.add_include('<cpu/iss_v2/include/cores/cva6/events.hpp>')
        iss.isa.add_implem_include('<cpu/iss_v2/include/cores/cva6/events_implem.hpp>')
        iss.add_sources(['cpu/iss_v2/src/event/event.cpp'])


isa_instances: dict[str,Isa] = {}

class Cva6V2(RiscvCommon):
    """CVA6 on the io_v2 protocol: the fetch, data and vector ports are io_v2 master ports."""

    def __init__(self,
            parent: Component,
            name: str,
            config: Cva6V2Config
        ):

        # The vector extension is optional so that the same class can model both a
        # standalone scalar CVA6 and the Ara host core.
        self.has_vector: bool = 'v' in config.isa[4:]

        isa_instance: Isa | None = isa_instances.get(config.isa)

        if isa_instances.get(config.isa) is None:

            # The instance is named differently from the iss v1 CVA6 one so that both
            # models can coexist in the same build with the same ISA string.
            isa_instance = cpu.iss.isa_gen.isa_riscv_gen.RiscvIsa("cva6_v2_io_v2_" + config.isa,
                config.isa, inc_user=True)
            isa_instances[config.isa] = isa_instance

            if self.has_vector:
                pulp.ara.ara_v2.extend_isa(isa_instance)

        modules: dict[str, IssModule] = {
            'exec': ExecInOrder(scoreboard=True),
            'regfile': Regfile(scoreboard=True),
            'prefetch': PrefetchSingleLine(),
            # 64-bit data port, so that 8-byte accesses are not split
            'lsu': LsuV2(width=8, nb_outstanding=config.lsu_outstanding,
                nb_outstanding_loads=config.lsu_outstanding_loads or None),
            'irq': Irq()
        }

        if config.branch_prediction:
            modules['prefetch'] = Cva6Frontend(config)
            modules['event'] = Cva6Event()

        if self.has_vector:
            modules['arch'] = Arch('Ara')
            modules['offload'] = Offload()

        super().__init__(parent, name, config=config, isa=isa_instance, modules=modules)

        # The core supports user mode, so that mret/sret fall back to it
        self.add_c_flags(['-DCONFIG_GVSOC_ISS_USER_MODE=1'])

        if self.has_vector:
            self.add_sources([
                'cpu/iss_v2/src/cores/ara/ara.cpp',
            ])

            pulp.ara.ara_v2.attach(self, config.vlen, nb_lanes=config.nb_lanes,
                lane_width=config.lane_width, vlsu_v2=True)


    def o_BARRIER_REQ(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('barrier_req', itf, signature='wire<bool>')

    def o_VLSU(self, itf: gvsoc.systree.SlaveItf):
        """Binds the vector data port.

        This port is used for issuing data accesses to the memory for vector loads and stores.\n
        It instantiates a port of type vp::IoMaster (io_v2).\n
        It is mandatory to bind it.\n

        Parameters
        ----------
        slave: gvsoc.systree.SlaveItf
            Slave interface
        """
        self.itf_bind(f'vlsu', itf, signature=IoV2SingleReq())

    @override
    def gen_gui(self, parent_signal: Signal) -> Signal:
        active = super().gen_gui(parent_signal)

        if not self.has_vector:
            return active

        ara = Signal(self, active, name='ara', path='ara/label', groups=['regmap'],
            display=DisplayStringBox())

        _ = Signal(self, ara, name="queue", path="ara/queue", groups=['regmap'])
        _ = Signal(self, ara, name="pc", path="ara/pc", groups=['regmap'])
        _ = Signal(self, ara, name="active", path="ara/active",
            display=DisplayPulse(), groups=['regmap'])
        _ = Signal(self, ara, name="queue_full", path="ara/queue_full",
            display=DisplayPulse(), groups=['regmap'])
        _ = Signal(self, ara, name="pending_insn", path="ara/nb_pending_insn", groups=['regmap'])
        _ = Signal(self, ara, name="waiting_insn", path="ara/nb_waiting_insn", groups=['regmap'])

        vlsu = Signal(self, ara, name='vlsu', path='ara/vlsu/label', groups=['regmap'], display=DisplayStringBox())
        _ = Signal(self, vlsu, name="active", path="ara/vlsu/active", display=DisplayPulse(), groups=['regmap'])
        _ = Signal(self, vlsu, name="queue", path="ara/vlsu/queue", groups=['regmap'])
        _ = Signal(self, vlsu, name="pc", path="ara/vlsu/pc", groups=['regmap'])
        _ = Signal(self, vlsu, name="pending_insn", path="ara/vlsu/nb_pending_insn", groups=['regmap'])
        _ = Signal(self, vlsu, name="addr", path="ara/vlsu/addr", groups=['regmap'])
        _ = Signal(self, vlsu, name="size", path="ara/vlsu/size", groups=['regmap'])
        _ = Signal(self, vlsu, name="is_write", path="ara/vlsu/is_write", display=DisplayPulse(), groups=['regmap'])

        vfpu = Signal(self, ara, name='vfpu', path='ara/vfpu/label', groups=['regmap'],
                      display=DisplayStringBox())
        _ = Signal(self, vfpu, name="active", path="ara/vfpu/active", display=DisplayPulse(),
                   groups=['regmap'])
        _ = Signal(self, vfpu, name="pc", path="ara/vfpu/pc", groups=['regmap'])

        vslide = Signal(self, ara, name='vslide', path='ara/vslide/label', groups=['regmap'],
                        display=DisplayStringBox())
        _ = Signal(self, vslide, name="active", path="ara/vslide/active",
                   display=DisplayPulse(), groups=['regmap'])
        _ = Signal(self, vslide, name="pc", path="ara/vslide/pc", groups=['regmap'])

        return active
