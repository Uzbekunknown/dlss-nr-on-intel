#!/usr/bin/env python3
"""
xmxres — the device-resident runtime: buffers that persist, dispatches that batch.

`xmx.py` runs one GEMM per submit and hands the result back to the host, which is
why the XMX path does not beat a good CPU BLAS: a 720p frame moves 16.46 GB across
the boundary and 62x the kernel's own time goes into the trip
(`notes/phase11-what-is-left.md`, `notes/phase13-torch-and-blas.md`).

Here the operands are device buffers addressed by pointer, the elementwise passes
run on the GPU too, and a whole chain records into one command buffer with a single
fence at the end. Because the APU's memory is shared and HOST_CACHED, a buffer's
contents are also a numpy array — `Buffer.view()` — so feeding an input or reading
an output is an address, not a transfer.

    rt = Runtime()
    a = rt.buffer_from(activations)          # float32, on device
    rt.begin()
    rt.to_half(a, a16, n)
    rt.gemm(a16, w16, out, M, N, K)
    rt.submit()
"""
from __future__ import annotations

import contextlib
import ctypes
import os
import pathlib

import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
IMAGE_SHADERS = ("image_preprocess.spv", "image_compose.spv", "image_stats.spv", "image_history.spv")
TM, TN, TK = 8, 16, 16

(E4M3, GATE, HALF, TO_HALF, SCALE, RESIDUAL, FROM_HALF, PARTITION, REVERSE, ADD_BIAS,
 SPLIT_HEADS, MERGE_HEADS, POOL2, UPSAMPLE2, SCALE_CHANNEL, ADD, PAD_END,
 GATE_E4M3_HALF, E4M3_HALF, GATE_HALF, UPSAMPLE_MERGE, UPSAMPLE_ADD, POOL2_SKIP) = range(23)
COSINE_PUBLISH, SOFTMAX, VIT_SOFTMAX = 0, 1, 6

# GEMM epilogues, applied to the accumulator on its way out of the kernel
EPI_NONE, EPI_E4M3, EPI_GATE, EPI_GATE_E4M3, EPI_HALF = 0, 1, 2, 3, 4


def _reads(a_half=False, b_half=False):
    """Operand width bits: 15 marks `a` as float16, 16 marks `b`."""
    return (0x8000 if a_half else 0) | (0x10000 if b_half else 0)


def _publish(epilogue, narrow):
    """The publish half of a pass's flags: bits 8-11 the epilogue, bit 12 a half output.

    Every shader reads the same layout, so a pass that ends in a publish never needs a
    second dispatch over the same buffer to apply it.
    """
    return (int(epilogue) << 8) | (0x1000 if narrow else 0)

_lib = None


class DeviceLost(RuntimeError):
    """`VK_ERROR_DEVICE_LOST`: the device went away under this process, normally the
    driver resetting a hung GPU.

    Unlike every other failure here it is final. Each later submit on this device fails
    the same way, so a caller should stop rather than retry; a new process gets a new
    device.
    """


def failure(lib, call):
    """The exception for a call that returned an error, told apart by the library's own
    record of a lost device rather than by the text of the message."""
    message = f"{call}: {lib.xmx_error().decode()}"
    return DeviceLost(message) if lib.xmx_device_lost() else RuntimeError(message)


def _load():
    global _lib
    if _lib is not None:
        return _lib
    import xmx
    lib = xmx._load()                      # shares the instance, device and queue
    for name, args in (
            ("xmx_res_init", [ctypes.c_char_p] * 6),
            ("xmx_buf_create", [ctypes.c_ulonglong]),
            ("xmx_buf_create_kind", [ctypes.c_ulonglong, ctypes.c_int]),
            ("xmx_buf_host_visible", [ctypes.c_int]),
            ("xmx_external_available", []),
            ("xmx_device_ids", [ctypes.c_void_p]),
            ("xmx_buf_import_win32", [ctypes.c_uint, ctypes.c_ulonglong,
                                     ctypes.c_ulonglong, ctypes.c_ulonglong, ctypes.c_uint]),
            ("xmx_sem_import_win32", [ctypes.c_uint, ctypes.c_ulonglong]),
            # Linux: a Vulkan client's exports by their file descriptors, libxmx's from the call on.
            ("xmx_buf_import_fd", [ctypes.c_int, ctypes.c_ulonglong, ctypes.c_ulonglong, ctypes.c_uint]),
            ("xmx_sem_import_fd", [ctypes.c_int]),
            ("xmx_sem_destroy", [ctypes.c_int]),
            ("xmx_external_acquire", [ctypes.c_int] * 3),
            ("xmx_external_release", [ctypes.c_int] * 3),
            # A D3D12 client (nr_gpu_transport.py, protocol 3): its buffers, its fence, and the
            # fence's values.
            ("xmx_device_luid", [ctypes.c_void_p]),
            ("xmx_buf_import_d3d12", [ctypes.c_uint, ctypes.c_ulonglong, ctypes.c_ulonglong]),
            ("xmx_sem_import_d3d12", [ctypes.c_uint, ctypes.c_ulonglong]),
            ("xmx_sem_wait", [ctypes.c_int, ctypes.c_ulonglong, ctypes.c_ulonglong]),
            ("xmx_sem_value", [ctypes.c_int, ctypes.POINTER(ctypes.c_ulonglong)]),
            ("xmx_sem_pass", [ctypes.c_int, ctypes.c_ulonglong, ctypes.c_ulonglong]),
            ("xmx_external_acquire_at", [ctypes.c_int] * 3 + [ctypes.c_ulonglong]),
            ("xmx_external_release_at", [ctypes.c_int] * 3 + [ctypes.c_ulonglong, ctypes.c_ulonglong,
                                                              ctypes.c_char_p, ctypes.c_uint]),
            ("xmx_image_pipeline_init", [ctypes.c_char_p]),
            ("xmx_rec_image_pipeline", [ctypes.c_int, ctypes.c_void_p] + [ctypes.c_uint] * 4),
            ("xmx_buf_zero", [ctypes.c_int]),
            ("xmx_staging_mode", []),
            ("xmx_buf_upload", [ctypes.c_int, ctypes.c_void_p,
                               ctypes.c_ulonglong, ctypes.c_ulonglong]),
            ("xmx_buf_download", [ctypes.c_int, ctypes.c_void_p,
                                 ctypes.c_ulonglong, ctypes.c_ulonglong]),
            ("xmx_buf_destroy", [ctypes.c_int]),
            ("xmx_begin", []),
            ("xmx_abort", []),
            ("xmx_sync", [ctypes.c_int]),
            ("xmx_specialize", [ctypes.c_uint]),
            ("xmx_staged_partial", [ctypes.c_uint]),
            ("xmx_staged32", [ctypes.c_uint]),
            ("xmx_staged32_calls", []),
            ("xmx_staged_calls", []),
            ("xmx_prefer_tiled", []),
            ("xmx_opencl_mode", []),
            ("xmx_prefer_tiled_set", [ctypes.c_uint]),
            ("xmx_shape_unoffered", []),
            ("xmx_staged32_init", [ctypes.c_char_p, ctypes.c_char_p]),
            ("xmx_staged_wide_init", [ctypes.c_char_p]),
            ("xmx_rows_init", [ctypes.c_char_p]),
            ("xmx_specialized_count", []),
            ("xmx_specialization", []),
            ("xmx_graph_capture", []),
            ("xmx_graph_run", [ctypes.c_int]),
            ("xmx_graph_destroy", [ctypes.c_int]),
            ("xmx_rec_copy", [ctypes.c_int] * 2 + [ctypes.c_ulonglong] * 3),
            ("xmx_submit", []),
            ("xmx_rec_gemm", [ctypes.c_int] * 3 + [ctypes.c_uint] * 14),
            ("xmx_rec_gemm_residual", [ctypes.c_int] * 5 + [ctypes.c_uint] * 4),
            ("xmx_rec_gemm_window_residual", [ctypes.c_int] * 5 + [ctypes.c_uint] * 8),
            ("xmx_window_init", [ctypes.c_char_p, ctypes.c_uint]),
            ("xmx_rec_gemm_qkv", [ctypes.c_int] * 6 + [ctypes.c_uint] * 5),
            ("xmx_rec_gemm_qkv_window", [ctypes.c_int] * 6 + [ctypes.c_uint] * 9),
            ("xmx_rec_gemm_dual", [ctypes.c_int] * 4 + [ctypes.c_uint] * 3),
            ("xmx_ffn_init", [ctypes.c_char_p]),
            ("xmx_rec_ffn", [ctypes.c_int] * 6 + [ctypes.c_uint] * 5),
            ("xmx_rec_ffn_merge", [ctypes.c_int] * 7 + [ctypes.c_uint] * 4),
            ("xmx_rec_ffn_stem", [ctypes.c_int] * 6 + [ctypes.c_uint] * 2),
            ("xmx_rec_gemm_window_residual_pool", [ctypes.c_int] * 6 + [ctypes.c_uint] * 8),
            ("xmx_window_block_init", [ctypes.c_char_p]),
            ("xmx_window_block_wide_init", [ctypes.c_char_p, ctypes.c_char_p]),
            ("xmx_window_block_wide_ok", []),
            ("xmx_rec_window_block", [ctypes.c_int] * 8 + [ctypes.c_uint] * 6),
            ("xmx_rec_window_block_wide", [ctypes.c_int] * 7 + [ctypes.c_uint] * 7),
            ("xmx_global_attention_init", [ctypes.c_char_p]),
            ("xmx_rec_global_attention", [ctypes.c_int] * 4 + [ctypes.c_uint] * 3),
            ("xmx_rec_unary2", [ctypes.c_uint] + [ctypes.c_int] * 5
             + [ctypes.c_uint, ctypes.c_uint, ctypes.c_float] + [ctypes.c_uint] * 5),
            ("xmx_rec_window_attention", [ctypes.c_int] * 5 + [ctypes.c_uint] * 3),
            ("xmx_rec_unary", [ctypes.c_uint] + [ctypes.c_int] * 4
             + [ctypes.c_uint, ctypes.c_uint, ctypes.c_float] + [ctypes.c_uint] * 5),
            ("xmx_rec_row", [ctypes.c_uint] + [ctypes.c_int] * 4 + [ctypes.c_uint] * 5
             + [ctypes.c_float]),
            ("xmx_profile", [ctypes.c_int]),
            ("xmx_rec_history", [ctypes.c_int] * 3 + [ctypes.c_uint] * 5),
            ("xmx_device_lost", []),
            ("xmx_driver", []),
            ("xmx_buf_mark_e4m3", [ctypes.c_int]),
            ("xmx_e4m3_weights", []),
            ("xmx_buf_mark_by_column", [ctypes.c_int]),
            ("xmx_weights_by_column", []),
            ("xmx_fused_by_column", []),
            ("xmx_e4m3_magic", []),
            ("xmx_ffn_in_regs", []),
            ("xmx_ffn_direct_epi", []),
            ("xmx_staged_window_packed", []),
            ("xmx_vec4_stores", []),
            ("xmx_staged_wide", []),
            ("xmx_image_divide_f64", []),
            # A frame's commands in one submission (Runtime.batch_*), 2026-11-26.
            ("xmx_batch_cut", []),
            ("xmx_batch_graph", [ctypes.c_int]),
            ("xmx_batch_submit", [ctypes.c_int, ctypes.c_ulonglong, ctypes.c_int, ctypes.c_ulonglong]),
            ("xmx_rec_external", [ctypes.c_int] * 3 + [ctypes.c_ulonglong, ctypes.c_char_p, ctypes.c_uint]),
            ("xmx_rec_timestamp", [ctypes.c_int]),
            ("xmx_timestamps", [ctypes.POINTER(ctypes.c_double), ctypes.c_int]),
            # The GPU path's frame in C (FrameArgs, FrameResult).
            ("xmx_frame_run", [ctypes.c_void_p, ctypes.c_void_p]),
            ("xmx_frame_second", [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]),
            ("xmx_frame_sizes", []),
            # The steady frame's pipe in C (ServeArgs), 2026-11-28.
            ("xmx_serve", [ctypes.c_void_p]),
            ("xmx_serve_frame", [ctypes.c_void_p]),
            ("xmx_serve_sizes", [])):
        getattr(lib, name).argtypes = args
        getattr(lib, name).restype = ctypes.c_int
    lib.xmx_buf_ptr.argtypes = [ctypes.c_int]
    lib.xmx_buf_ptr.restype = ctypes.c_void_p
    lib.xmx_buf_address.argtypes = [ctypes.c_int]
    lib.xmx_buf_address.restype = ctypes.c_ulonglong
    lib.xmx_buf_bytes.argtypes = [ctypes.c_int]
    lib.xmx_buf_bytes.restype = ctypes.c_ulonglong
    lib.xmx_buf_total_bytes.argtypes = []
    lib.xmx_buf_total_bytes.restype = ctypes.c_ulonglong
    lib.xmx_profile_reset.argtypes = []
    lib.xmx_profile_reset.restype = None
    lib.xmx_profile_ms.argtypes = [ctypes.c_uint]
    lib.xmx_profile_ms.restype = ctypes.c_double
    lib.xmx_profile_count.argtypes = [ctypes.c_uint]
    lib.xmx_profile_count.restype = ctypes.c_uint
    lib.xmx_profile_each_count.argtypes = []
    lib.xmx_profile_each_count.restype = ctypes.c_uint
    lib.xmx_profile_each_ms.argtypes = [ctypes.c_uint]
    lib.xmx_profile_each_ms.restype = ctypes.c_double
    lib.xmx_profile_each_kind.argtypes = [ctypes.c_uint]
    lib.xmx_profile_each_kind.restype = ctypes.c_uint
    # The shader paths take an environment override so a variant can be measured
    # against the shipped one without editing the tree.
    spv = [os.environ.get(name) or str(ROOT / "work" / default)
           for name, default in (("XMX_GEMM_SPV", "gemm_resident.spv"),
                                 ("XMX_UNARY_SPV", "resident.spv"),
                                 ("XMX_ROW_SPV", "attention.spv"),
                                 ("XMX_HISTORY_SPV", "history.spv"),
                                 ("XMX_TILED_SPV", "gemm_tiled.spv"),
                                 ("XMX_STAGED_SPV", "gemm_staged.spv"))]
    if lib.xmx_res_init(*[p.encode() for p in spv]) != 0:
        raise failure(lib, "xmx_res_init")
    small = [os.environ.get(name) or str(ROOT / "work" / default)
             for name, default in (("XMX_STAGED32_SPV", "gemm_staged32.spv"),
                                   ("XMX_STAGED32_DEEP_SPV", "gemm_staged32_deep.spv"))]
    if lib.xmx_staged32_init(*[p.encode() for p in small]) != 0:
        raise failure(lib, "xmx_staged32_init")
    wide = os.environ.get("XMX_STAGED_WIDE_SPV") or str(ROOT / "work" / "gemm_staged_wide.spv")
    if lib.xmx_staged_wide_init(wide.encode()) != 0:
        raise failure(lib, "xmx_staged_wide_init")
    rows = os.environ.get("XMX_ROWS_SPV") or str(ROOT / "work" / "attention_rows.spv")
    if lib.xmx_rows_init(rows.encode()) != 0:
        raise failure(lib, "xmx_rows_init")
    _lib = lib
    return lib


