Local copy of the MXCore PyGolden vector generator for the GVSOC testbench.
Run `python -m PyGolden.tests --memory_export ...` from `mxcore/tb`.

- `--mx_block_size` specifies input bytes per scale, independently of VS.
  The matching testbench option is `input_block_bytes`. Output SZ groups remain
  at up to 32 elements per NPE row.
- A vector crossing several input blocks uses each block's SA/SB and rounds
  once after the full dot product has been added to the FP32 accumulator.
- The input image preserves scale-block and vector order. SA/SB and Z/SZ are
  contiguous, with padding only at the end of each hex file.

The entry point writes memory and result vectors for the GVSOC TB. It uses the
original random input generators and quantizers.
