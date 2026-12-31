import argparse
import os
import random
from pathlib import Path

from . import utils
from . import fp_functions
from .mxcore_utils import quantize_result_to_bf16, quantize_bf16, pack_halfwords_to_lines, quantize_mx_segments

from .mxcore_gemm_tests import *
from . import mxcore_gemm_functions

default_path = str(Path(__file__).resolve().parent.parent / 'testdata')

def gemm_mxcore_vector_gen(folder_path=default_path, data_type="FP8", acc_data_type="FP32", seed=None, fp9_scale_range=[-127, 128], set_max_fp9=False, set_min_fp9=False, is_fp32_subnormal=False, force_fp32=False, exponent_range_fp32=[-127, 128], force_output_zero=None, mdim=128, kdim=128, ndim=128, mxdotp_vector_size=8, num_mx_units=8, num_out_buffers=4, memory_data_width=32, block_size=32, use_external_data=False, preload=False, block_poison_enable=False, folder_name=None, job_tag=""):

    result_mx_block_size = 32
    effective_vector_size = mxdotp_vector_size
    effective_block_size = block_size
    if not 2 <= block_size <= 1024 or block_size & (block_size - 1):
        raise ValueError("Input MX block size must be a power of two in [2, 1024] bytes.")
    if not 1 <= mxdotp_vector_size <= 1024 or mxdotp_vector_size & (mxdotp_vector_size - 1):
        raise ValueError("VS must be a power of two in [1, 1024] bytes.")
    if memory_data_width != 32:
        raise ValueError("The GVSOC testbench requires 32-bit memory words.")

    if data_type == "FP4":
        # FP4 consumes two 4-bit values per logical lane, so the effective operand
        # vector and input block size are doubled relative to the hardware VS.
        effective_vector_size = 2 * mxdotp_vector_size
        effective_block_size = 2 * block_size

    if not kdim or kdim % effective_vector_size:
        raise ValueError("K must contain a whole number of input vectors.")

    group = folder_name or ("preload" if preload else "nopreload")
    input_path = os.path.join(folder_path, 'input', group)
    golden_path = os.path.join(folder_path, 'golden', group)

    _tag = f"{data_type}_VS{mxdotp_vector_size}_MX{num_mx_units}_O{num_out_buffers}_M{mdim}_K{kdim}_N{ndim}_BS{block_size}{job_tag}"

    memory_file    = os.path.join(input_path, f"data_memory_{_tag}.txt")
    result_file    = os.path.join(golden_path, f"result/result_{_tag}.txt")
    result_mx_file = os.path.join(golden_path, f"result_mx/result_{_tag}.txt")
    result_mxfp8alt_file = os.path.join(golden_path, f"result_mxfp8alt/result_{_tag}.txt")
    result_mxfp4_file = os.path.join(golden_path, f"result_mxfp4/result_{_tag}.txt")
    result_bf16_file = os.path.join(golden_path, f"result_bf16/result_{_tag}.txt")
    # GVSOC consumes these memory and result files directly.
    files = [memory_file, result_file, result_mx_file, result_mxfp8alt_file,
             result_mxfp4_file, result_bf16_file]
    for path in files:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if mxcore_gemm_functions.MEMORY_EXPORT:
            Path(path).unlink(missing_ok=True)

    print("Running Test for GEMM - MXCore...")
    n_errors = run_mxcore_gemm(
        data_type=data_type,
        seed=seed,
        acc_data_type=acc_data_type,
        hardware_vector_size=mxdotp_vector_size,
        vector_size=effective_vector_size,
        result_mx_block_size=result_mx_block_size,
        mdim=mdim,
        kdim=kdim,
        ndim=ndim,
        num_compute_units=num_mx_units,
        num_out_buffers=num_out_buffers,
        BLOCK_SIZE=effective_block_size,
        memory_data_width=memory_data_width,
        mem_file=memory_file,
        res_file=result_file,
        res_mx_file=result_mx_file,
        res_mxfp8alt_file=result_mxfp8alt_file,
        res_mxfp4_file=result_mxfp4_file,
        allow_fp9_special_values=False,
        set_max_fp9=set_max_fp9,
        set_min_fp9=set_min_fp9,
        scale_range=fp9_scale_range,
        is_fp32_subnormal=is_fp32_subnormal,
        force_fp32=force_fp32,
        exponent_range_fp32=exponent_range_fp32,
        force_output_zero=force_output_zero,
        use_external_data=use_external_data,
        preload=preload,
        block_poison_enable=block_poison_enable,
    )

    if n_errors == 0 and mxcore_gemm_functions.MEMORY_EXPORT:
        quantize_result_to_bf16(result_file, result_bf16_file, memory_data_width=memory_data_width)

    if n_errors == 0:
        print("✅", end=" ")
    else:
        print("❌", end=" ")
    print(f"Tests completed with {n_errors} errors.")
    if mxcore_gemm_functions.MEMORY_EXPORT:
        print(f"Data Memory:            {memory_file}")
        print(f"MXCore FP32 Results:    {result_file}")
        print(f"MXCore MX Results:      {result_mx_file}")
        print(f"MXCore MXFP8ALT Results:{result_mxfp8alt_file}")
        print(f"MXCore MXFP4 Results:   {result_mxfp4_file}")
        print(f"MXCore BF16 Results:    {result_bf16_file}")

    return {
        "errors":      n_errors,
        "memory":      memory_file,
        "result":      result_file,
        "result_mx":   result_mx_file,
        "result_mxfp8alt": result_mxfp8alt_file,
        "result_mxfp4": result_mxfp4_file,
        "result_bf16": result_bf16_file,
    }


