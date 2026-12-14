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
    LsuV2, Mmu)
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
        iss.isa.add_define('CONFIG_GVSOC_CVA6_QUEUE_CF_RESTART', self.config.fetch_queue_cf_restart)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_FETCH_LINE_SIZE', self.config.fetch_line_size)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_MISPREDICT_PENALTY', self.config.mispredict_penalty)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_REDIRECT_PENALTY', self.config.redirect_penalty)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_WRONG_PATH_KILL', self.config.wrong_path_kill)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_WRONG_PATH_RESTART',
            self.config.wrong_path_restart)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_ICACHE_OUTSTANDING_KILL',
            int(self.config.icache_outstanding_kill))
        iss.isa.add_include('<cpu/iss_v2/include/cores/cva6/frontend.hpp>')
        iss.add_sources([
            'cpu/iss_v2/src/prefetch/prefetch_single_line.cpp',
            'cpu/iss_v2/src/cores/cva6/frontend.cpp',
        ])


class Cva6Event(IssModule):
    """Events feeding the CVA6 frontend with the dispatched instructions, and modelling the
    latencies of the functional units."""
    def __init__(self, config: Cva6V2Config):
        self.config = config

    @override
    def gen(self, iss: RiscvCommon):
        config = self.config
        iss.isa.add_define('CONFIG_GVSOC_ISS_EVENT', 'Cva6Events')
        iss.isa.add_include('<cpu/iss_v2/include/cores/cva6/events.hpp>')
        iss.isa.add_implem_include('<cpu/iss_v2/include/cores/cva6/events_implem.hpp>')
        iss.isa.add_define('CONFIG_GVSOC_CVA6_MUL_STALL', config.mul_stall)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_CSR_STALL', config.csr_stall)
        if config.irq_delay > 0:
            iss.isa.add_define('CONFIG_GVSOC_ISS_IRQ_DELAY', config.irq_delay)
        # An interrupt is taken on an instruction which reached the core, as at commit
        iss.isa.add_define('CONFIG_GVSOC_ISS_IRQ_AFTER_FETCH', 1)
        # mtvec and stvec in vectored mode enter an interrupt at base + 4 * cause, the base
        # aligned on 256 bytes in this mode (csr_regfile.sv)
        iss.isa.add_define('CONFIG_GVSOC_ISS_IRQ_VECTORED', 256)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_CSR_LATENCY', config.csr_latency)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_CSR_FLUSH_STALL', config.csr_flush_stall)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_FDIVSQRT_D_CYCLES', config.fdivsqrt_d_cycles)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_FDIVSQRT_S_CYCLES', config.fdivsqrt_s_cycles)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_FDIVSQRT_EXACT_CYCLES',
            config.fdivsqrt_exact_cycles)
        iss.isa.add_define('CONFIG_GVSOC_CVA6_FDIVSQRT_RESULT_LATENCY',
            config.fdivsqrt_result_latency)
        iss.add_sources(['cpu/iss_v2/src/event/event.cpp', 'cpu/iss_v2/src/cores/cva6/events.cpp'])


# Latency codes of the instructions, read by Cva6Events (kept in sync with events.hpp). They
# also give the functional unit, for its structural hazards: CVA6_LAT_FP + n, an FPU op whose
# result a dependent instruction can use n cycles more later; CVA6_LAT_FDIVSQRT, the FPU's
# divide / square root; CVA6_LAT_LSU, a load, store or atomic; the others (untagged
# included), the fixed-latency unit (ALU, branch, CSR, multiplier, divider).
CVA6_LAT_FP = 32
CVA6_LAT_MUL = 64
CVA6_LAT_DIV = 65
CVA6_LAT_FDIVSQRT = 66
CVA6_LAT_CSR = 67
CVA6_LAT_LSU = 68

CVA6_MUL = ['mul', 'mulh', 'mulhsu', 'mulhu', 'mulw']
CVA6_DIV = ['div', 'divu', 'rem', 'remu', 'divw', 'divuw', 'remw', 'remuw']
CVA6_LSU = ['lb', 'lh', 'lw', 'ld', 'lbu', 'lhu', 'lwu', 'sb', 'sh', 'sw', 'sd', 'flw', 'fld',
    'fsw', 'fsd', 'c.lw', 'c.ld', 'c.sw', 'c.sd', 'c.lwsp', 'c.ldsp', 'c.swsp', 'c.sdsp',
    'c.flw', 'c.fld', 'c.fsw', 'c.fsd', 'c.flwsp', 'c.fldsp', 'c.fswsp', 'c.fsdsp']
# wfi is done by csr_regfile at commit too: it holds the issue like a CSR read
CVA6_CSR = ['csrrw', 'csrrs', 'csrrc', 'csrrwi', 'csrrsi', 'csrrci', 'wfi']

