# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0

# cheshire_v2 with 4 CVA6 cores (NumCores = 4), the same as
# cheshire_v2:attr.soc/nb_cores=4. With --platform rtl, the configuration 5 of the
# testbench (tests/cheshire/rtl/patches/0004).

import importlib

from gvrun.target_qualifiers import set_default_attributes

_base = importlib.import_module('cheshire_v2')


class Target(_base.Target):

    gapy_description = "Cheshire virtual board, io_v2, 4 cores"

    def __init__(self, parser, options=None, name=None):
        set_default_attributes(['soc/nb_cores=4'])
        super().__init__(parser, options, name=name)
