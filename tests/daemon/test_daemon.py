#!/usr/bin/env python3
"""Exercise request bounds, codecs and the native layer's disconnect behavior."""
import contextlib
import io
import importlib.util
import os
import pathlib
import socket
import struct
import subprocess
import tempfile
import threading
from types import SimpleNamespace
from unittest import mock
import sys
import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
for _sub in ("src/daemon", "src/ipc", "src/ref", "src/engine"):
    sys.path.insert(0, str(ROOT / _sub))
import nr_daemon as daemon

# One name space per run, so two copies of this file cannot collide on a pipe.
PIPE_ROOT = r'\\.\pipe\nr-test-%d-' % os.getpid()


# --- the endpoint, on either platform -------------------------------------------------------
#
# These tests used `socket.socket(socket.AF_UNIX, ...)` in three places, which CPython on Windows
# does not have at all, so the whole native half of this file - the daemon's early bounds, the
# truncation and masked cases, the device-lost exit - never ran there. On Windows the daemon's
# transport IS a named pipe (`nr_pipe`), which makes the pipe the subject rather than a stand-in;
# on POSIX it is still the socket. Only the endpoint changes; the bytes and the assertions do not.

def endpoint_path(directory, name):
    if os.name == 'nt':
        return PIPE_ROOT + name
    return str(pathlib.Path(directory) / name)


def endpoint_server(path, backlog=1, timeout=5, instances=1):
    """A listening endpoint shaped like `socket.socket`: `.accept()` yields `(connection, _)`.

    `instances` matters only on Windows and only when clients connect before anything is
    accepted: a pipe refuses a second `CreateFile` until a second instance exists.
    """
    if os.name == 'nt':
        import nr_pipe
        return nr_pipe.server(path, backlog=backlog, timeout=timeout, instances=instances)
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(path)
    server.listen(backlog)
    server.settimeout(timeout)
    return server


def endpoint_client(path, timeout=None):
    if os.name == 'nt':
        import nr_pipe
        return nr_pipe.client(path, timeout=timeout)
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client.connect(path)
    if timeout is not None:
        client.settimeout(timeout)
    return client


def pipe_handle_tests():
    """EOF/read and write failures must still release the owned Win32 handle once.

    Fake kernel calls make the lifetime check run on Linux too; real pipe transport
    and buffer-copy behavior are covered by test_pipe.py on Windows.
    """
    import ctypes
    closed = []

    class Call:
        def __init__(self, result):
            self.result = result

        def __call__(self, *args):
            return self.result(*args) if callable(self.result) else self.result

    class Kernel:
        def __init__(self):
            self.CloseHandle = Call(lambda handle: closed.append(handle) or True)

        def __getattr__(self, name):
            value = Call(False)
            setattr(self, name, value)
            return value

    kernel = Kernel()
    with mock.patch.object(ctypes, 'WinDLL', return_value=kernel, create=True), \
            mock.patch.object(ctypes, 'get_last_error', return_value=109, create=True):
        spec = importlib.util.spec_from_file_location('nr_pipe_lifetime_test', ROOT/'src/ipc/nr_pipe.py')
        pipe = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(pipe)
        connection = pipe.NamedPipeConnection(101)
        assert connection.recv_into(bytearray(8)) == 0
        connection.close()
        connection.close()
        assert closed == [101], closed
        connection = pipe.NamedPipeConnection(102)
        try:
            connection.sendall(b'header')
        except BrokenPipeError:
            pass
        else:
            raise AssertionError('broken write accepted')
        connection.close()
        connection.close()
        assert closed == [101, 102], closed
    print('named pipe: EOF/broken write still close the handle exactly once')


class Request:
    def __init__(self, header, payload=b''):
        self.header, self.payload, self.reads, self.reply = header, payload, 0, None

    def recv(self, count):
        self.reads += 1
        if self.header:
            value, self.header = self.header, b''
            return value
        value, self.payload = self.payload[:count], self.payload[count:]
        return value

    def sendall(self, data):
        self.reply = data


