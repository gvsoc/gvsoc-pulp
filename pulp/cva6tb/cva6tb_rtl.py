# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""The RTL platform of cva6tb: the standalone testbench of the CVA6 RTL
(test/ of pulp-platform/cva6), compiled under $CVA6_RTL_HOME
(tests/calibration/targets/cva6/rtl, ci/hw/cva6.py of the SDK), which
preloads the Verilog hex image of the program into its DRAM and starts the
core at 0x8000_0000.
"""

import os
import re
import subprocess
import sys

import gvrun.runner

# What the testbench prints when its end-of-computation register is set with
# status 0
PASSED = '**SIMULATION PASSED**'

# A line of the console of the program, as the testbench prints it
CONSOLE_LINE = re.compile(r'^.*?\[CON\] ?(.*)$')


def rtl_simulator():
    """The simulator of the testbench (SIM of its Makefile): $CVA6_RTL_SIM,
    else hdlsim (v2) when gvrun's RTL simulator is gvsoc_svsim (gvbuild
    --simulator hdlsim exports it), else verilator. Both are cycle-identical
    on this testbench."""
    sim = os.environ.get('CVA6_RTL_SIM')
    if sim:
        return sim
    return 'hdlsim' if os.environ.get('GVRUN_RTL_SIMULATOR') == 'gvsoc_svsim' else 'verilator'


class Cva6tbRtlRunner(gvrun.runner.Runner):
    """Runs the binary of the target (soc/binary) on the testbench. The lines
    the program prints on its console are printed as they are, without the
    time and the [CON] tag the testbench adds; the run fails unless the
    program ends with status 0."""

    def __init__(self, target, config=None):
        self.target = target
        # The configuration of the testbench (CVA6_CONFIG of its Makefile), None for its
        # default one
        self.config = config

    def run(self, args):
        home = os.environ.get('CVA6_RTL_HOME')
        if not home:
            raise RuntimeError('cva6tb (rtl): $CVA6_RTL_HOME must be set (source the sourceme.sh of the SDK)')
        binary = self.target.model.get_parameter('soc/binary')
        if binary is None or not os.path.exists(binary):
            raise RuntimeError(f'cva6tb (rtl): no binary to run: {binary} (--param soc/binary=<elf>)')
        gcc = os.environ.get('RISCV_GCC')
        objcopy = os.path.join(gcc, 'bin', 'riscv64-unknown-elf-objcopy') if gcc else None
        if objcopy is None or not os.path.exists(objcopy):
            raise RuntimeError('cva6tb (rtl): no riscv64-unknown-elf-objcopy in $RISCV_GCC/bin, '
                               'which makes the image the testbench loads')

        work_dir = os.path.abspath(args.work_dir or os.getcwd())
        os.makedirs(work_dir, exist_ok=True)
        image = os.path.join(work_dir, os.path.basename(binary) + '.hex')
        subprocess.run([objcopy, '-O', 'verilog', binary, image], check=True)

        command = ['make', '-s', '-C', home, 'run', f'SIM={rtl_simulator()}', f'HEX={image}',
                   f'RUN_DIR={work_dir}']
        if self.config is not None:
            command.append(f'CVA6_CONFIG={self.config}')
        passed = False
        with subprocess.Popen(command, cwd=work_dir, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, errors='replace') as process:
            for line in process.stdout:
                passed = passed or PASSED in line
                match = CONSOLE_LINE.match(line.rstrip('\n'))
                sys.stdout.write(match.group(1) + '\n' if match else line)
                sys.stdout.flush()
        # (gvrun does not look at the value returned)
        if process.returncode != 0 or not passed:
            sys.exit(1)
        return 0
