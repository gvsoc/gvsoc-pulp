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
from cpu.iss.isa_gen.isa_smallfloats import Xf16, Xf16alt, Xf8, Xf8Snitch, XfvecSnitch, Xfaux
import gvsoc.systree
from gvsoc.systree import Component
import pulp.ara.ara_v2
import cpu.iss.isa_gen.isa_riscv_gen
from cpu.iss_v2.riscv import (Arch, ExecInOrder, Regfile, PrefetchSingleLine, Offload, Irq,
                              IrqExternal, Lsu, LsuV2)
from pulp.cpu.iss.spatz_config import SpatzConfig
from cpu.iss_v2.riscv import RiscvCommon, IssModule
from gvsoc.signature import IoV2SingleReq


isa_instances: dict[str,Isa] = {}

class SpatzEvent(IssModule):
    """Timing events of the Snitch + Spatz pair: the scalar mul / div
    offload (see cpu/iss_v2/include/cores/spatz/events.hpp)."""
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_EVENT', 'SpatzEvents')
        iss.isa.add_define('CONFIG_GVSOC_ISS_SPATZ_MULDIV_OFFLOAD', '1')
        iss.isa.add_include('<cpu/iss_v2/include/cores/spatz/events.hpp>')
        iss.add_sources(['cpu/iss_v2/src/event/event.cpp'])
        iss.isa.add_implem_include('<cpu/iss_v2/include/cores/spatz/events_implem.hpp>')
        iss.add_sources(['cpu/iss_v2/src/cores/spatz/events.cpp'])


class SnitchBarrierCsr(IssModule):
    """Snitch barrier CSR (0x7C2) in the core (see the Spatz class of
    cpu/iss_v2/include/cores/spatz/spatz.hpp)."""
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_SNITCH_BARRIER_CSR', '1')


