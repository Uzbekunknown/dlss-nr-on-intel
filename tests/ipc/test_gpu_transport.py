"""Host-only same-device control protocol and imported-resource lifecycle checks."""
from __future__ import annotations
import contextlib
import ctypes
import io
import os
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch

_ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(_ROOT / "src/ipc"),
                str(_ROOT / "src/daemon"),
                str(_ROOT / "src/engine"),
                str(_ROOT / "src/ref")]
import nr_gpu_transport as T

DEVICE_UUID = bytes([12]) * 16
DRIVER_UUID = bytes([34]) * 16
LUID = bytes(range(1, 9))


def packet(action=T.HELLO, **changes):
    p = dict(action=action, pid=42, width=1280, height=720, format=44,
             input_memory_type=1, output_memory_type=2, version=1,
             session=0x9876543210203040, input_alloc=1280 * 720 * 4 + 256,
             output_alloc=1280 * 720 * 4 + 256, bytes=1280 * 720 * 4,
             input_memory=100, output_memory=101, ready_sem=102, done_sem=103,
             device_uuid=DEVICE_UUID, driver_uuid=DRIVER_UUID)
    p.update(changes)
    return p


def d3d12_packet(action=T.HELLO, value=0, **changes):
    """Protocol 3 (nr_gpu_wire.h): D3D12 buffers and a fence, the adapter by LUID."""
    p = packet(action, version=T.D3D12, input_memory_type=0, output_memory_type=0,
               input_alloc=1280 * 720 * 4, output_alloc=1280 * 720 * 4 + T.STAMP.size,
               done_sem=value, device_uuid=LUID + bytes(8), driver_uuid=bytes(16))
    p.update(changes)
    return p


def encoded(p):
    return T.PACKET.pack(*p.values())


class Connection:
    def __init__(self, p, events):
        self.raw, self.events, self.replies = encoded(p), events, []

    def sendall(self, raw):
        reply = T.REPLY.unpack(raw)
        self.replies.append(reply)
        self.events.append(("reply", reply[0]))


class Buffer:
    def __init__(self, ident, events):
        self.id, self.events, self.freed = ident, events, False
        self.address = ident << 32

    def free(self):
        self.events.append(("free", self.id))
        self.freed = True


class Library:
    def __init__(self, events):
        self.events, self.external, self.lost = events, 1, 0
        self.next_sem, self.close_error = 0, 0
        self.buffers = {}
        self.destroy_error = 0
        self.pin_buffers = False
        self.luid_error = self.wait_result = 0

    def xmx_device_ids(self, out):
        out[:] = DEVICE_UUID + DRIVER_UUID
        return 0

    def xmx_device_luid(self, out):
        out[:] = LUID
        return self.luid_error

    def xmx_sem_import_d3d12(self, pid, handle):
        self.events.append(("import_fence", pid, handle))
        self.next_sem += 1
        return self.next_sem

    def xmx_sem_wait(self, fence, value, _timeout):
        self.events.append(("wait", fence, value))
        return self.wait_result

    def xmx_sem_pass(self, fence, wait, signal):
        self.events.append(("pass", fence, wait, signal))
        return 0

    def xmx_external_acquire_at(self, a, b, fence, value):
        self.events.append(("acquire_at", a, b, fence, value))
        return 0

    def xmx_external_release_at(self, a, b, fence, value, offset, stamp, size):
        self.events.append(("release_at", a, b, fence, value, offset, stamp, size))
        return 0

    def xmx_external_available(self):
        return self.external

    def xmx_device_lost(self):
        return self.lost

    def xmx_sem_import_win32(self, pid, handle):
        self.events.append(("import_sem", pid, handle))
        self.next_sem += 1
        return self.next_sem

    def xmx_sem_import_fd(self, fd):
        # As libxmx's: the descriptor is the import's from the call on.
        self.events.append(("import_sem_fd", fd))
        os.close(fd)
        self.next_sem += 1
        return self.next_sem

    def xmx_sem_destroy(self, ident):
        self.events.append(("destroy_sem", ident))
        return self.close_error

    def xmx_buf_destroy(self, ident):
        self.events.append(("free", ident))
        if not self.destroy_error and not self.pin_buffers:
            self.buffers.pop(ident, None)
        return self.destroy_error

    def xmx_buf_bytes(self, ident):
        return 4 if ident in self.buffers else 0

    def xmx_external_acquire(self, a, b, ready):
        self.events.append(("acquire", a, b, ready))
        return 0

    def xmx_external_release(self, a, b, done):
        self.events.append(("release", a, b, done))
        return 0


class Runtime:
    def __init__(self, lib, events):
        self.lib, self.events = lib, events

    def begin(self):
        self.events.append(("begin",))

    def copy(self, source, target, count):
        self.events.append(("copy", source.id, target.id, count))

    def submit(self):
        self.events.append(("submit",))

    def rec_external(self, a, b, release, stamp=None, stamp_offset=0):
        self.events.append(("rec_external", a, b, release, stamp, stamp_offset))

    def batch_submit(self, wait=-1, wait_value=0, signal=-1, signal_value=0):
        self.events.append(("batch_submit", wait, wait_value, signal, signal_value))
        return 0


class Backend:
    def __init__(self, lib, events):
        self.runtime = Runtime(lib, events)


class Images:
    def __init__(self, events):
        self.events, self.reason, self.error = events, None, False
        self.last = {"network_ms": 3.5}
        self.before_process = None
        self.motions = []

    def supported(self, *_args, **_kwargs):
        return self.reason

    def process_device(self, raw, *_args, motion=None, output=None, game_reset=None, motion_session=False,
                       own=None):
        self.owns = getattr(self, "owns", []) + [own]
        if own is not None and getattr(self, "joins", False):
            # As the real pipeline joins a frame: the acquire recorded into its first submission,
            # the release into its last, the answer composed into the shared output.
            self.events.append(("process", raw.id))
            own.record_acquire(self.runtime)
            own.submit_first(self.runtime)
            if getattr(self, "join_error", None) == "first":
                raise ValueError("controlled pipeline failure")
            own.record_release(self.runtime)
            own.submit_last(self.runtime)
            if getattr(self, "join_error", None) == "last":
                raise ValueError("controlled pipeline failure")
            return output
        if own is not None:
            own.acquire_now()  # a frame the pipeline cannot join: the hand-over as before
        self.events.append(("process", raw.id))
        self.motions.append(motion)
        self.scales = getattr(self, "scales", []) + [getattr(_args[3], "render_scale", None)]
        self.outputs = getattr(self, "outputs", []) + [output]
        self.words = getattr(self, "words", []) + [game_reset]
        if self.before_process:
            self.before_process()
        if isinstance(self.error, Exception):
            raise self.error
        if self.error:
            raise ValueError("controlled pipeline failure")
        if getattr(self, "into_output", False) and output is not None:
            return output      # composed straight into the shared output, as the real one does
        return Buffer(99, self.events)

    def reset_history(self):
        self.events.append(("reset_history",))

    def close(self):
        self.events.append(("close_images",))


class Process:
    def __init__(self, pid, events):
        self.pid, self.events = pid, events
        self.dead = self.closed = False
        self.wait_error = None

    def exited(self):
        if self.wait_error is not None:
            raise self.wait_error
        return self.dead

    def close(self):
        self.events.append(("close_process", self.pid))
        self.closed = True


