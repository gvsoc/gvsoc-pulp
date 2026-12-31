import gvsoc.systree
from gvsoc.signature import IoV2SingleReq, IoV2Sync


DEFAULT_INPUT_BLOCK_BYTES = 32


class MXCore(gvsoc.systree.Component):
    """MXCore controller, input buffers, compute engine and result buffers.

    Single jobs with existing RTL geometries keep their lane/FIFO timing. Other
    supported geometries use byte repacking with exploratory timing.

    Two MMIO configuration banks queue jobs while the engine is busy. A bank
    becomes available at compute acknowledgement. The older output retains its
    own destination and event owner while the next compatible job computes.
    Input tail padding is discarded at context changes. Switching the byte
    adapter waits for the older output. Multi-job timing is not RTL-calibrated.

    Parameters
    ----------
    parent: gvsoc.systree.Component
        Parent component in the system tree.
    name: str
        Instance name within the parent.
    vector_size: int
        Hardware byte lanes (VS): VS FP8 pairs or 2*VS packed FP4 pairs.
        Powers of two in [1,1024]. FP4 packs two elements per byte.
    npe: int
        Number of dot products issued in parallel, a power of two in [1,1024].
        NPE<32 quantizes a zero-padded block and emits only valid elements.
    reuse: int
        Rows sharing B inputs and partial sums, a power of two in [1,1024].
    num_pipe_regs: int
        Four, matching the fixed pipeline in fpnew_mxdotp_multi_opt.
    tcdm_bank_width: int
        Width of one TCDM bank in bytes.
    tcdm_bank_number: int
        Number of banks in a wide TCDM transfer.
    num_cores: int
        Number of cores supported for job submission and completion events.
    preload_threshold: int
        Number of complete FP32 C rows required before starting computation.
        Defaults to reuse / 2, matching the RTL PreloadThreshold.
    input_block_bytes: int
        Input bytes sharing one E8M0 scale, a power of two in [2,1024].
        Defaults to the RTL's 32 bytes. Output quantization groups are independent.
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str,
                 vector_size: int=32, npe: int=32, reuse: int=64,
                 num_pipe_regs: int=4, tcdm_bank_width: int=4,
                 tcdm_bank_number: int=16, num_cores: int=9,
                 preload_threshold: int=None, input_block_bytes: int=DEFAULT_INPUT_BLOCK_BYTES):

        super().__init__(parent, name)

        self.add_sources([
            'pulp/mxcore/mxcore_v2.cpp',
            'pulp/mxcore/mxdotp.cpp',
            'pulp/mxcore/input_fmt.cpp',
            'pulp/mxcore/quantizer.cpp'
        ])
        self.add_c_flags(['-std=c++17'])

        properties = dict(vector_size=vector_size, npe=npe, reuse=reuse,
                          num_pipe_regs=num_pipe_regs, tcdm_bank_width=tcdm_bank_width,
                          tcdm_bank_number=tcdm_bank_number, num_cores=num_cores,
                          input_block_bytes=input_block_bytes)

        for key, value in properties.items():
            if isinstance(value, bool) or not isinstance(value, int):
                raise ValueError(f'MXCore {key} must be an integer')

        for key, low, high in [('vector_size', 1, 1024), ('npe', 1, 1024),
                               ('reuse', 1, 1024), ('input_block_bytes', 2, 1024),
                               ('tcdm_bank_width', 1, 512),
                               ('tcdm_bank_number', 1, 512)]:
            value = properties[key]
            if not low <= value <= high or value & (value-1):
                raise ValueError(f'MXCore {key} must be a power of two in [{low},{high}]')

        bandwidth = tcdm_bank_width * tcdm_bank_number

        if not 4 <= bandwidth <= 512:
            raise ValueError('MXCore TCDM bandwidth must be in [4,512] bytes')

        if num_pipe_regs != 4:
            raise ValueError('MXCore num_pipe_regs must be 4 to match fpnew_mxdotp_multi_opt')

        if not 1 <= num_cores <= 16:
            raise ValueError('MXCore num_cores must be in [1,16]')

        if preload_threshold is None:
            preload_threshold = reuse // 2
        if isinstance(preload_threshold, bool) or not isinstance(preload_threshold, int):
            raise ValueError('MXCore preload_threshold must be an integer')
        if not 0 <= preload_threshold <= reuse:
            raise ValueError('MXCore preload_threshold must be in [0,reuse]')
        properties['preload_threshold'] = preload_threshold

        self.add_properties(properties)

    def i_INPUT(self, core: int=0) -> gvsoc.systree.SlaveItf:
        """ Return the submitting core's synchronous io_v2 register port.
            The core index determines the destination of completion events.
        """

        if isinstance(core, bool) or not isinstance(core, int) or not 0 <= core < self.get_property('num_cores'):
            raise ValueError('invalid MXCore submitting core index')
        name = 'input' if core == 0 else f'input_{core}'
        return gvsoc.systree.SlaveItf(self, name, signature=IoV2Sync())

    def o_IRQ(self, itf: gvsoc.systree.SlaveItf):
        """Bind the aggregate completion pulse."""
        self.itf_bind('done_irq', itf, signature='wire<bool>')

    def o_EVENT(self, itf: gvsoc.systree.SlaveItf, core: int=0, event: int=0):
        """Bind a per-core completion event: 0 is compute completion; 1 is output completion."""
        if not 0 <= core < self.get_property('num_cores') or not 0 <= event < 2:
            raise ValueError('invalid MXCore core/event index')
        self.itf_bind('event_{}_{}'.format(core, event), itf, signature='wire<bool>')

    def o_TCDM(self, itf: gvsoc.systree.SlaveItf):
        """ Bind the shared read/write TCDM master port using io_v2 single requests.
            The gvsoc model requires a response one cycle after grant.
        """
        self.itf_bind('tcdm', itf, signature=IoV2SingleReq())

    def gen_gtkw(self, tree, comp_traces):
        if tree.get_view() == 'overview':
            tree.add_trace(self, self.name, vcd_signal='busy', tag='overview')
            tree.add_trace(self, 'state', vcd_signal='state', tag='overview')
            # Stream IDs: A=0, B=1, SA=2, SB=3, Z=4, SZ=5, C=6.
            # dotp_fire[0/1]: input/retire; pipe_valid[0..3]: first..last stage.
            # result_fire: row accepted by quantizer/output FIFOs.
            # events[0/1]: compute/output completion wire levels.
            for name in ('tcdm_req', 'tcdm_gnt', 'tcdm_rsp', 'tcdm_addr', 'tcdm_stream',
                         'dotp_fire', 'pipe_valid', 'result_fire',
                         'preload_wait', 'preload_count', 'events'):
                tree.add_trace(self, name, vcd_signal=f'timing/{name}', tag='overview')
