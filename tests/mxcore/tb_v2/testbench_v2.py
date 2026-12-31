from pathlib import Path
import math
import json
import gvsoc.systree
from gvsoc.signature import IoV2SingleReq, IoV2Sync
from gvrun.parameter import TargetParameter
from pulp.mxcore.mxcore_v2 import DEFAULT_INPUT_BLOCK_BYTES


class Testbench(gvsoc.systree.Component):
    """Run one job, or submit a JSON ``jobs_file`` through the MMIO queue.

    A list (or {"jobs": [...]}) contains memory_file, golden_file, m, k, n
    and optional input/output/preload/standalone/standalone_input per job.
    Paths are relative to the JSON file. VS/NPE/REUSE and input block size
    are shared across jobs. Each job gets separate memory and is checked on its output IRQ.
    """

    def __init__(self, parent, name, m, k, n, vs, reuse, npe, input_block_bytes=DEFAULT_INPUT_BLOCK_BYTES):
        super().__init__(parent, name)

        self.add_sources(['tests/mxcore/tb_v2/testbench_v2.cpp'])
        memory_file = TargetParameter(self, name='memory_file', value='input.hex',
                                      description='RTL $readmemh input: 32-bit hex words').get_value()
        golden_file = TargetParameter(self, name='golden_file', value='',
                                      description='PyGolden result hex; defaults to testdata/golden/result_<input suffix>.txt').get_value()
        input_name = Path(memory_file).name
        golden_name = ('result_' + input_name[len('data_memory_'):]
                       if input_name.startswith('data_memory_') else f'result_{Path(input_name).stem}.txt')
        model_dir = Path(__file__).resolve().parents[3] / 'pulp' / 'mxcore'
        golden_file = (Path(golden_file).expanduser().resolve() if golden_file
                       else model_dir / 'testdata' / 'golden' / golden_name)
        input_format = TargetParameter(self, name='input', value='fp8',
                                       description='MXCore input format').get_value()
        output_format = TargetParameter(self, name='output', value='fp8',
                                        description='MXCore output format').get_value()
        preload = TargetParameter(self, name='preload', value=1,
                                  description='Preload FP32 accumulator from the C region').get_value()
        standalone = TargetParameter(self, name='standalone', value=0,
                                     description='Quantize C without matrix multiplication').get_value()
        standalone_input = TargetParameter(self, name='standalone_input', value='fp32',
                                           description='Standalone C format: fp32 or bf16').get_value().lower()
        no_stalls = TargetParameter(self, name='no_stalls', value=1,
                                   description='Disable TCDM bank stalls, matching RTL NO_STALLS=1').get_value()
        stall_probability = float(TargetParameter(self, name='stall_probability', value=0.1,
                                  description='Independent stall probability for each 32-bit TCDM port').get_value())
        stall_seed = TargetParameter(self, name='stall_seed', value=1,
                                     description='Reproducible GVSOC bank-stall seed').get_value()
        grant_file = TargetParameter(self, name='grant_file', value='',
                                     description='Optional replay: decimal clock cycle, hex 16-bit grant mask; missing cycles grant all').get_value()

        if preload not in (0, 1):
            raise ValueError('MXCore preload must be 0 or 1')
        if standalone not in (0, 1):
            raise ValueError('MXCore standalone must be 0 or 1')
        if standalone_input not in ('fp32', 'bf16'):
            raise ValueError('MXCore standalone_input must be fp32 or bf16')
        if no_stalls not in (0, 1):
            raise ValueError('MXCore no_stalls must be 0 or 1')
        if not math.isfinite(stall_probability) or not 0 <= stall_probability <= 1:
            raise ValueError('MXCore stall_probability must be in [0,1]')
        if isinstance(stall_seed, bool) or not isinstance(stall_seed, int) or not 0 <= stall_seed <= 0x7fffffff:
            raise ValueError('MXCore stall_seed must be an integer in [0,2147483647]')

        output_file = TargetParameter(self, name='output_file',
                                      value=str(Path(__file__).resolve().parent / 'output_tb_v2/benchmark_input/output.txt'),
                                      description='MXCore output as 32-bit hex words').get_value()

        self.add_properties(self.get_format_config(input_format, output_format))
        self.add_properties(dict(input_file=memory_file, input_format=input_format,
                                 output_format=output_format, output_file=output_file,
                                 golden_file=str(golden_file), preload=preload,
                                 standalone=standalone, standalone_input=standalone_input,
                                 standalone_input_bits=16 if standalone_input == 'bf16' else 32,
                                 no_stalls=no_stalls, stall_probability=stall_probability, stall_seed=stall_seed,
                                 grant_file=str(Path(grant_file).resolve()) if grant_file else '',
                                 m=m, k=k, n=n, vector_size=vs, reuse=reuse, npe=npe,
                                 input_block_bytes=input_block_bytes))

        jobs_file = TargetParameter(self, name='jobs_file', value='',
                                    description='Optional JSON job list; DUT uses its ordinary MMIO queue').get_value()
        jobs = []
        if jobs_file:
            path = Path(jobs_file).expanduser().resolve()
            content = json.loads(path.read_text())
            entries = content.get('jobs') if isinstance(content, dict) else content
            if not isinstance(entries, list) or not 1 <= len(entries) <= 1024:
                raise ValueError('jobs_file must contain 1..1024 jobs')
            hardware = [('vs', vs), ('npe', npe), ('reuse', reuse), ('input_block_bytes', input_block_bytes)]
            for entry in entries:
                if any(entry.get(key, value) != value for key, value in hardware):
                    raise ValueError('VS/NPE/REUSE and input block size are shared by all jobs')
                def data_file(key):
                    value = Path(entry[key]).expanduser()
                    return str((value if value.is_absolute() else path.parent / value).resolve())
                kind = entry.get('standalone_input', 'fp32').lower()
                if kind not in ('fp32', 'bf16'):
                    raise ValueError('invalid standalone input format')
                for flag in ('preload', 'standalone'):
                    if entry.get(flag, 0) not in (0, 1):
                        raise ValueError('job ' + flag + ' must be 0 or 1')
                job = dict(input_file=data_file('memory_file'), golden_file=data_file('golden_file'),
                           m=entry['m'], k=entry['k'], n=entry['n'], vector_size=vs, npe=npe, reuse=reuse,
                           input_format=entry.get('input', 'fp8'), output_format=entry.get('output', 'fp32'),
                           preload=entry.get('preload', 0), standalone=entry.get('standalone', 0),
                           standalone_input_bits=16 if kind == 'bf16' else 32,
                           trigger_value=entry.get('trigger_value', 0))
                job.update(self.get_format_config(job['input_format'], job['output_format']))
                jobs.append(job)
            self.add_properties(jobs[0])
        self.add_properties(dict(jobs=jobs))

    @staticmethod
    def get_format_config(input_format: str, output_format: str) -> dict:
        inputs = {
            'fp8': (3 << 9, 8),
            'e4m3': (5 << 9, 8),
            'fp4': (8 << 9, 4),
        }

        outputs = {
            'fp32': (0, 32),
            'bf16': (1 << 24, 16),
            'fp8': (1 << 23, 8),
            'e4m3': (1 << 22, 8),
            'fp4': (1 << 21, 4),
        }

        if output_format not in outputs:
            raise ValueError(f'MXCore unsupported output format: {output_format}')

        input_control, input_bits = inputs.get(input_format, (15 << 9, 8))
        output_control, result_bits = outputs[output_format]

        return dict(input_control=input_control, input_bits=input_bits,
                    output_control=output_control, result_bits=result_bits)

    def o_DUT_INPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('mmio', itf, signature=IoV2Sync())

    def o_DUT_RESET(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('dut_reset', itf, signature='wire<bool>')

    def i_COMPUTE_COMPLETION(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'compute_completion', signature='wire<bool>')

    def i_MEMORY(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'memory', signature=IoV2SingleReq())

    def i_COMPLETION(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'completion', signature='wire<bool>')

    def gen_gtkw(self, tree, comp_traces):
        if tree.get_view() == 'overview':
            tree.add_trace(self, 'clk', vcd_signal='timing/clk', tag='overview')
            tree.add_trace(self, 'reset', vcd_signal='timing/reset', tag='overview')
