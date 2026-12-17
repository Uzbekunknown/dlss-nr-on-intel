"""Full GPU image path parity and fallback/rebuild contracts.

--host-only runs lifecycle/guard tests without touching Vulkan. --full-model
also compares the real model's output bytes/history with the daemon's CPU image
algorithm; device-path calls forbid full image views/downloads. This diagnostic
reads the final result only after process_device has returned.
"""
from __future__ import annotations
import pathlib as _nr_pathlib, sys as _nr_sys
_NR_ROOT = _nr_pathlib.Path(__file__).resolve().parents[2]
for _nr_d in ("src/engine", "src/ref", "src/daemon", "src/ipc", "tests/engine"):
    if str(_NR_ROOT / _nr_d) not in _nr_sys.path:
        _nr_sys.path.insert(0, str(_NR_ROOT / _nr_d))
import argparse
import contextlib
import os
import pathlib
import struct
import sys
import unittest
from types import SimpleNamespace
from unittest.mock import patch
import numpy as np

ROOT=pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/"src/ref"))
sys.path.insert(0,str(ROOT/"src/daemon"))
import nr_daemon
import nr_frame
import nr_image
import xmxres as X
import gpu_image_pipeline as G
from test_image_stats import FakeRuntime


def settings(**changes):
    values=dict(profile="standard",intensity=1.,detail_strength=1.,colour_strength=1.,
                render_scale=1.,temporal=.8,cut_limit=.18,hold=.4,release=8.,min_extent=128)
    values.update(changes)
    return SimpleNamespace(**values)


class FakeFrame:
    def __init__(self,rt,height,width):
        self._closed=False;self.rt=rt
        self.input=rt.buffer(height*width*16,np.float16)
        self.head=rt.buffer(height*width*(4 if rt.compact_head else 16))
        self.preparations=0;self.runs=0
    def _prepare_scratch(self,*args): self.preparations+=1
    def input_buffer(self): return self.input
    def run_device(self): self.runs+=1;return self.head


class FakeBackend:
    def __init__(self):
        self.runtime=FakeRuntime();self.runtime.input_fp16=True;self.runtime.compact_head=True
        self.frames=[]
        self.runtime.copy=lambda *args:None
    def frame(self,height,width,*,device_image_io=False):
        if not device_image_io: raise AssertionError("pipeline requested a host frame")
        frame=FakeFrame(self.runtime,height,width);self.frames.append(frame);return frame


class FakePreprocessor:
    def __init__(self,*args,**kwargs): self.closed=False;self.calls=[]
    def record(self,*args,**kwargs): self.calls.append(kwargs)
    def close(self): self.closed=True


class FakeFollower:
    def __init__(self,rt,*,frame_size,crop,inner_size):
        top,bottom,left,right=crop;ih,iw=inner_size
        self.full=rt.buffer((bottom-top)*(right-left)*3);self.pixels=rt.buffer((bottom-top)*(right-left)*3)
        self.resampled=rt.buffer(ih*iw*3);self.inner=rt.buffer(ih*iw*3)
        self.motions=[];self.share=1.;self.closed=False;self.active_passes=[]
    def record(self,motion,active_pass=True,**kwargs):
        self.motions.append(motion);self.active_passes.append(active_pass)
    def cut(self,stats,inner,limit): raise AssertionError("the pipeline records the cut test's reductions")
    def record_cut(self,stats,inner): return lambda limit: None if self.share==0 else stats.cut
    def close(self): self.closed=True


class FakeResampler:
    def __init__(self,*args,**kwargs): pass
    def record(self,*args): pass


class FakeComposer:
    def __init__(self,rt,*,frame_size,head_size,vk_format,crop,head_row_width,head_channels):
        height,width=frame_size;top,bottom,left,right=crop
        self.encoded=rt.buffer(height*width*4,np.uint8)
        self.neural=rt.buffer((bottom-top)*(right-left)*3)
        self.composed=rt.buffer((bottom-top)*(right-left)*3)
        self.closed=False
    def configure(self,**kwargs): self.controls=kwargs
    def record(self,*args,**kwargs): self.calls=getattr(self,"calls",[])+[kwargs];return self.encoded
    def close(self): self.closed=True


