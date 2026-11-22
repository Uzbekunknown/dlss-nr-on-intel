"""Authenticated, same-Arc GPU requests; control messages contain no pixels.

The caller must explicitly enable this experimental transport. Imported resource
lifetimes belong to the authenticated process handle and the session, rather than
to an individual short-lived pipe connection. Cleanup is acknowledged only after
the runtime confirms that all imports were released.

Protocol 3 is a D3D12 client, the XeSS proxy, as nr_gpu_wire.h describes it: shared
committed buffers and one shared fence, waited for at the frame's value V and
signalled at V + 1 once the daemon is done with the buffers. Its queue waits for
V + 1 on the GPU, so a FRAME moves the fence on whether it is answered or not, once
the session's fence is imported and the client's queue has reached V; only a stamp
naming V after the answer says it was answered. A value that does not rise, a queue
that never reaches V, and a lost device leave the fence where it is, and the client
has to see to its own queue. A client with the game's motion vectors puts each pixel's
offset to the frame before after the frame, and the history follows them when the frame
they lead back to is the one this daemon answered last.
"""
from __future__ import annotations

import ctypes
import os
import struct
import time

import xmxres as X
from gpu_image_pipeline import GPUImagePipeline, JOIN_SUBMITS

MAGIC = 0x3147524E
PACKET = struct.Struct("<8I8Q16s16s")
REPLY = struct.Struct("<4I")
HELLO, FRAME, RELEASE = 0, 1, 2
D3D12 = 3                          # the protocol version of a D3D12 client
STAMP = struct.Struct("<4I")       # nr_gpu_stamp: magic, the frame's value low and high, 0
STAMP_MAGIC = 0x5453524E
MOTION = 8                         # bytes a pixel of the offsets after a frame, two float32
# The client sends FRAME once its queue holds the signal of V, so V comes within a frame
# of the game's GPU work; this is for a client that died first.
D3D12_WAIT_NS = 10_000_000_000
# A DirectX 12 game's own word on its resets decides its frames' history (the owner,
# 2026-11-15), where its client gives it (`tells_resets`); NR_DX12_CUT_TEST=1 decides by the cut
# test alone, as before, to compare. GPUImagePipeline.process_device(game_reset=).
GAME_RESETS = os.environ.get("NR_DX12_CUT_TEST", "0") != "1"


def peer_pid(connection):
    if os.name != "nt" or not getattr(connection, "_handle", None):
        raise ValueError("GPU requests require an authenticated Windows named pipe")
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    query = kernel.GetNamedPipeClientProcessId
    query.argtypes = (ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32))
    query.restype = ctypes.c_int
    pid = ctypes.c_uint32()
    if not query(ctypes.c_void_p(connection._handle), ctypes.byref(pid)):
        raise OSError(ctypes.get_last_error(), "GetNamedPipeClientProcessId")
    return pid.value


class _ProcessLifetime:
    """Retain the authenticated HELLO process identity even after PID reuse."""

    def __init__(self, pid):
        if os.name != "nt":
            raise ValueError("GPU process lifetimes require Windows")
        kernel = self.kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.argtypes = (ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32)
        kernel.OpenProcess.restype = ctypes.c_void_p
        kernel.WaitForSingleObject.argtypes = (ctypes.c_void_p, ctypes.c_uint32)
        kernel.WaitForSingleObject.restype = ctypes.c_uint32
        kernel.CloseHandle.argtypes = (ctypes.c_void_p,)
        kernel.CloseHandle.restype = ctypes.c_int
        self.handle = kernel.OpenProcess(0x00100000, False, pid)  # SYNCHRONIZE only
        if not self.handle:
            raise OSError(ctypes.get_last_error(), "OpenProcess for authenticated GPU client")

    def exited(self):
        result = self.kernel.WaitForSingleObject(self.handle, 0)
        if result == 0:  # WAIT_OBJECT_0
            return True
        if result == 258:  # WAIT_TIMEOUT
            return False
        raise OSError(ctypes.get_last_error(), "WaitForSingleObject for GPU client")

    def close(self):
        if self.handle:
            if not self.kernel.CloseHandle(self.handle):
                raise OSError(ctypes.get_last_error(), "CloseHandle for GPU client")
            self.handle = None


