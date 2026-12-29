"""GPU preparation, inference and composition with only reduced host metadata.

The host transport wrapper uploads raw bytes and downloads final bytes once. process_device
is the same image algorithm for external GPU buffers; its pixels never cross the CPU.
"""
from __future__ import annotations
import ctypes
import os
import time
import numpy as np
import xmxres as X
import nr_frame
from gpu_image_preprocess import GPUImagePreprocessor, GPUImageResampler
from gpu_image_compose import GPUImageComposer, fallback_reason
from gpu_image_history import GPUImageFollower, STALE
from gpu_image_stats import GPUImageStats

# nr_daemon's MASK_COVERAGE_LIMIT: an interface mask that holds more of the active region than this
# is the scene standing still, not a HUD, and is dropped (notes/phase43).
MASK_COVERAGE_LIMIT = 0.55


def interface_limit(area):
    """The most held pixels a mask may count in an active region of `area` pixels and still be
    used: the largest count c for which nr_daemon's `held.mean() > MASK_COVERAGE_LIMIT`, c / area
    in double, is false. image_compose.comp compares the count with it."""
    count = min(int(area * MASK_COVERAGE_LIMIT), area)
    while count < area and (count + 1) / area <= MASK_COVERAGE_LIMIT:
        count += 1
    while count > 0 and count / area > MASK_COVERAGE_LIMIT:
        count -= 1
    return count

# The history's buffers trade places at the end of a frame instead of being copied (see
# `_process_device`); NR_HISTORY_SWAP=0 is the comparison, the three copies as before.
HISTORY_SWAP = os.environ.get("NR_HISTORY_SWAP", "1") != "0"
# The change a frame's answer made (`change` in the daemon's frame line): a number for the log,
# and the composition's float32 copy exists only for it. Off by default since 2026-11-15, as in
# nr_daemon.CHANGE_METRIC: neither is recorded (0.2-0.4 ms of a 1280x720 frame, 1-1.5 at
# 1920x1080) and the line reads `change off`; NR_CHANGE_METRIC=1 (the setup window's checkbox)
# records both. The answer and the history are the same bytes either way.
CHANGE_METRIC = os.environ.get("NR_CHANGE_METRIC", "0") != "0"
# With motion, the composition reads the network's last output and the game's last frame along it
# itself (GPUImageComposer.record's `moved`) since 2026-11-15, where the follower's active-extent
# pass wrote both as full-resolution float32 images for it to read back: the same bytes, two
# images fewer written and read a frame. NR_FOLLOW_IN_COMPOSE=0 runs the pass, to compare.
FOLLOW_IN_COMPOSE = os.environ.get("NR_FOLLOW_IN_COMPOSE", "1") != "0"
# A session no motion comes in (every Vulkan game's): the composition reads the game's last frame
# as the bytes it came in (a copy of them, four bytes a pixel), decoded as the decode pass does,
# where that pass wrote a float32 copy of it, twelve bytes a pixel, for this one read; the same
# values. With motion its reads are the history's five-tap ones, and it stays float32.
# NR_RAW_PREVIOUS=0 keeps the float32 copy everywhere.
RAW_PREVIOUS = os.environ.get("NR_RAW_PREVIOUS", "1") != "0"
# A frame in two submissions where it was six (2026-11-26): the shared buffers' acquire, the
# letterbox check, the decode and the cut test in the first, behind the client's semaphore; the
# history, prep, the network's captured graph, the composition and the release in the second, which
# signals the client. Between six submissions, each waited for on the CPU, the GPU stood idle 1.3 ms
# a frame, in a game as on the light client (work/gpuidle-1126). The same commands in the same
# order, so the same bytes. NR_ONE_SUBMIT=0 keeps the six.
JOIN_SUBMITS = os.environ.get("NR_ONE_SUBMIT", "1") != "0"


class LocalSubmits:
    """The hand-over for a frame with no client (benchmarks and tests): the frame's submissions
    joined as the transport's are (`nr_gpu_transport._Ownership`), with no buffer handed over and
    no semaphore."""

    def __init__(self):
        self.acquired = self.released = False

    def acquire_now(self):
        self.acquired = True

    def record_acquire(self, rt):
        pass

    def submit_first(self, rt):
        rt.batch_submit()
        self.acquired = True

    def record_release(self, rt):
        pass

    def submit_last(self, rt):
        rt.batch_submit()
        self.released = True


# The frame in C (2026-11-26): a joined frame without motion runs from the acquire to the release
# in libxmx (`xmx_frame_run`), its image passes captured beforehand as graphs (`_FrameGraphs`), so
# the daemon's Python records nothing between its two submissions and decides nothing there. The
# same commands, so the same bytes. NR_FRAME_C=0 keeps the frame's own recording each frame.
FRAME_IN_C = os.environ.get("NR_FRAME_C", "1") != "0"


class _Taken:
    """The hand-over once the C frame's first submission took the buffers and the frame went back
    to Python (bars that moved): nothing to take again, and the caller releases them as before."""
    acquired, released = True, False

    def acquire_now(self):
        pass


