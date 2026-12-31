Shared MXCore PyGolden generator for the GVSoC V1 and V2 testbenches.

Run commands from `pulp/mxcore`. Paths below start at the PULP repository root.

```text
pulp/mxcore/
  PyGolden/
  testdata/
    input/
    golden/
tests/mxcore/
  tb/
  tb_v2/
```

Generate a small GEMM case with a vector crossing several input scale blocks:

```sh
python3 -m PyGolden.tests --memory_export --data_type FP8 \
  --gemm_mdim 4 --gemm_kdim 16 --gemm_ndim 4 \
  --mxdotp_vector_size 8 --num_mx_units 4 --num_out_buffers 4 \
  --mx_block_size 2 --scale -4 4
```

The default output root is `mxcore/testdata`, independent of the working
directory. `--testvector_path PATH` overrides that root. GEMM input files go in
`input/nopreload/` or `input/preload/`; golden files go in the matching group
under `golden/`, with separate `result`, `result_bf16`, `result_mx`,
`result_mxfp8alt` and `result_mxfp4` directories. The command prints all paths.
Pass the selected files as `memory_file` and `golden_file` to either testbench:

```sh
make -C ../../tests/mxcore/tb_v2 run m=4 k=16 n=4 vs=8 npe=4 reuse=4 input_block_bytes=2 \
  input=fp8 output=fp32 preload=0 \
  memory_file="$PWD/testdata/input/nopreload/data_memory_FP8_VS8_MX4_O4_M4_K16_N4_BS2.txt" \
  golden_file="$PWD/testdata/golden/nopreload/result/result_FP8_VS8_MX4_O4_M4_K16_N4_BS2.txt"
```

Use `-C ../../tests/mxcore/tb` for V1. Without an explicit `golden_file`, both
testbenches look for `pulp/mxcore/testdata/golden/result_<input suffix>.txt`
in the PULP repository, as used by the existing benchmark data.

The original RTL helpers, regression configuration and notebooks are included.
Generate GEMM, standalone FP32/BF16 quantization and multi-job vectors from a
configuration without starting an RTL simulator:

```sh
python3 -m PyGolden.run_tests --generate-only --tag ci
```

`--config PATH` selects another configuration and `--testdata-root PATH`
overrides the shared data root. Standalone files use the
`input/standalone/<input format>/` and `golden/standalone/<input format>/`
groups. Multi-job TXT manifests are written to `input/multicontext/`; these
retain the original RTL format. GVSoC's `jobs_file` uses JSON, as in the
existing `testdata/input/benchmark_jobs_*.json` files.

Without `--generate-only`, `run_tests.py` retains the original RTL regression
workflow. Its default RTL repository is the sibling `MXCore` workspace; use
`--rtl-root PATH` to select another repository containing `Bender.yml` and
`mxcore-rtl/`. RTL simulation requires the original Bender/Questa toolchain.
`random_tests.py` only needs `asap25` when external data is requested.

The existing GVSoC adaptations are preserved:

- `--mx_block_size` specifies input bytes per scale, independently of VS. Its
  testbench counterpart is `input_block_bytes`; powers of two from 2 to 1024
  are supported. Output SZ groups remain at up to 32 elements per NPE row.
- A vector crossing several input blocks uses each block's SA/SB and rounds
  once after the full dot product has been added to the FP32 accumulator.
- The input image preserves scale-block and vector order. SA/SB and Z/SZ are
  contiguous, with padding only at the end of each hex file.
- The default generation path exports memory and golden files without
  generating C headers or debug dumps.