class Spatz(RiscvCommon):

    def __init__(self,
            parent: Component,
            name: str,
            config: SpatzConfig,
            variant: str='',
            variant_modules: dict[str, IssModule]|None=None,
            variant_isa_setup=None
        ):
        """variant names a core derived from this one, with its own modules
        (added to the ones of Spatz, or replacing them) and a function called
        on its ISA when it is created."""

        # The LSU flavour (io v1 vs io_v2) adds defines to the generated ISA,
        # so cores differing only by vlsu_v2 cannot share an Isa instance —
        # key and name the ISA per flavour.
        isa_key = f"{config.isa}_iov2" if config.vlsu_v2 else config.isa
        # The M-extension offload timing is compiled into the ISS (a per-core
        # events class), so cores with and without it need distinct ISAs.
        if config.muldiv_offload:
            isa_key += '_muldiv'
        # The barrier CSR is compiled in too
        if config.barrier_csr:
            isa_key += '_barrier'
        # And so is the fetch size
        if config.fetch_size != 16:
            isa_key += f'_fetch{config.fetch_size}'
        isa_key += variant
        isa_instance: Isa | None = isa_instances.get(isa_key)

        if isa_instance is None:

            extensions = [ Xdma(), Xf16(), Xf16alt(), Xf8(), Xf8Snitch(), XfvecSnitch(), Xfaux() ]

            isa_instance = cpu.iss.isa_gen.isa_riscv_gen.RiscvIsa("spatz_" + isa_key,
                config.isa, extensions=extensions)
            isa_instances[isa_key] = isa_instance

            pulp.ara.ara_v2.extend_isa(isa_instance)
            if variant_isa_setup is not None:
                variant_isa_setup(isa_instance)

        modules: dict[str, IssModule] = {
            'arch': Arch('Spatz'),
            'exec': ExecInOrder(scoreboard=True),
            'regfile': Regfile(scoreboard=True),
            'prefetch': PrefetchSingleLine(size=config.fetch_size),
            'offload': Offload(),
            'irq': IrqExternal() if config.irq == 'external' else Irq()
        }
        if config.muldiv_offload:
            modules['event'] = SpatzEvent()
        if config.barrier_csr:
            modules['barrier'] = SnitchBarrierCsr()

        # The io_v2 VLSU variant pulls io_v2.hpp into the whole ISS translation
        # unit (see types.hpp), so the scalar data LSU has to switch to its v2
        # variant too — the v1 Lsu code uses v1-only API (arg stack,
        # IO_REQ_OK, get_resp_port, ...) that does not exist in io_v2.hpp.
        # The scalar-LSU depth and port width are facts of the instantiating
        # platform, not of this core model: the spatz_v3 cluster passes 5 and
        # 8 (its RTL pipelines four scalar FP loads in the FPU sequencer next
        # to Snitch's single integer one, and its scalar path is 64-bit end
        # to end), while the other users of this core -- the voscap CU
        # controller and IMC cores -- keep the historical 1 and 4 that their
        # calibration locks were measured against. Hardcoding 5/8 here is
        # what silently shifted the voscap DMA benches.
        modules['lsu'] = (LsuV2(nb_outstanding=config.lsu_nb_outstanding,
                                nb_outstanding_loads=config.lsu_nb_outstanding_loads or None,
                                width=config.lsu_width)
                          if config.vlsu_v2 else Lsu())

        if variant_modules is not None:
            modules.update(variant_modules)

        super().__init__(parent, name, config=config, isa=isa_instance, modules=modules)

        self.add_sources([
            'cpu/iss_v2/src/cores/spatz/spatz.cpp',
        ])

        self._vlsu_v2 = config.vlsu_v2

        pulp.ara.ara_v2.attach(self, config.vlen, nb_lanes=config.nb_lanes, use_spatz=True,
            spatz_nb_ports=config.nb_ports if config.nb_ports != 0 else None,
            lane_width=config.lane_width, vlsu_v2=config.vlsu_v2,
            nb_outstanding_reqs=config.nb_outstanding_reqs,
            nb_ipus=config.nb_ipus if config.nb_ipus != 0 else None)


    def o_BARRIER_REQ(self, itf: gvsoc.systree.SlaveItf):
        """Notification to the cluster barrier unit, on each barrier CSR read
        (config.barrier_csr)."""
        self.itf_bind('barrier_req', itf, signature='wire<bool>')

    def i_BARRIER_ACK(self) -> gvsoc.systree.SlaveItf:
        """Release from the cluster barrier unit, once all the cores arrived
        (config.barrier_csr)."""
        return gvsoc.systree.SlaveItf(self, 'barrier_ack', signature='wire<bool>')

    def o_VLSU(self, port: int, itf: gvsoc.systree.SlaveItf):
        """Binds the vector data port.

        This port is used for issuing data accesses to the memory for vector loads and stores.\n
        It instantiates a port of type vp::IoMaster.\n
        It is mandatory to bind it.\n

        Parameters
        ----------
        slave: gvsoc.systree.SlaveItf
            Slave interface
        """
        # Single-req initiator: each VLSU lane access is one request answered
        # by a single-beat response routed back by identity.
        self.itf_bind(f'vlsu_{port}', itf,
            signature=IoV2SingleReq() if getattr(self, '_vlsu_v2', False) else 'io')

    @override
    def gen_gui(self, parent_signal: Signal) -> Signal:
        active = super().gen_gui(parent_signal)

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

        vlsu = Signal(self, ara, name='vlsu', path='ara/vlsu/label', groups=['regmap'],
                      display=DisplayStringBox())
        _ = Signal(self, vlsu, name="active", path="ara/vlsu/active", display=DisplayPulse(),
                   groups=['regmap'])
        _ = Signal(self, vlsu, name="queue", path="ara/vlsu/queue", groups=['regmap'])
        _ = Signal(self, vlsu, name="pc", path="ara/vlsu/pc", groups=['regmap'])
        _ = Signal(self, vlsu, name="pending_insn", path="ara/vlsu/nb_pending_insn",
                   groups=['regmap'])
        for i in range(0, self.get_property('vu/nb_ports', int)):
            port = Signal(self, vlsu, name=f"port_{i}", path=f"ara/vlsu/port_{i}/addr",
                          groups=['regmap'])
            _ = Signal(self, port, name="size", path=f"ara/vlsu/port_{i}/size",
                       groups=['regmap'])
            _ = Signal(self, port, name="is_write", path=f"ara/vlsu/port_{i}/is_write",
                       display=DisplayPulse(), groups=['regmap'])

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