class FakeStats:
    def __init__(self,rt): self.cut=0.;self.bad=0;self.crop=None;self.known=None;self.checks=0
    def region(self,raw,width,height,fmt):
        self.known=self.crop or (0,height,0,width);return self.known
    find_region=region
    # The pipeline checks the last bounds inside its decode's submit and finds them afresh when
    # the bars moved: `known` is what the last search found, `crop` where the bars are now.
    def cached_region(self,width,height,fmt): return self.known
    def record_region_check(self,raw,width,height):
        self.checks+=1;return lambda: (self.crop or (0,height,0,width))==self.known
    def delta(self,*args,**kwargs): return self.cut
    def nonfinite(self,*args): return self.bad
    # the pipeline records these into its own submits and reads them after
    def record_delta(self,*args,**kwargs): return lambda decision_threshold=None: self.cut
    def record_nonfinite(self,*args,**kwargs): return lambda: self.bad
    def close(self): pass


class HostChecks(unittest.TestCase):
    def setUp(self):
        for name,value in (("GPUImageStats",FakeStats),("GPUImagePreprocessor",FakePreprocessor),
                           ("GPUImageResampler",FakeResampler),("GPUImageComposer",FakeComposer),
                           ("GPUImageFollower",FakeFollower)):
            current=patch.object(G,name,value);current.start();self.addCleanup(current.stop)
        self.backend=FakeBackend();self.pipe=G.GPUImagePipeline(self.backend)
        self.addCleanup(self.pipe.close)
        self.raw=self.backend.runtime.buffer(192*256*4,np.uint8)

    def test_default_daemon_takes_the_host_path(self):
        # Without NR_GPU_IMAGE, NR_GPU_TRANSPORT and NR_GPU_ONLY, and with no device whose GPU
        # image path is held to the host path's bytes (here no backend at all), a host frame is
        # accepted and reaches the host image path, and the GPU image pipeline is never built.
        # Where the path is exact the default takes it on Linux (the next test).
        class Reached(Exception): pass
        def region(*args): raise Reached
        class Connection:
            def __init__(self,data): self.data=data
            def recv(self,count):
                chunk,self.data=self.data[:count],self.data[count:]
                return chunk
            def sendall(self,data): raise AssertionError("answered before the host path")
        width,height=8,4
        frame=struct.pack("<4I",nr_daemon.MAGIC,width,height,37)+bytes(range(width*height*4))
        args=SimpleNamespace(live=SimpleNamespace(refresh=lambda:None),
                             letterbox=SimpleNamespace(region=region),dump=None,meter=None)
        keep={k:v for k,v in os.environ.items()
              if k not in ("NR_GPU_IMAGE","NR_GPU_TRANSPORT","NR_GPU_ONLY")}
        with patch.dict(os.environ,keep,clear=True),             patch.object(G,"GPUImagePipeline",side_effect=AssertionError("GPU image pipeline built")):
            with self.assertRaises(Reached):
                nr_daemon.process_connection(Connection(frame),None,args)
        self.assertEqual(args.image_transport,"cpu")

    def test_default_takes_the_gpu_path_where_it_is_exact_off_windows(self):
        # Unset, NR_GPU_IMAGE is on where the GPU image path is held to the host path's bytes
        # (xmxres.image_path_exact: here a library that divides through double) and the system
        # is not Windows, whose release sets the variable itself; 0 and 1 say so outright.
        class Lib:
            def __init__(self, divide): self.divide = divide
            def xmx_image_divide_f64(self): return self.divide
            def xmx_driver(self): return 0
        def backend(lib): return SimpleNamespace(runtime=SimpleNamespace(lib=lib))
        keep = {k: v for k, v in os.environ.items() if k != "NR_GPU_IMAGE"}
        with patch.dict(os.environ, keep, clear=True):
            with patch.object(nr_daemon.os, "name", "posix"):
                self.assertTrue(nr_daemon.gpu_image_wanted(backend(Lib(1))))
                self.assertFalse(nr_daemon.gpu_image_wanted(backend(Lib(0))))
                self.assertFalse(nr_daemon.gpu_image_wanted(None))
            with patch.object(nr_daemon.os, "name", "nt"):
                self.assertFalse(nr_daemon.gpu_image_wanted(backend(Lib(1))))
        for value, want in (("1", True), ("0", False)):
            with patch.dict(os.environ, {"NR_GPU_IMAGE": value}):
                self.assertEqual(nr_daemon.gpu_image_wanted(backend(Lib(1 - want))), want)

    def test_the_composition_reads_along_the_motion_itself(self):
        """NR_FOLLOW_IN_COMPOSE (the default): the follower leaves its active-extent pass out and
        the composition reads the network's last output and the game's last frame along the
        motion, with STALE; the network's history is still the follower's."""
        live=settings();pipe=self.pipe
        for _ in range(2): pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)
        follower=pipe.follower
        self.assertFalse(follower.active_passes[-1])
        self.assertIs(pipe.prep.calls[-1]["history"],follower.inner)
        call=pipe.compose.calls[-1]
        self.assertEqual(call["moved"],(8192,G.STALE))
        # the two read are this frame's previous ones, which then traded places with its own
        self.assertIs(call["history"],pipe.compose.neural);self.assertIs(call["previous"],pipe.active)
        with patch.object(G,"FOLLOW_IN_COMPOSE",False):
            pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)
        self.assertTrue(follower.active_passes[-1])
        self.assertIs(pipe.compose.calls[-1]["history"],follower.full)
        self.assertNotIn("moved",pipe.compose.calls[-1])

    @patch.object(G,"FOLLOW_IN_COMPOSE",False)
    def test_motion_is_followed_only_onto_a_history(self):
        live=settings();pipe=self.pipe
        pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)
        self.assertIsNone(pipe.follower)               # nothing yet to carry along it
        self.assertFalse(pipe.last["history"] or pipe.last["motion"])
        pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)
        follower=pipe.follower
        self.assertEqual(follower.motions,[8192])
        self.assertTrue(pipe.last["history"] and pipe.last["motion"])
        self.assertIs(pipe.prep.calls[-1]["history"],follower.inner)
        self.assertIs(pipe.compose.calls[-1]["history"],follower.full)
        self.assertIs(pipe.compose.calls[-1]["previous"],follower.pixels)
        pipe.stats.cut=.2                               # a cut even against the frame moved here
        pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)
        self.assertFalse(pipe.last["history"])
        self.assertIsNone(pipe.compose.calls[-1]["history"])
        pipe.stats.cut=0.;follower.share=0             # known nowhere
        pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)
        self.assertEqual((pipe.last["history"],pipe.last["cut"]),(False,0.0))
        follower.share=1                                # without motion, the identity history
        previous,target=pipe.previous_neural,pipe.compose.neural
        pipe.process_device(self.raw,256,192,37,live,motion_session=True)
        self.assertTrue(pipe.last["history"]);self.assertFalse(pipe.last["motion"])
        self.assertIs(pipe.compose.calls[-1]["history"],previous)
        # and the two traded places for the next frame, with no copy between them
        self.assertIs(pipe.previous_neural,target);self.assertIs(pipe.compose.neural,previous)
        self.assertEqual(len(follower.motions),3)
        pipe.process_device(self.raw,256,192,37,settings(temporal=0.,motion_session=True),motion=8192)
        self.assertFalse(pipe.last["motion"])
        pipe.process_device(self.raw,320,192,37,live,motion=8192,motion_session=True)   # another extent: rebuilt
        self.assertTrue(follower.closed);self.assertIsNone(pipe.follower)

    def test_a_games_own_word_on_its_resets_decides_the_history(self):
        """DirectX 12 (protocol 3): the game's reset drops the history, and its word that it did not
        start over keeps one its motion leads back to past the cut test's limit, which is still
        measured and said (`cut_over`); None is the cut test alone."""
        live=settings();pipe=self.pipe
        for _ in range(2): pipe.process_device(self.raw,256,192,37,live,motion=8192,game_reset=False,motion_session=True)
        self.assertTrue(pipe.last["history"] and pipe.last["motion"])
        pipe.stats.cut=.2                               # past the limit, and the game kept its shot
        pipe.process_device(self.raw,256,192,37,live,motion=8192,game_reset=False,motion_session=True)
        self.assertTrue(pipe.last["history"] and pipe.last["cut_over"])
        self.assertEqual(pipe.compose.calls[-1]["moved"],(8192,G.STALE))
        pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)        # nobody's word: the test
        self.assertFalse(pipe.last["history"] or pipe.last["cut_over"])
        pipe.stats.cut=0.
        for _ in range(2): pipe.process_device(self.raw,256,192,37,live,motion=8192,game_reset=False,motion_session=True)
        pipe.follower.share=0                           # known nowhere: dropped, whatever was said
        pipe.process_device(self.raw,256,192,37,live,motion=8192,game_reset=False,motion_session=True)
        self.assertFalse(pipe.last["history"])
        pipe.follower.share=1
        pipe.process_device(self.raw,256,192,37,live,game_reset=False,motion_session=True)  # no motion: the test, kept
        self.assertTrue(pipe.last["history"]);self.assertFalse(pipe.last["motion"])
        pipe.process_device(self.raw,256,192,37,live,game_reset=True,motion_session=True)   # the game started over
        self.assertFalse(pipe.last["history"] or pipe.last["cut_over"])
        self.assertEqual(pipe.history_frames,1)
        pipe.process_device(self.raw,256,192,37,live,motion=8192,game_reset=True,motion_session=True)
        self.assertFalse(pipe.last["history"])

    def test_no_history_first_frame_then_cut_and_reset(self):
        live=settings()
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertFalse(self.pipe.last["history"])
        self.assertEqual(self.pipe.history_frames,1)
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertTrue(self.pipe.last["history"])
        self.pipe.stats.cut=.2
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertFalse(self.pipe.last["history"])
        self.assertEqual(self.pipe.history_frames,1)
        self.pipe.stats.cut=0.
        self.pipe.reset_history()
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertFalse(self.pipe.last["history"])
        live.temporal=0.
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertEqual(self.pipe.history_frames,0)

    def test_a_session_without_motion_keeps_the_last_frame_as_bytes(self):
        """NR_RAW_PREVIOUS (the default): no float32 decode of the frame at its full extent, the
        composition reading the last frame's bytes, which a copy keeps; a motion session keeps
        the float32 decode, and motion arriving unannounced starts the history over in it."""
        pipe,live=self.pipe,settings();decoded=[]
        for _ in range(2): pipe.process_device(self.raw,256,192,37,live)
        pipe.decode.record=lambda *args: decoded.append(args)
        pipe.process_device(self.raw,256,192,37,live)
        call=pipe.compose.calls[-1]
        self.assertTrue(call["previous_raw"]);self.assertIs(call["previous"],pipe.previous_raw)
        self.assertFalse(decoded)
        pipe.change_metric=True                        # the metric reads the float32 frame
        pipe.process_device(self.raw,256,192,37,live)
        self.assertEqual(len(decoded),1);pipe.change_metric=False
        pipe.process_device(self.raw,256,192,37,live,motion=8192)   # unannounced: started over
        self.assertFalse(pipe.last["history"]);self.assertEqual(len(decoded),2)
        pipe.process_device(self.raw,256,192,37,live,motion=8192,motion_session=True)
        self.assertTrue(pipe.last["history"] and pipe.last["motion"]);self.assertEqual(len(decoded),3)
        with patch.object(G,"RAW_PREVIOUS",False):
            for _ in range(2): pipe.process_device(self.raw,256,192,37,live)
        self.assertFalse(pipe.compose.calls[-1]["previous_raw"])
        self.assertIs(pipe.compose.calls[-1]["previous"],pipe.active)   # traded places since

    def test_same_extent_skips_history_resize(self):
        """At 1:1 (active == inner), prep reads previous_neural directly and raw_mode skips inner_decode."""
        pipe,live=self.pipe,settings(render_scale=1.0)
        resizes,inner_decodes=[],[]
        pipe.process_device(self.raw,256,192,37,live)
        pipe.history_resize.record=lambda *args: resizes.append(args)
        pipe.inner_decode.record=lambda *args: inner_decodes.append(args)
        previous=pipe.previous_neural
        pipe.process_device(self.raw,256,192,37,live)
        self.assertFalse(resizes)
        self.assertFalse(inner_decodes)
        self.assertIs(pipe.prep.calls[-1]["history"],previous)
        live_scaled=settings(render_scale=0.5)
        pipe.process_device(self.raw,256,192,37,live_scaled)
        pipe.history_resize.record=lambda *args: resizes.append(args)
        pipe.inner_decode.record=lambda *args: inner_decodes.append(args)
        pipe.process_device(self.raw,256,192,37,live_scaled)
        self.assertEqual(len(resizes),1)
        self.assertEqual(len(inner_decodes),1)
        self.assertIs(pipe.prep.calls[-1]["history"],pipe.history_inner)

    def test_change_metric_off_records_neither_the_copy_nor_its_reduction(self):
        # NR_CHANGE_METRIC=0: the composition is asked for no float32 copy, the change's
        # reduction is never recorded, and the frame line's figure reads "off"
        slots=[]
        original=self.pipe.stats.record_delta
        def record_delta(*args,**kwargs):
            slots.append(kwargs.get("slot"));return original(*args,**kwargs)
        self.pipe.stats.record_delta=record_delta
        live=settings()
        for metric in (True,False):
            self.pipe.change_metric=metric;slots.clear()
            for _ in range(2):    # the second with a history: the cut test records too
                self.pipe.process_device(self.raw,256,192,37,live)
            self.assertEqual("change" in slots,metric)
            self.assertIn("cut",slots)
            self.assertEqual(self.pipe.compose.calls[-1]["composed"],metric)
            self.assertEqual(self.pipe.last["change"] is None,not metric)
        self.assertEqual(nr_daemon.change_text(None),"off")
        self.assertEqual(nr_daemon.change_text(.25),"0.25000")

    def test_profile_crop_scale_layout_and_closed_frame_rebuild(self):
        live=settings()
        self.pipe.process_device(self.raw,256,192,37,live)
        initial=self.pipe.frame;initial_prep=self.pipe.prep
        live.profile=next(name for name in nr_frame.PROFILES if name!="standard")
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertIs(self.pipe.frame,initial)
        self.assertFalse(self.pipe.last["history"])
        live.render_scale=.5
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertIsNot(self.pipe.frame,initial)
        self.assertTrue(initial_prep.closed)
        old=self.pipe.frame
        self.backend.runtime.compact_head=False
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertIsNot(self.pipe.frame,old)
        old=self.pipe.frame
        old._closed=True
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertIsNot(self.pipe.frame,old)
        checks=self.pipe.stats.checks
        self.pipe.stats.crop=(8,184,0,256)
        self.pipe.process_device(self.raw,256,192,37,live)
        self.assertEqual(self.pipe.last["crop"],(8,184,0,256))
        # the bars moved: the check in the decode's submit said so, and the frame was decoded
        # again on the bounds found afresh
        self.assertEqual(self.pipe.stats.checks,checks+1)
        self.assertEqual(self.pipe.stats.known,(8,184,0,256))
        self.assertFalse(self.pipe.last["history"])

    def test_fallbacks_before_recording_and_nonfinite_drops_history(self):
        live=settings()
        self.assertIn("A2B10G10R10",self.pipe.supported(256,192,97,live))
        self.assertIn("diagnostics",self.pipe.supported(256,192,37,live,diagnostic=True))
        # the interface mask and ten-bit frames are the GPU path's since 2026-12-12
        self.assertIsNone(self.pipe.supported(256,192,37,live,interface=True))
        self.assertIsNone(self.pipe.supported(256,192,64,live,interface=True))
        self.assertIn("enlarge",self.pipe.supported(160,28,37,settings(render_scale=.4)))
        self.assertIsNone(self.pipe.supported(64,32,37,settings(render_scale=1.)))
        for width,height in ((0,8),(8.5,8),(True,8)):
            with self.assertRaises(ValueError): self.pipe.process_device(self.raw,width,height,37,live)
        live.render_scale=np.nan
        with self.assertRaises(ValueError): self.pipe.process_device(self.raw,256,192,37,live)
        self.assertEqual(self.backend.frames,[])
        live.render_scale=1.
        self.pipe.process_device(self.raw,256,192,37,live)
        self.pipe.stats.bad=1
        with self.assertRaisesRegex(ValueError,"nonfinite"):
            self.pipe.process_device(self.raw,256,192,37,live)
        self.assertEqual(self.pipe.history_frames,0)
        self.assertEqual(self.backend.runtime.aborts,1)
        self.pipe.close();self.pipe.close()
        with self.assertRaisesRegex(ValueError,"closed"):
            self.pipe.process_device(self.raw,256,192,37,live)


