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

import gvrun.target
import gvsoc.runner
from pulp.chips.snitch.spatz_v3 import SpatzBoard

def _is_rtl(args) -> bool:
    return args is not None and getattr(args, 'platform', None) == 'rtl'


class Target(gvsoc.runner.Target):
    # Every component is configured from the compiled platform tree
    json_config = False


    gapy_description="Spatz virtual board (v3, io_v2 stack)"
    model = SpatzBoard
    name = "spatz"

    # The configuration of the RTL (--platform rtl), in the name of its
    # simulator
    rtl_variant = ''

    def __init__(self, parser, options=None, name=None):
        super(Target, self).__init__(parser, options,
            model=SpatzBoard, name=name)

        if _is_rtl(self.args):
            from pulp.chips.snitch.spatz_v3_rtl import SpatzRtlRunner
            self.register_runner('rtl', SpatzRtlRunner(self, self.rtl_variant))

    # With --platform rtl, the simulation is an external process (see
    # pulp/chips/snitch/spatz_v3_rtl.py): commands go to the registered
    # runner rather than to the GVSoC engine.

    def run(self, args=None):
        if _is_rtl(args if args is not None else getattr(self, 'args', None)):
            return gvrun.target.Target.run(self, args)
        if args is None:
            return super().run()
        return super().run(args)

    def generate_all(self, path):
        # (what the GVSoC engine reads)
        if not _is_rtl(getattr(self, 'args', None)):
            super().generate_all(path)

    def handle_command(self, command, args=None):
        if _is_rtl(args if args is not None else getattr(self, 'args', None)):
            return gvrun.target.Target.handle_command(self, command, args)
        if args is None:
            return super().handle_command(command)
        return super().handle_command(command, args)