class TransportCase(unittest.TestCase):
    def setUp(self):
        self.events, self.imports, self.processes = [], [], []
        self.lib = Library(self.events)
        self.images = Images(self.events)
        self.patches = [
            # Windows' logic, handles duplicated out of the client, on any system; Linux's
            # descriptors have their own cases (LinuxDescriptorTests).
            patch.object(T, "_linux", return_value=False),
            patch.object(T, "peer_pid", return_value=42),
            patch.object(T, "GPUImagePipeline", return_value=self.images),
            patch.object(T.X.Buffer, "import_win32", side_effect=self.import_buffer),
            patch.object(T.X.Buffer, "import_d3d12", side_effect=self.import_buffer),
            patch.object(T, "_ProcessLifetime", side_effect=self.process),
            patch.object(T.X, "failure", side_effect=lambda _lib, what:
                         T.X.DeviceLost(what) if _lib.lost else RuntimeError(what)),
        ]
        for p in self.patches:
            p.start()
            self.addCleanup(p.stop)
        self.transport = T.GPUSharedTransport(Backend(self.lib, self.events), enabled=True)
        self.images.runtime = self.transport.backend.runtime

    def process(self, pid):
        value = Process(pid, self.events)
        self.processes.append(value)
        return value

    def import_buffer(self, *arguments):
        self.imports.append(arguments)
        self.events.append(("import_buffer", *arguments))
        buffer = Buffer(len(self.imports), self.events)
        self.lib.buffers[buffer.id] = buffer
        return buffer

    def request(self, p):
        connection = Connection(p, self.events)

        def read(connection, length):
            self.assertEqual(length, 128)
            return connection.raw

        with contextlib.redirect_stdout(io.StringIO()):
            result = self.transport.handle(connection, p["width"], p["height"], p["format"], read, object())
        return connection, result