def gemm_mxcore_multi_job_gen(jobs, name, folder_path=default_path, l1_kib=128, mxdotp_vector_size=32, num_mx_units=32, num_out_buffers=64, memory_data_width=32, block_size=32, placement="pingpong"):
    mxcore_gemm_functions.MEMORY_EXPORT = True
    l1_bytes   = l1_kib * 1024
    half_bytes = l1_bytes // 2
    line_bytes = memory_data_width // 8
    out_dir = os.path.join(folder_path, 'input', 'multicontext')
    os.makedirs(out_dir, exist_ok=True)
    rows = []
    offset = 0

    for j, job in enumerate(jobs):
        kind      = job.get("kind", "gemm")
        data_type = job.get("data_type", "FP8")
        mdim, ndim = job["mdim"], job["ndim"]
        kdim      = mxdotp_vector_size if kind == "quant" else job["kdim"]
        output    = job.get("output", "FP32")
        preload   = bool(job.get("preload", False)) and kind == "gemm"
        input_fmt = job.get("input_fmt", "FP32")
        seed      = job.get("seed", j)

        dst_bits  = {"FP32": 32, "BF16": 16, "MXFP8": 8, "MXFP8ALT": 8, "MXFP4": 4}[output]
        result_bytes = (mdim * ndim * dst_bits + 7) // 8
        is_mx_out = output in ("MXFP8", "MXFP8ALT", "MXFP4")
        output_block_size = min(32, num_mx_units)
        sc_bytes = (mdim * ndim // output_block_size) if is_mx_out else 0

        if kind == "quant":
            a_bytes = b_bytes = sa_bytes = sb_bytes = 0
            c_bytes = mdim * ndim * (16 if input_fmt == "BF16" else 32) // 8
            c_words = (c_bytes + line_bytes - 1) // line_bytes
            files = quantizer_standalone_gen(
                folder_path=folder_path,
                input_fmt=input_fmt,
                mdim=mdim,
                ndim=ndim,
                num_mx_units=num_mx_units,
                num_out_buffers=num_out_buffers,
                block_size=output_block_size,
                seed=seed,
                memory_data_width=memory_data_width,
                job_tag=f"_S{seed}",
            )
            expected_mem_bytes = c_bytes
        else:
            src_bits    = 4 if data_type == "FP4" else 8
            scale_block = 2 * block_size if data_type == "FP4" else block_size
            k_blocks    = -(-kdim // scale_block)
            a_bytes  = mdim * kdim * src_bits // 8
            b_bytes  = kdim * ndim * src_bits // 8
            sa_bytes = mdim * k_blocks
            sb_bytes = ndim * k_blocks
            c_bytes  = mdim * ndim * 4 if preload else result_bytes
            c_words  = (c_bytes // line_bytes) if preload else 0
            files = gemm_mxcore_vector_gen(
                folder_path=folder_path,
                folder_name="multicontext",
                job_tag=f"_P{int(preload)}_S{seed}",
                data_type=data_type,
                seed=seed,
                mdim=mdim,
                kdim=kdim,
                ndim=ndim,
                mxdotp_vector_size=mxdotp_vector_size,
                num_mx_units=num_mx_units,
                num_out_buffers=num_out_buffers,
                memory_data_width=memory_data_width,
                block_size=block_size,
                preload=preload,
            )
            if files["errors"] != 0:
                raise RuntimeError(f"Job {j}: golden model reported {files['errors']} errors")
            expected_mem_bytes = a_bytes + b_bytes + sa_bytes + sb_bytes + (c_bytes if preload else 0)

        with open(files["memory"]) as f:
            mem_bytes = sum(1 for line in f if line.strip()) * line_bytes
        # Only the input file is word padded. Keep byte offsets within the image unchanged.
        expected_mem_bytes += (-expected_mem_bytes) % line_bytes
        if mem_bytes != expected_mem_bytes:
            raise ValueError(f"Job {j}: memory image is {mem_bytes} B, expected {expected_mem_bytes} B")

        footprint = a_bytes + b_bytes + sa_bytes + sb_bytes + c_bytes + sc_bytes
        if placement == "pingpong":
            if footprint > half_bytes:
                raise ValueError(f"Job {j}: footprint {footprint} B exceeds L1/2 = {half_bytes} B "
                                 f"({kind} {data_type} {mdim}x{kdim}x{ndim} -> {output}, preload={int(preload)})")
            half  = j % 2
            a_ptr = half * half_bytes
        else:
            if offset + footprint > l1_bytes:
                raise ValueError(f"Job {j}: linear placement exceeds L1 = {l1_bytes} B at offset {offset} + {footprint} B")
            half  = j
            a_ptr = offset
            offset += -(-footprint // 64) * 64
        b_ptr  = a_ptr + a_bytes
        sa_ptr = b_ptr + b_bytes
        sb_ptr = sa_ptr + sa_bytes
        c_ptr  = sb_ptr + sb_bytes
        sc_ptr = c_ptr + c_bytes

        result_file  = {"FP32": files["result"], "BF16": files["result_bf16"], "MXFP8": files["result_mx"],
                        "MXFP8ALT": files["result_mxfp8alt"], "MXFP4": files["result_mxfp4"]}[output]
        result_lines = (result_bytes + line_bytes - 1) // line_bytes

        rows.append((j, half, int(kind == "quant"), int(kind == "quant" and input_fmt == "BF16"), mdim, kdim, ndim, int(preload),
                     int(output == "MXFP4"), int(output == "MXFP8ALT"), int(output == "MXFP8"), int(output == "BF16"),
                     a_ptr, b_ptr, sa_ptr, sb_ptr, c_ptr, sc_ptr, c_words, result_lines, footprint,
                     os.path.abspath(files["memory"]), os.path.abspath(result_file)))

    manifest = os.path.join(out_dir, f"jobs_{name}.txt")
    with open(manifest, "w") as f:
        f.write(f"# L1 = {l1_kib} KiB, placement = {placement} (half = {half_bytes} B); layout per job: A | B | SA | SB | C | SC\n")
        f.write("# job half kind in_bf16 M K N preload quantize_mxfp4 quantize_mxfp8alt quantize_mxfp8 quantize_bf16 "
                "a_ptr b_ptr sa_ptr sb_ptr c_ptr sc_ptr c_words result_lines footprint memory_file result_file\n")
        for r in rows:
            f.write(" ".join(str(x) for x in r) + "\n")

    print(f"Multi-Context Manifest: {manifest}")
    for r in rows:
        print(f"  Job {r[0]}: {'quant' if r[2] else 'gemm'} @ {r[12]}, {r[4]}x{r[5]}x{r[6]}, footprint {r[20]} B ({100.0 * r[20] / half_bytes:.2f} % of L1/2)")
    return manifest


def _random_fp32_block(rng, block_size):
    base_exp = rng.randint(1, 254)
    words = []
    for _ in range(block_size):
        sign = rng.getrandbits(1) << 31
        r = rng.random()
        if r < 0.01:
            words.append(sign)
        elif r < 0.02:
            words.append(sign | rng.randint(1, 0x7FFFFF))
        elif r < 0.021:
            words.append(sign | 0x7F800000)
        elif r < 0.022:
            words.append(sign | 0x7FC00000 | rng.getrandbits(22))
        else:
            exp = min(254, max(1, base_exp - rng.randint(0, 40)))
            words.append(sign | (exp << 23) | rng.getrandbits(23))
    return words


def quantizer_standalone_gen(folder_path=default_path, input_fmt="FP32", mdim=128, ndim=128, num_mx_units=32, num_out_buffers=64, block_size=32, seed=None, memory_data_width=32, job_tag=""):
    # Each output row starts a fresh scale group, including single-PE rows.
    block_size = min(block_size, num_mx_units)
    rng = random.Random(seed)
    words = []
    for _ in range(mdim * ndim // block_size):
        words.extend(_random_fp32_block(rng, block_size))
    if input_fmt == "BF16":
        words = [(w & 0xFFFF0000) | (0x00400000 if ((w >> 23) & 0xFF) == 0xFF and (w & 0x7FFFFF) else 0) for w in words]

    group = os.path.join('standalone', input_fmt)
    tag = f"{input_fmt}_MX{num_mx_units}_O{num_out_buffers}_M{mdim}_N{ndim}_BS{block_size}{job_tag}"
    bytes_per_line = memory_data_width // 8
    segments = [words[k:k + block_size] for k in range(0, len(words), block_size)]

    if input_fmt == "BF16":
        memory_lines = pack_halfwords_to_lines([w >> 16 for w in words], memory_data_width)
    else:
        memory_lines = [f"{w:08x}" for w in words]
    outputs = {
        "memory":          (os.path.join('input', group, 'data_memory'), memory_lines),
        "result":          (os.path.join('golden', group, 'result/result'), [f"{w:08x}" for w in words]),
        "result_bf16":     (os.path.join('golden', group, 'result_bf16/result'), pack_halfwords_to_lines([quantize_bf16(w) for w in words], memory_data_width)),
        "result_mx":       (os.path.join('golden', group, 'result_mx/result'), quantize_mx_segments(segments, "FP8", block_size, False, bytes_per_line)),
        "result_mxfp8alt": (os.path.join('golden', group, 'result_mxfp8alt/result'), quantize_mx_segments(segments, "FP8ALT", block_size, False, bytes_per_line)),
        "result_mxfp4":    (os.path.join('golden', group, 'result_mxfp4/result'), quantize_mx_segments(segments, "FP4", block_size, False, bytes_per_line)),
    }

    files = {}
    for key, (prefix, lines) in outputs.items():
        path = os.path.join(folder_path, f"{prefix}_{tag}.txt")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            for line in lines:
                f.write(line + "\n")
        files[key] = path
    return files


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Generate MXCore GEMM test vectors from the golden model.")

    parser.add_argument(
        "--testvector_path",
        type=Path,
        default=Path(default_path),
        help=f"Path to the test vector directory (default: {default_path})"
    )
    parser.add_argument(
        "--main_seed",
        type=int,
        default=42,
        help="Seed for random number generation (default: 42)"
    )
    parser.add_argument(
        "--use_external_data",
        action="store_true",
        help="Use external data instead of generating random data (default: disabled)"
    )
    parser.add_argument(
        "--data_type",
        type=str,
        choices=["FP8", "FP8ALT", "FP4", "INT8"],
        default="FP8",
        help="Data type to use: FP8, FP8ALT, FP4, INT8 (default: FP8)"
    )
    parser.add_argument(
        "--acc_data_type",
        type=str,
        choices=["FP32", "BF16"],
        default="FP32",
        help="Accumulation data type to use: FP32, BF16 (default: FP32)"
    )
    parser.add_argument(
        "--scale",
        type=int,
        nargs=2,
        default=[-127, 128],
        help="FP9 scale range as [min, max] (default: [-127, 128])"
    )
    parser.add_argument(
        "--set_max_fp9",
        action="store_true",
        help="Set values to the maximum representable FP9 (default: disabled)"
    )
    parser.add_argument(
        "--set_min_fp9",
        action="store_true",
        help="Set values to the minimum representable FP9 (default: disabled)"
    )
    parser.add_argument(
        "--fp32_subnormal",
        action="store_true",
        help="Enable generation of subnormal FP32 values (default: disabled)"
    )
    parser.add_argument(
        "--force_fp32",
        action="store_true",
        help="Force generation of FP32 values (default: disabled)"
    )
    parser.add_argument(
        "--exponent_range_fp32",
        type=int,
        nargs=2,
        default=[-127, 128],
        help="Exponent range for FP32 when --force_fp32 is enabled (default: [-127, 128])"
    )
    parser.add_argument(
        "--force_output_zero",
        action="store_true",
        help="Force output vectors to zero (default: disabled)"
    )
    parser.add_argument(
        "--print",
        action="store_true",
        help="Enable printing of vectors to stdout (default: disabled)"
    )
    parser.add_argument(
        "--debug",
        action="store_true",
        help="Enable printing of debugging features to stdout (default: disabled)"
    )
    parser.add_argument(
        "--preload",
        action="store_true",
        help="Preload accumulator with random FP32 values (default: disabled)"
    )
    parser.add_argument(
        "--memory_export",
        action="store_true",
        help="Export data to a memory file for MXCore HWPE (default: disabled)"
    )

    gemm_group = parser.add_argument_group("GEMM MXCore Options")
    gemm_group.add_argument(
        "--gemm_mdim",
        type=int,
        default=128,
        help="Matrix A Rows (M) (default: 128)"
    )
    gemm_group.add_argument(
        "--gemm_kdim",
        type=int,
        default=128,
        help="GEMM Inner Dimension (K) (default: 128)"
    )
    gemm_group.add_argument(
        "--gemm_ndim",
        type=int,
        default=128,
        help="Matrix B Columns (N) (default: 128)"
    )
    gemm_group.add_argument(
        "--mxdotp_vector_size",
        type=int,
        default=32,
        help="Vector Size per MXDOTP Unit (VS) (default: 32)"
    )
    gemm_group.add_argument(
        "--num_mx_units",
        type=int,
        default=32,
        help="Number of MX Units (NPE) (default: 32)"
    )
    gemm_group.add_argument(
        "--num_out_buffers",
        type=int,
        default=64,
        help="Number of Output Buffer rows (Reuse) (default: 64)"
    )
    gemm_group.add_argument(
        "--memory_data_width",
        type=int,
        default=32,
        help="Width of Data Memory in bits (default: 32)"
    )
    gemm_group.add_argument(
        "--mx_block_size",
        type=int,
        choices=[1 << exponent for exponent in range(1, 11)],
        default=32,
        help="Input bytes per scale (powers of two from 2 to 1024; default 32)."
    )

    multictx_group = parser.add_argument_group("Multi-Context Options")
    multictx_group.add_argument(
        "--num_jobs",
        type=int,
        default=0,
        help="Generate a multi-context job sequence of this many jobs into multicontext/ (default: 0, disabled)"
    )
    multictx_group.add_argument(
        "--output",
        type=str,
        choices=["FP32", "BF16", "MXFP8", "MXFP8ALT", "MXFP4"],
        default="FP32",
        help="Output format of the multi-context jobs (default: FP32)"
    )
    multictx_group.add_argument(
        "--l1_kib",
        type=int,
        default=128,
        help="L1 size in KiB, double-buffered across contexts (default: 128)"
    )

    args = parser.parse_args()

    # Set global flags
    utils.PRINT_ENABLED = args.print
    utils.DEBUG = args.debug
    mxcore_gemm_functions.MEMORY_EXPORT = args.memory_export

    if args.num_jobs > 0:
        multictx_name = (f"{args.data_type}_VS{args.mxdotp_vector_size}_MX{args.num_mx_units}_O{args.num_out_buffers}"
                         f"_M{args.gemm_mdim}_K{args.gemm_kdim}_N{args.gemm_ndim}_BS{args.mx_block_size}"
                         f"_{args.output}_P{int(args.preload)}_J{args.num_jobs}")
        multictx_jobs = [dict(data_type=args.data_type, mdim=args.gemm_mdim, kdim=args.gemm_kdim, ndim=args.gemm_ndim,
                              output=args.output, preload=args.preload, seed=args.main_seed + j)
                         for j in range(args.num_jobs)]
        gemm_mxcore_multi_job_gen(
            multictx_jobs,
            multictx_name,
            folder_path=args.testvector_path,
            l1_kib=args.l1_kib,
            mxdotp_vector_size=args.mxdotp_vector_size,
            num_mx_units=args.num_mx_units,
            num_out_buffers=args.num_out_buffers,
            memory_data_width=args.memory_data_width,
            block_size=args.mx_block_size,
        )
        raise SystemExit(0)

    gemm_mxcore_vector_gen(
        folder_path=args.testvector_path,
        data_type=args.data_type,
        seed=args.main_seed,
        acc_data_type=args.acc_data_type,
        fp9_scale_range=args.scale,
        set_max_fp9=args.set_max_fp9,
        set_min_fp9=args.set_min_fp9,
        is_fp32_subnormal=args.fp32_subnormal,
        force_fp32=args.force_fp32,
        exponent_range_fp32=args.exponent_range_fp32,
        force_output_zero=args.force_output_zero,
        mdim=args.gemm_mdim,
        kdim=args.gemm_kdim,
        ndim=args.gemm_ndim,
        mxdotp_vector_size=args.mxdotp_vector_size,
        num_mx_units=args.num_mx_units,
        num_out_buffers=args.num_out_buffers,
        memory_data_width=args.memory_data_width,
        block_size=args.mx_block_size,
        use_external_data=args.use_external_data,
        preload=args.preload
    )