def unpack_packet(raw, width, height, fmt):
    if len(raw) != PACKET.size:
        raise ValueError("GPU control packet must be 128 bytes")
    names = ("action", "pid", "width", "height", "format", "input_memory_type", "output_memory_type", "version",
             "session", "input_alloc", "output_alloc", "bytes", "input_memory", "output_memory",
             "ready_sem", "done_sem", "device_uuid", "driver_uuid")
    p = dict(zip(names, PACKET.unpack(raw)))
    if p["action"] not in (HELLO, FRAME, RELEASE) or p["version"] not in (1, 2, D3D12) or not p["session"]:
        raise ValueError("unsupported GPU protocol action/version/session")
    if (p["width"], p["height"], p["format"]) != (width, height, fmt):
        raise ValueError("GPU control header and packet geometry disagree")
    # No extent ceiling: an empty extent is a corrupt header, but a LARGE one is a real swapchain.
    # The byte count is what has to agree - it is the size the client actually allocated, and a
    # mismatch is the only case where importing would read past it.
    if width < 1 or height < 1 or p["bytes"] != width * height * 4:
        raise ValueError("GPU control extent or byte count is invalid")
    if fmt not in (37, 43, 44, 50):
        raise ValueError("GPU transport supports SDR RGBA/BGRA only")
    for key in ("input_alloc", "output_alloc"):
        if p[key] < p["bytes"] or p[key] > (1 << 30):
            raise ValueError("invalid GPU allocation size")
    if any(p[key] >= 32 for key in ("input_memory_type", "output_memory_type")):
        raise ValueError("invalid GPU memory type index")
    if not p["pid"] or any(not p[k] for k in ("input_memory", "output_memory")):
        raise ValueError("GPU control request lacks process/handles")
    if p["version"] == 1 and (not p["ready_sem"] or not p["done_sem"]):
        raise ValueError("GPU semaphore protocol requires ready/done handles")
    if p["version"] == 2 and (p["ready_sem"] or p["done_sem"]):
        raise ValueError("GPU fence protocol must not carry semaphore handles")
    if p["input_memory"] == p["output_memory"] or (p["version"] == 1 and p["ready_sem"] == p["done_sem"]):
        raise ValueError("GPU input/output resources must be distinct")
    if p["version"] == D3D12:
        if p["output_alloc"] < p["bytes"] + STAMP.size:
            raise ValueError("D3D12 output buffer has no room for the frame stamp")
        if p["input_memory_type"] or p["output_memory_type"]:
            raise ValueError("D3D12 buffers carry no Vulkan memory type")
        if not p["ready_sem"] or p["ready_sem"] in (p["input_memory"], p["output_memory"]):
            raise ValueError("D3D12 protocol requires a shared fence of its own")
        if (p["action"] == FRAME) != bool(p["done_sem"]) or p["done_sem"] >= 1 << 62:
            raise ValueError("a D3D12 FRAME carries its fence value, and nothing else does")
        if (any(p["device_uuid"][8:]) or any(p["driver_uuid"][9:])
                or p["driver_uuid"][8] & ~SHRUNK not in (0, RESETS_TOLD, RESETS_TOLD | RESET_HERE)):
            raise ValueError("D3D12 protocol names its adapter by LUID alone")
        if p["driver_uuid"][8] and p["action"] != FRAME:
            raise ValueError("only a D3D12 FRAME tells its game's resets")
        before = motion_from(p)
        if before and (p["action"] != FRAME or before >= p["done_sem"]):
            raise ValueError("a D3D12 FRAME's motion leads back to an earlier frame, and nothing else names one")
        if before and not carries_motion(p):
            raise ValueError("a D3D12 FRAME names motion its input has no room for")
    return p


