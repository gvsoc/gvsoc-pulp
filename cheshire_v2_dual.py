# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0

# cheshire_v2 with 2 CVA6 cores (NumCores = 2), the same as
# cheshire_v2:attr.soc/nb_cores=2. With --platform rtl, the configuration 4 of the
# testbench (tests/cheshire/rtl/patches/0004).

import importlib

from gvrun.target_qualifiers import set_default_attributes

_base = importlib.import_module('cheshire_v2')


class Target(_base.Target):

    gapy_description = "Cheshire virtual board, io_v2, 2 cores"

    def __init__(self, parser, options=None, name=None):
        set_default_attributes(['soc/nb_cores=2'])
        super().__init__(parser, options, name=name)