def cpu_image_step(backend,letterbox,history,payload,width,height,fmt,live,motion=None):
    """Same preparation/history/native composition used in process_connection. `motion`: the
    frame's offsets, (height, width, 2) float32, cropped to the active region as `process` does."""
    whole=nr_daemon.decode(payload,width,height,fmt)
    crop=letterbox.region(whole,(width,height,fmt))
    top,bottom,left,right=crop
    colour=whole[top:bottom,left:right]
    ih,iw=colour.shape[:2]
    extent=nr_frame.render_extent(iw,ih,live.render_scale,live.min_extent)
    inner=nr_daemon.resample(colour,(extent[1],extent[0]))
    geometry=nr_frame.network_geometry(inner.shape[1],inner.shape[0],minimum=live.min_extent)
    shot=(width,height,fmt,top,bottom,left,right,live.profile)
    old_inner,old_neural,previous=history.take(shot,inner,live.cut_limit if live.temporal>0 else -1.,
        motion=None if motion is None else motion[top:bottom,left:right],colour=colour)
    features=nr_frame.build_features(inner,geometry=geometry,history=old_inner,
                                     **nr_frame.PROFILES[live.profile])
    head=geometry.crop(backend.run_features(features))
    channels=4 if old_neural is not None else 3
    neural=np.empty_like(colour) if live.temporal>0 else None
    grade=nr_frame.grade_for(**nr_frame.PROFILES[live.profile])
    encoded=np.frombuffer(bytearray(payload),np.uint8).reshape(height,width,4)
    fused=nr_frame.compose_encode(head[...,:channels],colour,encoded,top=top,left=left,
        bgra=nr_daemon.FORMATS[fmt][0]=="bgra8",intensity=live.intensity,
        history=old_neural,history_confidence=live.temporal,history_previous=previous,
        history_hold=live.hold,history_release=live.release,grade=grade,neural=neural)
    if fused is None: raise AssertionError("full-model parity needs native image library")
    if live.temporal>0: history.keep(shot,neural,inner,colour)
    return encoded.tobytes(),neural,crop,history.cut,old_neural is not None