def motion_from(p):
    """Protocol 3: the frame a FRAME's offsets lead back to, by its fence value; 0 for none."""
    return int.from_bytes(p["driver_uuid"][:8], "little")


# Protocol 3, driver_uuid[8] of a FRAME (nr_gpu_wire.h): the client tells its game's resets,
# and the game started its upscaler's history over at this frame.
RESETS_TOLD, RESET_HERE = 2, 1


def tells_resets(p):
    """Protocol 3: whether this FRAME's client gives its game's word on resets at all."""
    return bool(p["driver_uuid"][8] & RESETS_TOLD)


def reset_at(p):
    """Protocol 3: whether the game started its upscaler's history over at this FRAME."""
    return bool(p["driver_uuid"][8] & RESET_HERE)


# Protocol 3, driver_uuid[8] of a FRAME, added to the above (nr_gpu_wire.h): the client made the
# frame smaller itself, to the frame `render_extent` gives its output at the render scale.
SHRUNK = 4


def shrunk(p):
    """Protocol 3: whether the client handed this FRAME already at the render scale's frame."""
    return bool(p["driver_uuid"][8] & SHRUNK)


class _AtScaleOne:
    """The live settings for a frame its client already made smaller (`SHRUNK`): every knob as
    the settings have it, the render scale 1, so the frame is not made smaller twice. The XeSS
    proxy's `shrink` makes it as `render_extent` and `resample` would here (nr_xess.c
    `render_frame`), which saves the passes at the output's extent at 1440p and 4K."""

    render_scale = 1.0

    def __init__(self, live):
        self._live = live

    def __getattr__(self, name):
        return getattr(self._live, name)


def carries_motion(p):
    """Protocol 3: whether the input holds each pixel's offset after the frame."""
    return p["input_alloc"] >= p["bytes"] + p["width"] * p["height"] * MOTION


def network_us(last):
    """The network's time for the frame just answered, in microseconds, for a FRAME's SUCCESS.

    The reply's `detail` was 0 for a FRAME until 2026-11-05 and no client read it, so it carries
    this now, for the in-game panel's frame counter (nr_gpu_wire.h); a client before then ignores
    it. 0 when the pipeline measured nothing, which a client reads as "not reported".
    """
    ms = (last or {}).get("network_ms")
    if not isinstance(ms, (int, float)) or isinstance(ms, bool) or not ms > 0:
        return 0
    return min(int(round(ms * 1000.0)), 0xFFFFFFFF)


def _direct(context, p, width, height):
    """The shared output, for the pipeline to compose straight into, when it holds exactly the
    frame's bytes where the answer goes; None otherwise, and the answer is copied as before."""
    return context.output if p["bytes"] == width * height * 4 else None


def _copy_unless_direct(runtime, result, context, p):
    """The answer into the shared output, unless the pipeline composed it there already: a
    full-frame copy and a submit of its own each frame, before 2026-11-08."""
    if result is context.output:
        return
    runtime.begin()
    runtime.copy(result, context.output, p["bytes"])
    runtime.submit()


class _Ownership:
    """The shared buffers' hand-over inside the frame's own submissions (2026-11-26): the acquire
    recorded first in the frame's first submission, which waits on the client's semaphore, and the
    release last in its last, which signals the one the client's copy back waits on, where each was
    a submission of its own with a CPU wait (`xmx_external_acquire`, `_release`). A D3D12 client's
    fence goes from `wait_value` to `signal_value`, with its stamp. A frame the pipeline cannot
    join takes the buffers at once (`acquire_now`), and the transport releases them after it."""

    def __init__(self, lib, context, *, wait, signal, wait_value=0, signal_value=0, stamp=None,
                 stamp_offset=0):
        self.lib, self.a, self.b = lib, context.input.id, context.output.id
        self.wait, self.wait_value, self.signal, self.signal_value = wait, wait_value, signal, signal_value
        self.stamp, self.stamp_offset = stamp, stamp_offset
        self.acquired = self.released = False

    def acquire_now(self):
        if self.wait_value:
            failed = self.lib.xmx_external_acquire_at(self.a, self.b, self.wait, self.wait_value)
        else:
            failed = self.lib.xmx_external_acquire(self.a, self.b, self.wait)
        if failed:
            raise X.failure(self.lib, "GPU input ownership acquire")
        self.acquired = True

    def record_acquire(self, rt):
        rt.rec_external(self.a, self.b, False)

    def submit_first(self, rt):
        rt.batch_submit(self.wait, self.wait_value)
        self.acquired = True

    def record_release(self, rt):
        rt.rec_external(self.a, self.b, True, self.stamp, self.stamp_offset)

    def submit_last(self, rt):
        rt.batch_submit(signal=self.signal, signal_value=self.signal_value)
        self.released = True


