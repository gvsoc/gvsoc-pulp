# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""The RTL platform of snitch_v2: the RTL of the Snitch cluster with its
fesvr testbench (tb_bin), compiled under $SNITCH_RTL_HOME into a simulator
(work/sim/snitch) and the DPI library of the testbench, which loads the binary
and serves its system calls.
"""

import os
import re
import subprocess
import sys

import gvrun.runner


class SnitchRtlRunner(gvrun.runner.Runner):
    """Runs the binary of the target (chip/soc/binary) on the RTL simulator.
    The testbench ends normally whatever the program returns, which it only
    prints: the run ends with the exit code it printed, and fails if it printed
    none. SNITCH_RTL_IPC, <tx>,<rx>, gives the testbench the FIFOs of the
    verify.py of the kernels.

    variant: the configuration of the cluster, the suffix of its simulator."""

    def __init__(self, target, variant=''):
        self.target = target
        self.variant = variant

    def run(self, args):
        home = os.environ.get('SNITCH_RTL_HOME')
        if not home:
            raise RuntimeError('snitch_v2 (rtl): $SNITCH_RTL_HOME must be set (source the sourceme.sh of the SDK)')
        simulator = os.path.join(home, 'work', f'sim{self.variant}', 'snitch')
        dpi = os.path.join(home, 'work', f'snitch_tb_dpi{self.variant}.so')
        for path in (simulator, dpi):
            if not os.path.exists(path):
                raise RuntimeError(f'snitch_v2 (rtl): no {path}; build it with: make -C $SNITCH_RTL_HOME svsim')
        binary = self.target.model.get_parameter('chip/soc/binary')
        if binary is None or not os.path.exists(binary):
            raise RuntimeError(f'snitch_v2 (rtl): no binary to run: {binary} (--param chip/soc/binary=<elf>)')
        work_dir = os.path.abspath(args.work_dir or os.getcwd())
        os.makedirs(work_dir, exist_ok=True)
        # What is between +permissive and +permissive-off is not for fesvr,
        # which gets ++<arg> as <arg>
        command = [simulator, '--dpi', dpi, '+permissive', '+permissive-off',
                   '++' + os.path.abspath(binary)]
        ipc = os.environ.get('SNITCH_RTL_IPC')
        if ipc:
            command.append(f'++--ipc,{ipc}')
        status = None
        with subprocess.Popen(command, cwd=work_dir, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, errors='replace') as process:
            for line in process.stdout:
                if '[SUCCESS]' in line:
                    status = 0
                elif match := re.search(r'\[FAILURE\] Finished with exit code\s+(\d+)', line):
                    status = int(match.group(1)) or 1
                sys.stdout.write(line)
                sys.stdout.flush()
        # (gvrun does not look at the value returned)
        if status is None or (process.returncode != 0 and status == 0):
            status = 1
        if status != 0:
            sys.exit(status)
        return 0