class FullModelChecks(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not nr_frame.WEIGHTS.is_file() or nr_image.library() is None:
            raise RuntimeError("full model/native library is required for --full-model")
        if not X.image_path_exact():
            raise unittest.SkipTest(X.IMAGE_PATH_EXACT_ONLY)
        cls.backend=nr_frame.ResidentBackend(max_cached_frames=4)

    @classmethod
    def tearDownClass(cls): cls.backend.close()

    def test_exact_wire_and_history_while_forbidding_image_readbacks(self):
        rng=np.random.default_rng(735)
        pipe=G.GPUImagePipeline(self.backend)
        self.addCleanup(pipe.close)
        box,history=nr_daemon.Letterbox(),nr_daemon.History()
        live=settings(render_scale=.5)
        alternative=next(name for name in nr_frame.PROFILES if name!="standard")
        scenes={}
        sequence=(
            (96,160,37,8,88,{},0),
            (96,160,37,8,88,{},0),
            (96,160,37,8,88,{},1),
            (96,160,37,8,88,{"profile":alternative,"intensity":1.7},1),
            (112,176,44,8,104,{"profile":"standard"},0),
            (112,176,44,8,104,{"render_scale":1.0},0),
            (112,176,50,0,112,{},0),
            (112,176,50,0,112,{"temporal":0.},0),
        )
        original_download=X.Buffer.download
        readbacks=[]
        def reduced_only(buffer,*args,**kwargs):
            if buffer.kind!=X.HOST_READ:
                raise AssertionError("process_device downloaded a full image tensor")
            count=kwargs.get("count",args[1] if len(args)>1 else None)
            if count is None: raise AssertionError("metadata download must state its reduced count")
            readbacks.append(int(count))
            return original_download(buffer,*args,**kwargs)
        for turn,(height,width,fmt,top,bottom,changes,scene) in enumerate(sequence):
            for name,value in changes.items(): setattr(live,name,value)
            key=(height,width,fmt,top,bottom,scene)
            if key not in scenes:
                source=rng.integers(3,250,(height,width,4),dtype=np.uint8)
                if scene: source[...,:3]=255-source[...,:3]
                source[:top,:,:3]=0;source[bottom:,:,:3]=2
                scenes[key]=source
            raw=scenes[key].copy()
            payload=raw.tobytes()
            expected,neural,crop,cut,used_history=cpu_image_step(
                self.backend,box,history,payload,width,height,fmt,live)
            device=self.backend.runtime.buffer(raw.size,np.uint8,kind=X.DEVICE).upload(raw)
            try:
                self.assertFalse(device.mapped)
                with patch.object(X.Buffer,"view",side_effect=AssertionError("image host view")),\
                     patch.object(X,"host_view",side_effect=AssertionError("image host view")),\
                     patch.object(X.Buffer,"download",reduced_only),\
                     patch.object(X.Buffer,"download_into",side_effect=AssertionError("image readback")):
                    answer=pipe.process_device(device,width,height,fmt,live)
                actual=answer.download(np.uint8).tobytes()
                self.assertEqual(actual,expected,f"wire parity frame {turn}: {pipe.last}")
                self.assertEqual(pipe.last["crop"],crop)
                self.assertEqual(pipe.last["history"],used_history)
                self.assertAlmostEqual(pipe.last["cut"],cut,places=6)
                self.assertFalse(answer.mapped)
                self.assertFalse(pipe.frame.input_buffer().mapped)
                self.assertFalse(pipe.frame.head_buffer().mapped)
                if neural is not None:
                    got=pipe.previous_neural.download().reshape(neural.shape)
                    np.testing.assert_array_equal(got.view(np.uint32),neural.view(np.uint32),
                                                  err_msg=f"history parity frame {turn}")
            finally: device.free()
        self.assertTrue(readbacks)
        self.assertLessEqual(max(readbacks),max(176+112,((192*128*4)+1023)//1024))
        print(f"full model: {len(sequence)} exact wire/history frames; device calls read only reduced metadata")

    def test_exact_wire_and_history_with_the_change_metric_off(self):
        """The same frames with NR_CHANGE_METRIC=0: the composition's float32 copy and the
        change's reduction left out, the wire and the history the same bytes."""
        with patch.object(G,"CHANGE_METRIC",False):
            self.test_exact_wire_and_history_while_forbidding_image_readbacks()

    def test_exact_wire_and_history_with_the_last_frame_as_float32(self):
        """NR_RAW_PREVIOUS=0: the decode pass's float32 copy of the last frame for the
        composition, where the default reads its bytes: the same bytes out."""
        with patch.object(G,"RAW_PREVIOUS",False):
            self.test_exact_wire_and_history_while_forbidding_image_readbacks()

    def test_exact_wire_and_history_with_the_change_metric_on(self):
        """The same frames with NR_CHANGE_METRIC=1, the setup window's checkbox, which is off by
        default since 2026-11-15: the copy and its reduction recorded, the same bytes."""
        with patch.object(G,"CHANGE_METRIC",True):
            self.test_exact_wire_and_history_while_forbidding_image_readbacks()

    def test_exact_wire_and_history_along_motion_with_the_follow_pass(self):
        """The motion frames with NR_FOLLOW_IN_COMPOSE=0: the follower's active-extent pass
        writes the two images the composition reads; byte for byte the same as reading them
        along the motion in the composition, which the default test runs."""
        with patch.object(G,"FOLLOW_IN_COMPOSE",False):
            self.test_exact_wire_and_history_along_motion()

    def test_exact_wire_and_history_along_motion_in_c(self):
        """The same motion frames run as the transport runs them, joined into two submissions
        (G.LocalSubmits) and from the acquire to the release in libxmx (2026-11-29): the follower's
        passes and its cut test captured, its decision in C. Byte for byte the daemon's again, and
        the frames that follow motion ran in C."""
        self.test_exact_wire_and_history_along_motion(own=G.LocalSubmits,in_c=True)

    def test_exact_wire_and_history_along_motion_joined(self):
        """The same, joined but recorded each frame by Python (NR_FRAME_C=0)."""
        with patch.object(G,"FRAME_IN_C",False):
            self.test_exact_wire_and_history_along_motion(own=G.LocalSubmits,in_c=False)

    def test_exact_wire_and_history_along_motion(self, own=None, in_c=False):
        """The D3D12 transport's frames, each with its pixels' offsets to where they were: the
        pipeline's follower against the daemon's `History.follow`, byte for byte, frames that
        follow motion between ones that carry none. `own`: the frames joined as the transport's
        are; then one input buffer for all of them, as a session's shared input is."""
        rng=np.random.default_rng(1108)
        pipe=G.GPUImagePipeline(self.backend)
        self.addCleanup(pipe.close)
        kept=None
        if own is not None:
            kept=self.backend.runtime.buffer(96*160*4,np.uint8,kind=X.DEVICE)
            self.addCleanup(kept.free)
        ran_in_c=followed_in_c=0
        box,history=nr_daemon.Letterbox(),nr_daemon.History()
        live=settings(render_scale=.5)
        height,width,fmt=96,160,44
        base=rng.integers(3,250,(height,width,4),dtype=np.uint8)
        offsets=np.zeros((height,width,2),np.float32)
        offsets[...,0]=-2.0                       # every pixel was two to the left
        offsets[:,:2]=np.nan                      # and these were not on screen
        motion=self.backend.runtime.buffer(offsets.size,np.float32,kind=X.DEVICE).upload(offsets)
        self.addCleanup(motion.free)
        followed=0
        for turn in range(8):
            raw=np.roll(base,2*turn,axis=1).copy()
            raw[20:30,30+5*turn:50+5*turn,:3]=250  # and a block faster than the scene
            moving=turn%3!=2
            payload=raw.tobytes()
            expected,neural,crop,cut,used=cpu_image_step(self.backend,box,history,payload,width,
                height,fmt,live,motion=offsets if moving else None)
            device=(kept.upload(raw) if kept is not None
                    else self.backend.runtime.buffer(raw.size,np.uint8,kind=X.DEVICE).upload(raw))
            try:
                answer=pipe.process_device(device,width,height,fmt,live,
                                           motion=motion.address if moving else None,
                                           motion_session=True,own=own() if own else None)
                self.assertEqual(answer.download(np.uint8).tobytes(),expected,
                                 f"wire parity along motion, frame {turn}: {pipe.last}")
                self.assertEqual(pipe.last["history"],used)
                followed+=bool(pipe.last["motion"])
                ran_in_c+=bool(pipe.last.get("in_c"))
                followed_in_c+=bool(pipe.last.get("in_c") and pipe.last["motion"])
                if neural is not None:
                    got=pipe.previous_neural.download().reshape(neural.shape)
                    np.testing.assert_array_equal(got.view(np.uint32),neural.view(np.uint32),
                                                  err_msg=f"history parity along motion, frame {turn}")
            finally:
                if kept is None: device.free()
        self.assertGreaterEqual(followed,3)
        if in_c: self.assertGreaterEqual(followed_in_c,3)
        else: self.assertEqual(ran_in_c,0)
        print(f"full model: 8 exact wire/history frames, {followed} of them along motion, "
              f"{ran_in_c} in C ({followed_in_c} along motion)")


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--host-only",action="store_true")
    parser.add_argument("--full-model",action="store_true")
    args,remainder=parser.parse_known_args()
    if args.host_only and args.full_model: parser.error("--full-model uses Vulkan")
    sys.argv=[sys.argv[0],*remainder]
    suite=unittest.defaultTestLoader.loadTestsFromTestCase(HostChecks)
    if args.full_model: suite.addTests(unittest.defaultTestLoader.loadTestsFromTestCase(FullModelChecks))
    result=unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful())