class _Context:
    def __init__(self, lib, packet, process):
        self.lib, self.packet, self.process = lib, packet, process
        self.input = self.output = None
        self.ready = self.done = -1
        self.value = 0   # protocol 3: the fence's value as the daemon last moved it
        self.answered = 0   # ... and the frame it last answered, which motion may lead back to
        self.motion = False
        self.usable = False

    def open(self):
        p = self.packet
        if p["version"] == D3D12:
            # One fence both ways, kept as `ready`; the stamp goes after the answer, and the
            # offsets, when the client sends them, after the frame.
            self.motion = carries_motion(p)
            extent = p["bytes"] + (p["width"] * p["height"] * MOTION if self.motion else 0)
            self.input = X.Buffer.import_d3d12(p["pid"], p["input_memory"], extent)
            self.output = X.Buffer.import_d3d12(p["pid"], p["output_memory"], p["bytes"] + STAMP.size)
            self.ready = self.lib.xmx_sem_import_d3d12(p["pid"], p["ready_sem"])
            if self.ready < 0:
                raise X.failure(self.lib, "D3D12 fence import")
            self.usable = True
            return
        self.input = X.Buffer.import_win32(p["pid"], p["input_memory"], p["bytes"],
                                           p["input_alloc"], p["input_memory_type"])
        self.output = X.Buffer.import_win32(p["pid"], p["output_memory"], p["bytes"],
                                            p["output_alloc"], p["output_memory_type"])
        if p["version"] == 1:
            self.ready = self.lib.xmx_sem_import_win32(p["pid"], p["ready_sem"])
            if self.ready < 0:
                raise X.failure(self.lib, "GPU ready semaphore import")
            self.done = self.lib.xmx_sem_import_win32(p["pid"], p["done_sem"])
            if self.done < 0:
                raise X.failure(self.lib, "GPU done semaphore import")
        self.usable = True

    def close(self):
        self.usable = False
        if self.lib.xmx_device_lost():
            raise X.failure(self.lib, "GPU session cleanup on lost device; resources remain pinned")
        for name in ("ready", "done"):
            ident = getattr(self, name)
            if ident >= 0:
                if self.lib.xmx_sem_destroy(ident) or self.lib.xmx_device_lost():
                    raise X.failure(self.lib, "GPU imported semaphore cleanup")
                setattr(self, name, -1)
        for name in ("input", "output"):
            buffer = getattr(self, name)
            if buffer is not None:
                # Buffer.free historically discarded its id even on destroy failure.
                # Verify removal as a pending external submit may pin memory.
                if self.lib.xmx_buf_destroy(buffer.id) or self.lib.xmx_device_lost():
                    raise X.failure(self.lib, "GPU imported buffer cleanup")
                if self.lib.xmx_buf_bytes(buffer.id):
                    raise RuntimeError("GPU imported buffer cleanup: resources remain pinned")
                buffer.id = -1
                setattr(self, name, None)
        self.process.close()