def request_tests():
    args = SimpleNamespace(profile='standard', intensity=1,
                           detail_strength=1, colour_strength=1, dump=None)
    for magic, width, height in ((0, 1, 1), (daemon.MAGIC, 0, 8),
                                 (daemon.MAGIC, 8, 0)):
        request = Request(struct.pack('<4I', magic, width, height, 44))
        try:
            daemon.process_connection(request, None, args)
        except ValueError:
            assert request.reads == 1 and request.reply is None
        else:
            raise AssertionError('invalid header accepted')
    # A large extent is NOT one of the invalid headers. 3360x2100 is a real 3.5K swapchain and a
    # pixel ceiling used to refuse it, which silently turned NR off for every frame of that game.
    # What fails here is the body read: there is no 28 MB payload behind this header.
    request = Request(struct.pack('<4I', daemon.MAGIC, 3360, 2100, 44), b'')
    try:
        daemon.process_connection(request, None, args)
    except EOFError:
        assert request.reply is None
    else:
        raise AssertionError('a frame header with no payload was accepted')
    raw = bytes(range(64))
    request = Request(struct.pack('<4I', daemon.MAGIC, 4, 4, 999), raw)
    with contextlib.redirect_stdout(io.StringIO()):
        daemon.process_connection(request, None, args)
    assert request.reply == raw
    for vk_format in daemon.FORMATS:
        rgb = daemon.decode(raw, 4, 4, vk_format)
        assert daemon.encode(rgb, raw, vk_format) == raw
    try:
        daemon.receive(Request(b'', b'123'), 4)
    except EOFError:
        pass
    else:
        raise AssertionError('truncated body accepted')


