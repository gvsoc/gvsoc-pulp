# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)


from __future__ import annotations

from typing import Callable, Iterable
from typing_extensions import override
from gvsoc.systree import Component
from cpu.iss_v2.riscv import (RiscvCommon, IrqExternal, IssModule, ExecInOrder, Regfile, Arch, LsuV2, Hwloop)
from cpu.iss.isa_gen.isa_gen import Isa, IsaSubset
from cpu.iss.isa_gen.isa_riscv_gen import RiscvIsa
from cpu.iss.isa_gen.isa_pulpv2 import PulpV2
from cpu.iss.isa_gen.isa_pulpnn import PulpNn
from cpu.iss.isa_gen.isa_smallfloats import Xf16, Xf16alt, Xfvec
from config_tree import cfg_field
from cpu.iss_v2.riscv_config import RiscvConfig

isa_instances: dict[tuple[str, str], Isa] = {}


class Ri5kyExec(ExecInOrder):
    def __init__(self):
        super().__init__(scoreboard=True, class_name='Ri5kyExec',
                         inorder_commit=True)

    @override
    def gen(self, iss: RiscvCommon):
        super().gen(iss)
        iss.isa.add_include('<cpu/iss_v2/include/cores/ri5ky/exec.hpp>')
        iss.isa.add_implem_include('<cpu/iss_v2/include/cores/ri5ky/exec_implem.hpp>')

class Ri5kyLsu(LsuV2):
    """io_v2 LSU extended with the p.elw event load (park puts the core to
    sleep; an interrupt replays the instruction after the handler)."""
    def __init__(self, nb_outstanding: int=1, class_name: str='Ri5kyLsu'):
        super().__init__(nb_outstanding=nb_outstanding, class_name=class_name)

    @override
    def gen(self, iss: RiscvCommon):
        super().gen(iss)
        iss.isa.add_define('CONFIG_GVSOC_ISS_ELW', '1')
        iss.isa.add_include('<cpu/iss_v2/include/cores/ri5ky/lsu.hpp>')
        iss.add_sources(['cpu/iss_v2/src/cores/ri5ky/lsu.cpp'])

class Ri5kyNnLsu(Ri5kyLsu):
    """ri5ky LSU with the PULP-NN loads into registers of the core outside
    the register file (special-purpose registers, pv.qnt thresholds)."""
    def __init__(self, nb_outstanding: int=1):
        super().__init__(nb_outstanding=nb_outstanding, class_name='Ri5kyNnLsu')

    @override
    def gen(self, iss: RiscvCommon):
        super().gen(iss)
        iss.isa.add_include('<cpu/iss_v2/include/cores/ri5kynn/lsu.hpp>')

