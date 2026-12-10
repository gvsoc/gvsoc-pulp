# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0

# pulp-open_v2 (io_v2 and iss_v2) with a private FPU per core and an FP32 FMA
# unit with one pipeline register (the PULP cluster of the PULP / Snitch /
# Spatz comparison), now the FPUs of pulp-open_v2 and of the RTL of
# pulp-platform/pulp c496e05, which --platform rtl runs (work/svsim).

import importlib

from gvrun.target_qualifiers import set_default_attributes

_base = importlib.import_module('pulp-open_v2')


class Target(_base.Target):

    gapy_description = "Pulp-open virtual board (io_v2 and iss_v2), private FPUs"

    def __init__(self, parser, options=None, name=None):
        set_default_attributes(['cluster/nb_fpu=8', 'cluster/fp32_latency=1'])
        super().__init__(parser, options, name=name)
