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

"""CVA6 standalone testbench board with the CVA6 of Cheshire on the HPDcache.

The board of cva6tb_cheshire.py with the D$ of cv64a6_imafdchsclic_sv39_hpdcache_wb, the
configuration of Cheshire's default CVA6 (cv64a6_imafdchxhclic_sv39_hpdcache_wb but the CLIC
variant): the HPDcache, write-back, not flushed by fences, with the cbo.* instructions
(Zicbom). The HPDcache is not modelled yet: the D$ is a placeholder (Soc.hpd_dcache in
cva6tb.py). Its RTL platform is the same testbench built with that configuration (CVA6_CONFIG
of tests/calibration/targets/cva6/rtl/Makefile).
"""

import cva6tb


class Cva6tbHpdcacheChip(cva6tb.Cva6tbChip):
    cheshire = True
    hpdcache = True


class Target(cva6tb.Target):
    gapy_description = "CVA6 standalone testbench board, the CVA6 of Cheshire on the HPDcache"
    model = Cva6tbHpdcacheChip
    name = "cva6tb_hpdcache"
    rtl_config = 'cv64a6_imafdchsclic_sv39_hpdcache_wb'