def cva6_tag_latencies(isa: Isa, config: Cva6V2Config):
    """Tags the instructions of the ISA with their latency code (fpnew groups of pulp-v3)."""
    for insn in isa.get_insns():
        label = insn.label
        base = label.split('.')[0]
        if label in CVA6_LSU or base in ('lr', 'sc') or base.startswith('amo'):
            insn.set_latency(CVA6_LAT_LSU)
        elif label in CVA6_MUL:
            insn.set_latency(CVA6_LAT_MUL)
        elif label in CVA6_DIV:
            insn.set_latency(CVA6_LAT_DIV)
        elif label in CVA6_CSR:
            insn.set_latency(CVA6_LAT_CSR)
        elif base in ('fdiv', 'fsqrt'):
            insn.set_latency(CVA6_LAT_FDIVSQRT)
        elif base in ('fadd', 'fsub', 'fmul', 'fmadd', 'fmsub', 'fnmadd', 'fnmsub'):
            insn.set_latency(CVA6_LAT_FP + (config.fp_comp_d_latency if label.endswith('.d')
                else config.fp_comp_s_latency))
        elif base in ('fsgnj', 'fsgnjn', 'fsgnjx', 'fmin', 'fmax', 'feq', 'flt', 'fle',
                'fclass', 'fmv'):
            insn.set_latency(CVA6_LAT_FP + config.fp_noncomp_latency)
        elif base == 'fcvt':
            insn.set_latency(CVA6_LAT_FP + config.fp_conv_latency)


isa_instances: dict[tuple, Isa] = {}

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

        # The functional-unit latencies are tags of the instructions: an ISA instance per
        # set of them
        fu_latencies = config.branch_prediction and config.fu_latencies
        latencies = (config.fp_comp_d_latency, config.fp_comp_s_latency,
            config.fp_noncomp_latency, config.fp_conv_latency) if fu_latencies else None
        isa_key = (config.isa, latencies)
        isa_instance: Isa | None = isa_instances.get(isa_key)

        if isa_instance is None:

            # The instance is named differently from the iss v1 CVA6 one so that both
            # models can coexist in the same build with the same ISA string.
            isa_name = "cva6_v2_io_v2_" + config.isa
            if latencies is not None:
                isa_name += '_fu' + ''.join(str(latency) for latency in latencies)
            isa_instance = cpu.iss.isa_gen.isa_riscv_gen.RiscvIsa(isa_name,
                config.isa, inc_user=True)
            isa_instances[isa_key] = isa_instance

            if self.has_vector:
                pulp.ara.ara_v2.extend_isa(isa_instance)

            if fu_latencies:
                cva6_tag_latencies(isa_instance, config)

        modules: dict[str, IssModule] = {
            # The scoreboard window, with the frontend model (not calibrated with Ara)
            'exec': ExecInOrder(scoreboard=True,
                issue_window=config.issue_window if config.branch_prediction else 0,
                issue_window_release=config.issue_window_release),
            'regfile': Regfile(scoreboard=True),
            'prefetch': PrefetchSingleLine(),
            # 64-bit data port, so that 8-byte accesses are not split
            'lsu': LsuV2(width=8, nb_outstanding=config.lsu_outstanding,
                nb_outstanding_loads=config.lsu_outstanding_loads or None),
            'irq': Irq()
        }

        if config.mmu and config.tlb_entries > 0:
            modules['mmu'] = Mmu(tlb_entries=config.tlb_entries,
                walk_cycles=config.tlb_walk_cycles,
                walk_level_cycles=config.tlb_walk_level_cycles,
                sfence_cycles=config.sfence_cycles)

        if config.branch_prediction:
            modules['prefetch'] = Cva6Frontend(config)
            modules['event'] = Cva6Event(config)

        if self.has_vector:
            modules['arch'] = Arch('Ara')
            modules['offload'] = Offload()

        # pulp-v3 has no hardware support for misaligned accesses: they trap
        super().__init__(parent, name, config=config, isa=isa_instance, modules=modules,
            handle_misaligned=not config.misaligned_trap)

        # The core supports user mode, so that mret/sret fall back to it
        self.add_c_flags(['-DCONFIG_GVSOC_ISS_USER_MODE=1'])

        if config.misaligned_trap:
            self.add_c_flags([
                f'-DCONFIG_GVSOC_ISS_MISALIGNED_LOAD_TRAP_CYCLES={config.misaligned_load_trap_cycles}',
                f'-DCONFIG_GVSOC_ISS_MISALIGNED_STORE_TRAP_CYCLES={config.misaligned_store_trap_cycles}',
            ])

        if self.has_vector:
            self.add_sources([
                'cpu/iss_v2/src/cores/ara/ara.cpp',
            ])

            pulp.ara.ara_v2.attach(self, config.vlen, nb_lanes=config.nb_lanes,
                lane_width=config.lane_width, vlsu_v2=True)


    def o_FETCH_PROBE(self, itf: gvsoc.systree.SlaveItf):
        """Binds the fetch probe port to the probe port of the I$ (cache_v4 i_PROBE).

        The frontend reads through it, without side effect, what it fetches on a mispredicted
        path, to model the RAS updates and the I$ misses of that path. Optional: unbound, the
        wrong path is not modelled.
        """
        self.itf_bind('fetch_probe', itf, signature=IoV2SingleReq())

    def o_FETCH_FILL(self, itf: gvsoc.systree.SlaveItf):
        """Binds the fetch fill port to the fill port of the I$ (cache_v4 i_FILL).

        The frontend fills through it a line which missed on a mispredicted path and whose
        refill returned before the redirect. Optional, with o_FETCH_PROBE.
        """
        self.itf_bind('fetch_fill', itf, signature=IoV2SingleReq())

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