class _FrameGraphs:
    """The frame's image passes captured as graphs for the C frame, for the settings in force.
    `first`: the letterbox's check, the decode and, from the second frame of a history, the cut
    test; `pre`: the history's resize and prep, with timestamps 0 and 1 around them; `post`: the
    head's check, the composition, the frame's bytes kept and the change metric, between
    timestamps 2 and 3. Each by parity, which buffer of each of the history's pairs is this
    frame's (they trade places every frame), and pre and post by a history kept or dropped.
    Captured as each is first needed; all freed together when anything they hold changes."""

    def __init__(self, key, objects, parity_of):
        self.key, self.objects, self.parity_of, self.graphs = key, objects, parity_of, {}

    def holds(self, key, objects):
        """The same settings and the very same buffer objects. A buffer's id is a slot that a new
        buffer takes once the old one is freed (a session's shared buffers after a resize, the stats'
        scratch grown), and captured passes still hold the old one's address: identity, not ids."""
        return (self.key == key and len(self.objects) == len(objects)
                and all(a is b for a, b in zip(self.objects, objects)))

    def get(self, name, capture):
        graph = self.graphs.get(name)
        if graph is None:
            graph = self.graphs[name] = capture()
        return graph

    def free(self):
        for graph in self.graphs.values():
            graph.free()
        self.graphs = {}