class ProtocolTests(TransportCase):
    def test_memory_indices_and_packet_layout(self):
        p = packet()
        self.assertEqual(T.PACKET.size, 128)
        got = T.unpack_packet(encoded(p), 1280, 720, 44)
        self.assertEqual(got["input_memory_type"], 1)
        self.assertEqual(got["output_memory_type"], 2)
        connection, result = self.request(p)
        self.assertIsNone(result)
        self.assertEqual(self.imports, [(42, 100, p["bytes"], p["input_alloc"], 1),
                                      (42, 101, p["bytes"], p["output_alloc"], 2)])
        reply = connection.replies[-1]
        self.assertEqual(reply[:2], (0, os.getpid()))
        self.assertEqual((reply[3] << 32) | reply[2], p["session"])

    def test_bad_extent_and_allocation_rejected_before_import(self):
        for changed in ({"bytes": 4}, {"input_alloc": 1}, {"output_alloc": (1 << 30) + 1},
                        {"session": 0}, {"version": 2}, {"format": 64}, {"input_memory": 0},
                        {"input_memory_type": 32}, {"output_memory_type": 0xffffffff},
                        {"input_memory": 101}, {"ready_sem": 103}):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                self.request(packet(**changed))
        self.assertFalse(self.imports)

    def test_client_pid_is_authenticated(self):
        with patch.object(T, "peer_pid", return_value=43), self.assertRaisesRegex(ValueError, "process"):
            self.request(packet())
        self.assertFalse(self.imports)
        self.assertEqual(self.events[-1], ("reply", 1))

    def test_v2_fence_protocol_imports_memory_without_semaphores(self):
        p = packet(version=2, ready_sem=0, done_sem=0)
        parsed = T.unpack_packet(encoded(p), 1280, 720, 44)
        self.assertEqual(parsed["version"], 2)
        connection, _ = self.request(p)
        self.assertEqual(connection.replies[-1][0], 0)
        context = self.transport.contexts[(42, p["session"])]
        self.assertEqual((context.ready, context.done), (-1, -1))
        self.assertNotIn("import_sem", [e[0] for e in self.events])
        self.assertEqual(len(self.imports), 2)

    def test_protocol_versions_require_their_own_semaphore_contract(self):
        for changes in ({"version": 1, "ready_sem": 0}, {"version": 1, "done_sem": 0},
                        {"version": 2, "ready_sem": 0}, {"version": 2, "done_sem": 0},
                        {"version": 2}, {"version": 3, "ready_sem": 0, "done_sem": 0}):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                self.request(packet(**changes))
        self.assertFalse(self.imports)

    def test_v2_frame_fences_release_ownership_before_ack_without_semaphores(self):
        self.request(packet(version=2, ready_sem=0, done_sem=0))
        self.events.clear()
        connection, result = self.request(packet(T.FRAME, version=2, ready_sem=0, done_sem=0))
        self.assertEqual([e[0] for e in self.events],
                         ["reset_history", "acquire", "process", "begin", "copy", "submit", "release", "reply"])
        self.assertEqual(self.events[1], ("acquire", 1, 2, -1))
        self.assertEqual(self.events[-2], ("release", 1, 2, -1))
        self.assertEqual(result["sync"], "fence")
        self.assertEqual(connection.replies[-1][0], 0)

    def test_v2_release_checks_memory_cleanup_and_imported_version_is_immutable(self):
        self.request(packet(version=2, ready_sem=0, done_sem=0))
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "metadata"):
            self.request(packet(T.FRAME))
        self.assertEqual(self.events, [("reply", 2)])
        self.events.clear()
        connection, _ = self.request(packet(T.RELEASE, version=2, ready_sem=0, done_sem=0))
        self.assertEqual([e[0] for e in self.events], ["free", "free", "close_process", "reply"])
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertFalse(self.transport.contexts)

    def test_device_and_driver_mismatch_decline_before_import(self):
        for changed in ({"device_uuid": bytes(16)}, {"driver_uuid": bytes(16)}):
            connection, result = self.request(packet(**changed))
            self.assertIsNone(result)
            self.assertEqual(connection.replies[-1][0], 1)
        self.assertFalse(self.imports)

    def test_hello_retry_is_idempotent(self):
        self.request(packet())
        connection, _ = self.request(packet())
        self.assertEqual(len(self.imports), 2)
        self.assertEqual(connection.replies[-1][0], 0)

    def test_hello_changed_handles_do_not_acknowledge_stale_imports(self):
        self.request(packet())
        self.events.clear()
        try:
            connection, _ = self.request(packet(input_memory=555))
            self.assertNotEqual(connection.replies[-1][0], 0)
        except ValueError:
            self.assertNotIn(("reply", 0), self.events)
        self.assertEqual(len(self.imports), 2)

    def test_frame_has_ordered_acquire_process_release_and_ack(self):
        self.request(packet())
        self.events.clear()
        connection, result = self.request(packet(T.FRAME))
        self.assertEqual([e[0] for e in self.events],
                         ["reset_history", "acquire", "process", "begin", "copy", "submit", "release", "reply"])
        self.assertEqual(result["network_ms"], 3.5)
        self.assertEqual(connection.replies[-1][0], 0)
        # The network's time goes back with the answer, in microseconds, for the panel's counter.
        self.assertEqual(connection.replies[-1][1], 3500)

    def test_a_frame_composed_into_the_output_is_not_copied(self):
        self.request(packet())
        self.events.clear()
        self.images.into_output = True
        connection, _result = self.request(packet(T.FRAME))
        self.assertEqual([e[0] for e in self.events],
                         ["reset_history", "acquire", "process", "release", "reply"])
        self.assertIsNotNone(self.images.outputs[-1])           # it was offered the output
        self.assertEqual(connection.replies[-1][0], 0)
        # a frame whose bytes are not the whole output is offered none, and copied as before
        whole = SimpleNamespace(output=object())
        self.assertIs(T._direct(whole, {"bytes": 16}, 2, 2), whole.output)
        self.assertIsNone(T._direct(whole, {"bytes": 12}, 2, 2))

    def test_network_time_in_a_reply(self):
        self.assertEqual(T.network_us({"network_ms": 24.25}), 24250)
        self.assertEqual(T.network_us({"network_ms": 0.0}), 0)       # measured nothing
        self.assertEqual(T.network_us({}), 0)
        self.assertEqual(T.network_us(None), 0)
        self.assertEqual(T.network_us({"network_ms": float("nan")}), 0)
        self.assertEqual(T.network_us({"network_ms": True}), 0)
        self.assertEqual(T.network_us({"network_ms": 1e12}), 0xFFFFFFFF)

    def test_failed_pipeline_releases_ownership_before_failure_ack(self):
        self.request(packet())
        self.images.error = True
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "controlled pipeline"):
            self.request(packet(T.FRAME))
        self.assertEqual(self.events[-2][0], "release")
        self.assertEqual(self.events[-1], ("reply", 2))

    def session(self):
        return self.transport.contexts[(42, packet()["session"])]

    def test_a_joined_frame_hands_the_buffers_over_inside_its_own_submissions(self):
        self.request(packet())
        context = self.session()
        self.events.clear()
        self.images.joins = True
        connection, _result = self.request(packet(T.FRAME))
        a, b = context.input.id, context.output.id
        self.assertEqual(self.events, [
            ("reset_history",), ("process", a),
            ("rec_external", a, b, False, None, 0), ("batch_submit", context.ready, 0, -1, 0),
            ("rec_external", a, b, True, None, 0), ("batch_submit", -1, 0, context.done, 0),
            ("reply", 0)])
        self.assertEqual(connection.replies[-1][0], 0)

    def test_a_joined_frame_failing_after_its_release_is_not_released_again(self):
        self.request(packet())
        context = self.session()
        self.images.joins, self.images.join_error = True, "last"
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "controlled pipeline"):
            self.request(packet(T.FRAME))
        self.assertEqual(self.events[-3:], [("batch_submit", -1, 0, context.done, 0), ("reset_history",),
                                            ("reply", 2)])
        self.assertNotIn("release", [e[0] for e in self.events])

    def test_a_joined_frame_failing_before_its_release_is_released(self):
        self.request(packet())
        context = self.session()
        self.images.joins, self.images.join_error = True, "first"
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "controlled pipeline"):
            self.request(packet(T.FRAME))
        self.assertEqual(self.events[-2], ("release", context.input.id, context.output.id, context.done))
        self.assertEqual(self.events[-1], ("reply", 2))

    def test_no_hand_over_object_without_joining_or_a_direct_output(self):
        self.request(packet())
        self.images.joins = True
        with patch.object(T, "JOIN_SUBMITS", False):
            self.request(packet(T.FRAME))
        self.assertIsNone(self.images.owns[-1])
        self.assertIn("acquire", [e[0] for e in self.events])
        self.request(packet(T.FRAME))
        self.assertIsInstance(self.images.owns[-1], T._Ownership)

    def test_frame_metadata_must_match_imported_session(self):
        self.request(packet())
        self.events.clear()
        with self.assertRaises(ValueError):
            self.request(packet(T.FRAME, output_memory=555))
        self.assertNotIn("acquire", [e[0] for e in self.events])

    def test_model_swap_rebinds_the_engine_and_keeps_the_imports(self):
        """The network chooser must not be able to stop NR dead.

        A swap closes the image engine - it wraps the backend of the model it was built with -
        and the daemon used to close the whole transport with it. The `contexts` are the GAME's
        imports: buffers, semaphores and an authenticated process lifetime established by a
        HELLO the layer sent. Closing them leaves the layer holding handles to objects this
        daemon has already given back, so its next frame is answered `GPU frame has no matching
        imported session`, `gpu_blocked` is latched for the session, and NR stops processing -
        in a release whose strict mode was on, the game's own frame is what the player sees.

        The fix is that a swap rebinds the engine and leaves the contexts standing. This asserts
        both halves: the imports survive, and the engine that is rebuilt is the new model's. """
        self.request(packet())
        contexts, imports = dict(self.transport.contexts), len(self.imports)
        fresh = Backend(self.lib, self.events)
        built = []
        with patch.object(T, "GPUImagePipeline", side_effect=lambda backend:
                          built.append(backend) or self.images):
            self.events.clear()
            self.transport.rebind_backend(fresh)

            # The game's imports are untouched: same contexts, same buffers, no new ones.
            self.assertEqual(list(self.transport.contexts), list(contexts))
            self.assertEqual(len(self.imports), imports)
            self.assertNotIn("close_buffer", [e[0] for e in self.events])
            self.assertNotIn(("close_process", 42), self.events)
            self.assertIn(("close_images",), self.events)
            # The engine went, and the backend follows the new model.
            self.assertIsNone(self.transport.images)
            self.assertIs(self.transport.backend, fresh)

            # And a frame still works - which is the whole point: no "no matching imported session".
            self.events.clear()
            connection, _ = self.request(packet(T.FRAME))
            self.assertEqual(connection.replies[-1][0], 0)
            self.assertIn("process", [e[0] for e in self.events])
            # Rebuilt from the NEW backend, not the one the session was opened against.
            self.assertEqual([id(b) for b in built], [id(fresh)])
            self.assertEqual(len(self.imports), imports)

    def test_rebinding_the_same_backend_is_a_no_op(self):
        self.request(packet())
        self.events.clear()
        self.transport.rebind_backend(self.transport.backend)
        self.assertIsNotNone(self.transport.images)
        self.assertNotIn("close_images", self.events)

    def test_rebind_after_the_engine_was_already_dropped(self):
        """The daemon drops the engine on the swap and rebinds after it: neither step alone is
        enough, and doing them in this order must still leave a working transport. """
        self.request(packet())
        self.transport.images.close()
        self.transport.images = None
        self.events.clear()
        fresh = Backend(self.lib, self.events)
        self.transport.rebind_backend(fresh)
        connection, _ = self.request(packet(T.FRAME))
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertIn("process", [e[0] for e in self.events])

    def test_release_frees_imports_before_acknowledgement(self):
        self.request(packet())
        self.transport.active = (42, packet()["session"])
        self.events.clear()
        connection, _ = self.request(packet(T.RELEASE))
        self.assertEqual([e[0] for e in self.events],
                         ["destroy_sem", "destroy_sem", "free", "free", "close_process", "reset_history", "reply"])
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertFalse(self.transport.contexts)

    def test_release_on_lost_runtime_never_acknowledges_safe_cleanup(self):
        p = packet()
        self.request(p)
        self.lib.lost = 1
        self.events.clear()
        with self.assertRaises(RuntimeError):
            self.request(packet(T.RELEASE))
        self.assertNotIn(("reply", 0), self.events)
        self.assertIn((p["pid"], p["session"]), self.transport.contexts)

    def test_failed_semaphore_cleanup_never_acknowledges_release(self):
        p = packet()
        self.request(p)
        self.lib.close_error = -1
        self.events.clear()
        with self.assertRaises(RuntimeError):
            self.request(packet(T.RELEASE))
        self.assertNotIn(("reply", 0), self.events)
        self.assertIn((p["pid"], p["session"]), self.transport.contexts)

    def test_disabled_transport_is_opt_in_and_allocates_no_gpu_pipeline(self):
        self.transport = T.GPUSharedTransport(Backend(self.lib, self.events))
        connection, result = self.request(packet())
        self.assertIsNone(result)
        self.assertEqual(connection.replies[-1][0], 1)
        self.assertIsNone(self.transport.images)
        self.assertFalse(self.imports)
        self.assertFalse(self.processes)

    def test_changed_release_metadata_preserves_original_imports(self):
        p = packet()
        self.request(p)
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "metadata"):
            self.request(packet(T.RELEASE, ready_sem=999))
        self.assertIn((42, p["session"]), self.transport.contexts)
        self.assertEqual(self.events, [("reply", 2)])

    def test_buffer_destroy_failure_retains_id_and_cleanup_can_be_retried(self):
        p = packet()
        self.request(p)
        context = self.transport.contexts[(42, p["session"])]
        buffer = context.input
        self.lib.destroy_error = -1
        with self.assertRaisesRegex(RuntimeError, "buffer cleanup"):
            self.request(packet(T.RELEASE))
        self.assertIs(context.input, buffer)
        self.assertEqual(buffer.id, 1)
        self.assertFalse(context.usable)
        self.assertFalse(context.process.closed)
        self.lib.destroy_error = 0
        connection, _ = self.request(packet(T.RELEASE))
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertEqual(buffer.id, -1)
        self.assertFalse(self.transport.contexts)

    def test_pinned_buffer_with_zero_destroy_result_never_acknowledges_release(self):
        p = packet()
        self.request(p)
        self.lib.pin_buffers = True
        self.events.clear()
        with self.assertRaisesRegex(RuntimeError, "pinned"):
            self.request(packet(T.RELEASE))
        context = self.transport.contexts[(42, p["session"])]
        self.assertEqual(context.input.id, 1)
        self.assertNotIn(("reply", 0), self.events)

    def test_lost_device_during_import_is_propagated_with_context_retained(self):
        p = packet()

        def lost_import(*args):
            self.lib.lost = 1
            raise T.X.DeviceLost("controlled import loss")

        self.events.clear()
        with patch.object(T.X.Buffer, "import_win32", side_effect=lost_import), \
                self.assertRaises(T.X.DeviceLost):
            self.request(p)
        self.assertIn((42, p["session"]), self.transport.contexts)
        self.assertNotIn(("reply", 0), self.events)
        self.assertFalse(self.processes[0].closed)

    def test_lost_device_is_not_masked_by_disconnected_failure_reply(self):
        self.request(packet())
        self.images.error = T.X.DeviceLost("controlled pipeline loss")
        self.images.before_process = lambda: setattr(self.lib, "lost", 1)
        connection = Connection(packet(T.FRAME), self.events)
        with patch.object(connection, "sendall", side_effect=BrokenPipeError("gone")), \
                self.assertRaises(T.X.DeviceLost):
            self.transport.handle(connection, 1280, 720, 44, lambda c, n: c.raw, object())
        self.assertNotIn("release", [e[0] for e in self.events])

    def test_failed_import_cleans_partial_resources_before_decline(self):
        original = self.import_buffer

        def fail_second(*args):
            if self.imports:
                raise RuntimeError("controlled second import failure")
            return original(*args)

        with patch.object(T.X.Buffer, "import_win32", side_effect=fail_second):
            connection, _ = self.request(packet())
        self.assertEqual(connection.replies[-1][0], 1)
        self.assertFalse(self.transport.contexts)
        self.assertFalse(self.lib.buffers)
        self.assertTrue(self.processes[0].closed)

    def test_partial_import_cleanup_failure_keeps_context_without_success_reply(self):
        original = self.import_buffer

        def fail_second(*args):
            if self.imports:
                raise RuntimeError("controlled second import failure")
            return original(*args)

        self.lib.destroy_error = -1
        with patch.object(T.X.Buffer, "import_win32", side_effect=fail_second), \
                self.assertRaisesRegex(RuntimeError, "cleanup"):
            self.request(packet())
        self.assertTrue(self.transport.contexts)
        self.assertFalse(self.processes[0].closed)
        self.assertNotIn(("reply", 0), self.events)

    def test_exited_process_context_is_reaped_before_new_hello(self):
        self.request(packet(session=1))
        self.request(packet(session=2))
        self.transport.active = (42, 1)
        self.processes[0].dead = True
        connection, _ = self.request(packet(session=3))
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertEqual(set(self.transport.contexts), {(42, 2), (42, 3)})
        self.assertTrue(self.processes[0].closed)
        self.assertIsNone(self.transport.active)

    def test_live_process_sessions_are_never_pruned_to_make_room(self):
        self.request(packet(session=1))
        self.request(packet(session=2))
        connection, _ = self.request(packet(session=3))
        self.assertEqual(connection.replies[-1][0], 1)
        self.assertEqual(set(self.transport.contexts), {(42, 1), (42, 2)})
        self.assertFalse(any(p.closed for p in self.processes))

    def test_failed_exit_query_retains_context_and_never_acknowledges_request(self):
        self.request(packet())
        self.processes[0].wait_error = OSError("controlled process wait failure")
        self.events.clear()
        with self.assertRaisesRegex(OSError, "wait"):
            self.request(packet(session=2))
        self.assertEqual(len(self.transport.contexts), 1)
        self.assertEqual(self.events, [("reply", 2)])

    def test_pid_reuse_reimports_resources_from_new_authenticated_process(self):
        self.request(packet())
        first = self.processes[0]
        first.dead = True
        self.request(packet())
        self.assertEqual(len(self.imports), 4)
        self.assertTrue(first.closed)
        self.assertIs(self.transport.contexts[(42, packet()["session"])].process, self.processes[1])

    def test_cleanup_of_inactive_session_preserves_active_history(self):
        self.request(packet(session=1))
        self.request(packet(session=2))
        self.transport.active = (42, 2)
        self.processes[0].dead = True
        self.events.clear()
        self.transport.cleanup_stale()
        self.assertEqual(self.transport.active, (42, 2))
        self.assertNotIn(("reset_history",), self.events)


