# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""The RTL platform of spatz_v3: the RTL of the Spatz cluster with its fesvr
testbench (tb_bin), compiled under $SPATZ_RTL_HOME into a simulator
(work/sim/spatz) and the DPI library of the testbench, which loads the binary
and serves its system calls.
"""

import os
import subprocess
import sys

import gvrun.runner


class SpatzRtlRunner(gvrun.runner.Runner):
    """Runs the binary of the target (chip/soc/binary) on the RTL simulator.
    The testbench ends normally whatever the program returns, which it only
    prints: the run fails unless it printed [SUCCESS].
    variant: the configuration of the cluster, the suffix of its simulator."""

    def __init__(self, target, variant=''):
        self.target = target
        self.variant = variant

    def run(self, args):
        home = os.environ.get('SPATZ_RTL_HOME')
        if not home:
            raise RuntimeError('spatz_v3 (rtl): $SPATZ_RTL_HOME must be set (source the sourceme.sh of the SDK)')
        simulator = os.path.join(home, 'work', f'sim{self.variant}', 'spatz')
        dpi = os.path.join(home, 'work', f'spatz_tb_dpi{self.variant}.so')
        for path in (simulator, dpi):
            if not os.path.exists(path):
                raise RuntimeError(f'spatz_v3 (rtl): no {path}; build it with: make -C $SPATZ_RTL_HOME svsim')
        binary = self.target.model.get_parameter('chip/soc/binary')
        if binary is None or not os.path.exists(binary):
            raise RuntimeError(f'spatz_v3 (rtl): no binary to run: {binary} (--param chip/soc/binary=<elf>)')
        work_dir = os.path.abspath(args.work_dir or os.getcwd())
        os.makedirs(work_dir, exist_ok=True)
        # What is between +permissive and +permissive-off is not for fesvr,
        # which gets ++<arg> as <arg>: the binary
        command = [simulator, '--dpi', dpi, '+permissive', '+permissive-off',
                   '++' + os.path.abspath(binary)]
        success = False
        with subprocess.Popen(command, cwd=work_dir, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, errors='replace') as process:
            for line in process.stdout:
                success = success or '[SUCCESS]' in line
                sys.stdout.write(line)
                sys.stdout.flush()
        # (gvrun does not look at the value returned)
        if process.returncode != 0 or not success:
            sys.exit(1)
        return 0
