#
# Copyright (C) 2026 ETH Zurich and University of Bologna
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

"""The RTL platform of cheshire_v2: the Cheshire RTL with its simulation
testbench (target/sim/src/tb_cheshire_soc.sv), compiled by hdlsim v3 under
$CHESHIRE_RTL_HOME (tests/cheshire/rtl of the SDK, ci/hw/cheshire.py), one
simulator per testbench configuration (soc/rtl_config: 0 default, 1 AXI-RT,
2 CLIC, 3 vCLIC; with 2 or 4 cores, cheshire_v2:attr.soc/nb_cores=<n>, the
configurations 4 and 5).

The testbench loads the binary through JTAG (the debug module's system bus
access), starts the core at its entry point, then polls SCRATCH_2 until the
program writes its return code there. What the program writes on the UART is
printed by the testbench, one line at a time, after `[UART] `.
"""

import os
import re
import subprocess
import sys

import gvrun.runner

UART_LINE = re.compile(r'^\[UART\] ?(.*)$')


class CheshireV2RtlRunner(gvrun.runner.Runner):
    """Runs the binary of the target (soc/binary) on the testbench. The lines
    the program prints on the UART are printed as they are, the other lines of
    the testbench with their tags; the run fails unless the program returns 0
    (the exit code of the simulator)."""

    def __init__(self, target):
        self.target = target

    def run(self, args):
        home = os.environ.get('CHESHIRE_RTL_HOME')
        if not home:
            raise RuntimeError('cheshire_v2 (rtl): $CHESHIRE_RTL_HOME must be set (source the '
                               'sourceme.sh of the SDK)')
        model = self.target.model
        binary = model.get_parameter('soc/binary')
        if binary is None or not os.path.exists(binary):
            raise RuntimeError(f'cheshire_v2 (rtl): no binary to run: {binary} '
                               '(--param soc/binary=<elf>)')
        config = int(model.get_parameter('soc/rtl_config'))
        # The multi-core configurations of the testbench (patch 0004 of the RTL)
        nb_cores = getattr(model, 'nb_cores', 1)
        if nb_cores != 1:
            if config != 0:
                raise RuntimeError(f'cheshire_v2 (rtl): no testbench configuration with '
                                   f'{nb_cores} cores and soc/rtl_config={config}')
            config = {2: 4, 4: 5}[nb_cores]
        sim = os.path.join(home, 'work', f'cfg{config}', 'cheshire')
        dpi = os.path.join(home, 'work', 'dpi', 'libchs_dpi.so')
        for path in (sim, dpi):
            if not os.path.exists(path):
                raise RuntimeError(f'cheshire_v2 (rtl): {path} not built (make -C {home} build, or '
                                   'gvbuild -t cheshire_v2:rtl build)')

        work_dir = os.path.abspath(args.work_dir or os.getcwd())
        os.makedirs(work_dir, exist_ok=True)
        command = [sim, '--dpi', dpi, f'+BINARY={os.path.abspath(binary)}']
        with subprocess.Popen(command, cwd=work_dir, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, errors='replace') as process:
            for line in process.stdout:
                match = UART_LINE.match(line)
                sys.stdout.write(match.group(1) + '\n' if match else line)
                sys.stdout.flush()
        # (gvrun does not look at the value returned)
        if process.returncode != 0:
            sys.exit(1)
        return 0
