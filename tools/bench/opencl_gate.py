"""Exercise the Xe2 gate, publish and attention weights at every finite binary16 input."""
import ctypes
import pathlib
import sys

import numpy as np

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import opencl_gemm as cl

ROOT = pathlib.Path(__file__).resolve().parents[2]
PROBE = """
__attribute__((intel_reqd_sub_group_size(16)))
kernel void gemm(global ushort8 *out) {
    uint i = get_global_id(0);
    ushort8 bits = (ushort)(8*i) + (ushort8)(0,1,2,3,4,5,6,7);
    float8 x = convert_float8(as_half8(bits));
    float8 ref;
    for (int j = 0; j < 8; ++j) ref[j] = gate_1(x[j]);
    out[i] = as_ushort8(convert_half8_rte(ref));
    out[i+8192] = as_ushort8(convert_half8_rte(gate_8(x)));
    out[i+16384] = as_ushort8(convert_half8_rte(e4m3_8(ref)));
    out[i+24576] = as_ushort8(gate_publish8(x));
    out[i+32768] = as_ushort8(convert_half8_rte(e4m3_8(x)));
    out[i+40960] = as_ushort8(publish_half8(as_half8(bits)));
    float8 affine = clamp(x * 0.044921875f + 1.30078125f, 1.03125f, 1.5693359375f);
    ushort8 weight = as_ushort8(convert_half8_rte(affine));
    out[i+49152] = (weight << (ushort)5) + (ushort)0x8000;
    out[i+57344] = as_ushort8(window_weight_h8(x));
}
"""


def require(status, operation):
    if status:
        raise RuntimeError(f"{operation} failed with OpenCL status {status}")


def check():
    device, context = cl.device_and_context()
    err = cl.I()
    queue = cl.CL.clCreateCommandQueue(context, device, 0, ctypes.byref(err))
    require(err.value, "clCreateCommandQueue")
    source = (ROOT / "src/engine/opencl/xe2_kernels.cl").read_text(encoding="utf8")
    source = source[:source.index("inline float vit_weight_1")] + PROBE
    results = np.empty((8, 65536), np.uint16)
    output = cl.V(cl.CL.clCreateBuffer(context, cl.WRITE_ONLY, results.nbytes, None, ctypes.byref(err)))
    require(err.value, "clCreateBuffer")
    finite = np.isfinite(np.arange(65536, dtype=np.uint16).view(np.float16))
    for flags in ("-cl-intel-256-GRF-per-thread", "-cl-intel-enable-auto-large-GRF-mode"):
        for mode in ("", " -DNO_E4M3=1"):
            options = flags + mode
            kernel = cl.compile_kernel(context, device, source, options)
            require(cl.CL.clSetKernelArg(kernel, 0, ctypes.sizeof(cl.V), ctypes.byref(output)),
                    "clSetKernelArg")
            require(cl.CL.clEnqueueNDRangeKernel(queue, kernel, 1, None, ctypes.byref(cl.S(8192)),
                                                 ctypes.byref(cl.S(16)), 0, None, None),
                    "clEnqueueNDRangeKernel")
            require(cl.CL.clEnqueueReadBuffer(queue, output, 1, 0, results.nbytes,
                                              results.ctypes.data, 0, None, None), "clEnqueueReadBuffer")
            for i, label in [(0, "gate"), (2, "published gate"), (4, "half publish"),
                             (6, "window weight")]:
                bad = np.flatnonzero(finite & (results[i] != results[i + 1]))
                print(f"{options} {label}: {bad.size}/{finite.sum()} mismatches")
                if bad.size:
                    raise AssertionError(f"{label} differs for half inputs {bad[:8]}")


if __name__ == "__main__":
    check()