class D3D12ProtocolTests(TransportCase):
    """Protocol 3: whatever happens to a frame, its client's queue gets V + 1, and only once."""

    BYTES = 1280 * 720 * 4

    def frame(self, value):
        return self.request(d3d12_packet(T.FRAME, value))

    def test_packet_rules(self):
        for p in (d3d12_packet(), d3d12_packet(T.FRAME, 7), d3d12_packet(T.RELEASE)):
            self.assertEqual(T.unpack_packet(encoded(p), 1280, 720, 44)["version"], T.D3D12)
        for action, changes in ((T.HELLO, {"input_memory_type": 1}), (T.HELLO, {"ready_sem": 0}),
                                (T.HELLO, {"ready_sem": 100}), (T.HELLO, {"done_sem": 5}),
                                (T.FRAME, {}), (T.RELEASE, {"done_sem": 5}),
                                (T.FRAME, {"done_sem": 1 << 62}),
                                (T.HELLO, {"output_alloc": self.BYTES + 15}),
                                (T.HELLO, {"device_uuid": LUID + bytes([1]) + bytes(7)}),
                                (T.HELLO, {"driver_uuid": DRIVER_UUID})):
            with self.subTest(action=action, changes=changes), self.assertRaises(ValueError):
                self.request(d3d12_packet(action, **changes))
        self.assertFalse(self.imports)

    def test_hello_imports_d3d12_buffers_and_the_fence_by_luid(self):
        connection, result = self.request(d3d12_packet())
        self.assertIsNone(result)
        self.assertEqual(self.imports, [(42, 100, self.BYTES), (42, 101, self.BYTES + T.STAMP.size)])
        self.assertIn(("import_fence", 42, 102), self.events)
        self.assertNotIn("import_sem", [e[0] for e in self.events])
        self.assertEqual(connection.replies[-1][:2], (0, os.getpid()))

    def test_another_adapter_is_declined_before_import(self):
        connection, _ = self.request(d3d12_packet(device_uuid=bytes(range(9, 17)) + bytes(8)))
        self.assertEqual(connection.replies[-1][0], 1)
        self.lib.luid_error = -1
        connection, _ = self.request(d3d12_packet())
        self.assertEqual(connection.replies[-1][0], 1)
        self.assertFalse(self.imports)

    def test_frame_waits_answers_stamps_and_signals_the_next_value(self):
        self.request(d3d12_packet())
        self.events.clear()
        connection, result = self.frame(5)
        self.assertEqual([e[0] for e in self.events],
                         ["reset_history", "wait", "acquire_at", "process", "begin", "copy", "submit",
                          "release_at", "reply"])
        self.assertEqual(self.events[1], ("wait", 1, 5))
        self.assertEqual(self.events[2], ("acquire_at", 1, 2, 1, 5))
        self.assertEqual(self.events[-2], ("release_at", 1, 2, 1, 6, self.BYTES,
                                           T.STAMP.pack(T.STAMP_MAGIC, 5, 0, 0), T.STAMP.size))
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertEqual(result["sync"], "d3d12")
        context = self.transport.contexts[(42, packet()["session"])]
        self.assertEqual((context.value, context.usable), (6, True))
        self.events.clear()
        self.frame(1 << 33 | 7)
        self.assertEqual(self.events[-2][4], (1 << 33 | 7) + 1)
        self.assertEqual(self.events[-2][6], T.STAMP.pack(T.STAMP_MAGIC, 7, 2, 0))

    def test_a_value_that_does_not_rise_is_refused_and_signals_nothing(self):
        self.request(d3d12_packet())
        self.frame(5)
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "rise"):
            self.frame(5)
        self.assertEqual(self.events, [("reset_history",), ("reply", 2)])
        self.assertFalse(self.transport.contexts[(42, packet()["session"])].usable)

    def test_declined_frame_moves_the_fence_on_without_a_stamp(self):
        self.request(d3d12_packet())
        self.images.reason = "controlled decline"
        self.events.clear()
        connection, result = self.frame(3)
        self.assertIsNone(result)
        self.assertEqual(self.events, [("wait", 1, 3), ("pass", 1, 3, 4), ("reset_history",), ("reply", 1)])
        context = self.transport.contexts[(42, packet()["session"])]
        self.assertEqual((context.value, context.usable), (4, True))
        self.images.reason = None
        self.events.clear()
        connection, result = self.frame(5)
        self.assertEqual(connection.replies[-1][0], 0)

    MOTION_ALLOC = 1280 * 720 * (4 + T.MOTION)

    def test_motion_rules(self):
        roomy, back = {"input_alloc": self.MOTION_ALLOC}, (5).to_bytes(8, "little") + bytes(8)
        for p in (d3d12_packet(**roomy), d3d12_packet(T.FRAME, 7, driver_uuid=back, **roomy)):
            self.assertEqual(T.unpack_packet(encoded(p), 1280, 720, 44)["version"], T.D3D12)
        for action, value, changes in ((T.HELLO, 0, dict(driver_uuid=back, **roomy)),
                                       (T.FRAME, 5, dict(driver_uuid=back, **roomy)),
                                       (T.FRAME, 7, dict(driver_uuid=back)),
                                       (T.FRAME, 7, dict(driver_uuid=bytes(9) + bytes([1]) + bytes(6), **roomy))):
            with self.subTest(action=action, value=value, changes=changes), self.assertRaises(ValueError):
                T.unpack_packet(encoded(d3d12_packet(action, value, **changes)), 1280, 720, 44)

    def test_the_games_word_on_its_resets_reaches_the_pipeline(self):
        def word(byte):
            return bytes(8) + bytes([byte]) + bytes(7)
        unpack = lambda p: T.unpack_packet(encoded(p), 1280, 720, 44)
        for byte, tells, reset in ((0, False, False), (2, True, False), (3, True, True)):
            p = unpack(d3d12_packet(T.FRAME, 7, driver_uuid=word(byte)))
            self.assertEqual((T.tells_resets(p), T.reset_at(p)), (tells, reset))
        # A reset from a client that does not tell them, any other bit, or outside a FRAME: refused.
        for action, value, byte in ((T.FRAME, 7, 1), (T.FRAME, 7, 5), (T.FRAME, 7, 8), (T.FRAME, 7, 10),
                                    (T.HELLO, 0, 2), (T.RELEASE, 0, 3), (T.HELLO, 0, 4)):
            with self.subTest(action=action, byte=byte), self.assertRaises(ValueError):
                unpack(d3d12_packet(action, value, driver_uuid=word(byte)))
        self.request(d3d12_packet())
        _, result = self.request(d3d12_packet(T.FRAME, 5, driver_uuid=word(3)))
        self.assertTrue(result["game_reset"])
        self.request(d3d12_packet(T.FRAME, 7, driver_uuid=word(2)))
        _, result = self.frame(9)
        self.assertFalse(result["game_reset"])
        self.assertEqual(self.images.words, [True, False, None])
        # NR_DX12_CUT_TEST=1: the cut test alone, the word still in the log.
        with patch.object(T, "GAME_RESETS", False):
            _, result = self.request(d3d12_packet(T.FRAME, 11, driver_uuid=word(3)))
        self.assertTrue(result["game_reset"])
        self.assertIsNone(self.images.words[-1])

    def test_a_shrunk_frame_runs_at_render_scale_one(self):
        # The XeSS proxy's `shrink` hands the daemon its output already at the render scale's
        # frame: that frame is not made smaller again, and the settings themselves stay as they are.
        def word(byte):
            return bytes(8) + bytes([byte]) + bytes(7)
        unpack = lambda p: T.unpack_packet(encoded(p), 1280, 720, 44)
        for byte, shrunk, reset in ((2, False, False), (4, True, False), (6, True, False), (7, True, True)):
            p = unpack(d3d12_packet(T.FRAME, 7, driver_uuid=word(byte)))
            self.assertEqual((T.shrunk(p), T.reset_at(p)), (shrunk, reset))
        live = SimpleNamespace(render_scale=0.4, min_extent=320.0, temporal=0.8)

        def send(p):
            with contextlib.redirect_stdout(io.StringIO()):
                return self.transport.handle(Connection(p, self.events), p["width"], p["height"],
                                             p["format"], lambda connection, length: connection.raw, live)
        send(d3d12_packet())
        self.assertTrue(send(d3d12_packet(T.FRAME, 3, driver_uuid=word(6)))["shrunk"])
        self.assertFalse(send(d3d12_packet(T.FRAME, 5, driver_uuid=word(2)))["shrunk"])
        self.assertEqual(self.images.scales, [1.0, 0.4])
        self.assertEqual((live.render_scale, live.min_extent), (0.4, 320.0))
        wrapped = T._AtScaleOne(live)
        self.assertEqual((wrapped.render_scale, wrapped.min_extent, wrapped.temporal), (1.0, 320.0, 0.8))

    def test_motion_is_followed_back_to_the_frame_answered_last(self):
        self.request(d3d12_packet(input_alloc=self.MOTION_ALLOC))
        self.assertEqual(self.imports[0], (42, 100, self.MOTION_ALLOC))
        offsets = self.transport.contexts[(42, packet()["session"])].input.address + self.BYTES

        def frame(value, before):
            return self.request(d3d12_packet(T.FRAME, value, input_alloc=self.MOTION_ALLOC,
                                             driver_uuid=before.to_bytes(8, "little") + bytes(8)))
        frame(3, 0)                          # nothing to follow
        frame(5, 3)                          # back to the frame answered last
        frame(7, 3)                          # back past it
        self.images.reason = "controlled decline"
        connection, _ = frame(9, 7)          # declined, so not answered
        self.assertEqual(connection.replies[-1][0], 1)
        self.images.reason = None
        frame(11, 9)                         # back to the declined frame
        frame(13, 11)
        self.assertEqual(self.images.motions, [None, offsets, None, None, offsets])

    def test_failed_pipeline_releases_and_signals_without_a_stamp(self):
        self.request(d3d12_packet())
        self.images.error = True
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "controlled pipeline"):
            self.frame(3)
        self.assertEqual(self.events[-2], ("release_at", 1, 2, 1, 4, 0, None, 0))
        self.assertEqual(self.events[-1], ("reply", 2))
        self.assertNotIn("pass", [e[0] for e in self.events])
        context = self.transport.contexts[(42, packet()["session"])]
        self.assertEqual((context.value, context.usable), (4, False))

    def test_a_joined_frame_waits_and_signals_its_values_in_its_own_submissions(self):
        self.request(d3d12_packet())
        context = self.transport.contexts[(42, packet()["session"])]
        a, b = context.input.id, context.output.id
        self.images.joins = True
        self.events.clear()
        connection, result = self.frame(5)
        self.assertEqual(self.events, [
            ("reset_history",), ("wait", context.ready, 5), ("process", a),
            ("rec_external", a, b, False, None, 0), ("batch_submit", context.ready, 5, -1, 0),
            ("rec_external", a, b, True, T.STAMP.pack(T.STAMP_MAGIC, 5, 0, 0), self.BYTES),
            ("batch_submit", -1, 0, context.ready, 6), ("reply", 0)])
        self.assertEqual(result["sync"], "d3d12")
        self.assertEqual((context.value, context.usable, context.answered), (6, True, 5))

    def test_a_joined_frame_failing_after_its_signal_neither_releases_nor_passes(self):
        self.request(d3d12_packet())
        context = self.transport.contexts[(42, packet()["session"])]
        self.images.joins, self.images.join_error = True, "last"
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "controlled pipeline"):
            self.frame(3)
        self.assertEqual(self.events[-3:], [("batch_submit", -1, 0, context.ready, 4), ("reset_history",),
                                            ("reply", 2)])
        self.assertFalse({"release_at", "pass"} & {e[0] for e in self.events})
        self.assertEqual((context.value, context.usable), (4, False))

    def test_a_joined_frame_failing_before_its_signal_releases_without_a_stamp(self):
        self.request(d3d12_packet())
        context = self.transport.contexts[(42, packet()["session"])]
        self.images.joins, self.images.join_error = True, "first"
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "controlled pipeline"):
            self.frame(3)
        self.assertEqual(self.events[-2], ("release_at", context.input.id, context.output.id,
                                           context.ready, 4, 0, None, 0))
        self.assertEqual((context.value, context.usable), (4, False))

    def test_a_value_never_reached_signals_nothing(self):
        self.request(d3d12_packet())
        self.lib.wait_result = 1
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "never reached"):
            self.frame(3)
        self.assertEqual([e[0] for e in self.events], ["reset_history", "wait", "reset_history", "reply"])
        self.assertFalse(self.transport.contexts[(42, packet()["session"])].usable)

    def test_a_broken_session_still_lets_the_queue_go_on(self):
        self.request(d3d12_packet())
        self.lib.wait_result = 1
        with self.assertRaises(ValueError):
            self.frame(3)
        self.lib.wait_result = 0
        self.events.clear()
        with self.assertRaisesRegex(ValueError, "no matching"):
            self.frame(5)
        self.assertEqual(self.events, [("wait", 1, 5), ("pass", 1, 5, 6), ("reply", 2)])

    def test_release_frees_the_fence_and_both_buffers(self):
        self.request(d3d12_packet())
        self.events.clear()
        connection, _ = self.request(d3d12_packet(T.RELEASE))
        self.assertEqual([e[0] for e in self.events], ["destroy_sem", "free", "free", "close_process", "reply"])
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertFalse(self.transport.contexts)


