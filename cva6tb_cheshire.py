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

"""CVA6 standalone testbench board with the CVA6 of Cheshire.

The board of cva6tb.py with the core in the configuration of Cheshire,
cv64a6_imafdchsclic_sv39_wb: its write-back D$ (std_nbdcache, StdDcache). Zcb, Zicond and the
CLIC are not modelled yet, H is not calibrated. Its RTL platform is the same testbench built
with that configuration (CVA6_CONFIG of tests/calibration/targets/cva6/rtl/Makefile).
"""

import cva6tb


class Cva6tbCheshireChip(cva6tb.Cva6tbChip):
    cheshire = True


class Target(cva6tb.Target):
    gapy_description = "CVA6 standalone testbench board, the CVA6 of Cheshire (write-back D$)"
    model = Cva6tbCheshireChip
    name = "cva6tb_cheshire"
    rtl_config = 'cv64a6_imafdchsclic_sv39_wb'