def align(value, multiple):
    return -(-value // multiple) * multiple


# Intel's Windows driver, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS: where the GPU image path was
# proved byte for byte against the CPU's (notes/gpu-frame-path-20261013.md). Mesa lowers
# OpFDiv to a reciprocal and a multiply, and there preparation lands one float32 ulp off and
# composition up to 0.00049 (HANDOFF archive, 2026-10-14), so the path's parity tests hold the bytes
# on this driver alone. The path is off by default on every driver.
INTEL_WINDOWS_DRIVER = 5


def image_divide_f64(lib=None):
    """Whether the GPU image path takes its shaders' `_f64` builds, their division through
    double (libxmx `xmx_image_divide_f64`: Mesa's ANV with shaderFloat64, where the float
    division's correction is not kept exact; `XMX_IMAGE_DIVIDE_F64`)."""
    query = getattr(lib or _load(), "xmx_image_divide_f64", None)
    return bool(query is not None and query())


# The image shaders with a division, and their builds that divide through double.
IMAGE_F64 = {"image_preprocess.spv": "image_preprocess_f64.spv",
             "image_compose.spv": "image_compose_f64.spv",
             "image_history.spv": "image_history_f64.spv"}


def image_shader(name, lib):
    """The build of the image shader `name` the device behind `lib` runs, under `work/`; a
    stand-in runtime without one (the host-side tests') takes the float build."""
    if lib is not None and image_divide_f64(lib):
        name = IMAGE_F64.get(name, name)
    return ROOT / "work" / name


def image_path_exact(lib=None):
    """Whether the GPU image path's bytes are held to the CPU's on this device: on Intel's
    Windows driver, where they were proved first, and on Mesa with its division through double
    (`image_divide_f64`), from 2026-11-22. The daemon takes the path by default on Linux there."""
    lib = lib or _load()
    return lib.xmx_driver() == INTEL_WINDOWS_DRIVER or image_divide_f64(lib)


IMAGE_PATH_EXACT_ONLY = ("the GPU image path is held to the CPU's bytes on Intel's Windows driver "
                         "and on Mesa with its division through double; on this device it is not "
                         "(xmxres.image_path_exact)")


# what a buffer is for, which decides where it lives
GRAPH, HOST_READ, HOST_WRITE = 0, 1, 2
DEVICE = 3  # device-local and deliberately unmapped, including on shared-memory GPUs


class Buffer:
    """A device buffer, addressable as a numpy array when the host can see it.

    `kind` says what it is for. `HOST_READ` and `HOST_WRITE` are the buffers the host
    touches — always mapped, cached for reading. `GRAPH` follows the device: mapped where
    the host can see the card's memory, device-local and **unmapped** where it cannot, and
    then `view()` refuses rather than handing back memory the device will not see.

    That refusal is the point. The alternative — a host shadow that someone must remember
    to upload — was tried by somebody else's port of this and produced frames rendered from
    data that never left the host, with no error anywhere. A buffer either is addressable or
    says so.
    """

    __slots__ = ("id", "nbytes", "kind", "_lib", "e4m3", "by_column")

    def __init__(self, nbytes, kind=GRAPH):
        self._lib = _load()
        self.id = self._lib.xmx_buf_create_kind(int(nbytes), int(kind))
        if self.id < 0:
            raise failure(self._lib, "xmx_buf_create")
        self.nbytes = int(nbytes)
        self.kind = int(kind)
        self.e4m3 = False   # E4M3 bytes, a GEMM's B only (Runtime.buffer_e4m3)
        self.by_column = False   # cols x inner, a GEMM's B only (Runtime.weight)

    @property
    def mapped(self):
        return bool(self._lib.xmx_buf_host_visible(self.id))

    @classmethod
    def import_win32(cls, pid, handle, nbytes, allocation_size, memory_type):
        """Import a same-device dedicated GPU allocation; ownership stays explicit."""
        obj=cls.__new__(cls)
        obj._lib=_load()
        obj.nbytes,obj.kind,obj.e4m3,obj.by_column=int(nbytes),DEVICE,False,False
        obj.id=obj._lib.xmx_buf_import_win32(int(pid),int(handle),int(nbytes),
                                            int(allocation_size),int(memory_type))
        if obj.id<0: raise failure(obj._lib,"xmx_buf_import_win32")
        return obj

    @classmethod
    def import_fd(cls, fd, nbytes, allocation_size, memory_type):
        """Linux: import a same-device dedicated allocation by the file descriptor of its OPAQUE_FD
        export. The descriptor is libxmx's from this call on: kept by the import, or closed."""
        obj=cls.__new__(cls)
        obj._lib=_load()
        obj.nbytes,obj.kind,obj.e4m3,obj.by_column=int(nbytes),DEVICE,False,False
        obj.id=obj._lib.xmx_buf_import_fd(int(fd),int(nbytes),int(allocation_size),int(memory_type))
        if obj.id<0: raise failure(obj._lib,"xmx_buf_import_fd")
        return obj

    @classmethod
    def import_d3d12(cls, pid, handle, nbytes):
        """Import the first `nbytes` of a shared committed D3D12 buffer, unmapped."""
        obj=cls.__new__(cls)
        obj._lib=_load()
        obj.nbytes,obj.kind,obj.e4m3,obj.by_column=int(nbytes),DEVICE,False,False
        obj.id=obj._lib.xmx_buf_import_d3d12(int(pid),int(handle),int(nbytes))
        if obj.id<0: raise failure(obj._lib,"xmx_buf_import_d3d12")
        return obj

    @property
    def address(self):
        """Device address for GPU-only image passes; this never maps pixels on the host."""
        address = self._lib.xmx_buf_address(self.id)
        if not address:
            raise RuntimeError("device buffer is not live")
        return address

    def view(self, dtype=np.float32, shape=None):
        pointer = self._lib.xmx_buf_ptr(self.id)
        if not pointer:
            raise RuntimeError(
                "this buffer is in device memory the host cannot address: use upload() or "
                "download(), or a HOST_READ/HOST_WRITE buffer the graph copies through")
        count = self.nbytes // np.dtype(dtype).itemsize
        array = np.ctypeslib.as_array(
            ctypes.cast(pointer, ctypes.POINTER(ctypes.c_uint8)), shape=(self.nbytes,))
        array = array.view(dtype)[:count]
        return array if shape is None else array[:int(np.prod(shape))].reshape(shape)

    def upload(self, array, offset=0):
        """Host data into this buffer: a memcpy when mapped, a staged copy when not."""
        array = np.ascontiguousarray(array)
        if self._lib.xmx_buf_upload(self.id, array.ctypes.data, int(offset),
                                    int(array.nbytes)) != 0:
            raise failure(self._lib, "xmx_buf_upload")
        return self

    def download(self, dtype=np.float32, count=None, offset=0):
        out = np.empty(count if count is not None
                       else self.nbytes // np.dtype(dtype).itemsize, dtype)
        if self._lib.xmx_buf_download(self.id, out.ctypes.data, int(offset),
                                      int(out.nbytes)) != 0:
            raise failure(self._lib, "xmx_buf_download")
        return out

    def download_into(self, target, offset=0):
        """Read final wire bytes into a reusable writable buffer, without another image copy."""
        view = memoryview(target).cast("B")
        if view.readonly or not view.contiguous or not len(view):
            raise ValueError("download target must be nonempty writable contiguous bytes")
        if offset < 0 or offset > self.nbytes or len(view) > self.nbytes - offset:
            raise ValueError("download range exceeds device buffer")
        storage = (ctypes.c_uint8 * len(view)).from_buffer(view)
        if self._lib.xmx_buf_download(self.id, ctypes.cast(storage, ctypes.c_void_p),
                                     int(offset), len(view)):
            raise failure(self._lib, "xmx_buf_download")
        return view

    def zero(self):
        # the library decides how: a memset when mapped, a recorded fill when not, because
        # the scratch arena clears roles in the middle of the recording that will use them
        if self._lib.xmx_buf_zero(self.id) != 0:
            raise failure(self._lib, "xmx_buf_zero")
        return self

    def free(self):
        if self.id >= 0:
            if self._lib.xmx_buf_destroy(self.id):
                raise failure(self._lib, "xmx_buf_destroy")
            self.id = -1

    def __del__(self):
        try:
            self.free()
        except Exception:
            pass


def _e4m3_lookup():
    """Each half bit pattern's E4M3 byte (OCP E4M3FN: no infinities, 0x7f and 0xff NaN, and
    neither taken), or -1 where the half is no E4M3 value."""
    codes = np.arange(256, dtype=np.int64)
    exponent, mantissa = (codes >> 3) & 15, codes & 7
    value = np.where(exponent == 0, mantissa / 8.0 * 2.0 ** -6,
                     (1.0 + mantissa / 8.0) * 2.0 ** (exponent - 7.0))
    halves = np.where(codes & 0x80, -value, value).astype(np.float16)
    lookup = np.full(65536, -1, np.int16)
    taken = (codes & 0x7F) != 0x7F
    lookup[halves[taken].view(np.uint16)] = codes[taken]
    return lookup


_E4M3_LOOKUP = None


def e4m3_bytes(array):
    """`array` as half, each value's E4M3 byte, or None where one of them is no E4M3 value:
    the byte the staged loader decodes to exactly that half, ±0 included."""
    global _E4M3_LOOKUP
    if _E4M3_LOOKUP is None:
        _E4M3_LOOKUP = _e4m3_lookup()
    codes = _E4M3_LOOKUP[np.ascontiguousarray(array, dtype=np.float16).view(np.uint16)]
    return None if (codes < 0).any() else codes.astype(np.uint8)


def e4m3_codes(array):
    """A GEMM's B as an E4M3 B holds it (Runtime.buffer_e4m3): each value's byte, and each
    four columns' bytes in the order 0 2 1 3, which the staged loader decodes with a shift
    and two masks a pair (gemm_staged.comp, e4m3x4_halves). None where a value is no E4M3
    one, or the rows are not a whole number of fours."""
    array = np.asarray(array)
    codes = e4m3_bytes(array)
    if codes is None or array.ndim == 0 or array.shape[-1] % 4:
        return None
    return np.ascontiguousarray(codes.reshape(-1, 4)[:, [0, 2, 1, 3]]).reshape(codes.shape)


def _b_bytes(buffer):
    """Bytes an element of a GEMM's B: one where it holds E4M3 bytes, else two."""
    return 1 if getattr(buffer, "e4m3", False) else 2


def host_view(buffer, dtype=np.float32, shape=None, count=None):
    """Read a buffer from the host, addressable or not.

    A mapped buffer hands back its own memory, as it always did. An unmapped one — the
    graph's buffers on a card whose memory the host cannot see — is copied out through
    staging. Tests and diagnostics read buffers the graph never sends back, and should not
    have to know which kind they are holding.
    """
    if getattr(buffer, "mapped", True):
        array = buffer.view(dtype, shape)
        return array if count is None else array[:count]
    array = buffer.download(dtype, count)
    return array if shape is None else array[:int(np.prod(shape))].reshape(shape)


def host_write(buffer, array, rows=None):
    """Put host data into a buffer, addressable or not.

    `rows` is for the padded scratch layouts: the first rows of a `(padded, channels)`
    buffer are contiguous at its start, so writing them is one copy either way.
    """
    array = np.ascontiguousarray(array)
    if getattr(buffer, "mapped", True):
        if rows is None:
            buffer.view(dtype=array.dtype, shape=array.shape)[...] = array
        else:
            buffer.view(dtype=array.dtype, shape=rows)[:array.shape[0]] = array
        return buffer
    return buffer.upload(array)


def linear_grid(workgroups, limit=65535):
    """The `(x, y)` workgroup grid for `workgroups` groups of one invocation each.

    A device takes at most `maxComputeWorkGroupCount` groups in a dimension - 65535 on everything
    that matters - and a per-pixel image pass at 4K is 7 million invocations, or 110 000 groups at
    64 to a group. `xmx_rec_image_pipeline` refused that outright ("image dispatch exceeds device
    limits"), which is why an earlier pixel ceiling sat at 1 << 22: 65535 x 64 = 4 194 240. The
    image shaders turn a two-dimensional group id back into the same linear index the one-
    dimensional form used, so a dispatch that fits is unchanged and one that does not simply has
    more rows.
    """
    if workgroups <= limit:
        return int(workgroups), 1
    return int(limit), int((workgroups + limit - 1) // limit)


class ImagePipeline:
    """A cached image compute pipeline on the resident device.

    Call record between Runtime.begin and submit/capture. Buffer addresses and their
    layouts belong to the typed image wrappers; referenced buffers must remain alive.
    Pipelines are cached for the lifetime of the shared resident runtime.
    """
    def __init__(self, path):
        self._lib = _load()
        self.id = self._lib.xmx_image_pipeline_init(os.fsencode(path))
        if self.id < 0:
            raise failure(self._lib, "xmx_image_pipeline_init")

    def record(self, push, gx, gy=1, gz=1):
        if isinstance(push, (bytes, bytearray, memoryview)):
            data = bytes(push)
            storage = ctypes.create_string_buffer(data)
            pointer, count = ctypes.cast(storage, ctypes.c_void_p), len(data)
        else:
            storage = push
            pointer, count = ctypes.cast(ctypes.byref(storage), ctypes.c_void_p), ctypes.sizeof(storage)
        if self._lib.xmx_rec_image_pipeline(self.id, pointer, count, int(gx), int(gy), int(gz)):
            raise failure(self._lib, "xmx_rec_image_pipeline")


class CommandGraph:
    """Replayable commands. Referenced buffers must outlive this object."""

    def __init__(self, lib):
        self._lib = lib
        self.id = lib.xmx_graph_capture()
        if self.id < 0:
            raise failure(lib, "xmx_graph_capture")

    def run(self):
        passes = self._lib.xmx_graph_run(self.id)
        if passes < 0:
            raise failure(self._lib, "xmx_graph_run")
        return passes

    def free(self):
        if self.id >= 0:
            if self._lib.xmx_graph_destroy(self.id):
                raise failure(self._lib, "xmx_graph_destroy")
            self.id = -1

    def __del__(self):
        try:
            self.free()
        except Exception:
            pass


class ScratchArena:
    """Plan shared scratch by role, then freeze sizes before commands are recorded.

    Blocks run sequentially and may share each role's storage. Input, output and
    encoder skips belong to the frame separately. Unused roles allocate no memory.

    Every block plans every buffer its recorders might use, and which ones they do
    use depends on the switches in force: the fused paths never touch the float32
    scores, the half probabilities or the float32 QKV projection, and those are the
    largest buffers in the frame. `discover()` records once with a stand-in address
    for each role and sizes the role by the buffers that recording touched — 2.2 GiB
    of scratch at 1920x1088 became under half a gigabyte.
    """

    # Within a block these roles have disjoint live intervals. Barriers already
    # separate their producers/last consumers in nr_resident. Transition scratch
    # runs between blocks and reuses those same allocations. Keep FFN residuals
    # separate: they stay live until the closing attention residual.
    ALIASES = {
        # key16 is K when the projection's own epilogue writes it: k16's role is the
        # projection's input, which other workgroups are still reading at that moment
        **dict.fromkeys(("hidden16", "proj", "key16", "attended", "attention",
                         "transition.padded", "transition.projected"), "projection"),
        **dict.fromkeys(("branch", "v16"), "branch_value"),
        **dict.fromkeys(("value16", "win16", "ffn16", "k16",
                         "transition.pooled16", "transition.projected16"), "input_key"),
        **dict.fromkeys(("heads16", "core16", "q16", "probs16", "merged16"), "query_probability"),
        **dict.fromkeys(("scores", "context", "context16", "transition.upsampled"),
                        "scores_context"),
        **dict.fromkeys(("ffn", "transition.scaled"), "residual"),
    }

    def __init__(self, runtime):
        self.runtime = runtime
        self.buffers = {}
        self.sealed = False
        self._plan_state = [False]
        # while discovering, each touched role's stand-in buffer, by role
        self._stand_ins = [None]

    def buffer(self, name, count, dtype=np.float32):
        dtype = np.dtype(dtype)
        key = (self.ALIASES[name], "bytes") if name in self.ALIASES else (name, dtype.str)
        size = int(count) * dtype.itemsize
        if key not in self.buffers:
            if self.sealed:
                raise RuntimeError(f"scratch role was not planned: {name}")
            self.buffers[key] = _ScratchBuffer(self, size)
        buffer = self.buffers[key]
        if size > buffer.nbytes:
            if self.sealed:
                raise RuntimeError(f"scratch role exceeds its plan: {name}")
            buffer.nbytes = size
        return _ScratchHandle(buffer, key, name, size, self._stand_ins)

    @contextlib.contextmanager
    def discover(self):
        """Inside, a planned buffer's `id` is its role's stand-in and marks it used; on
        leaving, every role shrinks to the largest buffer used in it — nothing, if none
        was. A recording made inside must never run: its addresses are the stand-ins'."""
        if self.sealed or self._stand_ins[0] is not None:
            raise RuntimeError("scratch discovery comes once, before the seal")
        self._stand_ins[0] = {}
        try:
            yield self
        finally:
            for stand_in in self._stand_ins[0].values():
                stand_in.free()
            self._stand_ins[0] = None
        for buffer in self.buffers.values():
            buffer.nbytes = max((size for size, used in buffer.planned if used[0]), default=0)

    def seal(self):
        self.sealed = True
        self._plan_state[0] = True

    def free(self):
        for buffer in self.buffers.values():
            buffer.free()
        self.buffers.clear()


class _ScratchBuffer:
    def __init__(self, arena, nbytes):
        # Keep no reference back to the arena, so dropping a frame releases it.
        self.runtime = arena.runtime
        self._plan_state = arena._plan_state
        self.nbytes = nbytes
        self.planned = []          # (size, [used]) for every buffer planned in this role
        self._buffer = None
        self._zero = False
        self._closed = False

    def _get(self):
        if self._closed:
            raise RuntimeError("scratch buffer is closed")
        if not self._plan_state[0]:
            raise RuntimeError("scratch plan must be sealed before allocation")
        if self._buffer is None:
            self._buffer = self.runtime.buffer(self.nbytes, np.uint8)
            if self._zero:
                self._buffer.zero()
        return self._buffer

    @property
    def id(self):
        return self._get().id

    @property
    def mapped(self):
        return self._get().mapped

    def view(self, dtype=np.float32, shape=None):
        return self._get().view(dtype, shape)

    def upload(self, array, offset=0):
        return self._get().upload(array, offset)

    def download(self, dtype=np.float32, count=None, offset=0):
        return self._get().download(dtype, count, offset)

    def zero(self):
        self._zero = True
        if self._buffer is not None:
            self._buffer.zero()
        return self

    def free(self):
        if self._buffer is not None:
            self._buffer.free()
        self._closed = True


class _ScratchHandle:
    """One planned buffer: its own name and size, its role's storage.

    References only the role and a shared cell, never the arena or its siblings, so
    nothing here forms a cycle and a dropped frame releases its memory at once."""

    __slots__ = ("_role", "_key", "name", "nbytes", "_used", "_stand_ins")

    def __init__(self, role, key, name, nbytes, stand_ins):
        self._role, self._key, self.name, self.nbytes = role, key, name, nbytes
        self._used = [False]
        self._stand_ins = stand_ins
        role.planned.append((nbytes, self._used))

    def _get(self):
        if self._stand_ins[0] is not None:
            raise RuntimeError(f"scratch {self.name} reached from the host while discovering")
        if self.nbytes > self._role.nbytes:
            raise RuntimeError(f"scratch role exceeds its plan: {self.name}")
        return self._role._get()

    @property
    def id(self):
        stand_ins = self._stand_ins[0]
        if stand_ins is None:
            return self._get().id
        self._used[0] = True
        if self._key not in stand_ins:
            stand_ins[self._key] = self._role.runtime.buffer(256, np.uint8)
        return stand_ins[self._key].id

    @property
    def mapped(self):
        return self._get().mapped

    def view(self, dtype=np.float32, shape=None):
        return self._get().view(dtype, shape)

    def upload(self, array, offset=0):
        return self._get().upload(array, offset)

    def download(self, dtype=np.float32, count=None, offset=0):
        return self._get().download(dtype, count, offset)

    def zero(self):
        self._role.zero()
        return self

    def free(self):
        self._role.free()


# The families a profiled pass can belong to; a kind is `family * 32 + subkind`, so a
# unary or row pass is attributed to the specific operation rather than to its family.
PROFILE_FAMILIES = ("gemm", "gemm tiled", "gemm staged", "unary", "row", "history", "copy",
                    "start")


_PROFILING = False


def profile(on=True):
    """Turn GPU timestamping on. Off by default and free when off."""
    global _PROFILING
    lib = _load()
    if lib.xmx_profile(1 if on else 0):
        raise RuntimeError("xmx_profile: " + lib.xmx_error().decode())
    _PROFILING = bool(on)


def profiling():
    """Whether `profile` turned the per-pass timestamps on: a profiled frame is not joined into one
    submission (`Runtime.batch_cut` refuses), since its timestamps are read per recording."""
    return _PROFILING


class FrameArgs(ctypes.Structure):
    """libxmx's `struct xmx_frame_args`: a frame of the GPU path run in C (`Runtime.frame_run`)."""
    _fields_ = [("first", ctypes.c_int), ("pre", ctypes.c_int * 2), ("post", ctypes.c_int * 2),
                ("net", ctypes.c_int), ("a", ctypes.c_int), ("b", ctypes.c_int),
                ("wait", ctypes.c_int), ("signal", ctypes.c_int),
                ("wait_value", ctypes.c_ulonglong), ("signal_value", ctypes.c_ulonglong),
                ("stamp_offset", ctypes.c_ulonglong), ("stamp_bytes", ctypes.c_uint),
                ("stamp", ctypes.c_ubyte * 64),
                ("region", ctypes.c_int), ("cut", ctypes.c_int), ("nonfinite", ctypes.c_int),
                ("change", ctypes.c_int), ("cut_count", ctypes.c_uint), ("change_count", ctypes.c_uint),
                ("cut_elements", ctypes.c_ulonglong), ("change_elements", ctypes.c_ulonglong),
                ("cut_limit", ctypes.c_double), ("temporal", ctypes.c_int),
                ("history_frames", ctypes.c_int), ("game_reset", ctypes.c_int),
                ("follow", ctypes.c_int), ("share", ctypes.c_int), ("share_count", ctypes.c_uint),
                ("share_elements", ctypes.c_ulonglong)]


class FrameResult(ctypes.Structure):
    """libxmx's `struct xmx_frame_result`."""
    _fields_ = [("status", ctypes.c_int), ("history", ctypes.c_int), ("change_exact", ctypes.c_int),
                ("stage", ctypes.c_int), ("cut", ctypes.c_double), ("change", ctypes.c_double),
                ("stamps", ctypes.c_double * 4), ("first_ms", ctypes.c_double),
                ("second_ms", ctypes.c_double)]


class ServeArgs(ctypes.Structure):
    """libxmx's `struct xmx_serve_args`: the steady frames answered off the daemon's pipe in C
    (`Runtime.serve`, `nr_gpu_transport.GPUSharedTransport.serve_c`)."""
    _fields_ = [("frame", FrameArgs), ("first", (ctypes.c_int * 2) * 2),
                ("pre", (ctypes.c_int * 2) * 2), ("post", (ctypes.c_int * 2) * 2),
                ("cut_words", ctypes.c_int), ("parity", ctypes.c_int), ("history_frames", ctypes.c_int),
                ("request", ctypes.c_ubyte * 144), ("pid", ctypes.c_uint), ("process", ctypes.c_void_p),
                ("settings", ctypes.c_void_p * 2), ("stamps", ctypes.c_longlong * 2),
                ("name", ctypes.c_void_p), ("backlog", ctypes.c_uint), ("buffer_size", ctypes.c_uint),
                ("listening", ctypes.c_void_p), ("log", ctypes.c_void_p),
                ("head", ctypes.c_char * 128), ("middle", ctypes.c_char * 192), ("newline", ctypes.c_char * 4),
                ("others", ctypes.c_void_p * 2),
                ("d3d12", ctypes.c_int), ("motion_session", ctypes.c_int), ("resets", ctypes.c_int),
                ("follow", ctypes.c_int), ("share_words", ctypes.c_int),
                ("value", ctypes.c_ulonglong), ("answered", ctypes.c_ulonglong),
                ("reason", ctypes.c_int), ("got", ctypes.c_uint),
                ("bytes", ctypes.c_ubyte * 144), ("connection", ctypes.c_void_p),
                ("served", ctypes.c_uint), ("error", ctypes.c_uint), ("result", FrameResult),
                ("last_total_ms", ctypes.c_double), ("last_prep_ms", ctypes.c_double)]


def profile_reset():
    _load().xmx_profile_reset()


def profile_each():
    """Every pass's milliseconds since the last reset, in recording order; -1 where the
    device counter wrapped. What `profile_totals` sums away."""
    lib = _load()
    return [lib.xmx_profile_each_ms(i) for i in range(lib.xmx_profile_each_count())]


def profile_each_kinds():
    """The kind of every pass `profile_each` timed, in the same order: which family —
    GEMM base, tiled or staged, unary, row — actually ran it."""
    lib = _load()
    return [lib.xmx_profile_each_kind(i) for i in range(lib.xmx_profile_each_count())]


def profile_totals():
    """Milliseconds and pass count per kind, as {(family, subkind): (ms, passes)}.

    Only kinds that actually ran appear. `start` is the zero point of the first frame
    recorded and is not a pass, so it is dropped."""
    lib = _load()
    out = {}
    for kind in range(256):
        passes = lib.xmx_profile_count(kind)
        if not passes:
            continue
        family, sub = PROFILE_FAMILIES[kind // 32], kind % 32
        if family == "start":
            continue
        out[(family, sub)] = (lib.xmx_profile_ms(kind), passes)
    return out


class Runtime:
    """Records a chain of GPU passes and submits it once."""

    def __init__(self):
        self.lib = _load()
        self.recorded = 0
        self.fuse_qk = os.environ.get("NR_FUSE_QK", "1") != "0"
        self.batch_ffn = os.environ.get("NR_BATCH_FFN", "1") != "0"
        # On since 2026-09-25: the features are built as half, in the mapped input itself
        # (`ResidentFrame.input_view`), so the GPU's to_half pass and the host's copy both
        # go. The same bytes (test_input_fp16.py); NR_INPUT_FP16=0 is the float32 input.
        self.input_fp16 = os.environ.get("NR_INPUT_FP16", "1") != "0"
        # On since 2026-09-25: the last GEMM stores only the four useful head columns, so
        # the host reads 4 of 16 — 3.6 -> 0.75 ms at 1280x720, 4 ms of the frame, the same
        # bytes (notes/improve-compact-io.md). NR_COMPACT_HEAD=0 is the old sixteen.
        self.compact_head = os.environ.get("NR_COMPACT_HEAD", "1") != "0"
        # ProjectsCodex's fusions (notes/improve-fusions.md). On by default where they
        # were measured exact; each keeps its two-pass path behind a switch.
        self.fuse_residual = os.environ.get("NR_FUSE_RESIDUAL", "1") != "0"
        self.fuse_window_residual = os.environ.get("NR_FUSE_WINDOW_RESIDUAL", "1") != "0"
        self.fuse_window_attention = os.environ.get("NR_FUSE_WINDOW_ATTENTION", "1") != "0"
        # The head merge folded into the fused attention's store: Codex's
        # NR_FUSE_ATTENTION_MERGE, which it left off and unmeasured. Measured here,
        # bit-identical and 3.6-4.4 % of the frame at 720p.
        self.fuse_attention_merge = os.environ.get("NR_FUSE_ATTENTION_MERGE", "1") != "0"
        # Q/K normalised and V published in the QKV projection's own epilogue, so the
        # float32 projection never goes to memory (qkv_epilogue.glsl). On everywhere: it
        # is 22 % of a 720p frame (`notes/improve-qkv-epilogue.md`), and 143 -> 257 ms of
        # graph at 1344x768 when it is off.
        #
        # Fusing moves the epilogue's writes into the projection's own dispatch, and the
        # projection's input shares a scratch-arena role with `k16`; HANDOFF.md records
        # that the role table was built for passes that finish before the next starts, and
        # this one does not. The epilogue therefore writes K to `key16` instead.
        #
        # This was off on Windows for a while, after horizontal bands on the B580, and
        # that is withdrawn: the bands were the probe resetting the graph's Vulkan state
        # in the daemon's own process (fixed - the probe runs in a child now), and every
        # frame measured since is clean with this on, including with the NumPy host
        # passes. The owner measured the same frame byte-identical with it on and off over
        # 60 frames from three games. `test_gemm_qkv.py` does still differ by the sign of
        # a zero on that driver, with the switch on or off; -0 and +0 are equal in
        # everything downstream, and the test compares bytes deliberately, so it does not
        # implicate the fusion.
        self.qkv_epilogue = os.environ.get("NR_QKV_EPILOGUE", "1") != "0"
        # The full-resolution glue around blocks 0 and 70 in fewer passes: the stem's
        # GEMM also stores the half copy block 0's feed-forward reads, and block 70's
        # input is upsampled, scaled and merged in one pass that stores both widths.
        self.fuse_glue = os.environ.get("NR_FUSE_GLUE", "1") != "0"
        # A 32-channel block's feed-forward in one pass, the hidden layer on chip.
        self.fuse_ffn = os.environ.get("NR_FUSE_FFN", "1") != "0"
        # The branched (64-, 128- and 256-channel) blocks' feed-forwards in one fused pass a
        # block, where its fast path runs (`fuse_branched_ffn`, decided on first use).
        branched = os.environ.get("NR_FUSE_BRANCHED_FFN")
        self._fuse_branched_ffn = None if branched is None else branched != "0"
        # The window partition folded into the QKV projection's own loads.
        self.fuse_partition = os.environ.get("NR_FUSE_PARTITION", "1") != "0"
        # A decoder transition's upsample, scaled skip and add in one pass.
        self.fuse_transition = os.environ.get("NR_FUSE_TRANSITION", "1") != "0"
        # Block 70's input merged inside its fused feed-forward rather than stored twice
        # by a pass of its own for the feed-forward to read back.
        self.fuse_merge_ffn = os.environ.get("NR_FUSE_MERGE_FFN", "1") != "0"
        # Block 0's stem made inside its fused feed-forward, the same way.
        self.fuse_stem_ffn = os.environ.get("NR_FUSE_STEM_FFN", "1") != "0"
        # Block 0's output pooled and published in its window residual's own epilogue.
        self.fuse_pool = os.environ.get("NR_FUSE_POOL", "1") != "0"
        # A 32-channel window block's QKV projection, attention and output projection in
        # one pass a window, nothing in between leaving the workgroup.
        self.fuse_window_block = os.environ.get("NR_FUSE_WINDOW_BLOCK", "1") != "0"
        wide_mode = os.environ.get("NR_FUSE_WIDE_WINDOW_BLOCK", "1")
        self.fuse_wide_window_block = (
            frozenset((2, 4)) if wide_mode == "1" else
            frozenset((2,)) if wide_mode == "64" else
            frozenset((4,)) if wide_mode == "128" else
            frozenset()
        )
        # Block 70's output straight into the compact head inside that pass, never stored.
        self.fuse_head = os.environ.get("NR_FUSE_HEAD", "1") != "0"
        # A bottleneck block's QK^T, softmax, PV and head merge in one pass, no score stored.
        self.fuse_global_attention = os.environ.get("NR_FUSE_GLOBAL_ATTENTION", "1") != "0"
        # The bottleneck's weights as their E4M3 bytes where libxmx allows it, once this
        # driver has decoded every byte to its half in each staged build (_e4m3_decodes).
        self._e4m3 = bool(self.lib.xmx_e4m3_weights()) and self._e4m3_decodes()
        # The wide weights by column where libxmx says this driver reads them faster so, once
        # it has read one both ways to the same bytes in each staged build (_by_column_reads).
        self._by_column = bool(self.lib.xmx_weights_by_column()) and self._by_column_reads()

    def graph_key(self):
        return (self.lib.xmx_specialization() | (int(self.fuse_qk) << 3)
                | (int(self.batch_ffn) << 4) | (int(self.input_fp16) << 5)
                | (int(self.compact_head) << 6)
                # Bit 7 was the joint Q/K/V preparation's, removed on 2026-11-04, and is
                # left free. Bits 8 and up: ProjectsCodex keys these at 5-7, which here
                # are input_fp16, compact_head and that free bit: carried over as they
                # were, a graph captured with one setting would replay for the other, and
                # the picture would be wrong without an error anywhere.
                | (int(self.fuse_residual) << 8) | (int(self.fuse_window_residual) << 9)
                | (int(self.fuse_window_attention) << 10)
                | (int(self.fuse_attention_merge) << 11)
                | (int(self.qkv_epilogue) << 12)
                | (int(self.fuse_glue) << 13)
                | (int(self.fuse_ffn) << 14)
                | (int(self.fuse_branched_ffn) << 15)
                | (int(self.fuse_partition) << 16)
                | (int(self.fuse_transition) << 17)
                | (int(self.fuse_merge_ffn) << 18)
                | (int(self.fuse_stem_ffn) << 19)
                | (int(self.fuse_pool) << 20)
                | (int(self.fuse_window_block) << 21)
                | (int(self.fuse_head) << 22)
                | (int(self.fuse_global_attention) << 23)
                | ((1 if 2 in getattr(self, "fuse_wide_window_block", ()) else 0) << 24)
                | ((1 if 4 in getattr(self, "fuse_wide_window_block", ()) else 0) << 25))

    def scratch_key(self):
        """What decides which scratch a frame's recording touches: the switches, not the
        shader specialisation (the key's low three bits), so a frame keeps its scratch plan
        and its graphs across a change of specialisation."""
        return self.graph_key() & ~0x7

    @property
    def buffer_bytes(self):
        """Live resident buffer sizes, excluding driver allocations and host weights."""
        return self.lib.xmx_buf_total_bytes()

    # -- allocation ----------------------------------------------------

    @property
    def staging(self):
        """Whether the graph's buffers are unmapped, so the host reaches them by copies."""
        return bool(self.lib.xmx_staging_mode())

    def buffer(self, count, dtype=np.float32, kind=GRAPH):
        return Buffer(int(count) * np.dtype(dtype).itemsize, kind=kind)

    # the same two helpers as methods, for callers outside this package: `src/ref` reaches
    # a runtime through an object, not through an import path
    def read(self, buffer, dtype=np.float32, shape=None, count=None):
        return host_view(buffer, dtype, shape, count)

    def write(self, buffer, array, rows=None):
        return host_write(buffer, array, rows)

    def buffer_from(self, array, dtype=np.float32, pad=0):
        """A device buffer holding `array`, optionally padded with zeros at the end."""
        array = np.ascontiguousarray(array, dtype=dtype)
        buffer = Buffer((array.size + int(pad)) * array.dtype.itemsize)
        if buffer.mapped:
            flat = buffer.view(dtype)
            flat[:array.size] = array.reshape(-1)
            if pad:
                flat[array.size:] = 0
        else:
            # the weights go up once per extent, not once per frame; a staged copy is the
            # right cost here and the only one available with no mapping
            if pad:
                buffer.zero()
            buffer.upload(array.reshape(-1))
        return buffer

    @property
    def e4m3_weights(self):
        """Whether a GEMM's B may be E4M3 bytes on this device (`xmx_e4m3_weights`,
        `XMX_E4M3_WEIGHTS`): the bottleneck keeps its weights that way where it may."""
        return self._e4m3

    def _e4m3_decodes(self):
        """Whether this driver decodes every E4M3 byte of a GEMM's B to its half: an identity
        A times a B holding all 254 values, as bytes and as half, compared bit for bit on
        each staged build that takes the bottleneck's GEMMs (64 rows; 32 rows, a 64-deep step
        and not). Once a runtime; a driver that flushed a half subnormal would fail it, and
        the bottleneck then keeps its weights as half."""
        global _E4M3_LOOKUP
        if _E4M3_LOOKUP is None:
            _E4M3_LOOKUP = _e4m3_lookup()
        values = np.flatnonzero(_E4M3_LOOKUP >= 0).astype(np.uint16).view(np.float16)
        buffers = []
        try:
            for rows, inner in ((64, 64), (64, 1024), (32, 96)):
                b = np.zeros((inner, 32), np.float16)
                b.reshape(-1)[:rows * 32] = np.resize(values, rows * 32)
                a = np.zeros((rows, inner), np.float16)
                a[:, :rows] = np.eye(rows, dtype=np.float16)
                a_buf, half_b = self.buffer_from(a, np.float16), self.buffer_from(b, np.float16)
                byte_b = self.buffer_from(e4m3_codes(b), np.uint8)
                buffers += [a_buf, half_b, byte_b]
                if self.lib.xmx_buf_mark_e4m3(byte_b.id) != 0:
                    return False
                byte_b.e4m3 = True
                outs = []
                for operand in (half_b, byte_b):
                    out = Buffer(rows * 32 * 4, kind=HOST_READ)
                    buffers.append(out)
                    self.begin()
                    self.gemm(a_buf, operand, out, rows, 32, inner)
                    self.submit()
                    outs.append(host_view(out, np.float32, count=rows * 32).copy())
                if not (np.array_equal(outs[0].view(np.uint32), outs[1].view(np.uint32))
                        and np.array_equal(outs[1], b[:rows].astype(np.float32).reshape(-1))):
                    return False
            return True
        finally:
            for buffer in buffers:
                buffer.free()

    def buffer_e4m3(self, array):
        """A GEMM's B as its E4M3 bytes, a byte an element, or None where `array` holds a
        value E4M3 cannot: the staged GEMM decodes every byte to the half `array` rounds
        to, so the GEMM's output is the half B's bit for bit (`test_gemm_e4m3.py`)."""
        codes = e4m3_codes(array) if self._e4m3 else None
        if codes is None:
            return None
        buffer = self.buffer_from(codes, np.uint8)
        if self.lib.xmx_buf_mark_e4m3(buffer.id) != 0:
            buffer.free()
            raise failure(self.lib, "xmx_buf_mark_e4m3")
        buffer.e4m3 = True
        return buffer

    @property
    def prefer_tiled(self):
        """Whether plain GEMMs go to the tiled kernel rather than the staged one
        (`xmx_prefer_tiled`, `XMX_PREFER_TILED=1`): the experimental switch for Arc A-series
        cards, the same bytes either way."""
        return bool(self.lib.xmx_prefer_tiled())

    @property
    def opencl_mode(self):
        """Active compute backend: 0 = Vulkan, 1 = OpenCL Xe2 exact, 2 = OpenCL Xe2 fast."""
        return int(self.lib.xmx_opencl_mode())

    @property
    def shape_unoffered(self):
        """Whether this device runs the network's 8x16x16 without offering it: an Arc A-series
        card (`xmx_shape_unoffered`)."""
        return bool(self.lib.xmx_shape_unoffered())

    @property
    def weights_by_column(self):
        """Whether `weight` keeps a wide matrix by column on this device
        (`xmx_weights_by_column`, `XMX_WEIGHTS_BY_COLUMN`)."""
        return self._by_column

    @property
    def fused_by_column(self):
        """Whether the fused kernels keep their weights by column in shared memory, constant 4
        of `ffn_fused.comp` and `window_block.comp` (`xmx_fused_by_column`,
        `XMX_FUSED_BY_COLUMN`): the same bytes either way, a layout per driver."""
        return bool(self.lib.xmx_fused_by_column())

    @property
    def fuse_branched_ffn(self):
        """Whether the branched blocks' per-group feed-forwards run as one fused pass a block
        (`ffn_fused.comp`), not as two grouped GEMMs (`NR_FUSE_BRANCHED_FFN=0|1`). Unset, only
        where `branched_ffn_fast` holds: the plain fused pass was slower than the two GEMMs at
        every extent but 720p, and was removed on 2026-11-04 (archive, HANDOFF until
        2026-10-07), so a driver without the fast path, Mesa's, keeps the GEMMs. Timed again
        there on 2026-12-04: a network 3-13 % slower with it at every field."""
        if self._fuse_branched_ffn is None:
            self._fuse_branched_ffn = self.branched_ffn_fast()
        return self._fuse_branched_ffn

    @fuse_branched_ffn.setter
    def fuse_branched_ffn(self, value):
        self._fuse_branched_ffn = bool(value)

    @property
    def staged_window_packed(self):
        """Whether the staged GEMM gathers its window rows on its packed loads, constant 12 of
        `gemm_staged.comp` (`xmx_staged_window_packed`, `XMX_STAGED_WINDOW_PACKED`): the only
        loader that reads an E4M3 B beside a gathered A. The same bytes either way."""
        return bool(self.lib.xmx_staged_window_packed())

    def branched_ffn_fast(self):
        """Whether the fused pass takes its fast path for the branched blocks here, as
        `xmx_rec_ffn` decides it: weights by column (constant 4), the hidden layer in registers
        (constant 9, after the fragment layout probe) and the direct epilogue (constant 11),
        which libxmx turns on for Intel's Windows driver alone."""
        if not self.fused_by_column and self.lib.xmx_ffn_in_regs() <= 0:
            return False
        path = os.environ.get("XMX_FFN_SPV") or str(ROOT / "work" / "ffn_fused.spv")
        if self.lib.xmx_ffn_init(path.encode()) != 0:
            raise RuntimeError("fused feed-forward pipeline: " + self.lib.xmx_error().decode())
        return self.lib.xmx_ffn_in_regs() > 0 and bool(self.lib.xmx_ffn_direct_epi())

    @property
    def e4m3_magic(self):
        """Whether every E4M3 publish rounds by a magic constant, constant 5 of `publish.glsl`
        (`xmx_e4m3_magic`, `XMX_E4M3_MAGIC`): the same bits either way, the faster per driver."""
        return bool(self.lib.xmx_e4m3_magic())

    def weight(self, array, *, e4m3=False, by_column=None):
        """A weight matrix as a GEMM's B, and nothing else's operand: `array` is
        (..., inner, cols), a matrix a batch item.

        Where the device reads its weights faster by column (`weights_by_column`) and the
        matrix is wider than one 32-column block, it is kept transposed, (..., cols, inner),
        and marked: every GEMM kernel then reads the same values out of it
        (`xmx_buf_mark_by_column`; the staged one a column's `inner` as consecutive bytes,
        gemm_staged.comp 0x8000000), so the GEMM's output is the by-row B's bit for bit
        (`test_gemm_by_column.py`), and any other pass handed the buffer is refused. `e4m3`
        keeps the values as E4M3 bytes where the device takes them and each is one
        (`buffer_e4m3`), else as half. `by_column` overrides the choice, for a test."""
        array = np.asarray(array)
        if by_column is None:
            by_column = (self._by_column and array.ndim >= 2 and array.shape[-1] > 32
                         and array.shape[-1] % 32 == 0 and array.shape[-2] % 32 == 0)
        stored = np.swapaxes(array, -1, -2) if by_column else array
        buffer = self.buffer_e4m3(stored) if e4m3 else None
        if buffer is None:
            buffer = self.buffer_from(stored, np.float16)
        if by_column:
            if self.lib.xmx_buf_mark_by_column(buffer.id) != 0:
                buffer.free()
                raise failure(self.lib, "xmx_buf_mark_by_column")
            buffer.by_column = True
        return buffer

    def _by_column_reads(self):
        """Whether this driver reads a B kept by column to the bytes it reads by row: one
        GEMM both ways, bit for bit, on each staged build that takes the graph's GEMMs (64
        rows; 32 rows, a 64-deep step and not), as half and, where the device takes them, as
        E4M3 bytes. Once a runtime; a driver that failed it keeps its weights by row."""
        global _E4M3_LOOKUP
        if _E4M3_LOOKUP is None:
            _E4M3_LOOKUP = _e4m3_lookup()
        values = np.flatnonzero(_E4M3_LOOKUP >= 0).astype(np.uint16).view(np.float16)
        rng = np.random.default_rng(1211)
        buffers = []
        try:
            for rows, inner in ((64, 64), (64, 1024), (32, 96)):
                cols = 64
                b = values[rng.integers(0, values.size, inner * cols)].reshape(inner, cols)
                a = rng.integers(-8, 9, (rows, inner)).astype(np.float16)
                a_buf = self.buffer_from(a, np.float16)
                operands = [self.buffer_from(b, np.float16), self.weight(b, by_column=True)]
                buffers += [a_buf] + operands
                if self._e4m3:
                    operands.append(self.weight(b, e4m3=True, by_column=True))
                    buffers.append(operands[-1])
                outs = []
                for operand in operands:
                    out = Buffer(rows * cols * 4, kind=HOST_READ)
                    buffers.append(out)
                    self.begin()
                    self.gemm(a_buf, operand, out, rows, cols, inner)
                    self.submit()
                    outs.append(host_view(out, np.uint32, count=rows * cols).copy())
                if not all(np.array_equal(outs[0], other) for other in outs[1:]):
                    return False
            return True
        finally:
            for buffer in buffers:
                buffer.free()

    # -- recording -----------------------------------------------------

    def begin(self):
        if self.lib.xmx_begin() != 0:
            raise RuntimeError("xmx_begin: " + self.lib.xmx_error().decode())
        self.recorded = 0
        return self

    def independent(self):
        """A `with` block whose dispatches are known not to depend on one another.

        Everything inside records without a barrier between; leaving the block emits
        one. The graph has several such runs — a branched feed-forward's per-head GEMMs
        write disjoint slices of one buffer, the three head splits read one buffer and
        write three — and on small dispatches the overlap is worth having.
        """
        return _Independent(self)

    def capture(self):
        """Finish recording without executing; return reusable commands."""
        return CommandGraph(self.lib)

    def abort(self):
        """Discard unfinished recording after an error; completed graphs survive."""
        if self.lib.xmx_abort() != 0:
            raise RuntimeError("xmx_abort: " + self.lib.xmx_error().decode())

    # -- one submission for a frame (2026-11-26) -----------------------
    # Each `submit` waits for its commands on the CPU, and between a frame's six the GPU stood
    # idle 1.3 ms a frame. These put the frame's recordings and the network's captured graph into
    # one vkQueueSubmit, behind a client's semaphore and ahead of the one it waits on.

    def batch_cut(self):
        """End the recording in hand as the next part of one submission; `begin` starts another."""
        if self.lib.xmx_batch_cut() != 0:
            raise RuntimeError("xmx_batch_cut: " + self.lib.xmx_error().decode())

    def batch_graph(self, graph):
        """A captured graph (`capture`) as the next part, between two cut recordings."""
        if self.lib.xmx_batch_graph(graph.id) != 0:
            raise RuntimeError("xmx_batch_graph: " + self.lib.xmx_error().decode())

    def batch_submit(self, wait=-1, wait_value=0, signal=-1, signal_value=0):
        """The parts cut so far and the recording in hand, in one submission behind external
        semaphore `wait` and signalling `signal` (-1: none; a D3D12 fence at its value), waited
        for once. Returns the passes."""
        passes = self.lib.xmx_batch_submit(int(wait), int(wait_value), int(signal), int(signal_value))
        if passes < 0:
            raise failure(self.lib, "xmx_batch_submit")
        return passes

    def rec_external(self, a, b, release, stamp=None, stamp_offset=0):
        """The shared buffers' hand-over recorded into the recording in hand, as
        `xmx_external_acquire`/`_release` submit it alone; a release can write `stamp` at
        `stamp_offset` in `b` first."""
        if self.lib.xmx_rec_external(int(a), int(b), 1 if release else 0, int(stamp_offset) if stamp else 0,
                                     stamp, len(stamp) if stamp else 0) != 0:
            raise failure(self.lib, "xmx_rec_external")

    def rec_timestamp(self, slot):
        """A GPU timestamp into slot 0-7 once everything recorded before it has finished; slot 0
        resets the eight, so it comes first."""
        if self.lib.xmx_rec_timestamp(int(slot)) != 0:
            raise RuntimeError("xmx_rec_timestamp: " + self.lib.xmx_error().decode())

    def timestamps(self, count):
        """The first `count` timestamps of the last submission that wrote them, in nanoseconds."""
        out = (ctypes.c_double * count)()
        if self.lib.xmx_timestamps(out, count) != 0:
            raise RuntimeError("xmx_timestamps: " + self.lib.xmx_error().decode())
        return list(out)

    def frame_layout_ok(self):
        """Whether this libxmx's frame structures are the ones FrameArgs and FrameResult describe."""
        ok = getattr(self, "_frame_layout", None)
        if ok is None:
            try:
                sizes = self.lib.xmx_frame_sizes()
            except AttributeError:
                sizes = -1
            ok = self._frame_layout = sizes == ctypes.sizeof(FrameArgs) * 1000 + ctypes.sizeof(FrameResult)
        return ok

    def frame_run(self, args, result):
        """A whole frame of captured graphs in C (`xmx_frame_run`); `result.stage` says how far it got
        even when this raises."""
        if self.lib.xmx_frame_run(ctypes.addressof(args), ctypes.addressof(result)) != 0:
            raise failure(self.lib, "xmx_frame_run")
        return result

    def frame_second(self, args, history, result):
        """The frame's second submission, its history decided by the caller (status 3)."""
        if self.lib.xmx_frame_second(ctypes.addressof(args), 1 if history else 0,
                                     ctypes.addressof(result)) != 0:
            raise failure(self.lib, "xmx_frame_second")
        return result

    def serve_layout_ok(self):
        """Whether this libxmx's `struct xmx_serve_args` is the one ServeArgs describes."""
        ok = getattr(self, "_serve_layout", None)
        if ok is None:
            try:
                ok = self.lib.xmx_serve_sizes() == ctypes.sizeof(ServeArgs) and self.frame_layout_ok()
            except AttributeError:
                ok = False
            self._serve_layout = ok
        return ok

    def serve(self, args):
        """Steady frames off the daemon's pipe until a request is the daemon's (`xmx_serve`);
        `args.reason` says why it returned. A failure of the pipe itself raises OSError, as
        `NamedPipeServer.accept` does."""
        if self.lib.xmx_serve(ctypes.addressof(args)) != 0:
            raise OSError(f"xmx_serve: {self.lib.xmx_error().decode()}")
        return args.reason

    def serve_frame(self, args):
        """One steady frame without the pipe (`xmx_serve_frame`), for the tests: 0 answered, 1 left
        to Python before it ran, 2 handed back after it began; a failure raises."""
        code = self.lib.xmx_serve_frame(ctypes.addressof(args))
        if code < 0:
            raise failure(self.lib, "xmx_serve_frame")
        return code

    def copy(self, source, target, nbytes, source_offset=0, target_offset=0):
        if min(nbytes, source_offset, target_offset) < 0:
            raise ValueError("copy sizes and offsets must be nonnegative")
        if self.lib.xmx_rec_copy(source.id, target.id, nbytes,
                                  source_offset, target_offset) != 0:
            raise RuntimeError("xmx_rec_copy: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def specialize(self, mask=7):
        """Select cached shader variants: GEMM=1, elementwise=2, rows=4.

        The default enables all three. Zero retains the generic shaders for exact
        A/B tests on the same buffers. Switch only between command buffers.
        """
        if self.lib.xmx_specialize(mask) != 0:
            raise RuntimeError("xmx_specialize: " + self.lib.xmx_error().decode())
        return self

    def gemm_residual(self, a, b, skip, cosine, target, rows, cols, inner, *,
                      epilogue=0, narrow=False, skip_half=False, reverse=None):
        """A @ B + skip * cosine, the residual folded into the GEMM's epilogue.

        The two-pass path writes the float32 branch out and reads it back in a residual
        pass of its own; this adds `skip * cosine` before the publish instead, so the
        branch never touches memory and the result is bit-identical
        (`src/gpu/test_gemm_residual.py`). With `reverse=(height, width, 8, origin)` the
        rows are a window block's, padded and in window order, and the output lands
        straight back in the unpadded image. Ported from ProjectsCodex's phases 38-39.
        """
        for extent, multiple, name in ((rows, TM, "rows"), (cols, TN, "cols"), (inner, TK, "inner")):
            if extent <= 0 or extent % multiple:
                raise ValueError(f"{name}={extent} must be a positive multiple of {multiple}")
        output_rows = rows
        window = ()
        if reverse is not None:
            height, width, size, origin = reverse
            if height <= 0 or width <= 0 or size != 8 or any(not -65535 <= v <= 0 for v in origin):
                raise ValueError("window residual needs positive extents, 8x8 windows "
                                 "and nonpositive origins")
            ph, pw, (top, left) = self.window_extent(height, width, origin, size)
            if rows != ph * pw:
                raise ValueError("window residual rows must match the padded image")
            output_rows = height * width
            window = (height, width, pw // size, (top << 16) | left)
        if target.id in (a.id, b.id) or target.id == cosine.id:
            raise ValueError("GEMM residual output must not alias matrix inputs or cosine")
        if target.id == skip.id and narrow != skip_half:
            raise ValueError("in-place residual requires matching skip and output widths")
        for buf, size in ((a, rows * inner * 2), (b, inner * cols * _b_bytes(b)),
                          (skip, output_rows * cols * (2 if skip_half else 4)), (cosine, cols * 4),
                          (target, output_rows * cols * (2 if narrow else 4))):
            if buf.nbytes < size:
                raise ValueError("GEMM residual buffer is too small")
        flags = _publish(epilogue, narrow) | (0x40000 if skip_half else 0)
        record = (self.lib.xmx_rec_gemm_window_residual if window
                  else self.lib.xmx_rec_gemm_residual)
        if record(a.id, b.id, target.id, skip.id, cosine.id,
                  rows, cols, inner, flags, *window) != 0:
            raise RuntimeError("xmx_rec_gemm_residual: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def window_block(self, image, qkv, projection, target, bias, cosine, scale, height, width,
                     origin, *, epilogue=0, narrow=False, image_half=False, pooled=None,
                     head=None, head_columns=4):
        """A 32-channel window block's attention half in one pass (window_block.comp).

        What `gemm_qkv(image, qkv, ..., window=(height, width, origin))`, `window_attention(
        ..., merged=True)` and `gemm_residual(attended, projection, image, cosine, target,
        ..., reverse=(height, width, 8, origin))` write into `target`, bit for bit, with
        nothing in between leaving the workgroup (`src/gpu/test_window_block.py`). `image`
        is the projection's input and the residual's skip, float32 or half; one head.

        With `pooled`, block 0's output as `gemm_residual_pool` writes it: `target` takes the
        published skip (half), `pooled` the published 2x2 pool; even extents and pads.

        With `head` (the head's padded 32 x 16 weights), block 70's: its output is not stored
        and `target` takes what `gemm(output16, head, target, pixels, 16, 32,
        compact_output=True)` would, four float32 columns a pixel — or with
        `head_columns=16` what the same GEMM stores without the compact output.
        """
        ph, pw, (top, left) = self.window_extent(height, width, origin, 8)
        if pooled is not None:
            if height % 2 or width % 2 or top % 2 or left % 2 or epilogue or not narrow:
                raise ValueError("a pooled window block needs even extents and pads, no "
                                 "publish and a half target")
            if pooled.nbytes < height * width // 4 * 32 * 2 or pooled.id == target.id:
                raise ValueError("the pooled output is too small or aliases the target")
        windows = (ph // 8) * (pw // 8)
        if height <= 0 or width <= 0 or not windows:
            raise ValueError("a window block needs a positive extent")
        if target.id in {image.id, qkv.id, projection.id, bias.id, cosine.id, scale.id}:
            raise ValueError("the window block's target must not alias its inputs")
        pixels = height * width
        if head is not None and (pooled is not None or epilogue or narrow):
            raise ValueError("the head is block 70's: no pool, no publish, a float32 target")
        if head_columns not in (4, 16):
            raise ValueError("the head stores four columns or all sixteen")
        output = (pixels * head_columns * 4 if head is not None
                  else pixels * 32 * (2 if narrow else 4))
        for buf, needed in ((image, pixels * 32 * (2 if image_half else 4)), (qkv, 32 * 96 * 2),
                            (projection, 32 * 32 * 2), (bias, 64 * 64 * 4), (cosine, 32 * 4),
                            (scale, 4), (target, output)) + (((head, 32 * 16 * 2),) if head else ()):
            if buf.nbytes < needed:
                raise ValueError("window block buffer is too small")
        path = os.environ.get("XMX_WINDOW_BLOCK_SPV") or str(ROOT / "work" / "window_block.spv")
        if self.lib.xmx_window_block_init(path.encode()) != 0:
            raise RuntimeError("window block pipeline: " + self.lib.xmx_error().decode())
        flags = (_publish(epilogue, narrow) | (0x8000 if image_half else 0)
                 | (0x800000 if pooled is not None else 0)
                 | (0x1000000 if head is not None else 0)
                 | (0x2000000 if head is not None and head_columns == 16 else 0))
        if pooled is not None:
            flags &= ~0x1000                     # the pool's target is half by definition
        extra = pooled if pooled is not None else head
        if self.lib.xmx_rec_window_block(image.id, qkv.id, projection.id, target.id, bias.id,
                                         cosine.id, scale.id,
                                         extra.id if extra is not None else -1, windows,
                                         height, width, pw // 8, (top << 16) | left,
                                         flags) != 0:
            raise RuntimeError("xmx_rec_window_block: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def _init_wide_window_block(self):
        p64 = os.environ.get("XMX_WINDOW_BLOCK64_SPV") or str(ROOT / "work" / "window_block64.spv")
        p128 = os.environ.get("XMX_WINDOW_BLOCK128_SPV") or str(ROOT / "work" / "window_block128.spv")
        if self.lib.xmx_window_block_wide_init(p64.encode(), p128.encode()) != 0:
            raise RuntimeError("wide window block pipeline: " + self.lib.xmx_error().decode())

    def window_block_wide_ok(self, heads):
        if heads not in self.fuse_wide_window_block:
            return False
        self._init_wide_window_block()
        return bool(self.lib.xmx_window_block_wide_ok())

    def window_block_wide(self, image, qkv, projection, target, bias, cosine, scale, heads,
                          height, width, origin=(0, 0), epilogue=0, narrow=False,
                          image_half=False, publish_image=False):
        """64- or 128-channel window block attention half in one pass (window_block_wide.comp)."""
        if heads not in (2, 4):
            raise ValueError("wide window block supports heads 2 (C=64) or 4 (C=128)")
        channels = heads * 32
        ph, pw, (top, left) = self.window_extent(height, width, origin, 8)
        windows = (ph // 8) * (pw // 8)
        if height <= 0 or width <= 0 or not windows:
            raise ValueError("a window block needs a positive extent")
        if target.id in {image.id, qkv.id, projection.id, bias.id, cosine.id, scale.id}:
            raise ValueError("the window block's target must not alias its inputs")
        pixels = height * width
        output = pixels * channels * (2 if narrow else 4)
        for buf, needed in ((image, pixels * channels * (2 if image_half else 4)),
                            (qkv, channels * 3 * channels * 2),
                            (projection, channels * channels * 2),
                            (bias, heads * 64 * 64 * 4),
                            (cosine, channels * 4),
                            (scale, heads * 4),
                            (target, output)):
            if buf.nbytes < needed:
                raise ValueError("wide window block buffer is too small")
        self._init_wide_window_block()
        if not self.lib.xmx_window_block_wide_ok():
            raise RuntimeError("wide window block requires subgroup-32 IN_REGS layout")
        flags = (_publish(epilogue, narrow)
                 | (0x4000 if publish_image else 0)
                 | (0x8000 if image_half else 0))
        if self.lib.xmx_rec_window_block_wide(image.id, qkv.id, projection.id, target.id,
                                              bias.id, cosine.id, scale.id, heads, windows,
                                              height, width, pw // 8, (top << 16) | left,
                                              flags) != 0:
            raise RuntimeError("xmx_rec_window_block_wide: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def global_attention(self, q, k, v, merged, rows, tokens, heads):
        """A bottleneck block's attention in one pass (global_attention.comp).

        What `gemm(q, k, scores, rows, rows, 32, batch=heads, transpose_b=True)`,
        `vit_softmax(scores, probs, reciprocal, heads * rows, tokens, stride=rows)`,
        `gemm(probs, v, context, ...)` and `merge_heads(context, merged, 1, rows, 32 * heads,
        heads, epilogue=EPI_E4M3, narrow=True, scale=reciprocal)` write into `merged`, bit
        for bit, with no score stored (`src/gpu/test_global_attention.py`).
        """
        if (rows <= 0 or rows % 16 or not 0 < tokens <= rows or heads <= 0
                or -(-rows // 64) != -(-tokens // 64)):
            raise ValueError("global attention needs rows a multiple of 16 within the "
                             "tokens' 64-block")
        if merged.id in {q.id, k.id, v.id}:
            raise ValueError("global attention's output must not alias its inputs")
        for buf in (q, k, v, merged):
            if buf.nbytes < heads * rows * 32 * 2:
                raise ValueError("global attention buffer is too small")
        path = os.environ.get("XMX_GLOBAL_ATTENTION_SPV") or str(ROOT / "work" / "global_attention.spv")
        if self.lib.xmx_global_attention_init(path.encode()) != 0:
            raise RuntimeError("global attention pipeline: " + self.lib.xmx_error().decode())
        if self.lib.xmx_rec_global_attention(q.id, k.id, v.id, merged.id, rows, tokens,
                                             heads) != 0:
            raise RuntimeError("xmx_rec_global_attention: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def gemm_residual_pool(self, a, b, skip, cosine, skip_out, pooled, rows, inner, reverse, *,
                           skip_half=False):
        """Block 0's window residual with both of its readers served from the epilogue.

        What `gemm_residual(..., reverse=reverse)` into a float32 output followed by
        `pool2_skip(output, pooled, skip_out, height, width, 32)` write, bit for bit, without
        the float32 output existing (`src/gpu/test_glue.py`): `skip_out` takes every value
        published as half, `pooled` the published 2x2 pool. 32 channels, even extents and
        pads.
        """
        height, width, size, origin = reverse
        if height <= 0 or width <= 0 or height % 2 or width % 2 or size != 8:
            raise ValueError("a pooled window residual needs even extents and 8x8 windows")
        ph, pw, (top, left) = self.window_extent(height, width, origin, size)
        if top % 2 or left % 2 or rows != ph * pw:
            raise ValueError("a pooled window residual needs even pads and the padded rows")
        if len({a.id, b.id, skip.id, cosine.id, skip_out.id, pooled.id}) != 6:
            raise ValueError("pooled window residual operands must be distinct")
        pixels = height * width
        for buf, needed in ((a, rows * inner * 2), (b, inner * 32 * 2),
                            (skip, pixels * 32 * (2 if skip_half else 4)), (cosine, 32 * 4),
                            (skip_out, pixels * 32 * 2), (pooled, pixels // 4 * 32 * 2)):
            if buf.nbytes < needed:
                raise ValueError("pooled window residual buffer is too small")
        if self.lib.xmx_rec_gemm_window_residual_pool(
                a.id, b.id, skip_out.id, skip.id, cosine.id, pooled.id, rows, 32, inner,
                0x40000 if skip_half else 0, height, width, pw // size,
                (top << 16) | left) != 0:
            raise RuntimeError("xmx_rec_gemm_window_residual_pool: "
                               + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def gemm_qkv(self, a, weight, q, k, v, scale, rows, channels, heads, tokens, *,
                 window=None, image_half=False, publish_image=False, vit=False):
        """The QKV projection, finished in its own epilogue: Q and K cosine-normalised
        (Q times its head's scale), V published, all three as E4M3 halves in
        (window, head, token, 32) order — what the projection into float32 followed by
        two `cosine_publish` and one `split_heads` would write, bit for bit
        (`src/gpu/test_gemm_qkv.py`). `rows` is windows * tokens.

        With `window=(height, width, origin)`, `a` is the image itself (float32, or half
        with `image_half`) and the shifted-window partition happens in the projection's
        own loads: what `partition` into a half buffer then this would write, bit for bit.
        `publish_image` rounds the image to E4M3 on the way in, as a partition with that
        epilogue would. `vit` normalises as the ViT does (`cosine_publish(vit=True)`).
        """
        if (min(rows, heads, tokens) <= 0 or channels != heads * 32 or rows % tokens
                or rows % TM or channels % TK):
            raise ValueError("QKV projection needs 32 channels per head, whole windows "
                             "and tile-aligned extents")
        if len({q.id, k.id, v.id}) != 3 or {q.id, k.id, v.id} & {a.id, weight.id, scale.id}:
            raise ValueError("QKV targets must be distinct from each other and the inputs")
        if window is not None:
            if vit:
                raise ValueError("the ViT's projection has no windows")
            height, width, origin = window
            ph, pw, (top, left) = self.window_extent(height, width, origin, 8)
            if tokens != 64 or rows != ph * pw or rows % 64 or channels % 32:
                raise ValueError("a window-gathered QKV projection takes whole 8x8 windows")
            if a.nbytes < height * width * channels * (2 if image_half else 4):
                raise ValueError("QKV projection image is too small")
            for buf in (q, k, v):
                if buf.nbytes < rows * channels * 2:
                    raise ValueError("QKV projection buffer is too small")
            if self.lib.xmx_rec_gemm_qkv_window(a.id, weight.id, q.id, k.id, v.id, scale.id,
                                                rows, channels, heads, tokens, width, height,
                                                pw // 8, (top << 16) | left,
                                                int(image_half) | 2 * int(publish_image)) != 0:
                raise RuntimeError("xmx_rec_gemm_qkv_window: " + self.lib.xmx_error().decode())
            self.recorded += 1
            return self
        if publish_image:
            raise ValueError("only a window-gathered projection publishes its image")
        for buf, size in ((a, rows * channels * 2),
                          (weight, channels * 3 * channels * _b_bytes(weight)),
                          (q, rows * channels * 2), (k, rows * channels * 2),
                          (v, rows * channels * 2), (scale, heads * 4)):
            if buf.nbytes < size:
                raise ValueError("QKV projection buffer is too small")
        if self.lib.xmx_rec_gemm_qkv(a.id, weight.id, q.id, k.id, v.id, scale.id,
                                     rows, channels, heads, tokens, int(vit)) != 0:
            raise RuntimeError("xmx_rec_gemm_qkv: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def gemm_dual(self, a, b, c, half_copy, rows, cols, inner):
        """C = A @ B in float32, and the same values published into `half_copy`: what a
        GEMM then an `e4m3_half` of its output would write, in one pass — block 0's stem,
        raw for its feed-forward's residual and published for its GEMM."""
        for extent, multiple, name in ((rows, TM, "rows"), (cols, TN, "cols"), (inner, TK, "inner")):
            if extent <= 0 or extent % multiple:
                raise ValueError(f"{name}={extent} must be a positive multiple of {multiple}")
        if len({a.id, b.id, c.id, half_copy.id}) != 4:
            raise ValueError("GEMM outputs must not alias each other or the inputs")
        for buf, size in ((a, rows * inner * 2), (b, inner * cols * 2), (c, rows * cols * 4),
                          (half_copy, rows * cols * 2)):
            if buf.nbytes < size:
                raise ValueError("GEMM buffer is too small")
        if self.lib.xmx_rec_gemm_dual(a.id, b.id, c.id, half_copy.id, rows, cols, inner) != 0:
            raise RuntimeError("xmx_rec_gemm_dual: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def ffn_fused(self, a, expand, projection, target, rows, channels, hidden, *, groups=1,
                  skip=None, cosine=None, epilogue=0, narrow=False, skip_half=False):
        """A feed-forward in one pass, the hidden layer never leaving the chip.

        With one group of 32 channels and a `skip`, the narrow blocks' whole feed-forward:
        what `gemm(..., EPI_GATE_E4M3, narrow)` into a hidden buffer and `gemm_residual` out
        of it write, bit for bit. With `groups`, the branched blocks' per-group expand and
        projection into `target`'s column slices — what their two grouped GEMMs write —
        and no residual. `src/gpu/test_ffn_fused.py`.
        """
        out = groups * 32
        if (channels <= 0 or channels % 16 or hidden <= 0 or hidden % 32 or rows <= 0
                or rows % 16 or groups <= 0):
            raise ValueError("fused feed-forward needs channels a multiple of 16, hidden of "
                             "32 and 16-row blocks")
        if (skip is None) != (cosine is None) or (skip is not None and (groups != 1
                                                                           or channels != 32)):
            raise ValueError("the fused residual is for one group of 32 channels")
        inputs = {a.id, expand.id, projection.id} | ({cosine.id} if cosine is not None else set())
        if target.id in inputs or (skip is not None and target.id == skip.id
                                   and narrow != skip_half):
            raise ValueError("fused feed-forward output must not alias its inputs")
        sizes = [(a, rows * channels * 2), (expand, groups * channels * hidden * 2),
                 (projection, groups * hidden * 32 * 2), (target, rows * out * (2 if narrow else 4))]
        if skip is not None:
            sizes += [(cosine, channels * 4), (skip, rows * channels * (2 if skip_half else 4))]
        if any(buf.nbytes < size for buf, size in sizes):
            raise ValueError("fused feed-forward buffer is too small")
        path = os.environ.get("XMX_FFN_SPV") or str(ROOT / "work" / "ffn_fused.spv")
        if self.lib.xmx_ffn_init(path.encode()) != 0:
            raise RuntimeError("fused feed-forward pipeline: " + self.lib.xmx_error().decode())
        flags = _publish(epilogue, narrow) | (0x40000 if skip_half else 0)
        if self.lib.xmx_rec_ffn(a.id, expand.id, projection.id, target.id,
                                skip.id if skip is not None else -1,
                                cosine.id if cosine is not None else -1,
                                rows, channels, hidden, groups, flags) != 0:
            raise RuntimeError("xmx_rec_ffn: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def ffn_fused_merge(self, source, skip, sincos, expand, projection, target, cosine,
                        height, width, source_width, *, epilogue=0, narrow=False):
        """Block 70's feed-forward with its input made in the same pass.

        What `upsample_merge(source, skip, sincos, merged, merged16, ...)` followed by
        `ffn_fused(merged16, ..., skip=merged, cosine=cosine)` write into `target`, bit for
        bit, without `merged` or `merged16` existing (`src/gpu/test_glue.py`). 32 channels,
        128 hidden; `source` (half) is the level above at half the extent.
        """
        rows = height * width
        if rows <= 0 or rows % 16 or height % 2 or width % 2 or source_width < width // 2:
            raise ValueError("the merged feed-forward needs an even extent in 16-row blocks")
        if target.id in {source.id, skip.id, sincos.id, expand.id, projection.id, cosine.id}:
            raise ValueError("merged feed-forward output must not alias its inputs")
        sizes = [(source, (height // 2) * source_width * 32 * 2), (skip, rows * 32 * 2),
                 (sincos, 64 * 4), (expand, 32 * 128 * 2), (projection, 128 * 32 * 2),
                 (cosine, 32 * 4), (target, rows * 32 * (2 if narrow else 4))]
        if any(buf.nbytes < size for buf, size in sizes):
            raise ValueError("merged feed-forward buffer is too small")
        path = os.environ.get("XMX_FFN_SPV") or str(ROOT / "work" / "ffn_fused.spv")
        if self.lib.xmx_ffn_init(path.encode()) != 0:
            raise RuntimeError("fused feed-forward pipeline: " + self.lib.xmx_error().decode())
        if self.lib.xmx_rec_ffn_merge(source.id, skip.id, sincos.id, expand.id, projection.id,
                                      target.id, cosine.id, height, width, source_width,
                                      _publish(epilogue, narrow)) != 0:
            raise RuntimeError("xmx_rec_ffn_merge: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def ffn_fused_stem(self, features, adapter, expand, projection, target, cosine, rows, *,
                       epilogue=0, narrow=False):
        """Block 0's feed-forward with its input, the stem, made in the same pass.

        What `gemm_dual(features, adapter, stem, stem16, rows, 32, 16)` followed by
        `ffn_fused(stem16, ..., skip=stem, cosine=cosine)` write into `target`, bit for bit,
        without `stem` or `stem16` existing (`src/gpu/test_glue.py`). `features` is half,
        rows x 16; 32 channels, 128 hidden.
        """
        if rows <= 0 or rows % 16:
            raise ValueError("the stem feed-forward needs 16-row blocks")
        if target.id in {features.id, adapter.id, expand.id, projection.id, cosine.id}:
            raise ValueError("stem feed-forward output must not alias its inputs")
        sizes = [(features, rows * 16 * 2), (adapter, 16 * 32 * 2), (expand, 32 * 128 * 2),
                 (projection, 128 * 32 * 2), (cosine, 32 * 4),
                 (target, rows * 32 * (2 if narrow else 4))]
        if any(buf.nbytes < size for buf, size in sizes):
            raise ValueError("stem feed-forward buffer is too small")
        path = os.environ.get("XMX_FFN_SPV") or str(ROOT / "work" / "ffn_fused.spv")
        if self.lib.xmx_ffn_init(path.encode()) != 0:
            raise RuntimeError("fused feed-forward pipeline: " + self.lib.xmx_error().decode())
        if self.lib.xmx_rec_ffn_stem(features.id, adapter.id, expand.id, projection.id,
                                     target.id, cosine.id, rows,
                                     _publish(epilogue, narrow)) != 0:
            raise RuntimeError("xmx_rec_ffn_stem: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def upsample_merge(self, source, skip, sincos, merged, merged16, height, width,
                       source_width, channels):
        """merged = upsample2(source) * sin + skip * cos, stored float32 and published.

        `source` (half) is the level above at half the extent, `skip` (half) the
        full-resolution skip, `sincos` the per-channel sin then cos. The same values the
        upsample2, scale_channel, residual and e4m3_half passes produce, in one pass
        (`src/gpu/test_glue.py`).
        """
        count = height * width * channels
        if len({source.id, skip.id, sincos.id, merged.id, merged16.id}) != 5:
            raise ValueError("upsample merge operands must be distinct")
        for buf, size in ((skip, count * 2), (sincos, channels * 8), (merged, count * 4),
                          (merged16, count * 2),
                          (source, -(-height // 2) * source_width * channels * 2)):
            if buf.nbytes < size:
                raise ValueError("upsample merge buffer is too small")
        if self.lib.xmx_rec_unary2(UPSAMPLE_MERGE | _reads(True, True), source.id, skip.id,
                                   merged.id, sincos.id, merged16.id, int(count),
                                   int(channels), 1.0, 0, int(width), int(source_width),
                                   0, 0) != 0:
            raise RuntimeError("xmx_rec_unary2: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def window_attention(self, q, k, v, target, batches, heads, *, bias=None, merged=False):
        """QK^T, softmax and PV for full 8x8 windows, in one dispatch, into `target`.

        The scores and probabilities never leave shared memory. The result is the same
        FP32 context the three-pass path writes, bit for bit
        (`src/gpu/test_window_attention.py`). ProjectsCodex's phase42.

        `merged` does the head merge in the same dispatch: `target` then receives what
        `merge_heads(context, ..., epilogue=EPI_E4M3, narrow=True)` would have written —
        float16 E4M3 values in (window, token, head, channel) order — also bit for bit.
        """
        if (batches <= 0 or heads <= 0 or batches % heads
                or batches * 2048 > 0xffffffff or heads * 4096 > 0xffffffff):
            raise ValueError("invalid window attention batch/head count")
        operands = (q, k, v) + ((bias,) if bias is not None else ())
        if any(target.id == buf.id for buf in operands):
            raise ValueError("window attention output must not alias an input")
        sizes = [(q, batches * 4096), (k, batches * 4096), (v, batches * 4096),
                 (target, batches * (4096 if merged else 8192))]
        if bias is not None:
            sizes.append((bias, heads * 4096 * 4))
        if any(buf.nbytes < size for buf, size in sizes):
            raise ValueError("window attention buffer is too small")
        path = os.environ.get("XMX_WINDOW_SPV") or str(ROOT / "work" / "window_attention.spv")
        if self.lib.xmx_window_init(path.encode(), int(merged)) != 0:
            raise RuntimeError("window attention pipeline: " + self.lib.xmx_error().decode())
        if self.lib.xmx_rec_window_attention(q.id, k.id, v.id,
                                             bias.id if bias is not None else -1,
                                             target.id, batches, heads, int(merged)) != 0:
            raise RuntimeError("window attention: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def gemm(self, a, b, c, rows, cols, inner, *, batch=1, strides=None, transpose_b=False,
             leading=None, offsets=(0, 0, 0), epilogue=0, narrow=False,
             compact_output=False):
        """C = A @ B for tile-aligned extents; A and B are float16, C float32.

        `strides` are element counts per batch item, defaulting to the dense packing;
        `leading` overrides the row strides of A, B and C, and `offsets` shifts each
        operand's base in elements, so a GEMM can read or write a slice of a wider
        buffer — which is how the branched and split feed-forwards place their heads.
        `compact_output` stores only the first four of sixteen columns in FP32,
        using the base kernel's shared-memory scatter. Batch output stride defaults
        to rows*4; custom leading/offsets and epilogues are deliberately excluded.
        Extents must already be multiples of 8 / 16 / 16: cooperative-matrix loads are
        not bounds-checked on this device (`cooperativeMatrixRobustBufferAccess` is
        false), so the padding has to be in the buffer, not in a guard.
        """
        for extent, multiple, name in ((rows, TM, "rows"), (cols, TN, "cols"), (inner, TK, "inner")):
            if extent % multiple:
                raise ValueError(f"{name}={extent} must be a multiple of {multiple}")
        if compact_output:
            if cols != 16 or narrow or epilogue or leading is not None or offsets != (0, 0, 0):
                raise ValueError('compact output requires 16 columns, plain FP32 and no custom leading/offsets')
            leading = (0, 0, 4)
        if strides is None:
            strides = (rows * inner, cols * inner if transpose_b else inner * cols,
                       rows * (4 if compact_output else cols))
        lda, ldb, ldc = leading or (0, 0, 0)
        flags = ((1 if transpose_b else 0) | _publish(epilogue, narrow)
                 | (0x10000 if compact_output else 0))
        if self.lib.xmx_rec_gemm(a.id, b.id, c.id, rows, cols, inner, batch,
                                 strides[0], strides[1], strides[2], flags,
                                 lda, ldb, ldc, *offsets) != 0:
            raise RuntimeError("xmx_rec_gemm: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def unary(self, kind, source, target, count, *, scale=1.0, second=None,
              third=None, channels=0, epilogue=0, narrow=False, a_half=False,
              b_half=False, _dims=None, _pad=0):
        second = second if second is not None else source
        third = third if third is not None else source
        batch, height, width, across = _dims or (0, 0, 0, 0)
        if self.lib.xmx_rec_unary(kind | _publish(epilogue, narrow) | _reads(a_half, b_half),
                                  source.id, second.id, target.id, third.id,
                                  int(count), int(channels), float(scale),
                                  int(batch), int(height), int(width), int(across),
                                  int(_pad)) != 0:
            raise RuntimeError("xmx_rec_unary: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def e4m3(self, source, target, count, scale=1.0):
        return self.unary(E4M3, source, target, count, scale=scale)

    def gate(self, source, target, count, scale=1.0):
        return self.unary(GATE, source, target, count, scale=scale)

    def half(self, source, target, count, scale=1.0):
        return self.unary(HALF, source, target, count, scale=scale)

    def gate_e4m3_half(self, source, target, count):
        """gate, publish and narrow in one read and one write.

        The graph writes a float32 hidden buffer, gates it, publishes it and narrows
        it to half — four trips over 503 MB at 720p in block 0 alone. This is one.
        """
        return self.unary(GATE_E4M3_HALF, source, target, count)

    def e4m3_half(self, source, target, count):
        return self.unary(E4M3_HALF, source, target, count)

    def gate_half(self, source, target, count):
        return self.unary(GATE_HALF, source, target, count)

    def to_half(self, source, target, count, scale=1.0):
        """float32 -> float16, for a GEMM operand."""
        return self.unary(TO_HALF, source, target, count, scale=scale)

    def from_half(self, source, target, count, scale=1.0):
        return self.unary(FROM_HALF, source, target, count, scale=scale)

    def scale(self, source, target, count, factor):
        return self.unary(SCALE, source, target, count, scale=factor)

    def residual(self, branch, skip, cosine, target, count, channels, *, reverse=None,
                 epilogue=0, narrow=False, a_half=False, b_half=False):
        """target = branch + skip * cosine, one cosine per channel."""
        if reverse is not None:
            height, width, size, origin = reverse
            _, pw, (top, left) = self.window_extent(height, width, origin, size)
            return self.unary(RESIDUAL | 0x4000, branch, target, count, second=skip,
                              third=cosine, channels=channels, epilogue=epilogue,
                              narrow=narrow, a_half=a_half, b_half=b_half,
                              _dims=(size, height, width, pw // size),
                              _pad=(top << 16) | left)
        return self.unary(RESIDUAL, branch, target, count, second=skip, third=cosine,
                          channels=channels, epilogue=epilogue, narrow=narrow,
                          a_half=a_half, b_half=b_half)

    @staticmethod
    def window_extent(height, width, origin=(0, 0), size=8):
        """-> (padded height, padded width, pads) for a shifted-window partition."""
        pad_top, pad_left = -origin[0], -origin[1]
        padded_height = pad_top + height + (-(height + pad_top)) % size
        padded_width = pad_left + width + (-(width + pad_left)) % size
        return padded_height, padded_width, (pad_top, pad_left)

    def partition(self, source, target, height, width, channels, size=8, origin=(0, 0),
                  *, epilogue=0, narrow=False, a_half=False):
        """NHWC -> (windows, tokens, channels), the shifted-window origin folded in.

        The vendor pads by up to one window before partitioning; rather than write that
        padded copy, the gather reads zero outside the image.
        """
        ph, pw, (top, left) = self.window_extent(height, width, origin, size)
        return self.unary(PARTITION, source, target, ph * pw * channels,
                          channels=channels, scale=1.0, epilogue=epilogue, narrow=narrow,
                          a_half=a_half,
                          _dims=(size, height, width, pw // size),
                          _pad=(top << 16) | left)

    def reverse(self, source, target, height, width, channels, size=8, origin=(0, 0)):
        """(windows, tokens, channels) -> NHWC, cropping the shifted-window pad away."""
        ph, pw, (top, left) = self.window_extent(height, width, origin, size)
        return self.unary(REVERSE, source, target, height * width * channels,
                          channels=channels, scale=1.0,
                          _dims=(size, height, width, pw // size),
                          _pad=(top << 16) | left)

    def split_heads(self, source, target, windows, tokens, channels, heads, part,
                    *, epilogue=0, narrow=False):
        """(windows, tokens, 3C) -> Q, K or V as (windows, heads, tokens, 32)."""
        return self.unary(SPLIT_HEADS, source, target, windows * tokens * channels,
                          channels=channels, epilogue=epilogue, narrow=narrow,
                          _dims=(heads, tokens, part, 0))

    def merge_heads(self, source, target, windows, tokens, channels, heads,
                    *, epilogue=0, narrow=False, scale=None):
        """(windows, heads, tokens, 32) -> (windows, tokens, C). With `scale` — a
        reciprocal a (window, head, token) row, as `vit_softmax` writes them — each value is
        rounded to half and multiplied by its row's: the ViT's normalisation."""
        if scale is None:
            return self.unary(MERGE_HEADS, source, target, windows * tokens * channels,
                              channels=channels, epilogue=epilogue, narrow=narrow,
                              _dims=(heads, tokens, 0, 0))
        if scale.nbytes < windows * heads * tokens * 4 or scale.id in (source.id, target.id):
            raise ValueError("the head merge's reciprocals need a buffer of their own")
        return self.unary(MERGE_HEADS | 0x20000, source, target, windows * tokens * channels,
                          channels=channels, third=scale, epilogue=epilogue, narrow=narrow,
                          _dims=(heads, tokens, 0, 0))

    def pool2_skip(self, source, pooled, skip, height, width, channels):
        """`pool2` with the E4M3 publish into half `pooled`, and `e4m3_half` of the same
        float32 `source` into `skip`, in one read of it (`src/gpu/test_glue.py`). Even
        extents only: an odd last row or column would be pooled away and never skipped."""
        count = (height // 2) * (width // 2) * channels
        if height % 2 or width % 2:
            raise ValueError("pool2_skip needs even extents")
        if len({source.id, pooled.id, skip.id}) != 3:
            raise ValueError("pool2_skip operands must be distinct")
        for buf, size in ((source, height * width * channels * 4), (pooled, count * 2),
                          (skip, height * width * channels * 2)):
            if buf.nbytes < size:
                raise ValueError("pool2_skip buffer is too small")
        if self.lib.xmx_rec_unary2(POOL2_SKIP | _publish(EPI_E4M3, True), source.id,
                                   source.id, pooled.id, source.id, skip.id, int(count),
                                   int(channels), 1.0, 0, int(height), int(width), 0, 0) != 0:
            raise RuntimeError("xmx_rec_unary2: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def pool2(self, source, target, height, width, channels, *, epilogue=0, narrow=False,
              a_half=False):
        """2x2 average pool, NHWC."""
        return self.unary(POOL2, source, target, (height // 2) * (width // 2) * channels,
                          channels=channels, epilogue=epilogue, narrow=narrow, a_half=a_half,
                          _dims=(0, height, width, 0))

    def upsample2(self, source, target, source_width, height, width, channels, *,
                  a_half=False, narrow=False):
        """Nearest 2x upsample, cropped to (height, width)."""
        return self.unary(UPSAMPLE2, source, target, height * width * channels,
                          channels=channels, a_half=a_half, narrow=narrow,
                          _dims=(0, width, source_width, 0))

    def pad_end(self, source, target, height, width, padded_height, padded_width, channels,
                *, a_half=False, narrow=False):
        """Extend to a larger extent with zeros, as `pad_spatial_end` does."""
        return self.unary(PAD_END, source, target,
                          padded_height * padded_width * channels, channels=channels,
                          a_half=a_half, narrow=narrow, _dims=(0, height, width, padded_width))

    def upsample_add(self, source, skip, factors, target, height, width, source_width,
                     channels, *, skip_half=False, epilogue=0, narrow=False, published=None):
        """target = upsample2(source) + skip * factors, published: what upsample2, then
        scale_channel of the skip, then add with the epilogue write, in one pass
        (`src/gpu/test_glue.py`). `source` is float32, cropped to (height, width).
        `published` takes the same values published to E4M3 as halves, besides `target`."""
        if published is None:
            return self.unary(UPSAMPLE_ADD, source, target, height * width * channels,
                              channels=channels, second=skip, third=factors, epilogue=epilogue,
                              narrow=narrow, b_half=skip_half,
                              _dims=(0, width, source_width, 0))
        count = height * width * channels
        if published.id in {source.id, skip.id, factors.id, target.id} or published.nbytes < count * 2:
            raise ValueError("the published merge needs a buffer of its own")
        if self.lib.xmx_rec_unary2(UPSAMPLE_ADD | _publish(epilogue, narrow) | _reads(False, skip_half),
                                   source.id, skip.id, target.id, factors.id, published.id,
                                   int(count), int(channels), 1.0, 0, int(width),
                                   int(source_width), 0, 0) != 0:
            raise RuntimeError("xmx_rec_unary2: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def scale_channel(self, source, factors, target, count, channels, *, a_half=False):
        """target = source * factors, one factor per channel."""
        return self.unary(SCALE_CHANNEL, source, target, count, channels=channels,
                          third=factors, a_half=a_half)

    def add(self, left, right, target, count, *, epilogue=0, narrow=False,
            a_half=False, b_half=False):
        return self.unary(ADD, left, target, count, second=right, epilogue=epilogue,
                          narrow=narrow, a_half=a_half, b_half=b_half)

    def add_bias(self, source, bias, target, count, tokens, heads):
        """scores + the per-head attention bias."""
        return self.unary(ADD_BIAS, source, target, count, channels=tokens,
                          third=bias, _dims=(heads, 0, 0, 0))

    def cosine_publish(self, source, target, rows, *, tokens=0, heads=0, scale=None,
                       narrow=False, from_half=False, qkv_part=None, vit=False):
        """Normalise rows of 32 through the kernel's fragment tree, then publish as E4M3.

        With `scale` the query path also multiplies by its head's `attn_scale`; rows are
        ordered (batch, head, token), so the head follows from the row index. `vit` takes
        the ViT's tree instead, and its query half(sqrt(32)) before the scale.
        """
        third = scale if scale is not None else source
        flags = (COSINE_PUBLISH | _publish(0, narrow) | (0x8000 if from_half else 0)
                 | (0x80000 if vit else 0))
        if qkv_part is not None:
            if qkv_part not in (0, 1) or tokens <= 0 or heads <= 0 or from_half:
                raise ValueError("QKV gather needs part 0/1, positive tokens/heads and float32 input")
            flags |= 0x20000 | (qkv_part << 18)
        if self.lib.xmx_rec_row(flags,
                                source.id, source.id, target.id, third.id,
                                int(rows), int(tokens), int(heads),
                                1 if scale is not None else 0, 0, 0.0) != 0:
            raise RuntimeError("xmx_rec_row: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def vit_softmax(self, source, target, reciprocal, rows, tokens, *, stride=0,
                    narrow=True):
        """The ViT's softmax (attention.comp, `vit_softmax`): each row's weights
        published unnormalised into `target`, and its reciprocal, the vendor's denominator,
        into `reciprocal` (float32, one a row) for `merge_heads(scale=...)` to apply."""
        width = stride or tokens
        if rows <= 0 or not 0 < tokens <= width:
            raise ValueError("the ViT softmax needs rows and at least one token a row")
        if reciprocal.nbytes < rows * 4 or reciprocal.id in (source.id, target.id):
            raise ValueError("the ViT softmax's reciprocals need a buffer of their own")
        if self.lib.xmx_rec_row(VIT_SOFTMAX | _publish(0, narrow), source.id, source.id,
                                target.id, reciprocal.id, int(rows), int(tokens), 0, 0,
                                int(stride), 0.0) != 0:
            raise RuntimeError("xmx_rec_row: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def softmax(self, source, target, rows, width, *, stride=0, cap=0.0, narrow=False,
                bias=None, heads=0):
        """The bit-affine softmax, one row per invocation.

        `stride` lets a row be wider than its token count, which the global blocks
        need: their token count is the bottleneck's pixel count and need not be a
        multiple of the tile. `cap` is the symmetric logit clamp the vit_1d kernels
        apply.
        """
        flags = SOFTMAX | _publish(0, narrow) | (0x2000 if bias is not None else 0)
        if self.lib.xmx_rec_row(flags, source.id, (bias or source).id, target.id, source.id,
                                int(rows), int(width), int(heads), 0,
                                int(stride), float(cap)) != 0:
            raise RuntimeError("xmx_rec_row: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def sample_history(self, history, motion, target, height, width, channels=3,
                       absolute=False):
        """Reproject `history` with the recovered five-tap Catmull-Rom filter.

        `motion` holds either the offsets, or the sample coordinates themselves when
        `absolute`, which is the form `sample_history` in the reference takes.
        """
        if self.lib.xmx_rec_history(history.id, motion.id, target.id,
                                    height * width, channels, height, width,
                                    1 if absolute else 0) != 0:
            raise RuntimeError("xmx_rec_history: " + self.lib.xmx_error().decode())
        self.recorded += 1
        return self

    def submit(self):
        count = self.lib.xmx_submit()
        if count < 0:
            raise RuntimeError("xmx_submit: " + self.lib.xmx_error().decode())
        return count


class _Independent:
    __slots__ = ("runtime",)

    def __init__(self, runtime):
        self.runtime = runtime

    def __enter__(self):
        self.runtime.lib.xmx_sync(0)
        return self.runtime

    def __exit__(self, *exc):
        self.runtime.lib.xmx_sync(1)
        return False