class GPUSharedTransport:
    def __init__(self, backend, *, enabled=False):
        self.backend, self.lib = backend, backend.runtime.lib
        self.enabled = bool(enabled)
        self.contexts = {}
        self.images = None  # disabled requests allocate no GPU resources
        self.active = None
        self.last = {}
        self.fallback_reason = None

    def rebind_backend(self, backend):
        """Follow a model swap, keeping the imports the game established.

        The backend this transport was built with belongs to the model it was built with, and the
        engine is rebuilt lazily from `self.backend` on the next frame - so a swap that leaves
        this object alone would rebuild the pipeline on the model it just replaced. The imports
        in `self.contexts` are the game's and are untouched by this: only the engine they feed
        goes, which is the same thing `close_gpu_images(keep_sessions=True)` does on the daemon
        side. Called with the new backend after every swap."""
        if backend is self.backend:
            return
        self.backend, self.lib = backend, backend.runtime.lib
        engine, self.images = self.images, None
        if engine is not None:
            engine.close()
        self.active = None

    def _reply(self, connection, p, status, detail=0):
        connection.sendall(REPLY.pack(status, detail, p["session"] & 0xffffffff, p["session"] >> 32))

    def _failure_reply(self, connection, p):
        # A disconnected pipe must not mask DeviceLost or a cleanup failure.
        try:
            self._reply(connection, p, 2)
        except OSError:
            pass

    def reset_history(self):
        if self.images is not None:
            self.images.reset_history()
        self.active = None

    def cleanup_stale(self):
        """Reap only clients whose retained authenticated process has exited.

        Called on each request so a crashed game cannot occupy both slots
        forever. Unknown process state or failed cleanup retains the imports.
        GPU cleanup stays on the daemon's frame thread.
        """
        for key, context in list(self.contexts.items()):
            if context.process.exited():
                context.close()
                del self.contexts[key]
                if self.active == key:
                    self.reset_history()

    def _decline(self, connection, p, reason):
        self.reset_history()
        self._reply(connection, p, 1)
        if self.fallback_reason != reason:
            print("GPU shared transport fallback: " + reason, flush=True)
            self.fallback_reason = reason
        return None

    def handle(self, connection, width, height, fmt, read, live, *, diagnostic=False):
        p = unpack_packet(read(connection, PACKET.size), width, height, fmt)
        if p["version"] == D3D12 and shrunk(p):
            live = _AtScaleOne(live)
        key = (p["pid"], p["session"])
        if peer_pid(connection) != p["pid"]:
            self._reply(connection, p, 1)
            raise ValueError("GPU packet process does not match named-pipe client")
        if not self.enabled:
            return self._decline(connection, p, "experimental GPU image/transport is disabled")
        try:
            self.cleanup_stale()
        except Exception:
            self._failure_reply(connection, p)
            raise
        context = self.contexts.get(key)
        hello = {**p, "action": HELLO}
        if p["version"] == D3D12:
            hello["done_sem"] = 0   # a FRAME's fence value is its own, and so is its motion's
            hello["driver_uuid"] = bytes(len(p["driver_uuid"]))
        if context is not None and context.packet != hello:
            self._reply(connection, p, 2)
            raise ValueError("GPU request metadata does not match imported session")
        if p["action"] == RELEASE:
            try:
                if context is not None:
                    context.close()
                    del self.contexts[key]
                if self.active == key:
                    self.reset_history()
            except Exception:
                self._failure_reply(connection, p)
                raise
            self._reply(connection, p, 0)
            return None
        identity = (ctypes.c_ubyte * 32)()
        if self.lib.xmx_device_ids(identity):
            self._failure_reply(connection, p)
            raise X.failure(self.lib, "GPU identity query")
        if self.lib.xmx_device_lost():
            self._failure_reply(connection, p)
            raise X.failure(self.lib, "GPU request on lost device")
        if not self.lib.xmx_external_available():
            return self._decline(connection, p, "driver lacks GPU memory/semaphore sharing")
        if p["version"] == D3D12:
            # D3D12 knows its adapter by LUID; Vulkan's UUIDs are not for it to see.
            luid = (ctypes.c_ubyte * 8)()
            if self.lib.xmx_device_luid(luid):
                return self._decline(connection, p, "the network's GPU reports no LUID")
            if bytes(luid) != p["device_uuid"][:8]:
                return self._decline(connection, p, "game and network must use the same GPU")
        elif bytes(identity) != p["device_uuid"] + p["driver_uuid"]:
            return self._decline(connection, p, "game and network must use the same Arc and driver")
        if self.images is None:
            self.images = GPUImagePipeline(self.backend)
        reason = self.images.supported(width, height, fmt, live, diagnostic=diagnostic)
        if reason:
            if p["version"] == D3D12 and p["action"] == FRAME and context is not None:
                self._pass_or_fail(connection, context, p)
            return self._decline(connection, p, reason)
        self.fallback_reason = None
        if p["action"] == HELLO:
            if context is not None and not context.usable:
                self._reply(connection, p, 2)
                raise ValueError("GPU imported session requires cleanup before reuse")
            if context is None:
                if len(self.contexts) >= 2:
                    return self._decline(connection, p, "GPU imported session capacity reached")
                try:
                    process = _ProcessLifetime(p["pid"])
                    context = self.contexts[key] = _Context(self.lib, {**p}, process)
                    context.open()
                except X.DeviceLost:
                    self._failure_reply(connection, p)
                    raise
                except (ValueError, OSError, RuntimeError) as error:
                    if context is not None:
                        try:
                            context.close()
                            del self.contexts[key]
                        except Exception:
                            self._failure_reply(connection, p)
                            raise
                    return self._decline(connection, p, str(error))
            self._reply(connection, p, 0, os.getpid())
            return None
        if context is None or not context.usable:
            if context is not None and p["version"] == D3D12:
                self._pass_or_fail(connection, context, p)
            self._reply(connection, p, 2)
            raise ValueError("GPU frame has no matching imported session")
        if self.active != key:
            self.reset_history()
            self.active = key
        started = time.perf_counter()
        if p["version"] == D3D12:
            return self._frame_d3d12(connection, context, p, width, height, fmt, live, started)
        acquired = False
        direct = _direct(context, p, width, height)
        # The acquire into the frame's first submission and the release into its last, where the
        # pipeline can join them; only with the answer composed in place, since the copy into the
        # shared output would come after the release.
        own = (_Ownership(self.lib, context, wait=context.ready, signal=context.done)
               if JOIN_SUBMITS and direct is not None else None)
        try:
            if own is None:
                if self.lib.xmx_external_acquire(context.input.id, context.output.id, context.ready):
                    raise X.failure(self.lib, "GPU input ownership acquire")
                acquired = True
            result = self.images.process_device(context.input, width, height, fmt, live,
                                                output=direct, own=own)
            if own is not None:
                acquired = own.acquired and not own.released
            if own is None or not own.released:
                _copy_unless_direct(self.backend.runtime, result, context, p)
                if self.lib.xmx_external_release(context.input.id, context.output.id, context.done):
                    raise X.failure(self.lib, "GPU output ownership release")
            acquired = False
            # v2's caller waits its private capture fence before FRAME and does
            # not start its output copy until this release fence and ACK finish.
            # Pixel ownership still transfers through GPU queue-family barriers.
            self.last = {**self.images.last, "total_seconds": time.perf_counter() - started,
                         "sync": "fence" if p["version"] == 2 else "semaphore"}
            self._reply(connection, p, 0, network_us(self.last))
            return self.last
        except Exception:
            context.usable = False
            self.reset_history()
            if own is not None:
                acquired = own.acquired and not own.released
            try:
                if acquired and not self.lib.xmx_device_lost():
                    if self.lib.xmx_external_release(context.input.id, context.output.id, context.done):
                        raise X.failure(self.lib, "GPU failed-frame ownership release")
            except Exception:
                self._failure_reply(connection, p)
                raise
            self._failure_reply(connection, p)
            raise

    def _reached(self, context, value):
        """Wait for the client's queue to reach V; a session whose client never gets there ends."""
        if value <= context.value:
            context.usable = False
            raise ValueError("a D3D12 frame's fence value must rise")
        waited = self.lib.xmx_sem_wait(context.ready, value, D3D12_WAIT_NS)
        if waited:
            context.usable = False
            if waited < 0:
                raise X.failure(self.lib, "D3D12 fence wait")
            raise ValueError("the game's queue never reached the frame's fence value")

    def _pass_or_fail(self, connection, context, p):
        """A D3D12 frame not answered: its fence still goes on to V + 1, with no stamp."""
        try:
            self._reached(context, p["done_sem"])
            if self.lib.xmx_sem_pass(context.ready, p["done_sem"], p["done_sem"] + 1):
                context.usable = False
                raise X.failure(self.lib, "D3D12 fence pass")
            context.value = p["done_sem"] + 1
        except Exception:
            self._failure_reply(connection, p)
            raise

    def _frame_d3d12(self, connection, context, p, width, height, fmt, live, started):
        value, reached, acquired, own = p["done_sem"], False, False, None
        try:
            self._reached(context, value)
            reached = True
            direct = _direct(context, p, width, height)
            stamp = STAMP.pack(STAMP_MAGIC, value & 0xffffffff, value >> 32, 0)
            if JOIN_SUBMITS and direct is not None:
                # As the Vulkan path's: the fence's V waited for in the frame's first submission,
                # V + 1 and the stamp in its last.
                own = _Ownership(self.lib, context, wait=context.ready, wait_value=value,
                                 signal=context.ready, signal_value=value + 1, stamp=stamp,
                                 stamp_offset=p["bytes"])
            else:
                if self.lib.xmx_external_acquire_at(context.input.id, context.output.id, context.ready, value):
                    raise X.failure(self.lib, "GPU input ownership acquire")
                acquired = True
            # The offsets are followed only back to the frame the history holds.
            before = motion_from(p)
            motion = (context.input.address + p["bytes"]
                      if context.motion and before and before == context.answered else None)
            # The game's own word on its resets, where its client gives it (GAME_RESETS).
            word = reset_at(p) if GAME_RESETS and tells_resets(p) else None
            result = self.images.process_device(context.input, width, height, fmt, live, motion=motion,
                                                output=direct, game_reset=word,
                                                motion_session=bool(context.motion), own=own)
            if own is not None:
                acquired = own.acquired and not own.released
            if own is None or not own.released:
                _copy_unless_direct(self.backend.runtime, result, context, p)
                if self.lib.xmx_external_release_at(context.input.id, context.output.id, context.ready,
                                                    value + 1, p["bytes"], stamp, STAMP.size):
                    raise X.failure(self.lib, "GPU output ownership release")
            acquired = False
            context.value = value + 1
            context.answered = value
            self.last = {**self.images.last, "total_seconds": time.perf_counter() - started,
                         "sync": "d3d12", "game_reset": reset_at(p), "shrunk": shrunk(p)}
            self._reply(connection, p, 0, network_us(self.last))
            return self.last
        except Exception:
            context.usable = False
            context.answered = 0
            self.reset_history()
            if own is not None:
                acquired = own.acquired and not own.released
                if own.released:
                    context.value = max(context.value, value + 1)   # the last submission signalled it
            try:
                # The client's queue waits for V + 1 whatever happened here.
                if reached and not self.lib.xmx_device_lost() and context.value <= value:
                    if acquired:
                        if self.lib.xmx_external_release_at(context.input.id, context.output.id,
                                                            context.ready, value + 1, 0, None, 0):
                            raise X.failure(self.lib, "GPU failed-frame ownership release")
                    elif self.lib.xmx_sem_pass(context.ready, value, value + 1):
                        raise X.failure(self.lib, "D3D12 fence pass")
                    context.value = value + 1
            except Exception:
                self._failure_reply(connection, p)
                raise
            self._failure_reply(connection, p)
            raise

    def close(self):
        for key, context in list(self.contexts.items()):
            context.close()
            del self.contexts[key]
        if self.images is not None:
            self.images.close()
        self.active = None