class Ri5kyEvent(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_EVENT', 'Ri5kyEvents')
        iss.isa.add_include('<cpu/iss_v2/include/cores/ri5ky/events.hpp>')
        iss.add_sources(['cpu/iss_v2/src/event/event.cpp'])
        iss.isa.add_implem_include('<cpu/iss_v2/include/cores/ri5ky/events_implem.hpp>')
        iss.add_sources(['cpu/iss_v2/src/cores/ri5ky/events.cpp'])

class Ri5kyConfig(RiscvConfig):
    zfinx: bool = cfg_field(default=False, dump=True, desc=(
        "True if the FP instructions use the integer register file (PULP_ZFINX of the core: "
        "a single register file, as on pulp-open)"
    ))
    nb_fpu: int = cfg_field(default=0, dump=True, desc=(
        "FPUs the cores of the parent component share, core hart_id on FPU hart_id % nb_fpu "
        "(the cluster APU interconnect of pulp-platform/pulp, NB_FPNEW): two cores issuing an "
        "FP instruction on the same FPU in the same cycle are serialised. 0: a private FPU"
    ))
    fpu_id: int = cfg_field(default=-1, dump=True, desc=(
        "FPU of the core among the nb_fpu FPUs it shares (the order of the cluster APU "
        "interconnect). -1: hart_id % nb_fpu"
    ))
    divsqrt_bandwidth: int = cfg_field(default=0, dump=True, desc=(
        "Cycles between two operations of the divide / square-root unit the cores of the "
        "parent component share (an iterative unit, outside the FPUs). 0: no such unit, a "
        "divide or square root costs what another FP instruction costs"
    ))
    divsqrt_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a divide or square root holds the core after its issue cycle, the time the "
        "result takes to come back from the divide / square-root unit, when the unit is "
        "free (divsqrt_bandwidth > 0)"
    ))
    divsqrt_small_bandwidth: int = cfg_field(default=0, dump=True, desc=(
        "divsqrt_bandwidth for the divides and square roots of the formats smaller than "
        "FP32 (FP16, bfloat16, FP8)"
    ))
    divsqrt_small_stall: int = cfg_field(default=0, dump=True, desc=(
        "divsqrt_stall for the divides and square roots of the formats smaller than FP32"
    ))
    divsqrt_exact_bandwidth: int = cfg_field(default=0, dump=True, desc=(
        "divsqrt_bandwidth for an FP32 divide or square root whose result is exact, which "
        "an iterative unit ending on a zero remainder finishes early (the CVFPU THMULTI "
        "unit). 0: no early end, an exact result costs what another one costs"
    ))
    divsqrt_exact_stall: int = cfg_field(default=0, dump=True, desc=(
        "divsqrt_stall for an FP32 divide or square root whose result is exact "
        "(divsqrt_exact_bandwidth > 0)"
    ))
    shared_int64: bool = cfg_field(default=False, dump=True, desc=(
        "True if the Int64 instructions (register pairs) go to a 64-bit ALU shared by the "
        "cores of the FPU of the core (nb_fpu, fpu_id), one instruction per cycle; False: "
        "the core's own"
    ))
    shared_div_chunk_bits: int = cfg_field(default=0, dump=True, desc=(
        "Divides and remainders on a divider shared by the cores of the FPU of the core "
        "(nb_fpu, fpu_id): bits of the dividend it processes per cycle (one cycle for each "
        "chunk which is not only a sign or zero extension). 0: the core's own serial divider"
    ))
    shared_div_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a divide holds the core on top of the cycles of the shared divider"
    ))
    shared_rem_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a remainder holds the core on top of the cycles of the shared divider"
    ))
    apu_nonblocking: bool = cfg_field(default=False, dump=True, desc=(
        "True if an instruction of a unit shared by the cores (FPU, divide / square root, "
        "divider) which holds the core until its result is there (divsqrt_stall, "
        "shared_div_stall, ...) only holds its destination registers: the instructions "
        "which do not use them go on, and the next instruction of a shared unit waits until "
        "it is done (CV32E40P: its APU has one multi-cycle operation at a time). False: the "
        "core waits (RI5CY)"
    ))
    fp32_latency: int = cfg_field(default=0, dump=True, desc=(
        "Pipeline registers of the FP32 FMA (C_LAT_FP32 of the core): an instruction using "
        "the result of an FP32 add / mul / FMA waits that many cycles more, independent ones "
        "still issue one per cycle. 0: the combinational FMA of pulp-platform/pulp"
    ))