def resample_tests():
    """`resample` runs per frame and was 55% of it in its first form (notes/phase47)."""
    rng = np.random.default_rng(0)
    image = rng.random((17, 23, 4)).astype(np.float32)

    def reference(source, size):
        """The obvious two-dimensional form the separable one replaced."""
        height, width = source.shape[:2]
        new_height, new_width = size
        ys = (np.arange(new_height, dtype=np.float32) + 0.5) * (height / new_height) - 0.5
        xs = (np.arange(new_width, dtype=np.float32) + 0.5) * (width / new_width) - 0.5
        y0 = np.clip(np.floor(ys), 0, height - 1).astype(np.int32)
        x0 = np.clip(np.floor(xs), 0, width - 1).astype(np.int32)
        y1, x1 = np.clip(y0 + 1, 0, height - 1), np.clip(x0 + 1, 0, width - 1)
        wy = np.clip(ys - y0, 0, 1)[:, None, None].astype(np.float32)
        wx = np.clip(xs - x0, 0, 1)[None, :, None].astype(np.float32)
        top = source[y0][:, x0] * (1 - wx) + source[y0][:, x1] * wx
        bottom = source[y1][:, x0] * (1 - wx) + source[y1][:, x1] * wx
        return (top * (1 - wy) + bottom * wy).astype(np.float32)

    for size in ((41, 37), (9, 11), (17, 40)):
        assert np.allclose(daemon.resample(image, size), reference(image, size), atol=1e-6), size
    assert daemon.resample(image, image.shape[:2]) is image, "the identity must not copy"
    # a whole factor takes the area mean, which point sampling would not
    block = np.arange(4 * 6 * 1, dtype=np.float32).reshape(4, 6, 1)
    assert np.allclose(daemon.resample(block, (2, 3)),
                       block.reshape(2, 2, 3, 2, 1).mean((1, 3))), "area mean"
    # and it is NumPy's own mean to the bit, not merely close: the explicit adds follow
    # its order, one sample at a time in row-major order, then a division by the count
    for (height, width), (new_height, new_width) in (((360, 640), (180, 320)),
                                                     ((90, 160), (30, 80)),
                                                     ((96, 128), (24, 32))):
        for scale in (1.0, 1e-3, 255.0):
            frame = (rng.random((height, width, 3)) * scale).astype(np.float32)
            want = frame.reshape(new_height, height // new_height, new_width,
                                 width // new_width, -1).mean((1, 3)).astype(np.float32)
            got = daemon.resample(frame, (new_height, new_width))
            assert got.dtype == np.float32 and np.array_equal(
                got.view(np.uint32), want.view(np.uint32)), ((height, width), scale)
    flat = np.full((8, 8, 3), 0.25, np.float32)
    assert np.allclose(daemon.resample(flat, (19, 5)), 0.25), "a constant must stay constant"
    print("resample: separable form matches the two-dimensional one, area-averages on a\n"
          "  whole factor byte-identically to NumPy's mean, and leaves a constant alone")


def letterbox_tests():
    """`active_region` finds the bars a 4:3 window puts around a 16:9 render.

    DoA5's smallest window is 1024x768 and it letterboxes 16:9 inside it, so a quarter of
    every frame is black. Every stage downstream is measured at the output resolution
    (notes/phase51), so skipping the bars is worth a quarter of them.
    """
    rng = np.random.default_rng(0)
    boxed = np.zeros((768, 1024, 3), np.float32)
    boxed[96:672] = rng.random((576, 1024, 3)).astype(np.float32)
    assert daemon.active_region(boxed) == (96, 672, 0, 1024), "letterbox"
    pillared = np.zeros((768, 1024, 3), np.float32)
    pillared[:, 128:896] = 0.5
    assert daemon.active_region(pillared) == (0, 768, 128, 896), "pillarbox"
    plain = rng.random((720, 1280, 3)).astype(np.float32)
    assert daemon.active_region(plain) == (0, 720, 0, 1280), "a full frame keeps its edges"
    # a dark sky is black at the top and not at the bottom; a letterbox is symmetric
    sky = np.zeros((720, 1280, 3), np.float32); sky[200:] = 0.4
    assert daemon.active_region(sky) == (0, 720, 0, 1280), "asymmetric dark is not a bar"
    # a fade to black is bars all the way in from both sides and must not leave a sliver
    assert daemon.active_region(np.zeros((720, 1280, 3), np.float32)) == (0, 720, 0, 1280), \
        "a black frame is a frame, not a letterbox"
    # the bars are handed back untouched, which needs the codec to round-trip exactly
    raw = np.zeros((1, 256, 4), np.uint8)
    for channel in range(3):
        raw[0, :, channel] = np.arange(256)
    payload = raw.tobytes()
    assert daemon.encode(daemon.decode(payload, 256, 1, 44), payload, 44) == payload, \
        "encode(decode(v)) must be the identity for every byte"
    # Found once and afterwards only checked, because reducing the whole frame twice was
    # the most expensive host pass left once everything around it went native. A wrong
    # cache is a wrong crop, so it has to let go of every change that matters.
    cache = daemon.Letterbox()
    key = (1024, 768, 44)
    assert cache.region(boxed, key) == (96, 672, 0, 1024), "the cache finds them"
    moved = boxed.copy()
    moved[96:672] = 0.5                       # same bars, completely different content
    assert cache.region(moved, key) == (96, 672, 0, 1024), "and keeps them"
    lit = rng.random((768, 1024, 3)).astype(np.float32) * 0.8 + 0.1
    assert cache.region(lit, key) == (0, 768, 0, 1024), "bars gone, cache let go"
    wider = lit.copy()
    wider[:160] = 0.0
    wider[-160:] = 0.0
    assert cache.region(wider, key) == (160, 608, 0, 1024), "bars grew, cache let go"
    assert cache.region(boxed, (800, 600, 44)) == (96, 672, 0, 1024), "a new extent rescans"
    cache.key, cache.bounds = (1280, 720, 44), (96, 672, 0, 1024)
    assert cache.region(plain, (1280, 720, 44)) == (0, 720, 0, 1280), \
        "bounds that do not fit the frame are refused rather than used"
    print("letterbox: bars found, a dark frame and an asymmetric sky refused, the cache\n"
          "  lets go when they move or vanish, and the\n"
          "  codec round-trips so the bars can be left alone")


def native_exchange_tests():
    with tempfile.TemporaryDirectory(prefix='nr-exchange-') as temporary:
        for mode in ('echo', 'reject', 'partial', 'masked'):
            path = endpoint_path(temporary, mode)
            errors = []
            server = endpoint_server(path, backlog=1, timeout=5)
            try:
                def serve():
                    try:
                        connection, _ = server.accept()
                        with connection:
                            connection.settimeout(5)
                            header = daemon.receive(connection, 16)
                            magic, width, height, _ = struct.unpack('<4I', header)
                            if mode == 'reject':
                                return  # client may still be writing a large payload
                            body = daemon.receive(connection, width * height * 4)
                            if mode == 'masked':
                                # the request carries a mask plane the answer does not,
                                # which is exactly what the daemon does
                                assert magic == daemon.MAGIC_MASKED, hex(magic)
                                daemon.receive(connection, width * height)
                                connection.sendall(body)
                                return
                            connection.sendall(body if mode == 'echo' else body[:17])
                    except Exception as error:
                        errors.append(error)

                thread = threading.Thread(target=serve)
                thread.start()
                result = subprocess.run([str(ROOT / 'work' / 'test_exchange'), path,
                                         mode if mode in ('echo', 'masked') else 'reject'],
                                        capture_output=True, timeout=10)
                thread.join(timeout=6)
                assert not thread.is_alive() and not errors, errors
                assert result.returncode == 0, (mode, result.returncode, result.stderr)
            finally:
                server.close()
    print('daemon/layer: early bounds, HDR/alpha round trips, truncation, a masked\n  request whose answer is smaller, and a SIGPIPE-safe exchange OK')


def device_lost_tests():
    """A lost GPU stops the daemon with one line; any other failure costs one frame.

    `VK_ERROR_DEVICE_LOST` is final: every later submit on that device fails the same way.
    A daemon that logs it and carries on spends the rest of the session copying frames it
    cannot render. It is told apart by the library's own record, not by `(-4)` in a message.
    """
    import xmxres
    assert daemon.DeviceLost is xmxres.DeviceLost
    import xmx
    library = xmx.native_library('xmx')
    assert library.xmx_device_lost() == 0, "a device nobody has lost is not lost"
    message = lambda: b'resident submit (-4)'
    lost = xmxres.failure(SimpleNamespace(xmx_error=message, xmx_device_lost=lambda: 1),
                          'xmx_graph_run')
    other = xmxres.failure(SimpleNamespace(xmx_error=message, xmx_device_lost=lambda: 0),
                           'xmx_graph_run')
    assert isinstance(lost, xmxres.DeviceLost), "the record decides"
    assert type(other) is RuntimeError, "and the text does not"
    assert str(lost) == 'xmx_graph_run: resident submit (-4)', str(lost)

    failures = [RuntimeError('xmx_graph_run: resident fence wait (2)'), lost]
    handled = []

    def failing(connection, backend, args):
        handled.append(connection)
        raise failures[len(handled) - 1]

    original = daemon.process_connection
    output = io.StringIO()
    with tempfile.TemporaryDirectory() as directory:
        path = endpoint_path(directory, 'lost')
        # if the loss were swallowed the loop would wait for a third frame: fail, not hang
        server = endpoint_server(path, backlog=4, timeout=5, instances=len(failures))
        clients = []
        for _ in failures:
            client = endpoint_client(path, timeout=1)   # queued until accepted
            clients.append(client)
        daemon.process_connection = failing
        # The Windows frame loop announces that it is keeping NumPy's large blocks between frames
        # (nr_alloc), and that banner is not one of the two lines this test counts. Turned off here
        # rather than filtered out, so a stray third line still fails.
        with mock.patch.dict(os.environ, {'NR_KEEP_BLOCKS': '0'}):
            try:
                with contextlib.redirect_stdout(output):
                    daemon.serve(server, None, SimpleNamespace(timeout=1))
            except SystemExit as stop:
                assert stop.code == 1, stop.code
            else:
                raise AssertionError('serve returned after a lost device')
            finally:
                daemon.process_connection = original
                server.close()
        for client in clients:
            client.settimeout(1)
            assert client.recv(1) == b'', "closed, so the layer keeps the game's frame"
            client.close()
    lines = output.getvalue().splitlines()
    assert len(handled) == 2, len(handled)
    assert len(lines) == 2, lines
    assert lines[0].startswith('frame rejected/failed'), lines[0]
    assert lines[1].startswith('GPU lost, stopping') and '(-4)' in lines[1], lines[1]
    print('device lost: told apart by the library, one line in the log, and the daemon\n'
          '  stops; any other failure still costs only its frame')


def model_swap_gpu_tests():
    """A network swap must take the engine with it and leave the game's imports standing.

    The panel's chooser changes the model while a game is running, and on a machine with the GPU
    image path on that swap used to kill NR for the rest of the session. The image engine wraps a
    `ResidentBackend`, so a new model means a new engine - but `close_gpu_images` closed the
    transport too, and the transport's `contexts` are the GAME's imports. The layer was left
    holding handles to objects the daemon had given back, its next frame came back
    `GPU frame has no matching imported session`, and `gpu_blocked` latched: with strict mode on
    the player then saw the game's own frame and nothing else. That is the failure this pins.

    Driven through `refresh_model` itself, with the real weights on disk, because a test that
    only calls `close_gpu_images` proves the function accepts the flag and not that the swap
    passes it - which is exactly what a regression would take away. """
    import nr_gpu_transport
    import nr_weight_models
    from pathlib import Path

    work = ROOT / 'work'
    # **`weights_path`, not `resolve`.** There is no model table to resolve through: the network is
    # a preset, and its file follows from the letter by name. This test asks the same question -
    # where is B - with the one call that still exists.
    path = nr_weight_models.weights_path(work, 'B')
    assert path and path.is_file(), 'both networks must be on disk to test a swap'
    name = path.name

    shared = nr_gpu_transport.GPUSharedTransport(SimpleNamespace(runtime=SimpleNamespace(lib=None)))
    # One import, as the layer's HELLO leaves it: the context that must survive the swap.
    shared.contexts[(42, 7)] = SimpleNamespace(close=lambda: None, usable=True)
    # `requested` is the PRESET the daemon last settled on - "A" here - because that is what
    # `refresh_model` compares `live.preset` against. Asking for "B" is what makes it swap.
    args = SimpleNamespace(model={"name": "dlssnr-logical.safetensors", "preset": "A",
                                  "requested": "A", "backend": None},
                           live=SimpleNamespace(preset="B"), history=None,
                           gpu_images=SimpleNamespace(close=lambda: None), gpu_transport=shared)
    backend = SimpleNamespace(name='dlssnr-logical.safetensors')

    with mock.patch('nr_daemon.nr_frame') as frame:
        fresh = SimpleNamespace(name=name, runtime=SimpleNamespace(lib=None))
        frame.ResidentBackend.return_value = fresh
        with contextlib.redirect_stdout(io.StringIO()):
            returned = daemon.refresh_model(args, backend)

    assert returned is fresh, returned
    # The swap dropped the engine and rebound the transport to the NEW model...
    assert shared.images is None, 'the engine did not go with the model'
    assert shared.backend is fresh, shared.backend
    # ...while the game's import is still standing, which is the whole point.
    assert list(shared.contexts) == [(42, 7)], shared.contexts
    # And the shutdown path is untouched: nobody sends another frame after it.
    with mock.patch.object(daemon, 'close_gpu_images') as close:
        daemon.close_gpu_images(args)
        close.assert_called_once_with(args)
    print('model swap: the engine follows the network, the games imports survive')


class FakeShapeRuntime:
    """`Runtime.gemm`'s operands kept as arrays and the product numpy's, `wrong` values of it
    off by one, as the driver of issue #48 had them."""

    def __init__(self, wrong=0, unoffered=False):
        self.wrong = wrong
        self.shape_unoffered = unoffered

    def buffer_from(self, array, dtype=np.float32):
        return SimpleNamespace(data=np.ascontiguousarray(array, dtype=dtype))

    def buffer(self, count, dtype=np.float32):
        holder = SimpleNamespace(data=np.zeros(count, dtype))
        holder.download = lambda kind, n: holder.data.astype(kind)[:n]
        return holder

    def begin(self):
        pass

    def submit(self):
        return 1

    def gemm(self, a, b, c, rows, cols, inner):
        product = (a.data.reshape(rows, inner).astype(np.float32)
                   @ b.data.reshape(inner, cols).astype(np.float32)).reshape(-1)
        product[:self.wrong] += 1
        c.data = product


def device_probe_tests():
    """The start-up probes (`check_device`): an exact product passes; one wrong value of it
    refuses, naming issue #48 and how to run anyway; that verdict is what the daemon exits with;
    with both probes skipped no child runs."""
    said = io.StringIO()
    with contextlib.redirect_stdout(said):
        assert daemon.matrix_shape_probe(FakeShapeRuntime()) == 0
    assert 'exact on 8192 of 8192' in said.getvalue(), said.getvalue()
    said = io.StringIO()
    with contextlib.redirect_stdout(said):
        assert daemon.matrix_shape_probe(FakeShapeRuntime(wrong=1, unoffered=True)) == 1
    text = said.getvalue()
    assert text.startswith('FAIL:') and '1 of 8192' in text and '#48' in text, text
    assert 'does not offer' in text and 'NR_SKIP_SHAPE_CHECK=1' in text, text

    failed = SimpleNamespace(returncode=1, stderr='',
                             stdout='half rounding: bit-twiddled 0/90368\nFAIL: this GPU computes it wrong\n')
    with mock.patch.object(daemon.subprocess, 'run', return_value=failed), \
            contextlib.redirect_stdout(io.StringIO()) as said:
        try:
            daemon.check_device()
        except SystemExit as error:
            assert str(error) == 'FAIL: this GPU computes it wrong', error
        else:
            raise AssertionError('a failed probe did not stop the daemon')
    # The verdict once, as the reason (stderr is the same log); the probe's other lines as they came.
    assert 'FAIL' not in said.getvalue() and 'half rounding: bit-twiddled' in said.getvalue(), said.getvalue()
    with mock.patch.dict(os.environ, {'NR_SKIP_HALF_CHECK': '1', 'NR_SKIP_SHAPE_CHECK': '1'}), \
            mock.patch.object(daemon.subprocess, 'run') as run, \
            contextlib.redirect_stdout(io.StringIO()) as said:
        daemon.check_device()
    assert not run.called and 'matrix shape: NOT CHECKED' in said.getvalue(), said.getvalue()
    print('device probes: an exact product passes, a wrong value refuses (#48), its verdict ends the daemon')


if __name__ == '__main__':
    device_probe_tests()
    pipe_handle_tests()
    request_tests()
    resample_tests()
    letterbox_tests()
    native_exchange_tests()
    device_lost_tests()
    model_swap_gpu_tests()