def is_open(fd):
    try:
        os.fstat(fd)
        return True
    except OSError:
        return False


class LinuxDescriptorTests(TransportCase):
    """Linux's HELLO brings the exports as descriptors (nr_gpu_rpc.h, SCM_RIGHTS), in the packet's
    order, and the client is the process the kernel names for the socket."""

    def setUp(self):
        super().setUp()
        self.fd_imports, self.received = [], []
        for change in (patch.object(T, "_linux", return_value=True),
                       patch.object(T, "receive_packet", side_effect=self.receive),
                       patch.object(T.X.Buffer, "import_fd", side_effect=self.import_fd)):
            change.start()
            self.addCleanup(change.stop)

    def descriptors(self, count):
        fds = []
        for _ in range((count + 1) // 2):
            fds += os.pipe()
        for fd in fds[count:]:
            os.close(fd)
        fds = fds[:count]
        self.addCleanup(lambda: [os.close(fd) for fd in fds if is_open(fd)])
        return fds

    def receive(self, connection):
        return connection.raw, list(self.received.pop(0))

    def import_fd(self, fd, *arguments):
        self.fd_imports.append((fd, *arguments))
        os.close(fd)
        if getattr(self, "fail_import", 0) == len(self.fd_imports):
            raise RuntimeError("controlled import failure")
        return self.import_buffer(fd, *arguments)

    def request_with(self, p, fds):
        self.received.append(fds)
        return self.request(p)

    def test_hello_imports_its_descriptors_in_the_packets_order(self):
        p = packet()
        fds = self.descriptors(4)
        connection, _ = self.request_with(p, fds)
        self.assertEqual(connection.replies[-1][:2], (0, os.getpid()))
        self.assertEqual(self.fd_imports, [(fds[0], p["bytes"], p["input_alloc"], 1),
                                          (fds[1], p["bytes"], p["output_alloc"], 2)])
        self.assertEqual([e for e in self.events if e[0] == "import_sem_fd"],
                         [("import_sem_fd", fds[2]), ("import_sem_fd", fds[3])])
        self.assertFalse(any(is_open(fd) for fd in fds))
        self.assertEqual(self.processes[0].pid, 42)

    def test_the_client_is_the_process_the_kernel_names(self):
        # A client in another PID namespace knows itself by another number: the kernel's is kept.
        with patch.object(T, "peer_pid", return_value=777):
            connection, _ = self.request_with(packet(), self.descriptors(4))
            self.assertEqual(connection.replies[-1][0], 0)
            self.assertEqual(self.processes[0].pid, 777)
            self.assertIn((777, packet()["session"]), self.transport.contexts)
            connection, _ = self.request_with(packet(T.FRAME), [])
            self.assertEqual(connection.replies[-1][0], 0)

    def test_a_hello_short_of_descriptors_is_declined_and_they_are_closed(self):
        fds = self.descriptors(2)
        connection, _ = self.request_with(packet(), fds)
        self.assertEqual(connection.replies[-1][0], 1)
        self.assertFalse(self.fd_imports)
        self.assertFalse(any(is_open(fd) for fd in fds))
        self.assertFalse(self.transport.contexts)

    def test_a_failed_import_closes_the_descriptors_no_import_reached(self):
        self.fail_import = 2
        fds = self.descriptors(4)
        connection, _ = self.request_with(packet(), fds)
        self.assertEqual(connection.replies[-1][0], 1)
        self.assertEqual([fd for fd, *_ in self.fd_imports], fds[:2])
        self.assertFalse(any(is_open(fd) for fd in fds))
        self.assertFalse(self.transport.contexts)

    def test_only_a_hello_brings_descriptors(self):
        self.request_with(packet(), self.descriptors(4))
        fds = self.descriptors(1)
        with self.assertRaisesRegex(ValueError, "only a HELLO"):
            self.request_with(packet(T.FRAME), fds)
        self.assertFalse(is_open(fds[0]))

    def test_a_d3d12_client_is_windows_own(self):
        fds = self.descriptors(3)
        connection, _ = self.request_with(d3d12_packet(), fds)
        self.assertEqual(connection.replies[-1][0], 1)
        self.assertFalse(any(is_open(fd) for fd in fds))


class Call:
    def __init__(self, result):
        self.result = result
        self.args = []

    def __call__(self, *args):
        self.args.append(args)
        return self.result


class Kernel:
    def __init__(self):
        self.OpenProcess = Call(501)
        self.WaitForSingleObject = Call(258)
        self.CloseHandle = Call(1)


class ProcessLifetimeTests(unittest.TestCase):
    def fake_process(self, kernel):
        with patch.object(T.os, "name", "nt"), \
                patch.object(ctypes, "WinDLL", return_value=kernel, create=True):
            return T._ProcessLifetime(42)

    def test_authenticated_process_handle_uses_only_synchronize_access(self):
        kernel = Kernel()
        process = self.fake_process(kernel)
        self.assertEqual(kernel.OpenProcess.args, [(0x00100000, False, 42)])
        self.assertFalse(process.exited())
        kernel.WaitForSingleObject.result = 0
        self.assertTrue(process.exited())
        self.assertEqual(kernel.WaitForSingleObject.args, [(501, 0), (501, 0)])
        process.close()
        process.close()
        self.assertEqual(kernel.CloseHandle.args, [(501,)])

    def test_failed_process_query_is_not_treated_as_exit(self):
        kernel = Kernel()
        process = self.fake_process(kernel)
        kernel.WaitForSingleObject.result = 0xffffffff
        with patch.object(ctypes, "get_last_error", return_value=5, create=True), \
                self.assertRaises(OSError):
            process.exited()
        self.assertEqual(process.handle, 501)

    def test_failed_close_retains_process_handle_for_retry(self):
        kernel = Kernel()
        process = self.fake_process(kernel)
        kernel.CloseHandle.result = 0
        with patch.object(ctypes, "get_last_error", return_value=5, create=True), \
                self.assertRaises(OSError):
            process.close()
        self.assertEqual(process.handle, 501)
        kernel.CloseHandle.result = 1
        process.close()
        self.assertIsNone(process.handle)

    @unittest.skipUnless(T._linux(), "uses Linux's pidfd")
    def test_real_child_exit_is_detected_through_its_pidfd(self):
        child = subprocess.Popen([sys.executable, "-c", "import sys; sys.stdin.buffer.read(1)"],
                                 stdin=subprocess.PIPE, stdout=subprocess.DEVNULL)
        process = None
        try:
            process = T._ProcessLifetime(child.pid)
            self.assertFalse(process.exited())
            child.communicate(b"x", timeout=10)
            self.assertTrue(process.exited())
        finally:
            if child.poll() is None:
                child.kill()
                child.communicate(timeout=10)
            if process is not None:
                process.close()
                process.close()
                self.assertIsNone(process.handle)

    @unittest.skipUnless(os.name == "nt", "uses Win32 process lifetime handles")
    def test_real_owned_cpu_child_exit_is_detected_through_retained_handle(self):
        child = subprocess.Popen([getattr(sys, "_base_executable", sys.executable), "-c",
                                  "import sys; sys.stdin.buffer.read(1)"],
                                 stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                 stderr=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW)
        process = None
        try:
            process = T._ProcessLifetime(child.pid)
            self.assertFalse(process.exited())
            child.communicate(b"x", timeout=10)
            self.assertEqual(child.returncode, 0)
            self.assertTrue(process.exited())
        finally:
            if child.poll() is None:
                child.kill()
                child.communicate(timeout=10)
            if process is not None:
                process.close()


class Handed:
    """nr_pipe.HandedConnection's shape: the request's handle and the bytes C read of it."""

    def __init__(self, handle, read=b"", timeout=None):
        self.handle, self.read, self.timeout, self.replies = handle, read, timeout, []

    def sendall(self, raw):
        self.replies.append(T.REPLY.unpack(raw))


class SteadyFrameTests(TransportCase):
    """The steady frames libxmx answers off the pipe (`serve_c`, 2026-11-28): what arms them, what
    `xmx_serve` hands back and how the transport finishes it. libxmx's own loop is a fake here; its
    frames are checked against Python's byte for byte on the GPU, outside these tests."""

    def setUp(self):
        super().setUp()
        self.images.joins = True
        self.images.last = {"network_ms": 3.5, "in_c": True}
        self.tables, self.states, self.resumed = [], [], []
        self.images.serve_table = lambda s, live: self.tables.append(live) or True
        self.images.serve_state = lambda s, answered: self.states.append((s.parity, answered))
        self.images.resume_c = self.resume_c
        self.runtime = self.transport.backend.runtime
        self.runtime.serve_layout_ok = lambda: True
        self.server = SimpleNamespace(_handles=[7], path=r"\\.\pipe\nr-test", backlog=4, buffer_size=1 << 20)
        self.live = SimpleNamespace(path=None, live_path=None)
        for p in (patch.object(T, "_stdout_handle", return_value=1), patch.object(T, "SERVE_IN_C", True),
                  patch.object(T, "WINDOWS", True),
                  patch.dict(sys.modules, {"nr_pipe": SimpleNamespace(HandedConnection=Handed)})):
            p.start()
            self.addCleanup(p.stop)
        self.request(packet())
        self.session().process.handle = 77
        self.request(packet(T.FRAME))

    def session(self):
        return self.transport.contexts[(42, packet()["session"])]

    def resume_c(self, raw, width, height, fmt, live, output, own, s, failed):
        self.resumed.append((s.result.status, failed))
        own.acquired, own.released = s.result.stage >= 1, s.result.stage >= 2
        if failed:
            raise RuntimeError("xmx_frame_run: controlled failure")
        return output

    def serving(self, reason, served=3, got=144, stage=2, status=0):
        def serve(s):
            self.served_request = bytes(s.request)
            s.reason, s.served, s.got, s.connection, s.listening = reason, served, got, 55, 8
            s.result.stage, s.result.status = stage, status
            return reason
        self.runtime.serve = serve

    def test_a_frame_in_c_arms_the_steady_frames_with_its_own_bytes(self):
        p = packet(T.FRAME)
        self.assertEqual(self.transport.armed["request"],
                         T.struct.pack("<4I", T.MAGIC, p["width"], p["height"], p["format"]) + encoded(p))
        armed = self.transport.armed["request"]
        self.serving(0)
        connection, resume = self.transport.serve_c(self.server, self.live, ("head ", "middle "), 2.0)
        self.assertIsNone(resume)
        self.assertEqual((connection.handle, connection.timeout), (55, 2.0))
        self.assertEqual(self.served_request, armed)
        self.assertEqual(self.server._handles, [8])     # the instance C left listening is the daemon's again
        self.assertEqual(self.states, [(0, True)])
        self.assertIsNone(self.transport.armed)         # until the daemon answers a C frame again

    def test_nothing_arms_them_but_a_frame_in_c(self):
        self.request(packet())                           # a HELLO
        self.assertIsNone(self.transport.serve_c(self.server, self.live, ("h", "m"), None))
        self.images.last = {"network_ms": 3.5}           # a frame Python ran
        self.request(packet(T.FRAME))
        self.assertIsNone(self.transport.serve_c(self.server, self.live, ("h", "m"), None))

    def test_settings_written_lately_leave_the_frames_to_python(self):
        live = SimpleNamespace(path="settings.json", stamp=10, stamp_settled=False, live_path=None)
        self.assertIsNone(self.transport.serve_c(self.server, live, ("h", "m"), None))
        self.assertEqual(self.tables, [])
        self.assertEqual(self.server._handles, [7])

    def test_a_frame_handed_back_is_finished_as_handle_finishes_one(self):
        context = self.session()
        self.serving(1, stage=1, status=3)
        connection, resume = self.transport.serve_c(self.server, self.live, ("h", "m"), None)
        self.events.clear()
        width, height, fmt, metrics = resume()
        self.assertEqual((width, height, fmt), (1280, 720, 44))
        self.assertEqual(self.resumed, [(3, False)])
        self.assertIn(("release", context.input.id, context.output.id, context.done), self.events)
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertTrue(metrics["in_c"])
        self.assertIsNotNone(self.transport.armed)       # a frame finished in C arms them again

    def test_a_frame_whose_call_failed_releases_what_it_took_and_fails(self):
        context = self.session()
        self.serving(3, stage=1)
        connection, resume = self.transport.serve_c(self.server, self.live, ("h", "m"), None)
        with self.assertRaisesRegex(RuntimeError, "controlled failure"):
            resume()
        self.assertEqual(self.resumed, [(0, True)])
        self.assertIn(("release", context.input.id, context.output.id, context.done), self.events)
        self.assertEqual(connection.replies[-1][0], 2)
        self.assertFalse(context.usable)

    def test_a_lost_reply_ends_the_session(self):
        context = self.session()
        self.serving(2)
        _connection, resume = self.transport.serve_c(self.server, self.live, ("h", "m"), None)
        self.assertEqual(self.states, [(0, True)])
        with self.assertRaises(OSError):
            resume()
        self.assertFalse(context.usable)

    def other_session(self, handle=88):
        process = self.process(43)
        process.handle = handle
        context = SimpleNamespace(process=process, closed=False)
        context.close = lambda: setattr(context, "closed", True)
        self.transport.contexts[(43, 7)] = context
        return context

    def calls_of(self, *turns):
        """`xmx_serve` returning each turn's (reason, served, got, connection) in order; the `others`
        it was given, per call."""
        calls = []

        def serve(s):
            calls.append(list(s.others))
            turn = turns[len(calls) - 1]
            if callable(turn):
                turn = turn()
            s.reason, s.served, s.got, s.connection = turn
            s.listening = 8 + len(calls)
            return s.reason
        self.runtime.serve = serve
        return calls

    def test_another_session_ending_is_cleaned_up_between_frames_and_c_goes_on(self):
        other = self.other_session()

        def ended():
            other.process.dead = True
            return 4, 5, 0, None
        calls = self.calls_of(ended, (0, 2, 144, 55))
        connection, resume = self.transport.serve_c(self.server, self.live, ("h", "m"), None)
        self.assertEqual(calls, [[88, None], [None, None]])   # watched, then gone
        self.assertTrue(other.closed)
        self.assertNotIn((43, 7), self.transport.contexts)
        self.assertIsNone(resume)
        self.assertEqual(connection.handle, 55)
        self.assertEqual(self.states, [(0, True)])               # one hand-over of the history, at the end
        self.assertEqual(self.server._handles, [10])
        self.assertEqual(self.tables, [self.live])               # the table is not filled again

    def test_a_handle_that_ends_nothing_is_not_watched_again(self):
        self.other_session()
        calls = self.calls_of((4, 0, 0, None), (0, 1, 144, 55))
        self.transport.serve_c(self.server, self.live, ("h", "m"), None)
        self.assertEqual(calls, [[88, None], [None, None]])
        self.assertIn((43, 7), self.transport.contexts)

    def test_the_sessions_own_end_leaves_the_pipe_to_the_daemon(self):
        context = self.session()

        def ended():
            context.process.dead = True
            return 4, 3, 0, None
        self.calls_of(ended)
        self.assertIsNone(self.transport.serve_c(self.server, self.live, ("h", "m"), None))
        self.assertEqual(self.server._handles, [9])
        self.assertEqual(self.states, [(0, True)])


class D3D12SteadyFrameTests(TransportCase):
    """A D3D12 client's steady frames in C (protocol 3, 2026-11-29): armed by its FRAME that ran in C;
    C gets the fence as the daemon moved it and gives it back; a frame it waited for and handed back
    is finished from its own packet, with no second wait."""

    def setUp(self):
        super().setUp()
        self.images.joins = True
        self.images.last = {"network_ms": 3.5, "in_c": True}
        self.images.serve_table = lambda s, live: True
        self.states = []
        self.images.serve_state = lambda s, answered: self.states.append(answered)
        self.images.resume_c = self.resume_c
        self.runtime = self.transport.backend.runtime
        self.runtime.serve_layout_ok = lambda: True
        self.server = SimpleNamespace(_handles=[7], path=r"\\.\pipe\nr-test", backlog=4, buffer_size=1 << 20)
        self.live = SimpleNamespace(path=None, live_path=None)
        for p in (patch.object(T, "_stdout_handle", return_value=1), patch.object(T, "SERVE_IN_C", True),
                  patch.object(T, "WINDOWS", True),
                  patch.dict(sys.modules, {"nr_pipe": SimpleNamespace(HandedConnection=Handed)})):
            p.start()
            self.addCleanup(p.stop)
        self.request(d3d12_packet())
        self.context = self.transport.contexts[(42, packet()["session"])]
        self.context.process.handle = 77
        self.request(d3d12_packet(T.FRAME, 5))

    def resume_c(self, raw, width, height, fmt, live, output, own, s, failed):
        own.acquired, own.released = s.result.stage >= 1, s.result.stage >= 2
        return output

    def test_a_frame_in_c_arms_them_and_c_moves_the_fence(self):
        armed = self.transport.armed
        self.assertTrue(armed["d3d12"])
        self.assertEqual(armed["request"][16:], encoded(d3d12_packet(T.FRAME, 5)))
        seen = {}

        def serve(s):
            seen.update(d3d12=s.d3d12, value=s.value, answered=s.answered, resets=s.resets,
                        motion=s.motion_session)
            s.value, s.answered = 12, 11          # three frames answered in C
            s.reason, s.served, s.got, s.connection, s.listening = 0, 3, 144, 55, 8
            return 0
        self.runtime.serve = serve
        connection, resume = self.transport.serve_c(self.server, self.live, ("h", "m"), None)
        self.assertEqual(seen, {"d3d12": 1, "value": 6, "answered": 5, "resets": int(T.GAME_RESETS),
                                "motion": 0})
        self.assertIsNone(resume)
        self.assertEqual((self.context.value, self.context.answered), (12, 11))
        self.assertEqual(self.states, [True])

    def test_a_frame_handed_back_is_finished_from_its_own_packet_without_a_second_wait(self):
        request = T.struct.pack("<4I", T.MAGIC, 1280, 720, 44) + encoded(d3d12_packet(T.FRAME, 9))

        def serve(s):
            s.value, s.answered = 8, 7             # one frame answered, then this one handed back
            ctypes.memmove(s.bytes, request, 144)
            s.reason, s.served, s.got, s.connection, s.listening = 1, 1, 144, 55, 8
            s.result.stage, s.result.status = 1, 3
            return 1
        self.runtime.serve = serve
        connection, resume = self.transport.serve_c(self.server, self.live, ("h", "m"), None)
        self.events.clear()
        width, height, fmt, metrics = resume()
        self.assertNotIn("wait", [e[0] for e in self.events])
        released = [e for e in self.events if e[0] == "release_at"]
        self.assertEqual(released, [("release_at", 1, 2, 1, 10, 1280 * 720 * 4,
                                     T.STAMP.pack(T.STAMP_MAGIC, 9, 0, 0), T.STAMP.size)])
        self.assertEqual((self.context.value, self.context.answered), (10, 9))
        self.assertEqual(connection.replies[-1][0], 0)
        self.assertEqual(self.transport.armed["request"], request)   # armed again by its own bytes

    def test_a_shrunk_frame_arms_them_at_render_scale_one(self):
        # The proxy's `shrink` (SHRUNK): its frame ran at scale 1 (`handle`), so the steady frames
        # after it take their graphs and settings at scale 1 too; C takes only frames that say SHRUNK
        # as the one that armed it did (libxmx `serve_d3d12`).
        scales = []
        self.images.serve_table = lambda s, live: scales.append(live.render_scale) or True

        def serve(s):
            s.reason, s.served, s.got, s.connection, s.listening = 0, 0, 144, 55, 8
            return 0
        self.runtime.serve = serve
        live = SimpleNamespace(path=None, live_path=None, render_scale=0.4)
        for value, byte in ((7, 6), (9, 2), (11, 4)):
            self.request(d3d12_packet(T.FRAME, value, driver_uuid=bytes(8) + bytes([byte]) + bytes(7)))
            self.assertIsNotNone(self.transport.serve_c(self.server, live, ("h", "m"), None))
        self.assertEqual(scales, [1.0, 0.4, 1.0])
        self.assertEqual(live.render_scale, 0.4)


if __name__ == "__main__":
    unittest.main()