class Ri5kyCsr(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_CSR', 'Ri5kyCsr')
        iss.isa.add_include('<cpu/iss_v2/include/cores/ri5ky/csr.hpp>')
        iss.isa.add_implem_include('<cpu/iss_v2/include/cores/ri5ky/csr_implem.hpp>')
        iss.isa.add_define('CONFIG_GVSOC_ISS_CSR_EXTERNAL_PCCR', 1)
        iss.isa.add_define('CONFIG_GVSOC_ISS_CSR_EXTERNAL_PCCR_FIRST', 12)
        iss.isa.add_define('CONFIG_GVSOC_ISS_CSR_EXTERNAL_PCCR_LAST', 16)
        iss.add_sources([
            'cpu/iss_v2/src/cores/ri5ky/csr.cpp',
            'cpu/iss_v2/src/csr.cpp'
        ])

class Ri5ky(RiscvCommon):

    # Tag used in ISA-cache and generated ISA-class names. Subclasses that
    # layer extra ISA extensions on top must override this so they get their
    # own ISA instance (and don't collide with the base ri5ky cache entry).
    isa_name: str = 'ri5ky'

    def __init__(self, parent: Component, name: str, config: Ri5kyConfig,
                 extra_extensions: Iterable[Callable[[], IsaSubset]] = (),
                 exec_module: IssModule | None = None,
                 arch_module: IssModule | None = None,
                 lsu_module: IssModule | None = None,
                 regfile_module: IssModule | None = None):

        cache_key = (type(self).isa_name, config.isa)
        isa_instance: Isa | None = isa_instances.get(cache_key)

        if isa_instance is None:

            # Ordering matters: `pulp_v2.hpp` uses iss_v2 macros (REG_GET,
            # REG_OUT, iss_insn_next, ...) without including them itself, so
            # an iss_v2-aware header must be emitted before it.
            # `rvXf16.hpp` pulls in `cpu/iss_v2/include/isa_lib/macros.h`,
            # so the smallfloats extensions are listed before PulpV2 to
            # satisfy that dependency.
            # The extra extensions are given by the functions creating them (or
            # their classes), only called here, when the ISA is not cached yet
            extensions: list[IsaSubset] = [
                Xf16(), Xf16alt(), Xfvec(),
                *(make() for make in extra_extensions),
                PulpV2(),
            ]

            isa_instance = RiscvIsa(f"{type(self).isa_name}_{config.isa}",
                config.isa, extensions=extensions)

            # RI5CY behaviours of the ISA and core code shared with other
            # cores: vfmre is rd = rs1*rs2 - rd and a vector compare puts each
            # lane result at the bottom of its lane, as fpnew does; an mstatus
            # write only keeps MIE and MPIE, MPP stays M (PULP_SECURE=0).
            isa_instance.add_define('CONFIG_GVSOC_ISS_RI5KY', 1)

            isa_instances[cache_key] = isa_instance

        modules: dict[str, IssModule] = {
            'arch': Arch('Ri5ky', source='cpu/iss_v2/src/cores/ri5ky/ri5ky.cpp')
                if arch_module is None else arch_module,
            'irq': IrqExternal(),
            'event': Ri5kyEvent(),
            'csr': Ri5kyCsr(),
            'exec': Ri5kyExec() if exec_module is None else exec_module,
            # LSU is single-issue at the request level. Ri5kyExec's
            # inorder_commit=True path absorbs the back-to-back-load case
            # (same-cycle re-dispatch in insn_terminate) so a stalled
            # second load doesn't see a spurious stall cycle.
            'lsu': Ri5kyLsu(nb_outstanding=1) if lsu_module is None else lsu_module,
            'regfile': Regfile(scoreboard=True) if regfile_module is None else regfile_module,
            'hwloop': Hwloop(),
        }
        super().__init__(parent, name, config=config, isa=isa_instance, modules=modules,
                         zfinx=config.zfinx,
                         stack_checker=True)


def _pulp_nn() -> IsaSubset:
    """The PULP-NN extension, with the header of its handlers."""
    pulpnn = PulpNn()
    pulpnn.includes = ['<cpu/iss_v2/include/isa/pulp_nn.hpp>']
    return pulpnn


class Ri5kyNn(Ri5ky):
    """Ri5ky with the PULP-NN extension (XpulpNN: SIMD on nibbles and crumbs,
    mac-load, quantization), whose special-purpose registers are held by its
    arch (cpu/iss_v2/include/cores/ri5kynn)."""

    isa_name = 'ri5ky_nn'

    def __init__(self, parent: Component, name: str, config: Ri5kyConfig,
                 extra_extensions: Iterable[Callable[[], IsaSubset]] = ()):
        super().__init__(parent, name, config=config,
                         extra_extensions=[_pulp_nn, *extra_extensions],
                         arch_module=Arch('Ri5kyNn',
                             source='cpu/iss_v2/src/cores/ri5kynn/ri5kynn.cpp'),
                         lsu_module=Ri5kyNnLsu(nb_outstanding=1))
        self.add_sources(['cpu/iss_v2/src/cores/ri5ky/ri5ky.cpp'])