class GPUImagePipeline:
    def __init__(self, backend):
        self.backend, self.rt = backend, backend.runtime
        self.change_metric = CHANGE_METRIC
        self.stats = GPUImageStats(self.rt)
        self.key = None
        self.history_key = None
        self.history_frames = 0
        self._raw_mode = False      # set by process_device for each frame (RAW_PREVIOUS)
        self.buffers = []
        self.prep = self.compose = None
        self.follower = None   # made at the first frame with motion
        self.raw = None
        self.wire = None
        self.mask = None       # the interface mask's buffer, made at the first masked frame
        self.last = {}
        self.frame = None
        self._fg = None        # the image passes captured for the C frame (_FrameGraphs)
        self._c_last = None    # the C frame just answered, which xmx_serve's frames repeat (serve_table)
        self.frame_in_c = FRAME_IN_C
        self._closed = False

    def supported(self, width, height, vk_format, live, *, interface=False, diagnostic=False):
        if self._closed: return "GPU image pipeline is closed"
        reason = fallback_reason(vk_format=vk_format, detail_strength=live.detail_strength,
                                 colour_strength=live.colour_strength, interface=interface)
        if reason: return reason
        if not self.rt.input_fp16: return "GPU image preparation requires NR_INPUT_FP16=1"
        if diagnostic: return "dump/meter diagnostics use the reference CPU image path"
        if any(not isinstance(v,(int,np.integer)) or isinstance(v,(bool,np.bool_)) or v<1
               for v in (width,height)): return "invalid frame extent"
        if int(width)*int(height)>0xffffffff//16: return "frame exceeds GPU image indexing capacity"
        if live.profile not in nr_frame.PROFILES: return "unknown image profile"
        values=(live.intensity,live.temporal,live.hold,live.release,live.cut_limit,live.render_scale,
                live.min_extent)
        if not np.isfinite(values).all(): return "GPU image settings must be finite"
        if not .05<=live.render_scale<=1: return "render scale must be between 0.05 and 1"
        if not 128<=live.min_extent<=4096: return "minimum network extent must be 128..4096"
        inner_width, inner_height = nr_frame.render_extent(
            int(width), int(height), float(live.render_scale), int(live.min_extent))
        if inner_width > width or inner_height > height:
            return "GPU image preparation cannot enlarge the active image; use the CPU image path"
        return None

    def _buffer(self, count, dtype=np.float32):
        buffer = self.rt.buffer(count, dtype, kind=X.DEVICE)
        self.buffers.append(buffer)
        return buffer

    def _clear(self):
        # The captured passes hold the buffers' addresses: they go first.
        self._c_last = None
        if self._fg is not None: self._fg.free(); self._fg = None
        if self.prep is not None: self.prep.close()
        if self.compose is not None: self.compose.close()
        if self.follower is not None: self.follower.close()
        for buffer in self.buffers: buffer.free()
        self.buffers = []
        self.prep = self.compose = self.follower = None
        self.frame = None  # cached graph lifetime belongs to the backend, not this wrapper
        self.key = self.history_key = None
        self.history_frames = 0

    def reset_history(self):
        """Drop the temporal link when transport/fallback stops using this image path."""
        self.history_key = None
        self.history_frames = 0
        self._c_last = None

    def _configure(self, width, height, fmt, crop, live):
        top,bottom,left,right=crop
        ah,aw=bottom-top,right-left
        iw,ih=nr_frame.render_extent(aw,ah,float(live.render_scale),int(live.min_extent))
        geometry=nr_frame.network_geometry(iw,ih,minimum=int(live.min_extent))
        if iw>aw or ih>ah:
            raise ValueError("GPU image preparation requires an inner extent no larger than the active image")
        key=(width,height,fmt,crop,ih,iw,geometry.network_height,geometry.network_width,
             bool(self.rt.compact_head),bool(self.rt.input_fp16))
        if key!=self.key or getattr(getattr(self,"frame",None),"_closed",False):
            self._clear()
            self.frame=self.backend.frame(geometry.network_height,geometry.network_width,
                                          device_image_io=True)
            self.frame._prepare_scratch(None)
            self.prep=GPUImagePreprocessor(self.rt,width,height,fmt,inner_size=(ih,iw),
                network_size=(geometry.network_height,geometry.network_width),crop=crop)
            self.active=self._buffer(ah*aw*3)
            self.inner=self._buffer(ih*iw*3)
            self.previous_inner=self._buffer(ih*iw*3)
            self.previous_active=self._buffer(ah*aw*3)
            self.previous_neural=self._buffer(ah*aw*3)
            self.previous_raw=self._buffer(width*height,np.uint32)
            self.history_inner=self._buffer(ih*iw*3)
            self.decode=GPUImageResampler(self.rt,(height,width),(ah,aw),crop=crop,vk_format=fmt)
            self.inner_decode=GPUImageResampler(self.rt,(height,width),(ih,iw),crop=crop,vk_format=fmt)
            self.history_resize=GPUImageResampler(self.rt,(ah,aw),(ih,iw))
            self.compose=GPUImageComposer(self.rt,frame_size=(height,width),head_size=(ih,iw),
                vk_format=fmt,crop=crop,head_row_width=geometry.network_width,
                head_channels=4 if self.rt.compact_head else 16)
            # The composer's neural target trades places with `previous_neural` every frame
            # (the end of `_process_device`), so either may be the composer's when this
            # pipeline is cleared: both are freed with the pipeline's own buffers.
            self.buffers.append(self.compose.neural)
            self.key=key
        self._same_extent=(aw==iw and ah==ih)
        self.geometry=geometry
        # The last frame kept as bytes or as float32 (RAW_PREVIOUS): a change starts over.
        hkey=(width,height,fmt,crop,live.profile,ih,iw,self._raw_mode)
        if hkey!=self.history_key:
            self.history_frames=0
            self.history_key=hkey
        self.compose.configure(intensity=live.intensity,history_confidence=live.temporal,
            history_hold=live.hold,history_release=live.release,
            blend_scale=getattr(self.backend,"blend_scale",nr_frame.BLEND_SCALE),
            grade=nr_frame.grade_for(**nr_frame.PROFILES[live.profile]),keep_neural=live.temporal>0,
            detail_strength=live.detail_strength,colour_strength=live.colour_strength)
        return ih,iw,ah,aw

    def process_device(self, raw, width, height, fmt, live, motion=None, output=None, game_reset=None,
                       motion_session=False, own=None, interface=None):
        """Return a device wire-image buffer. Only line maxima and scalar reductions are read.

        ``motion``: the device address of each pixel's offset to where its surface was on the
        frame before this pipeline was last given, two float32 a pixel at the frame's extent,
        NaN where it was not on screen; the history then follows it (`History.follow`).
        ``output``: a buffer of the frame's bytes for the composition to write the answer into,
        which is then what is returned - the transport's shared output, saving its copy. On a
        refused frame it may hold part of an answer; the transport hands it on only on success.
        ``game_reset``: a DirectX 12 game's own word on this frame (protocol 3), None from a
        client that says nothing, as every Vulkan one. True: its upscaler started its history
        over here, and so does this pipeline, whatever the cut test reads. False: it did not, so
        a history its motion leads back to is the shot before this one and is kept even where the
        cut test reads past the limit (still measured, and said in the log: `cut_over`). None:
        the cut test alone decides, as it always did.
        ``motion_session``: the client may hand motion (a DirectX 12 session with room for it),
        so the game's last frame is kept as float32 for the history's reads along it.
        ``own``: the shared buffers' hand-over (`nr_gpu_transport._Ownership`, or `LocalSubmits`).
        Given, the frame runs in two submissions where it can (`JOIN_SUBMITS`), the acquire
        recorded into the first and the release into the last, and ``own.released`` says the
        buffers went back. Where it cannot, ``own.acquire_now()`` takes them before anything, and
        the caller releases them after, as before. The transport gives one only with an output to
        compose into, since its copy into the shared output would come after the release.
        ``interface``: the layer's interface mask, a byte a pixel at the frame's extent: the held
        pixels come back as the game drew them, as `nr_daemon.process`'s control mask and restore
        do, unless they cover more than MASK_COVERAGE_LIMIT of the active region; `last`'s
        "interface" then holds the count and the area. A host frame's alone, so never with
        `own`."""
        reason=self.supported(width,height,fmt,live,interface=interface is not None)
        self._c_last=None
        if reason: raise ValueError(reason)
        # Motion in a session that said none: float32 from here, the history starting over
        # (the history's key changes), rather than a follow reading a last frame never decoded.
        self._raw_mode=RAW_PREVIOUS and not motion_session and motion is None
        try:
            if interface is not None and own is not None:
                raise ValueError("an interface mask comes with a host frame, not a shared one")
            return self._process_device(raw,width,height,fmt,live,motion,output,game_reset,own,
                                        interface)
        except Exception:
            self.rt.abort()
            self.reset_history()
            raise

    # -- the frame in C ----------------------------------------------------------------------

    def _frame_graphs(self, raw, output, width, height, iw, ih, aw, ah, live, follower=None):
        """The captured passes for the settings in force, started afresh when anything they hold
        changes: the pipeline's own buffers (`_clear` frees them first), the shared buffers, the
        profile, the composition's flags, the bars' bounds and the stats' scratch; in a session with
        motion, the follower and its cut test's scratch too."""
        # The stats' scratch the captured passes read and write, made now at its final size: a
        # later, larger one would move under them. Their ids are in the key besides.
        channels=4 if self.rt.compact_head else 16
        raw_cut=self._raw_mode and self._same_extent and follower is None
        counts={"cut":-(-iw*ih//1024) if raw_cut else -(-iw*ih*3//1024),"change":-(-aw*ah*3//1024),
                "head":-(-self.geometry.network_width*self.geometry.network_height*channels//1024)}
        if follower is not None:
            counts.update(follow_share=-(-iw*ih//1024),follow_apart=-(-iw*ih*3//1024))
        for slot,count in counts.items(): self.stats._reduction_storage(count,slot)
        self.stats._storage(max(8,width+height,counts["cut"],counts["change"]))
        objects=(raw,output,self.frame,self.frame.input_buffer(),self.frame.head_buffer(),self.stats.output,
                 *(b for slot in counts for b in self.stats.slots[slot]),
                 self.compose,self.prep,self.decode,self.inner_decode,self.history_resize,
                 *((follower,*follower.buffers) if follower is not None else ()))
        key=(self.key,live.profile,self._raw_mode,self.change_metric,live.temporal>0,
             self.compose.keep_neural,self.compose.has_grade,self.compose.detailed,self.stats.key,
             self.stats.bounds)
        fg=self._fg
        if fg is None or not fg.holds(key,objects):
            if fg is not None: fg.free()
            neural=self.compose.neural
            fg=self._fg=_FrameGraphs(key,objects,lambda:0 if self.compose.neural is neural else 1)
        return fg,counts

    def _capture(self, record):
        self.rt.begin()
        try:
            record()
            return self.rt.capture()
        except Exception:
            self.rt.abort()
            raise

    def _record_first(self, raw, width, height, iw, ih, cut, motion=None):
        """`motion`: a frame whose history follows it, as `_process_device`'s `follow`: the network's
        last output resampled, both follow passes and the follower's cut test, where the cut was."""
        self.stats.record_region_check(raw,width,height)
        if not self._raw_mode or self.change_metric: self.decode.record(raw,self.active)
        raw_cut=self._raw_mode and self._same_extent and motion is None
        if not raw_cut: self.inner_decode.record(raw,self.inner)
        if motion is not None:
            follower=self.follower
            self.history_resize.record(self.previous_neural,follower.resampled)
            follower.record(motion,neural=self.previous_neural,previous=self.previous_active,active=self.active,
                            previous_inner=self.previous_inner,inner=self.inner,active_pass=False)
            follower.record_cut(self.stats,self.inner)
        elif cut:
            if raw_cut:
                self.stats.record_delta(raw,self.previous_raw,width,height,slot="cut",
                                        raw_bounds=self.key[3],vk_format=self.key[2])
            else:
                self.stats.record_delta(self.inner,self.previous_inner,iw,ih,slot="cut")

    def _record_pre(self, raw, live, history, follow=False):
        """`follow`: the history the follower resampled along the motion in the first submission."""
        self.rt.rec_timestamp(0)
        if history and not follow and not self._same_extent:
            self.history_resize.record(self.previous_neural,self.history_inner)
        inner_history=(self.follower.inner if follow else
                       (self.previous_neural if self._same_extent else self.history_inner)) if history else None
        self.prep.record(raw,self.frame.input_buffer(),history=inner_history,**nr_frame.PROFILES[live.profile])
        self.rt.rec_timestamp(1)

    def _record_post(self, raw, output, width, height, aw, ah, live, history, motion=None):
        """`motion`: a history kept along it, the composition reading the last output and frame
        moved there itself (FOLLOW_IN_COMPOSE)."""
        raw_mode=self._raw_mode
        self.rt.rec_timestamp(2)
        head=self.frame.head_buffer()
        self.stats.record_nonfinite(head,self.geometry.network_width,self.geometry.network_height,
                                    4 if self.rt.compact_head else 16,slot="head")
        if history and motion is not None:
            self.compose.record(raw,head,history=self.previous_neural,previous=self.previous_active,
                                moved=(motion,STALE),target=output,composed=self.change_metric)
        else:
            save_raw=bool(raw_mode and live.temporal>0 and history)
            self.compose.record(raw,head,history=self.previous_neural if history else None,
                                previous=(self.previous_raw if raw_mode else self.previous_active) if history else None,
                                target=output,composed=self.change_metric,previous_raw=raw_mode and history,
                                save_previous_raw=save_raw)
        if raw_mode and live.temporal>0 and not (history and motion is None):
            self.rt.copy(raw,self.previous_raw,width*height*4)
        if self.change_metric: self.stats.record_delta(self.compose.composed,self.active,aw,ah,slot="change")
        self.rt.rec_timestamp(3)

    def _frame_in_c(self, raw, width, height, fmt, live, output, game_reset, own, graph, configured, crop,
                    started, motion=None):
        """A joined frame run by libxmx from the acquire to the release (`xmx_frame_run`), its image
        passes captured (`_FrameGraphs`); this keeps the history's state as `_process_device` does.
        `motion`: the device address of the frame's offsets, which its history follows (2026-11-29)."""
        a,counts=self._c_args(raw,width,height,live,output,game_reset,own,graph,configured,crop,motion)
        res=X.FrameResult()
        called=time.perf_counter()
        try:
            self.rt.frame_run(a,res)
            if res.status==3: self._c_exact(a,res,live,motion)
        finally:
            own.acquired=own.acquired or res.stage>=1
            own.released=own.released or res.stage>=2
        return self._c_done(raw,width,height,fmt,live,output,game_reset,own,a,res,counts,configured,crop,
                            started,called,motion)

    def _c_exact(self, a, res, live, motion=None):
        """Status 3: the cut test's compensated sum cannot decide, so its float64 sum does, as in
        GPUImageStats, and the frame goes on from its second submission. With motion, the follower's
        whole test as `_process_device` runs it, from the words the first submission wrote."""
        game_reset=None if a.game_reset<0 else bool(a.game_reset)
        if a.follow:
            stats,follower=self.stats,self.follower

            def reduction(slot,channels,threshold=None):
                words=stats.slots[slot][1].download(np.uint32,3)
                return stats._delta_value(words,follower.inner_width,follower.inner_height,channels,threshold,
                                          stats.slots[slot][0])
            # `_active_known` runs the active extent's pass with this frame's buffers if it must.
            follower._active=(motion,self.previous_neural,self.previous_active,self.active,follower.full,
                              follower.pixels,follower.known)
            follower._active_done=False
            cut=follower._cut(stats,live.cut_limit,lambda:reduction("follow_share",1),
                              lambda threshold:reduction("follow_apart",3,threshold))
            kept=(not game_reset and cut is not None and (cut<=live.cut_limit or game_reset is False))
            exact=0.0 if cut is None else cut
        else:
            exact=self.stats._exact_delta(a.cut_elements,a.cut_count,self.stats.slots["cut"][0])
            kept=(live.temporal>0 and self.history_frames>0 and exact<=live.cut_limit
                  and game_reset is not True)
        self.rt.frame_second(a,kept,res)
        res.cut=exact

    def _trade(self):
        """This frame's buffers become the previous ones by trading places, as `_process_device`'s do:
        the parity of the C frame's graphs."""
        self.compose.neural,self.previous_neural=self.previous_neural,self.compose.neural
        self.inner,self.previous_inner=self.previous_inner,self.inner
        self.active,self.previous_active=self.previous_active,self.active

    def _graphs_for(self, fg, raw, output, width, height, configured, live, parity, cut, motion):
        """The first, pre and post graphs of a parity, a history behind the frame (`cut`) and a
        motion its history follows (None: none), each captured where not yet."""
        ih,iw,ah,aw=configured
        first=fg.get(("first",parity,cut,motion),
                     lambda:self._capture(lambda:self._record_first(raw,width,height,iw,ih,cut,motion)))
        follow=motion is not None
        pre=[fg.get(("pre",parity,h,follow and h),
                    lambda h=h:self._capture(lambda:self._record_pre(raw,live,h,follow and h)))
             for h in (False,True)]
        post=[fg.get(("post",parity,h,motion if h else None),
                     lambda h=h:self._capture(lambda:self._record_post(raw,output,width,height,aw,ah,live,h,
                                                                       motion if h else None)))
              for h in (False,True)]
        return first,pre,post

    def _c_args(self, raw, width, height, live, output, game_reset, own, graph, configured, crop=None,
                motion=None):
        """The C frame's FrameArgs, its graphs for this parity and history captured where not yet.
        With `motion` and a history behind the frame, the history follows it (`_process_device`'s
        `follow`), and the cut test is the follower's."""
        ih,iw,ah,aw=configured
        follower=self._follower(width,height,crop,ih,iw) if motion is not None else None
        fg,counts=self._frame_graphs(raw,output,width,height,iw,ih,aw,ah,live,follower)
        parity,cut=fg.parity_of(),self.history_frames>0
        follow=motion is not None and live.temporal>0 and cut
        first,pre,post=self._graphs_for(fg,raw,output,width,height,configured,live,parity,cut,
                                        motion if follow else None)
        a=X.FrameArgs()
        a.first,a.net=first.id,graph.id
        a.pre[0],a.pre[1],a.post[0],a.post[1]=pre[0].id,pre[1].id,post[0].id,post[1].id
        a.a,a.b=getattr(own,"a",-1),getattr(own,"b",-1)
        a.wait,a.wait_value=getattr(own,"wait",-1),getattr(own,"wait_value",0) or 0
        a.signal,a.signal_value=getattr(own,"signal",-1),getattr(own,"signal_value",0) or 0
        stamp=getattr(own,"stamp",None)
        if stamp:
            a.stamp_bytes,a.stamp_offset=len(stamp),getattr(own,"stamp_offset",0)
            ctypes.memmove(a.stamp,stamp,len(stamp))
        a.region=self.stats.output.id
        a.cut=self.stats.slots["cut"][1].id if cut else -1
        a.cut_count,a.cut_elements,a.cut_limit=counts["cut"],iw*ih*3,float(live.cut_limit)
        a.nonfinite=self.stats.slots["head"][1].id
        a.change=self.stats.slots["change"][1].id if self.change_metric else -1
        a.change_count,a.change_elements=counts["change"],aw*ah*3
        a.temporal=1 if live.temporal>0 else 0
        a.history_frames=self.history_frames
        a.game_reset=-1 if game_reset is None else int(bool(game_reset))
        a.share=-1
        if follow:
            a.follow=1
            a.cut,a.share=self.stats.slots["follow_apart"][1].id,self.stats.slots["follow_share"][1].id
            a.cut_count,a.cut_elements=counts["follow_apart"],iw*ih*3
            a.share_count,a.share_elements=counts["follow_share"],iw*ih
        return a,counts

    def _c_done(self, raw, width, height, fmt, live, output, game_reset, own, a, res, counts, configured, crop,
                started, called, motion=None):
        """The C frame's end in Python: the frame handed back (the bars moved) done as before, the
        head's check, the history's state, the figures; and what the steady frames start from."""
        self._c_last=None
        if res.status==1:
            # The bars moved: found afresh and the frame done as before, its buffers already taken.
            self.stats.key=None
            return self._process_device(raw,width,height,fmt,live,motion,output,game_reset,_Taken())
        history=bool(res.history)
        if not history: self.history_frames=0
        if res.status==2:
            self.history_frames=0
            raise ValueError("GPU network head contains nonfinite values; original frame retained")
        change=None
        if self.change_metric:
            change=(self.stats._exact_delta(a.change_elements,a.change_count,self.stats.slots["change"][0])
                    if res.change_exact else res.change)
        done=time.perf_counter()
        if live.temporal>0:
            # As `_process_device`: this frame's buffers become the previous ones by trading places.
            self._trade()
        self.history_frames=self.history_frames+1 if live.temporal>0 else 0
        follow=bool(a.follow)
        self._c_figures(res,1000*(called-started)+res.first_ms,change,crop,1000*(time.perf_counter()-done),
                        follow,bool(history and res.cut>live.cut_limit))
        # What `xmx_serve` answers the next frames from, when nothing changes (serve_table).
        self._c_last={"raw":raw,"output":output,"width":width,"height":height,"configured":configured,
                      "crop":crop,"counts":counts,"a":X.FrameArgs.from_buffer_copy(a),"motion":motion}
        return output if output is not None else self.compose.encoded

    def _c_figures(self, res, host_ms, change, crop, metadata_ms=0.0, follow=False, cut_over=False):
        """`last` for a C frame: prep from its host time and the GPU's stamps, as before. `follow`:
        its history followed the client's motion; `cut_over`: a history the game's word kept past
        the cut's limit."""
        pre_ms,net_ms,post_ms=((res.stamps[i+1]-res.stamps[i])/1e6 for i in range(3))
        self.last={"preprocess_ms":host_ms+pre_ms,"network_ms":net_ms,
                   "compose_ms":post_ms,"metadata_history_ms":metadata_ms,
                   "network":(self.geometry.network_width,self.geometry.network_height),
                   "change":change,"cut":res.cut,"history":bool(res.history),"motion":follow,"crop":crop,
                   "cut_over":cut_over,"joined":True,"in_c":True}
        self.backend.split=(0.0,net_ms/1000,0.0)

    # -- the steady frames off the pipe in C (2026-11-28) ------------------------------------------

    def serve_table(self, s, live):
        """`s` (xmxres.ServeArgs) for the steady frames `xmx_serve` answers: the C frame just answered
        as their constant part, and its graphs by parity and by history, those of the other parity
        captured now where no frame has needed them yet. False where the last frame did not run in C,
        or the change metric, which only Python reads exactly, is on."""
        last=self._c_last
        if last is None or self._fg is None or self.change_metric: return False
        raw,output,width,height=last["raw"],last["output"],last["width"],last["height"]
        fg,temporal,motion=self._fg,live.temporal>0,last.get("motion")
        s.frame=last["a"]
        for row in (s.first,s.pre,s.post):
            for p in (0,1): row[p][0]=row[p][1]=-1
        # With a history every frame has one behind it (it counts from 1 after any frame), and the two
        # parities alternate; without one, neither happens. In a session with motion every frame with
        # a history behind it follows the motion.
        for _ in (0,1) if temporal else (0,):
            p=fg.parity_of()
            cut=temporal
            first,pre,post=self._graphs_for(fg,raw,output,width,height,last["configured"],live,p,cut,
                                            motion if cut else None)
            s.first[p][int(cut)]=first.id
            for h in (False,True) if temporal else (False,):
                s.pre[p][int(h)],s.post[p][int(h)]=pre[h].id,post[h].id
            if temporal: self._trade()
        s.cut_words=self.stats.slots["follow_apart" if motion is not None else "cut"][1].id
        s.follow,s.share_words=0,-1
        if motion is not None and temporal:
            # The follower's cut test, whatever the frame that armed them was.
            ih,iw=last["configured"][:2]
            counts=last["counts"]
            s.follow,s.share_words=1,self.stats.slots["follow_share"][1].id
            s.frame.cut_count,s.frame.cut_elements=counts["follow_apart"],iw*ih*3
            s.frame.share_count,s.frame.share_elements=counts["follow_share"],iw*ih
        s.parity=fg.parity_of()
        s.history_frames=self.history_frames
        return True

    def serve_state(self, s, answered):
        """The history's state back from `xmx_serve` (`s`): the parity by trading places as its frames
        did, the count; and, where its last frame was answered there, that frame's figures."""
        if self._fg is not None and s.parity!=self._fg.parity_of(): self._trade()
        self.history_frames=s.history_frames
        if answered and self._c_last is not None:
            res=s.result
            self._c_figures(res,s.last_prep_ms-(res.stamps[1]-res.stamps[0])/1e6,None,self._c_last["crop"],
                            follow=bool(s.frame.follow),cut_over=bool(res.history and res.cut>s.frame.cut_limit))

    def resume_c(self, raw, width, height, fmt, live, output, own, s, failed):
        """A frame `xmx_serve` began and handed back, its ServeArgs `s`: finished as `_frame_in_c`
        finishes one from its `frame_run`. `failed`: the frame's own call failed."""
        last=self._c_last
        if last is None: raise RuntimeError("a frame handed back with no C frame behind it")
        started=called=time.perf_counter()
        a,res=s.frame,s.result
        try:
            try:
                if failed: raise X.failure(self.rt.lib,"xmx_frame_run")
                if res.status==3: self._c_exact(a,res,live,last.get("motion"))
            finally:
                own.acquired=own.acquired or res.stage>=1
                own.released=own.released or res.stage>=2
            game_reset=None if a.game_reset<0 else bool(a.game_reset)
            return self._c_done(raw,width,height,fmt,live,output,game_reset,own,a,res,last["counts"],
                                last["configured"],last["crop"],started,called,last.get("motion"))
        except Exception:
            self.rt.abort()
            self.reset_history()
            raise

    def _follower(self, width, height, crop, ih, iw):
        if self.follower is None:
            self.follower=GPUImageFollower(self.rt,frame_size=(height,width),crop=crop,inner_size=(ih,iw))
        return self.follower

    def _interface(self, interface, width, height):
        """The mask's buffer filled for this frame: four words of header, the count at zero, then
        the mask's bytes (image_mask.glsl)."""
        mask=np.frombuffer(interface,np.uint8)
        if mask.size!=width*height:
            raise ValueError("the interface mask has a byte for each pixel")
        nbytes=16+(width*height+3)//4*4
        if self.mask is None or self.mask.nbytes!=nbytes:
            if self.mask is not None: self.mask.free()
            self.mask=self.rt.buffer(nbytes//4,np.uint32,kind=X.HOST_WRITE)
        words=np.zeros(nbytes,np.uint8)
        words[16:16+mask.size]=mask
        self.mask.upload(words.view(np.uint32))
        return self.mask

    def _process_device(self, raw, width, height, fmt, live, motion=None, output=None, game_reset=None,
                        own=None, interface=None):
        started=time.perf_counter()
        # The letterbox: the last frame's bounds are checked inside the decode's own submit, which
        # spares a submit and its wait (0.25 ms a frame, 11-26), and a frame whose bars moved is
        # decoded again on the bounds found afresh, so every frame decodes on its own bounds as when
        # the check came first. A first frame, or a new size, finds them before anything.
        crop=self.stats.cached_region(width,height,fmt)
        check=crop is not None
        # Two submissions (JOIN_SUBMITS) where the frame can have them: bounds known before the
        # frame is read, so nothing reads the shared input ahead of the acquire; the network's
        # commands captured; no per-pass profile. Otherwise the acquire comes first, as before.
        configured=graph=None
        if own is not None:
            if JOIN_SUBMITS and check and not X.profiling():
                configured=self._configure(width,height,fmt,crop,live)
                graph=self.frame.captured_graph()
            # With motion too since 2026-11-29, where the composition follows it itself.
            if (graph is not None and self.frame_in_c and (motion is None or FOLLOW_IN_COMPOSE) and HISTORY_SWAP
                    and self.rt.frame_layout_ok()):
                return self._frame_in_c(raw,width,height,fmt,live,output,game_reset,own,graph,configured,
                                        crop,started,motion)
            if graph is None: own.acquire_now()
        if not check: crop=self.stats.find_region(raw,width,height,fmt)
        first=True
        while True:
            ih,iw,ah,aw=configured if configured is not None else self._configure(width,height,fmt,crop,live)
            configured=None
            follow=motion is not None and live.temporal>0 and self.history_frames>0
            follower=self._follower(width,height,crop,ih,iw) if follow else None
            # One submit for the decode and what reads it before the CPU decides anything: the
            # letterbox's check, and the cut test, or with motion the follower and its cut test's
            # two reductions. They ran as separate submits in this order, and each image pass is
            # still recorded behind a barrier (`xmx_rec_image_pipeline`).
            raw_mode=self._raw_mode
            self.rt.begin()
            # The first submission of a joined frame takes the shared buffers itself, behind the
            # client's semaphore; one decoded again on new bounds has them already.
            joined_first=graph is not None and first
            if joined_first: own.record_acquire(self.rt)
            holds=self.stats.record_region_check(raw,width,height) if check else None
            # Without motion only the change metric reads the frame as float32 at its full extent.
            if not raw_mode or self.change_metric: self.decode.record(raw,self.active)
            raw_cut=raw_mode and self._same_extent and not follow
            if not raw_cut: self.inner_decode.record(raw,self.inner)
            cut_of=None
            if follow:
                self.history_resize.record(self.previous_neural,follower.resampled)
                follower.record(motion,neural=self.previous_neural,previous=self.previous_active,
                                active=self.active,previous_inner=self.previous_inner,inner=self.inner,
                                active_pass=not FOLLOW_IN_COMPOSE)
                cut_of=follower.record_cut(self.stats,self.inner)
            elif self.history_frames:
                if raw_cut:
                    cut_of=self.stats.record_delta(raw,self.previous_raw,width,height,slot="cut",
                                                   raw_bounds=crop,vk_format=fmt)
                else:
                    cut_of=self.stats.record_delta(self.inner,self.previous_inner,iw,ih,slot="cut")
            if joined_first: own.submit_first(self.rt)
            else: self.rt.submit()
            first=False
            if holds is None or holds(): break
            crop=self.stats.find_region(raw,width,height,fmt)
            check=False
        # Bars that moved can put the frame on another field, whose network is not captured yet:
        # then the rest of it runs as before, and the caller releases what the first submission took.
        if graph is not None: graph=self.frame.captured_graph()
        if follow:
            # Known nowhere, or a cut even against the last frame moved here: no history. A game
            # that said it did not start over keeps it past the limit, though not where its
            # motion is known nowhere.
            cut=cut_of(live.cut_limit)
            history=(not game_reset and cut is not None
                     and (cut<=live.cut_limit or game_reset is False))
            cut=0.0 if cut is None else cut
        else:
            cut=cut_of(live.cut_limit) if cut_of is not None else 0.0
            history=(live.temporal>0 and self.history_frames>0 and cut<=live.cut_limit
                     and not game_reset)
        # Where the game's word kept a history the cut test alone would have dropped.
        cut_over=bool(history and cut>live.cut_limit)
        if not history: self.history_frames=0
        mask=limit=None
        if interface is not None:
            # Set before the recording: the composer's settings take the mask's address and the
            # count past which it is dropped, for this frame's active region.
            mask=self._interface(interface,width,height)
            limit=interface_limit((crop[1]-crop[0])*(crop[3]-crop[2]))
            self.compose.set_mask(mask,limit)
        self.rt.begin()
        if graph is not None: self.rt.rec_timestamp(0)
        if history and not follow and not self._same_extent:
            self.history_resize.record(self.previous_neural,self.history_inner)
        inner_history=(self.follower.inner if follow else
                       (self.previous_neural if self._same_extent else self.history_inner)) if history else None
        self.prep.record(raw,self.frame.input_buffer(),
            history=inner_history,**nr_frame.PROFILES[live.profile])
        if graph is not None:
            # The network's captured commands between this recording and the next, in the one
            # submission; their time comes from the GPU's timestamps on either side.
            self.rt.rec_timestamp(1)
            self.rt.batch_cut()
            self.rt.batch_graph(graph)
            head=self.frame.head_buffer()
            self.rt.begin()
            self.rt.rec_timestamp(2)
        else:
            self.rt.submit()
            prepared=time.perf_counter()
            head=self.frame.run_device()
            ran=time.perf_counter()
            self.rt.begin()
        # The head's check, the composition and the change it made, in one submit. The
        # composition now runs before the check is read; when the head is not finite its answer
        # is dropped as before (the transport copies it out only on success), the history
        # restarts, and the buffers do not trade places, so the neural it kept is never read.
        nonfinite_of=self.stats.record_nonfinite(head,self.geometry.network_width,
            self.geometry.network_height,4 if self.rt.compact_head else 16,slot="head")
        if mask is not None: self.stats.record_interface(mask,width,height,crop)
        if history and follow and FOLLOW_IN_COMPOSE:
            # The follower's active-extent pass in the composition: the two images it read,
            # read here along the same motion (`moved`).
            result=self.compose.record(raw,head,history=self.previous_neural,previous=self.previous_active,
                                       moved=(motion,STALE),target=output,composed=self.change_metric,
                                       mask=mask is not None)
        elif history and follow:
            result=self.compose.record(raw,head,history=self.follower.full,previous=self.follower.pixels,
                                       target=output,composed=self.change_metric,mask=mask is not None)
        else:
            result=self.compose.record(raw,head,history=self.previous_neural if history else None,
                                       previous=(self.previous_raw if raw_mode else self.previous_active)
                                       if history else None,
                                       target=output,composed=self.change_metric,
                                       previous_raw=raw_mode and history,
                                       save_previous_raw=bool(raw_mode and live.temporal>0 and history),
                                       mask=mask is not None)
        # The frame's bytes, for the next frame's composition: skipped when compose wrote them in-place.
        if raw_mode and live.temporal>0 and not (history and not follow):
            self.rt.copy(raw,self.previous_raw,width*height*4)
        change_of=(self.stats.record_delta(self.compose.composed,self.active,aw,ah,slot="change")
                   if self.change_metric else None)
        if graph is not None:
            # The release last, after the composition's writes and the copy of the frame's bytes:
            # the client's copy back waits on what this submission signals.
            self.rt.rec_timestamp(3)
            own.record_release(self.rt)
            handed=time.perf_counter()
            own.submit_last(self.rt)
            stamps=self.rt.timestamps(4)
        else:
            self.rt.submit()
        if nonfinite_of():
            self.history_frames=0
            raise ValueError("GPU network head contains nonfinite values; original frame retained")
        held=(int(mask.download(np.uint32,1)[0]),(crop[1]-crop[0])*(crop[3]-crop[2])) if mask is not None else None
        composed=time.perf_counter()
        change=change_of() if change_of is not None else None
        if live.temporal>0 and not HISTORY_SWAP:
            self.rt.begin()
            self.rt.copy(self.compose.neural,self.previous_neural,aw*ah*3*4)
            self.rt.copy(self.inner,self.previous_inner,iw*ih*3*4)
            self.rt.copy(self.active,self.previous_active,aw*ah*3*4)
            self.rt.submit()
        elif live.temporal>0:
            # This frame's buffers become the previous ones by trading places, not by copies:
            # three full-frame copies were 0.7 ms of a 1280x720 frame and 1.4 at 1920x1080.
            # Every submit above has been waited for, so nothing still reads either side, and
            # each buffer the next frame writes into is one whose contents no one needs: the
            # frame before this one's. Each target is handed to its pass at recording time.
            self.compose.neural,self.previous_neural=self.previous_neural,self.compose.neural
            self.inner,self.previous_inner=self.previous_inner,self.inner
            self.active,self.previous_active=self.previous_active,self.active
        self.history_frames=self.history_frames+1 if live.temporal>0 else 0
        if graph is not None:
            # One submission held prep, the network and the composition: their times are the GPU's,
            # and prep's also holds the CPU's until the submission went to the queue.
            pre,net,post=((stamps[i+1]-stamps[i])/1e6 for i in range(3))
            timing={"preprocess_ms":1000*(handed-started)+pre,"network_ms":net,"compose_ms":post}
        else:
            timing={"preprocess_ms":1000*(prepared-started),"network_ms":1000*(ran-prepared),
                    "compose_ms":1000*(composed-ran)}
        self.last={**timing,"metadata_history_ms":1000*(time.perf_counter()-composed),
                   "network":(self.geometry.network_width,self.geometry.network_height),
                   "change":change,"cut":cut,"history":history,"motion":follow,"crop":crop,
                   "cut_over":cut_over,"joined":graph is not None,"interface":held}
        self.backend.split=(0.0,timing["network_ms"]/1000,0.0)
        return result

    def process_host(self,payload,width,height,fmt,live,interface=None):
        reason=self.supported(width,height,fmt,live,interface=interface is not None)
        if reason: raise ValueError(reason)
        nbytes=width*height*4
        if memoryview(payload).nbytes!=nbytes: raise ValueError("raw image byte count does not match geometry")
        if self.raw is None or self.raw.nbytes!=nbytes:
            if self.raw is not None: self.raw.free()
            self.raw=self.rt.buffer(nbytes,np.uint8,kind=X.DEVICE)
            self.wire=bytearray(nbytes)
        self.raw.upload(np.frombuffer(payload,np.uint8))
        result=self.process_device(self.raw,width,height,fmt,live,interface=interface)
        return result.download_into(self.wire)

    def close(self):
        self._clear()
        if self.raw is not None: self.raw.free();self.raw=None
        if self.mask is not None: self.mask.free();self.mask=None
        self.stats.close()
        self.wire=None
        self._closed=True
