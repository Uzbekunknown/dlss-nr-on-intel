/* nr_xess.hlsl — the proxy's compute passes.
 *
 * Built once per pass (build_xess.bat). With mode=carry, NR's change to an
 * earlier frame is carried to this one:
 *   CLEAR   empties the claims;
 *   CLAIM   marks, on the last frame's pixels, the vectors of the surfaces that came from each;
 *   TRACK   follows the game's motion vectors, frame by frame, back to the frame NR was given;
 *   MATCH   reads each change where the tracker says, and how far to trust it there;
 *   REDUCE  sums what MATCH trusted over CELL-pixel squares;
 *   APPLY   adds the change to the colour XeSS is about to upscale, filling what MATCH did not
 *           trust from the trusted change around it.
 * With mode=cut, the game's command list is cut at XeSS and NR answers this very frame
 * between the halves (nr_xess_split.cpp):
 *   ENCODE  the frame NR is given, into the buffer the daemon shares, before the cut;
 *   MOTION  after it in that buffer, each pixel's offset to the frame NR was given before,
 *           which the daemon's history follows;
 *   COMPOSE NR's change to it added to the colour, after the cut, when its answer came.
 * With mode=after and `cache=N`, NR answers one execute in up to N (a refresh) and its edit is
 * carried to the others on XeSS's output, which has no jitter (nr_game edit-cache's DESIGN.md):
 *   CAPTURE in the refresh's continuation, the edit NR made as a log ratio, with the frame's
 *           depth and what NR was given, into the change MATCH reads;
 *   DEPTH   each frame's depth at the output's pixels, as log2 of a pseudo-linear depth, and
 *           how far its pixels moved, a workgroup at a time, for the cadence;
 * and CLEAR, CLAIM, TRACK, MATCH, REDUCE, APPLY as for mode=carry, MATCH also refusing a change
 * whose depth is another surface's, APPLY laying it on as a ratio (`flags`), and MOTION handing the
 * daemon the tracker's offsets to the last refresh instead of one frame's.
 * With mode=deferred, NR answers the colour as with mode=cut (ENCODE, MOTION), the game's XeSS
 * upscales the clean colour, and an XeSS context of the proxy's own enlarges NR's edit alone:
 *   CARRIER in the continuation, the edit as a log ratio at the colour's extent, carried in half
 *           floats about 0.5, for our XeSS to read;
 *   LAY     what our XeSS made of it laid on the game's output as APPLY lays a ratio.
 * With mode=after and `shrink` (on unless shrink=0), the daemon is given XeSS's output made smaller,
 * to the frame it would make of it at its render scale, and its change is laid on the whole output:
 *   SHRINK  the output made smaller as the daemon makes a frame smaller, on its display levels;
 *   SPREAD  in the continuation, that frame's change, read bilinearly, added as COMPOSE adds it.
 *
 * Most passes use root buffer descriptors. SHRINK_TEXTURE and SPREAD_TEXTURE
 * share a typed FP16 UAV on XeSS's output to avoid both full-resolution copies.
 *
 * Positions. A colour pixel's index is its centre. Pixel c of a frame drawn with jitter J
 * shows the scene at c - J, the "unjittered" position (XeSS shears the projection by +J, so
 * the picture moves by +J). A motion vector points from where a surface is now to where it
 * was the frame before, in pixels of the motion texture, and holds no jitter.
 *
 * A tracker holds, for each pixel of the current frame, how far its surface has moved since
 * the frame NR was given: unjittered position then, minus unjittered position now. It is
 * zero on the frame NR was given, and each frame adds that frame's vector to the tracker of
 * the frame before, read where the surface was — at the nearest edge for a surface that was
 * off screen then. Whether the surface found there is the same one, MATCH asks the picture;
 * the tracker only gives up where two surfaces that move differently came from the same place
 * (CLAIM, `contested`): a surface uncovered behind something that moved. There it holds
 * UNKNOWN, which reads as off screen from then on.
 */
#if defined(SHRINK_TEXTURE)
#define SHRINK
#define RS "RootConstants(num32BitConstants=40, b0), DescriptorTable(UAV(u2)), UAV(u0)"
#elif defined(SPREAD_TEXTURE)
#define SPREAD
#define RS "RootConstants(num32BitConstants=40, b0), DescriptorTable(UAV(u2)), SRV(t1), SRV(t2)"
#elif defined(HARVEST_ASYNC)
#define RS "RootConstants(num32BitConstants=40, b0), SRV(t0), SRV(t1), SRV(t2), UAV(u0), UAV(u1), UAV(u2), UAV(u3)"
#elif defined(TRACK_ASYNC)
#define RS "RootConstants(num32BitConstants=40, b0), SRV(t0), SRV(t1), SRV(t2), UAV(u0), UAV(u1), UAV(u2)"
#elif defined(SPREAD_ASYNC_TEXTURE)
#define SPREAD_ASYNC
#define RS "RootConstants(num32BitConstants=40, b0), DescriptorTable(UAV(u2)), SRV(t1), SRV(t2), SRV(t3), SRV(t4)"
#elif defined(SPREAD_ASYNC)
#define RS "RootConstants(num32BitConstants=40, b0), SRV(t0), SRV(t1), SRV(t2), SRV(t3), SRV(t4), UAV(u0)"
#else
#define RS "RootConstants(num32BitConstants=40, b0), SRV(t0), SRV(t1), SRV(t2), SRV(t3), SRV(t4), " \
           "SRV(t5), SRV(t6), UAV(u0), UAV(u1)"
#endif
#if defined(SHRINK_TEXTURE) || defined(SPREAD_TEXTURE) || defined(SPREAD_ASYNC_TEXTURE)
RWTexture2D<float4> scene_output : register(u2);
#endif

/* `flags`, for the edit cache's passes; mode=carry sets none. */
#define FLAG_RATIO   1u    /* the change is a log ratio of NR's answer to what it was given */
#define FLAG_DEPTH   2u    /* MATCH refuses a change whose depth is not this frame's there */
#define FLAG_TRUSTED 4u    /* MATCH's fading takes all of the newest where the older is not trusted */
#define FLAG_REVERSED 8u   /* DEPTH: the depth is reversed, 1 near and 0 far */
/* `options`, for the cut's passes. */
#define OPTION_TRACKED 1u  /* MOTION: the offsets are the tracker's, to the last refresh */
#define OPTION_DEPTH   2u  /* CAPTURE: t5 holds the frame's depth */
#define OPTION_ASYNC_DISCARD       4u   /* HARVEST_ASYNC: ignore completed answer (resetHistory intervened) */
#define OPTION_ASYNC_RESET_READY   8u   /* TRACK_ASYNC: clear ready_meta[0] = 0 */
#define OPTION_ASYNC_STEP_READY    16u  /* TRACK_ASYNC: step src_ready -> dst_ready */
#define OPTION_ASYNC_STEP_INFLIGHT 32u  /* TRACK_ASYNC: step src_inflight -> dst_inflight */
#define OPTION_ASYNC_ZERO_INFLIGHT 64u  /* TRACK_ASYNC: write (0, 0) to dst_inflight */
#define OPTION_ASYNC_ZERO_READY    128u /* TRACK_ASYNC: write (0, 0) to dst_ready */
/* The ratio's floor, in the proxy's linear light, so black has a ratio too (DESIGN.md). */
#define RATIO_EPS (1.0 / 512)
/* mode=deferred: the stops either way the carrier holds, 0 and 1 its ends and 0.5 no change. NR's
 * edits of the Hogwarts recordings stay within 3.8 (2026-11-22). */
#define CARRIER_RANGE 4.0

#if defined(ENCODE) || defined(COMPOSE) || defined(MOTION) || defined(CAPTURE) || defined(CARRIER) || defined(LAY) \
    || defined(SHRINK) || defined(SPREAD) || defined(HARVEST_ASYNC) || defined(TRACK_ASYNC) || defined(SPREAD_ASYNC)

/* nr_xess.c `struct cut_constants`, field for field. */
cbuffer Constants : register(b0)
{
    uint width;            /* the colour's extent */
    uint height;
    uint pitch;            /* bytes between rows of the colour and of the result */
    uint kind;             /* 0 R16G16B16A16_FLOAT, 1 R11G11B10_FLOAT, 2 R10G10B10A2_UNORM, and a display
                              picture: 3 R8G8B8A8, 4 B8G8R8A8 (UNORM, SRGB or TYPELESS) */
    float white;           /* the scene value the proxy shows as display white */
    float strength;        /* compose: 0 adds nothing, 1 all of NR's change */
    uint2 frame;           /* compose: the frame's fence value, low and high, as the stamp names it */
    uint motion_pitch;     /* motion: bytes between rows of the motion copy */
    uint offsets;          /* ... where the offsets start in the buffer the daemon shares */
    uint2 motion_size;     /* ... the motion region, in its texels */
    float2 motion_scale;   /* ... a texel's value to colour pixels (velocity scale, extents) */
    float2 motion_texels;  /* ... motion texels per colour pixel */
    float2 jitter;         /* ... this frame's */
    float2 previous_jitter;/* ... the frame's NR was given before */
    uint options;          /* OPTION_* */
    uint carried_pitch;    /* lay: bytes between rows of our XeSS's output */
    float neutral;         /* lay: what our XeSS returns for an unchanged carrier, less 0.5 */
    uint align;            /* a uint2 may not cross 16 bytes: other_size starts the next four */
    uint2 other_size;      /* shrink: the output's extent, which the frame NR is given is made from;
                              spread: the frame NR was given's, whose change is laid on the output */
    float2 other_scale;    /* ... over this pass's extent, divided on the CPU: the GPU's division is
                              not exact, and 1:1 must read each pixel's own change */
    uint2 output_base;     /* XeSS can write a subregion of a larger texture */
    float async_match_from;
    float async_match_to;
};

#else

cbuffer Constants : register(b0)
{
    uint width;            /* the colour's extent */
    uint height;
    uint pitch;            /* match, apply: bytes between rows of the colour and of the result */
    uint kind;             /* match, apply: 0 R16G16B16A16_FLOAT, 1 R11G11B10_FLOAT, 2 R10G10B10A2_UNORM
                              (mode=carry takes no display picture) */
    float white;           /* the scene value the proxy showed as display white */
    float strength;        /* apply: 0 adds nothing, 1 all of NR's change */
    uint change_pitch;     /* match: bytes between rows of a change */
    uint warp;             /* match: 1 reads each change where its tracker says */
    float2 shift;          /* match: the newest change's frame's jitter, minus this frame's */
    uint motion_pitch;     /* the vectors' passes: bytes between rows of the motion copy */
    uint reset;            /* track: 1 starts the tracker afresh, on the frame NR is given */
    uint2 motion_size;     /* ... the motion region, in its texels */
    float2 motion_scale;   /* ... a texel's value to colour pixels (velocity scale, extents) */
    float2 motion_texels;  /* ... motion texels per colour pixel */
    float2 jitter;         /* ... this frame's */
    float2 previous_jitter;/* claim, track: the last frame's */
    uint vectors;          /* track: 1 t2 holds this frame's claims, 2 t3 the last frame's vectors;
                              reduce, apply: 1 this frame's vectors are bound */
    uint fading;           /* match: t3 and t4 hold the change before the newest, fading out */
    float2 old_shift;      /* match: its frame's jitter, minus this frame's */
    float fade;            /* match: 0 all the older change, 1 all the newest */
    uint cell;             /* reduce, apply: pixels a side of a cell */
    uint2 cells;           /* reduce, apply: the cells' extent */
    float match_from;      /* match: how far outside the neighbourhood a change starts to be refused */
    float match_to;        /* match: ... and where it is refused entirely */
    uint flags;            /* FLAG_*: the edit cache's */
    float depth_tolerance; /* match: how far, in log2 of depth, the newest change's depth may lie from this frame's */
    float old_depth_tolerance; /* ... the older one's */
    uint depth_pitch;      /* depth: bytes between rows of the depth's copy */
    uint2 depth_base;      /* ... where the region the upscaler reads starts in it */
    uint2 depth_size;      /* ... and its extent */
};

#endif

/* What MATCH leaves for each pixel, seven floats: the change it trusted times the trust
 * (rgb), the trust (0-1), and the pixel's own `likeness` (rgb). REDUCE leaves the same seven
 * summed over a cell, the last three weighted by the trust, and two more: the cell's vectors,
 * weighted by the trust too. */
#define MATCHED 28
#define SUMMED 36

/* A tracker's value for a surface it cannot follow: far off any screen, so MATCH reads no
 * change for it and the daemon is told nothing of where it was. */
#define UNKNOWN 1e30

#if defined(CLAIM) || defined(TRACK) || defined(REDUCE) || defined(APPLY) || defined(MOTION) || defined(DEPTH) \
    || defined(TRACK_ASYNC)

/* The vector at an unjittered colour position, to where its surface was the frame before, in
 * colour pixels: the nearest texel, because high-resolution vectors are dilated to the
 * foremost surface and blending them across an edge invents a motion neither side has. */
float2 vector_in(ByteAddressBuffer vectors_of, float2 u)
{
    int2 t = clamp(int2(floor((u + 0.5) * motion_texels)), 0, int2(motion_size) - 1);
    /* motion_pitch's low byte, which a row pitch leaves free (nr_xess.c `motion_pitch_word`): 1
     * for R16G16B16A16_FLOAT vectors, eight bytes a texel with x and y in the first word as
     * R16G16_FLOAT has them */
    uint v = vectors_of.Load(t.y * (motion_pitch & ~0xFFu) + t.x * ((motion_pitch & 1u) ? 8u : 4u));
    return float2(f16tof32(v), f16tof32(v >> 16)) * motion_scale;
}

/* How far apart two vectors may be and still be one surface's: a little for the vectors' own
 * precision, and more for a fast surface, whose vectors spread across it as it turns or nears
 * the camera. Two surfaces that part faster than this are told apart. */
float spread(float2 m)
{
    return 1.5 + 0.15 * length(m);
}

#endif

#if defined(MATCH) || defined(APPLY) || defined(ENCODE) || defined(COMPOSE) || defined(LAY) || defined(SHRINK) \
    || defined(SPREAD) || defined(SPREAD_ASYNC)

ByteAddressBuffer colour : register(t0);       /* the colour, in its own format */

float4 load_texel(uint at)
{
    float4 c;
    if (kind == 0) {
        uint2 v = colour.Load2(at);
        c = float4(f16tof32(v.x), f16tof32(v.x >> 16), f16tof32(v.y), f16tof32(v.y >> 16));
    } else {
        uint v = colour.Load(at);
        if (kind == 1)  /* 6- and 5-bit mantissas, the same exponent as a half */
            c = float4(f16tof32((v & 0x7FF) << 4), f16tof32(((v >> 11) & 0x7FF) << 4),
                       f16tof32(((v >> 22) & 0x3FF) << 5), 1);
        else
            c = float4(v & 0x3FF, (v >> 10) & 0x3FF, (v >> 20) & 0x3FF, (v >> 30) * 341)
                / 1023.0;
    }
    return c;
}

/* The proxy's linear light: over white and through the knee on luminance, as nr_xess.c
 * `encode_proxy` has a colour before its sRGB table. */
float3 proxy_of(float3 c)
{
    float3 d = max(c, 0) / white;
    float lit = dot(d, float3(0.2126, 0.7152, 0.0722));
    if (lit > 0.75)
        d *= (0.75 + 0.25 * (1 - exp(-(lit - 0.75) / 0.25))) / lit;
    return d;
}

/* A display picture's word (kind 3 or 4, nr_xess.c `display_kind`) with R in its low byte, or
 * back: the swap of B8G8R8A8's two outer channels is its own inverse. Alpha stays the top byte.
 * The edit cache's passes never see one (nr_xess.c `after_upscale`). */
uint rgba_of(uint v)
{
    return kind == 4 ? (v & 0xFF00FF00) | ((v >> 16) & 0xFF) | ((v & 0xFF) << 16) : v;
}

/* What the match compares: the square root of each of the proxy's channels, over white and
 * through the knee, as the CPU has them for a frame NR was given (nr_xess.c `publish`). Each
 * channel, not the luminance alone: a blue surface and a beige one as bright are different
 * surfaces. The root spreads the darks the way display levels would. */
float3 likeness(float3 c)
{
    return sqrt(saturate(proxy_of(c)));
}

#endif

#if defined(APPLY) || defined(COMPOSE) || defined(LAY) || defined(SPREAD) || defined(SPREAD_ASYNC)

RWByteAddressBuffer result : register(u0);     /* the colour XeSS gets */

void store_texel(uint at, float4 c)
{
    if (kind == 0) {
        result.Store2(at, uint2(f32tof16(c.r) | (f32tof16(c.g) << 16),
                                f32tof16(c.b) | (f32tof16(c.a) << 16)));
        return;
    }
    if (kind == 1) {
        /* Rounded to nearest, and held below infinity: a carry out of the largest finite
         * value would otherwise land on the format's infinity. */
        uint r = min((f32tof16(c.r) + 0x8) >> 4, 0x7BF);
        uint g = min((f32tof16(c.g) + 0x8) >> 4, 0x7BF);
        uint b = min((f32tof16(c.b) + 0x10) >> 5, 0x3DF);
        result.Store(at, r | (g << 11) | (b << 22));
        return;
    }
    uint4 q = uint4(round(saturate(c) * float4(1023, 1023, 1023, 3)));
    result.Store(at, q.r | (q.g << 10) | (q.b << 20) | (q.a << 30));
}

/* What the proxy's knee took from a pixel, as a factor: a change made to its proxy, scaled by
 * it, is the model's relative change at the original's own level, which is what `resolve` does
 * there. */
float knee_gain(float3 c)
{
    float lit = dot(max(c, 0) / white, float3(0.2126, 0.7152, 0.0722));
    float rolled = 0.75 + 0.25 * (1 - exp(-(lit - 0.75) / 0.25));
    return lit > 0.75 ? lit / rolled : 1;
}

#endif

/* Claims: for each pixel of the last frame, the least and the most of each component of the
 * vectors that came from it this frame, sixteen bytes, as unsigned integers that keep the
 * floats' order (`ordered`), so the atomics can take them. Nobody came from a pixel whose
 * least x is still CLEAR's 0xFFFFFFFF. */

#if defined(CLAIM) || defined(TRACK)

uint ordered(float f)
{
    uint u = asuint(f);
    return (u & 0x80000000) ? ~u : u | 0x80000000;
}

float unordered(uint u)
{
    return asfloat((u & 0x80000000) ? u & 0x7FFFFFFF : ~u);
}

#endif

#ifdef CLEAR

RWByteAddressBuffer claims : register(u0);

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    claims.Store4((id.y * width + id.x) * 16, uint4(0xFFFFFFFF, 0, 0xFFFFFFFF, 0));
}

#endif

#ifdef CLAIM

ByteAddressBuffer motion : register(t0);    /* this frame's vectors (vector_in reads their format) */
RWByteAddressBuffer claims : register(u0);

/* Each pixel of this frame claims the last frame's pixel nearest to where its surface was,
 * and leaves its vector there. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    float2 u = float2(id.xy) - jitter;
    float2 m = vector_in(motion, u);
    int2 i = int2(floor(u + m + previous_jitter + 0.5));
    if (any(i < 0) || any(i >= int2(width, height)))
        return;
    uint at = (i.y * width + i.x) * 16;
    claims.InterlockedMin(at, ordered(m.x));
    claims.InterlockedMax(at + 4, ordered(m.x));
    claims.InterlockedMin(at + 8, ordered(m.y));
    claims.InterlockedMax(at + 12, ordered(m.y));
}

#endif

#ifdef TRACK

ByteAddressBuffer motion : register(t0);    /* this frame's vectors (vector_in reads their format) */
ByteAddressBuffer before : register(t1);    /* the tracker as of the last frame */
ByteAddressBuffer claims : register(t2);    /* this frame's claims, when `vectors & 1` */
ByteAddressBuffer last_motion : register(t3);  /* the last frame's vectors, when `vectors & 2` */
RWByteAddressBuffer after : register(u0);   /* the tracker as of this frame */

float2 tracker_at(int2 i)
{
    return asfloat(before.Load2((i.y * width + i.x) * 8));
}

/* Whether a surface that moves otherwise came from about where this one did — the last
 * frame's pixels within one of where this surface was, claimed by vectors further from its
 * own than `spread` — and this one is not the surface that was there. So it is for a surface
 * uncovered behind something that moved: the vectors trace it back to the thing in front,
 * the thing in front came from there too, and the tracker there would carry the thing in
 * front's change onto it, which the picture alone cannot always refuse: hair looks like dark
 * wood. The surface that was there moves on much as it moved then, so the one whose vector
 * is near the last frame's vector there, nearer than half the claims' spread, keeps its
 * tracker; the other is not followed, and APPLY fills it from the surfaces round it that move
 * as it does. Without the last frame's vectors neither keeps it. The claims are one frame's
 * vectors, so how the camera sped up since the last does not count against them; only the
 * owner's own vector is held to the last frame's, against the claims' own spread. A thing
 * that starts to move from rest loses the race to what it uncovers, for that frame. */
bool contested(float2 g, float2 was, float2 m)
{
    int2 n = clamp(int2(floor(g + 0.5)), 0, int2(width, height) - 1);
    float2 low = m, high = m;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
            int2 q = clamp(n + int2(dx, dy), 0, int2(width, height) - 1);
            uint4 c = claims.Load4((q.y * width + q.x) * 16);
            if (c.x != 0xFFFFFFFF) {
                low = min(low, float2(unordered(c.x), unordered(c.z)));
                high = max(high, float2(unordered(c.y), unordered(c.w)));
            }
        }
    float2 apart2 = max(m - low, high - m);
    float apart = max(apart2.x, apart2.y);
    bool lost = apart > spread(m);
    if (lost && (vectors & 2)) {
        float2 then = vector_in(last_motion, was);
        lost = !(length(then - m) < max(spread(m), 0.5 * apart));
    }
    return lost;
}

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint at = (id.y * width + id.x) * 8;
    if (reset) {
        after.Store2(at, asuint(float2(0, 0)));
        return;
    }
    float2 extent = float2(width, height);
    float2 u = float2(id.xy) - jitter;          /* this pixel's surface, unjittered */
    float2 m = vector_in(motion, u);            /* to where it was the frame before */
    float2 g = u + m + previous_jitter;         /* ... on the last frame's pixel grid */
    if ((vectors & 1) && contested(g, u + m, m)) {
        after.Store2(at, asuint(float2(UNKNOWN, UNKNOWN)));
        return;
    }
    /* Off screen then: the nearest edge's tracker, as a pan carries it on. */
    float2 c = clamp(g, 0, extent - 1);
    int2 i = int2(floor(c));
    int2 j = min(i + 1, int2(extent) - 1);
    float2 f = c - floor(c);
    float2 a = tracker_at(i), b = tracker_at(int2(j.x, i.y));
    float2 d = tracker_at(int2(i.x, j.y)), e = tracker_at(j);
    after.Store2(at, asuint(m + lerp(lerp(a, b, f.x), lerp(d, e, f.x), f.y)));
}

#endif

#ifdef MATCH

ByteAddressBuffer change : register(t1);       /* NR's newest change */
ByteAddressBuffer tracker : register(t2);      /* where this frame's surfaces were on its frame */
ByteAddressBuffer old_change : register(t3);   /* the change before it, while it fades out */
ByteAddressBuffer old_tracker : register(t4);
ByteAddressBuffer depth_now : register(t5);    /* this frame's DEPTH, with FLAG_DEPTH */
RWByteAddressBuffer matched : register(u0);

/* A change is NR's answer minus what NR was given, both in the proxy's linear light
 * (src/ref/nr_display.py `encode`), sixteen bytes a pixel of the frame NR was given: the
 * change in three halves, and what NR was given there as `likeness` measures it in three
 * more. The edit cache's (CAPTURE) is the log ratio of the two instead, with the frame's
 * depth, as DEPTH measures it, in the half after the change. */
struct texel
{
    float3 change;
    float3 given;
    float depth;
};

texel change_texel(ByteAddressBuffer changes, int2 i)
{
    uint4 d = changes.Load4(i.y * change_pitch + i.x * 16);
    texel t;
    t.change = float3(f16tof32(d.x), f16tof32(d.x >> 16), f16tof32(d.y));
    t.given = float3(f16tof32(d.z), f16tof32(d.z >> 16), f16tof32(d.w));
    t.depth = f16tof32(d.y >> 16);
    return t;
}

/* Bilinear between the change's pixel centres. */
texel change_at(ByteAddressBuffer changes, float2 g)
{
    float2 extent = float2(width, height);
    float2 c = clamp(g, 0, extent - 1);
    int2 i = int2(floor(c));
    int2 j = min(i + 1, int2(extent) - 1);
    float2 f = c - floor(c);
    texel a = change_texel(changes, i), b = change_texel(changes, int2(j.x, i.y));
    texel d = change_texel(changes, int2(i.x, j.y)), e = change_texel(changes, j);
    texel t;
    t.change = lerp(lerp(a.change, b.change, f.x), lerp(d.change, e.change, f.x), f.y);
    t.given = lerp(lerp(a.given, b.given, f.x), lerp(d.given, e.given, f.x), f.y);
    t.depth = lerp(lerp(a.depth, b.depth, f.x), lerp(d.depth, e.depth, f.x), f.y);
    return t;
}

/* One change for this pixel, and how far to trust it: read where the tracker says its
 * surface was on the change's frame, trusted as far as what NR was given there looks like
 * this frame round here — inside the range of the pixel's 3x3 neighbourhood, as temporal
 * upscalers clamp their history, so a jittered edge still matches itself. A surface come into
 * view, one uncovered behind something that moved, a look the vectors do not carry: not
 * trusted, and APPLY fills it. With FLAG_DEPTH, nor where the depth found there lies further
 * from this frame's than `tolerance`, in log2 of depth: another surface at the same colour. */
float4 trusted(ByteAddressBuffer changes, ByteAddressBuffer places, float2 offset, int2 p,
               float3 low, float3 high, float tolerance)
{
    float4 found = float4(0, 0, 0, 0);
    if (!warp) {
        found = float4(change_texel(changes, p).change, 1);
    } else {
        float2 g = float2(p) + asfloat(places.Load2((p.y * width + p.x) * 8)) + offset;
        float2 extent = float2(width, height);
        if (all(g >= -0.5) && all(g <= extent - 0.5)) {
            texel d = change_at(changes, g);
            float3 outside3 = max(low - d.given, d.given - high);
            float outside = max(outside3.r, max(outside3.g, outside3.b));
            found = float4(d.change, saturate((match_to - outside) / (match_to - match_from)));
            if ((flags & FLAG_DEPTH)
                && !(abs(d.depth - asfloat(depth_now.Load((p.y * width + p.x) * 4))) <= tolerance))
                found.a = 0;
        }
    }
    return found;
}

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint size = kind == 0 ? 8 : 4;
    float3 own = likeness(load_texel(id.y * pitch + id.x * size).rgb);
    float3 low = own, high = own;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
            int2 q = clamp(int2(id.xy) + int2(dx, dy), 0, int2(width, height) - 1);
            float3 l = likeness(load_texel(q.y * pitch + q.x * size).rgb);
            low = min(low, l);
            high = max(high, l);
        }
    float4 now = trusted(change, tracker, shift, int2(id.xy), low, high, depth_tolerance);
    float3 sum = now.rgb * now.a;
    float trust = now.a;
    if (fading) {  /* the change before, giving way over the frames until the next arrives */
        float4 then = trusted(old_change, old_tracker, old_shift, int2(id.xy), low, high,
                              old_depth_tolerance);
        /* FLAG_TRUSTED: where the older change is not trusted there is nothing to fade from,
         * and the newest comes in whole (playback.py `--fade-mode trusted`) */
        float a = (flags & FLAG_TRUSTED) ? fade + (1 - fade) * (1 - then.a) : fade;
        sum = lerp(then.rgb * then.a, sum, a);
        trust = lerp(then.a, trust, a);
    }
    uint at = (id.y * width + id.x) * MATCHED;
    matched.Store4(at, asuint(float4(sum, trust)));
    matched.Store3(at + 16, asuint(own));
}

#endif

#ifdef REDUCE

ByteAddressBuffer matched : register(t0);
ByteAddressBuffer motion : register(t1);       /* this frame's vectors, when `vectors` */
RWByteAddressBuffer sums : register(u0);

/* One thread a cell: the trusted change, the trust, and the trust-weighted likeness and
 * vectors, summed row by row over the cell's pixels. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= cells.x || id.y >= cells.y)
        return;
    float3 change_sum = 0, alike = 0;
    float2 moving = 0;
    float trust = 0;
    for (uint y = id.y * cell; y < min((id.y + 1) * cell, height); y++)
        for (uint x = id.x * cell; x < min((id.x + 1) * cell, width); x++) {
            uint at = (y * width + x) * MATCHED;
            float4 m = asfloat(matched.Load4(at));
            change_sum += m.rgb;
            trust += m.a;
            alike += m.a * asfloat(matched.Load3(at + 16));
            if (vectors)
                moving += m.a * vector_in(motion, float2(x, y) - jitter);
        }
    uint at = (id.y * cells.x + id.x) * SUMMED;
    sums.Store4(at, asuint(float4(change_sum, trust)));
    sums.Store3(at + 16, asuint(alike));
    sums.Store2(at + 28, asuint(moving));
}

#endif

#ifdef APPLY

ByteAddressBuffer matched : register(t1);
ByteAddressBuffer sums : register(t2);
ByteAddressBuffer motion : register(t3);       /* this frame's vectors, when `vectors` */

/* The trusted pixels' worth of support below which a fill is weaker than the change it reads:
 * a surface with little of its own trusted round it takes little, rather than all of what
 * some unlike cell happened to hold. */
#define SUPPORT 8

/* The change where MATCH did not trust its own: the trusted change of the cells round the
 * pixel, each by how much of it was trusted, how near its centre is, how alike its pixels
 * are to this one and how alike they move — so a background uncovered behind something that
 * moved takes the background's change, not the change of what moved, however alike the two
 * look. Less where little round it was trusted, nothing where nothing was. */
float3 fill(int2 p, float3 own)
{
    int2 home = int2(uint2(p) / cell);
    float2 mine = 0;
    [branch]                            /* not `vectors ? ... : 0`, which reads without vectors too */
    if (vectors)
        mine = vector_in(motion, float2(p) - jitter);
    float reach = spread(mine);
    float3 sum = 0;
    float total = 0;
    for (int cy = -1; cy <= 1; cy++)
        for (int cx = -1; cx <= 1; cx++) {
            int2 c = home + int2(cx, cy);
            if (any(c < 0) || any(c >= int2(cells)))
                continue;
            uint at = (c.y * cells.x + c.x) * SUMMED;
            float4 s = asfloat(sums.Load4(at));
            if (s.a < 1e-3)
                continue;
            float3 alike = asfloat(sums.Load3(at + 16)) / s.a - own;
            float2 centre = (float2(c) + 0.5) * cell - 0.5;
            float near = saturate(1.5 - length(float2(p) - centre) / cell);
            float weight = s.a * near * exp(-dot(alike, alike) / (0.04 * 0.04));
            if (vectors) {
                float2 apart = asfloat(sums.Load2(at + 28)) / s.a - mine;
                weight *= exp(-dot(apart, apart) / (reach * reach));
            }
            sum += weight * s.rgb / s.a;
            total += weight;
        }
    return sum / max(total, SUPPORT);
}

/* Where the proxy's knee compressed a pixel the change is scaled back up by the same ratio
 * (`knee_gain`). With FLAG_RATIO the change is a log ratio, laid on this frame's own proxy
 * value, and what that moves the proxy by goes back the same way. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint at = id.y * pitch + id.x * (kind == 0 ? 8 : 4);
    float4 c = load_texel(at);
    uint here = (id.y * width + id.x) * MATCHED;
    float4 m = asfloat(matched.Load4(here));
    float3 delta = m.rgb;
    if (m.a < 1)
        delta += (1 - m.a) * fill(int2(id.xy), asfloat(matched.Load3(here + 16)));
    if (flags & FLAG_RATIO) {
        float3 p = saturate(proxy_of(c.rgb));
        delta = (p + RATIO_EPS) * exp2(delta) - RATIO_EPS - p;
    }
    c.rgb = max(c.rgb + white * strength * knee_gain(c.rgb) * delta, 0);
    store_texel(at, c);
}

#endif

#if defined(ENCODE) || defined(COMPOSE) || defined(SHRINK)

/* nr_xess.c `srgb8`, packed four to a word: linear [0, 1] in 1/16384 steps to an sRGB byte */
#if defined(ENCODE) || defined(SHRINK)
ByteAddressBuffer srgb : register(t1);
#else
ByteAddressBuffer srgb : register(t4);
#endif

#define SRGB_STEPS 16384

uint srgb_byte(float v)
{
    uint i = v >= 1 ? SRGB_STEPS : uint(v * SRGB_STEPS + 0.5);
    return (srgb.Load(i & ~3u) >> ((i & 3u) * 8)) & 0xFF;
}

#endif

#ifdef ENCODE

RWByteAddressBuffer given : register(u0);      /* the frame NR is given, R8G8B8A8 */

/* nr_xess.c `give_texel` on the GPU: a display picture's own bytes, opaque; scene light as
 * `encode_proxy` has it, over white, the knee on luminance, then sRGB through the CPU's own
 * table, so that the daemon sees what mode=carry hands it. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint at = id.y * pitch + id.x * (kind == 0 ? 8 : 4);
    if (kind >= 3) {
        given.Store((id.y * width + id.x) * 4, rgba_of(colour.Load(at)) | 0xFF000000);
        return;
    }
    float3 d = max(load_texel(at).rgb, 0) / white;
    float lit = dot(d, float3(0.2126, 0.7152, 0.0722));
    if (lit > 0.75)
        d *= (0.75 + 0.25 * (1 - exp(-(lit - 0.75) / 0.25))) / lit;
    given.Store((id.y * width + id.x) * 4,
                srgb_byte(d.r) | (srgb_byte(d.g) << 8) | (srgb_byte(d.b) << 16) | 0xFF000000);
}

#endif

#if defined(COMPOSE) || defined(CAPTURE) || defined(CARRIER) || defined(SPREAD) || defined(HARVEST_ASYNC)

ByteAddressBuffer given : register(t1);        /* the frame NR was given, R8G8B8A8 */
ByteAddressBuffer answer : register(t2);       /* its answer, R8G8B8A8, and the daemon's stamp after it */
ByteAddressBuffer linear8 : register(t3);      /* nr_xess.c `linear8`: an sRGB byte's linear value */

#define STAMP_MAGIC 0x5453524E                 /* nr_gpu_wire.h `NR_GPU_STAMP_MAGIC` */

float3 linear_of(uint rgba)
{
    return float3(asfloat(linear8.Load((rgba & 0xFF) * 4)), asfloat(linear8.Load(((rgba >> 8) & 0xFF) * 4)),
                  asfloat(linear8.Load(((rgba >> 16) & 0xFF) * 4)));
}

/* Whether the stamp after an answer of so many pixels names this frame: the daemon answered it. */
bool answered_in(uint pixels)
{
    uint4 stamp = answer.Load4(pixels * 4);
    return stamp.x == STAMP_MAGIC && stamp.y == frame.x && stamp.z == frame.y;
}

/* ... the answer being this pass's extent */
bool answered()
{
    return answered_in(width * height);
}

#endif

#ifdef CAPTURE

ByteAddressBuffer depth_now : register(t5);    /* this frame's DEPTH, with OPTION_DEPTH */
RWByteAddressBuffer change : register(u0);     /* the change MATCH reads, sixteen bytes a pixel */

/* A refresh's edit, for the frames NR does not answer: the log ratio of NR's answer to what it
 * was given, in the proxy's linear light, each over RATIO_EPS so black has one; the frame's
 * depth; and what NR was given in `likeness`, the root of its proxy value (MATCH's layout).
 * Where the daemon did not answer the frame, no edit: the frames after go on without NR until
 * the next refresh, as this one does. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint p = (id.y * width + id.x) * 4;
    float3 g = linear_of(given.Load(p));
    float3 ratio = answered() ? log2((linear_of(answer.Load(p)) + RATIO_EPS) / (g + RATIO_EPS)) : 0;
    float depth = (options & OPTION_DEPTH) ? asfloat(depth_now.Load(p)) : 0;
    float3 alike = sqrt(g);
    change.Store4(p * 4, uint4(f32tof16(ratio.r) | (f32tof16(ratio.g) << 16),
                               f32tof16(ratio.b) | (f32tof16(depth) << 16),
                               f32tof16(alike.r) | (f32tof16(alike.g) << 16), f32tof16(alike.b)));
}

#endif

#ifdef COMPOSE

/* The colour XeSS gets: the game's, with NR's change to this very frame added as APPLY adds a
 * carried one, when the stamp after the answer names this frame; otherwise the game's as it
 * was, the daemon having declined it or not come. A display picture takes the answer's own
 * bytes at strength 1, and at another strength that much of the change in linear light, back
 * through the CPU's sRGB table; its alpha is the game's. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint at = id.y * pitch + id.x * (kind == 0 ? 8 : 4);
    uint p = (id.y * width + id.x) * 4;
    bool taken = answered() && strength > 0;
    if (kind >= 3) {
        uint v = colour.Load(at);
        if (taken) {
            uint a = answer.Load(p);
            if (strength != 1) {
                float3 g = linear_of(given.Load(p));
                float3 mixed = saturate(g + strength * (linear_of(a) - g));
                a = srgb_byte(mixed.r) | (srgb_byte(mixed.g) << 8) | (srgb_byte(mixed.b) << 16);
            }
            v = (v & 0xFF000000) | (rgba_of(a) & 0x00FFFFFF);
        }
        result.Store(at, v);
        return;
    }
    float4 c = load_texel(at);
    if (taken) {
        float3 delta = linear_of(answer.Load(p)) - linear_of(given.Load(p));
        c.rgb = max(c.rgb + white * strength * knee_gain(c.rgb) * delta, 0);
    }
    store_texel(at, c);
}

#endif

#ifdef MOTION

ByteAddressBuffer motion : register(t0);       /* this frame's vectors (vector_in); the tracker with OPTION_TRACKED */
RWByteAddressBuffer shared_input : register(u0);   /* the frame NR is given, then the offsets */

/* For each pixel of the frame NR is given, the offset in its pixels to where its surface was
 * on the frame NR was given before: TRACK's one step from a fresh tracker, the vector at the
 * unjittered position and the two frames' jitter. NaN where that was off screen, as
 * nr_xess.c `measure_motion` hands the daemon (nr_gpu_wire.h, "Motion"); the daemon tells a
 * surface uncovered behind something that moved by the picture, as its history does. With
 * OPTION_TRACKED the frames between go uncounted by NR (the edit cache's), and the offset is
 * the tracker's, chained since that frame; UNKNOWN reads as off screen. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    /* One read or the other. `tracked ? a : b` makes both, and either runs past the other's
     * buffer: the tracker is eight bytes a pixel of the frame, the vectors' copy the vectors' own
     * size. A root descriptor bounds neither, and a read where nothing is mapped resets the GPU
     * (Dead or Alive 6 Last Round, 2026-12-22: a 768x432 frame, 960x540 vectors). */
    float2 m;
    [branch]
    if (options & OPTION_TRACKED)
        m = asfloat(motion.Load2((id.y * width + id.x) * 8));
    else
        m = vector_in(motion, float2(id.xy) - jitter);
    float2 d = m + previous_jitter - jitter;
    float2 g = float2(id.xy) + d;
    bool off = g.x < -0.5 || g.y < -0.5 || g.x > width - 0.5 || g.y > height - 0.5;
    float nan = asfloat(0x7FC00000u);
    shared_input.Store2(offsets + (id.y * width + id.x) * 8, asuint(off ? float2(nan, nan) : d));
}

#endif

#ifdef DEPTH

ByteAddressBuffer depth_copy : register(t0);   /* the game's depth, plane 0, 32-bit floats */
ByteAddressBuffer motion : register(t1);       /* this frame's vectors, when `vectors` */
RWByteAddressBuffer depth_now : register(u0);  /* log2 of a pseudo-linear depth, a float a pixel */
RWByteAddressBuffer moved : register(u1);      /* the vectors' lengths summed, a float a workgroup */

groupshared float lengths[64];

/* With FLAG_DEPTH, each output pixel's depth where the upscaler read it (the nearest texel, as
 * MATCH wants one surface's, not two blended), as log2 of 1/d for reversed depth or of 1/(1 - d):
 * a depth over the near plane either way, so two of them compare by their ratio whatever the
 * near plane is. And, for the cadence, how far the frame's surfaces moved since the frame before,
 * the vectors' lengths in output pixels summed over each workgroup; nr_xess.c adds the groups. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex, uint3 group : SV_GroupID)
{
    float length_here = 0;
    if (id.x < width && id.y < height) {
        if (flags & FLAG_DEPTH) {
            uint2 t = min(uint2((float2(id.xy) + 0.5) * float2(depth_size) / float2(width, height)),
                          depth_size - 1) + depth_base;
            float d = asfloat(depth_copy.Load(t.y * depth_pitch + t.x * 4));
            float z = (flags & FLAG_REVERSED) ? 1 / max(d, 1e-9) : 1 / max(1 - d, 1e-9);
            depth_now.Store((id.y * width + id.x) * 4, asuint(log2(z)));
        }
        if (vectors)
            length_here = length(vector_in(motion, float2(id.xy) - jitter));
    }
    lengths[index] = length_here;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (index < s)
            lengths[index] += lengths[index + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0)
        moved.Store((group.y * ((width + 7) / 8) + group.x) * 4, asuint(lengths[0]));
}

#endif

#ifdef CARRIER

RWByteAddressBuffer carried : register(u0);    /* the carrier, R16G16B16A16_FLOAT rows `pitch` apart */

/* mode=deferred: NR's edit of this frame at the colour's extent, for our XeSS to enlarge with the
 * game's vectors and jitter: the log2 ratio of the answer to what NR was given, each in the proxy's
 * linear light over RATIO_EPS as CAPTURE has it, carried as 0.5 + 0.5 r / CARRIER_RANGE. A ratio
 * rather than a difference: offline it kept the hair's edges free of the specks a compressed
 * difference left there (proto_deferred_xess, 2026-11-22). No edit where the daemon did not
 * answer this frame. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint p = (id.y * width + id.x) * 4;
    float3 r = 0;
    if (answered())
        r = log2((linear_of(answer.Load(p)) + RATIO_EPS) / (linear_of(given.Load(p)) + RATIO_EPS));
    float3 c = 0.5 + 0.5 * clamp(r / CARRIER_RANGE, -1, 1);
    /* To the nearest half: Intel's Windows driver rounds f32tof16 toward zero (a step below
     * nr_xess.c `to_half` on a third of the channels, never above, 2026-11-22), which would take
     * 0.1 % off every edit. */
    uint3 h = f32tof16(c);
    float3 down = f16tof32(h), up = f16tof32(h + 1);
    h += c - down > up - c ? 1 : 0;
    carried.Store2(id.y * pitch + id.x * 8, uint2(h.r | (h.g << 16), h.b | (f32tof16(1.0) << 16)));
}

#endif

#ifdef LAY

ByteAddressBuffer enlarged : register(t1);     /* our XeSS's output, R16G16B16A16_FLOAT rows `carried_pitch` apart */

/* mode=deferred: the game's own output (t0, in its format, never a display picture) with NR's
 * edit laid on as APPLY lays a ratio, on this pixel's proxy value: the carrier our XeSS made, less
 * what it makes of an unchanged one (`neutral` over 0.5), back to stops. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint at = id.y * pitch + id.x * (kind == 0 ? 8 : 4);
    float4 c = load_texel(at);
    uint2 e = enlarged.Load2(id.y * carried_pitch + id.x * 8);
    float3 carrier = float3(f16tof32(e.x), f16tof32(e.x >> 16), f16tof32(e.y)) - neutral;
    float3 ratio = clamp(carrier - 0.5, -0.5, 0.5) * (2 * CARRIER_RANGE);
    float3 p = saturate(proxy_of(c.rgb));
    float3 delta = (p + RATIO_EPS) * exp2(ratio) - RATIO_EPS - p;
    c.rgb = max(c.rgb + white * strength * knee_gain(c.rgb) * delta, 0);
    store_texel(at, c);
}

#endif

#ifdef SHRINK

RWByteAddressBuffer given : register(u0);      /* the frame NR is given, R8G8B8A8, at this pass's extent */

/* An output pixel's display level, 0-255, as ENCODE gives it to NR: over white, the knee, sRGB. */
float3 level_from_rgb(float3 rgb, float inv_white)
{
    float3 d = max(rgb, 0) * inv_white;
    float lit = dot(d, float3(0.2126, 0.7152, 0.0722));
    if (lit > 0.75)
        d *= (0.75 + 0.25 * (1 - exp(-(lit - 0.75) * 4))) * rcp(lit);
    d = saturate(d);
    float3 s = d < 0.0031308 ? d * 12.92 : 1.055 * pow(d, 1 / 2.4) - 0.055;
    return round(saturate(s) * 255.0);
}

float3 level_at(uint2 q, float inv_white)
{
#ifdef SHRINK_TEXTURE
    return level_from_rgb(scene_output[output_base + q].rgb, inv_white);
#else
    return level_from_rgb(load_texel(q.y * pitch + q.x * (kind == 0 ? 8 : 4)).rgb, inv_white);
#endif
}

float3 rgb_r11g11b10(uint v)
{
    return float3(f16tof32((v & 0x7FFu) << 4),
                  f16tof32(((v >> 11) & 0x7FFu) << 4),
                  f16tof32(((v >> 22) & 0x3FFu) << 5));
}

float3 rgb_r10g10b10(uint v)
{
    return float3(v & 1023u, (v >> 10) & 1023u, (v >> 20) & 1023u) * (1.0 / 1023.0);
}

/* Fetch four texels `(p00, p10)` on row `p00.y` and `(p01, p11)` on row `p01.y`, coalescing
 * adjacent horizontal reads with Load4 (RGBA16F) or Load2 (4-byte formats) and switching once. */
void load_quad(uint2 p00, uint2 p10, uint2 p01, uint2 p11,
               out float3 c00, out float3 c10, out float3 c01, out float3 c11)
{
#ifdef SHRINK_TEXTURE
    c00 = scene_output[output_base + p00].rgb;
    c10 = scene_output[output_base + p10].rgb;
    c01 = scene_output[output_base + p01].rgb;
    c11 = scene_output[output_base + p11].rgb;
#else
    uint stride = kind == 0 ? 8u : 4u;
    uint off0 = p00.y * pitch + p00.x * stride;
    uint off1 = p01.y * pitch + p01.x * stride;
    bool horiz = (p10.x == p00.x + 1u) && (p11.x == p01.x + 1u);
    if (kind == 0) {
        if (horiz) {
            uint4 r0 = colour.Load4(off0);
            uint4 r1 = colour.Load4(off1);
            c00 = float3(f16tof32(r0.x), f16tof32(r0.x >> 16), f16tof32(r0.y));
            c10 = float3(f16tof32(r0.z), f16tof32(r0.z >> 16), f16tof32(r0.w));
            c01 = float3(f16tof32(r1.x), f16tof32(r1.x >> 16), f16tof32(r1.y));
            c11 = float3(f16tof32(r1.z), f16tof32(r1.z >> 16), f16tof32(r1.w));
        } else {
            uint2 r00 = colour.Load2(off0), r10 = colour.Load2(p10.y * pitch + p10.x * 8u);
            uint2 r01 = colour.Load2(off1), r11 = colour.Load2(p11.y * pitch + p11.x * 8u);
            c00 = float3(f16tof32(r00.x), f16tof32(r00.x >> 16), f16tof32(r00.y));
            c10 = float3(f16tof32(r10.x), f16tof32(r10.x >> 16), f16tof32(r10.y));
            c01 = float3(f16tof32(r01.x), f16tof32(r01.x >> 16), f16tof32(r01.y));
            c11 = float3(f16tof32(r11.x), f16tof32(r11.x >> 16), f16tof32(r11.y));
        }
    } else {
        uint v00, v10, v01, v11;
        if (horiz) {
            uint2 r0 = colour.Load2(off0), r1 = colour.Load2(off1);
            v00 = r0.x; v10 = r0.y; v01 = r1.x; v11 = r1.y;
        } else {
            v00 = colour.Load(off0); v10 = colour.Load(p10.y * pitch + p10.x * 4u);
            v01 = colour.Load(off1); v11 = colour.Load(p11.y * pitch + p11.x * 4u);
        }
        if (kind == 1) {
            c00 = rgb_r11g11b10(v00); c10 = rgb_r11g11b10(v10);
            c01 = rgb_r11g11b10(v01); c11 = rgb_r11g11b10(v11);
        } else {
            c00 = rgb_r10g10b10(v00); c10 = rgb_r10g10b10(v10);
            c01 = rgb_r10g10b10(v01); c11 = rgb_r10g10b10(v11);
        }
    }
#endif
}

/* `shrink`: the frame NR is given, the upscaler's output (t0, `other_size`, in its own format) made
 * smaller as the daemon makes a frame smaller for the network in mode=after (nr_daemon.py
 * `resample`): on the display levels it would have been handed, the mean of each block where the
 * output divides evenly, a bilinear sample at the pixel's centre otherwise. So NR sees what it sees
 * after XeSS; a mean of the light instead made its change softer (2026-11-22). */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    float inv_white = rcp(white);
    uint2 p00, p10, p01, p11;
    float2 w = 0;
    bool is_2x2 = other_size.x == width * 2u && other_size.y == height * 2u;
    if (is_2x2) {
        p00 = id.xy * 2u;
        p10 = p00 + uint2(1u, 0u);
        p01 = p00 + uint2(0u, 1u);
        p11 = p00 + 1u;
    } else {
        uint2 size = uint2(width, height);
        uint2 factor = other_size / size;
        if (all(factor * size == other_size) && all(factor > 1)) {
            float3 sum = 0;
            for (uint y = 0; y < factor.y; y++)
                for (uint x = 0; x < factor.x; x++)
                    sum += level_at(id.xy * factor + uint2(x, y), inv_white);
            sum /= factor.x * factor.y;
            uint3 bw = uint3(min(round(sum), 255));
            given.Store((id.y * width + id.x) * 4, bw.r | (bw.g << 8) | (bw.b << 16) | 0xFF000000);
            return;
        }
        float2 centre = (float2(id.xy) + 0.5) * other_scale - 0.5;
        uint2 low = uint2(clamp(floor(centre), 0, float2(other_size - 1)));
        uint2 high = min(low + 1, other_size - 1);
        w = saturate(centre - float2(low));
        p00 = low;
        p10 = uint2(high.x, low.y);
        p01 = uint2(low.x, high.y);
        p11 = high;
    }
    float3 c00, c10, c01, c11;
    load_quad(p00, p10, p01, p11, c00, c10, c01, c11);
    float3 l00 = level_from_rgb(c00, inv_white);
    float3 l10 = level_from_rgb(c10, inv_white);
    float3 l01 = level_from_rgb(c01, inv_white);
    float3 l11 = level_from_rgb(c11, inv_white);
    float3 v = is_2x2 ? (l00 + l10 + l01 + l11) * 0.25
                      : lerp(lerp(l00, l01, w.y), lerp(l10, l11, w.y), w.x);
    uint3 b = uint3(min(round(v), 255));
    given.Store((id.y * width + id.x) * 4, b.r | (b.g << 8) | (b.b << 16) | 0xFF000000);
}

#endif

#ifdef SPREAD

/* NR's answer less what it was given at a pixel of the smaller frame (`other_size`), in display
 * levels over 255: the residual the daemon added to that frame, as it adds its head to a frame */
float3 residual_raw(uint a, uint g)
{
    int3 av = int3(a & 0xFFu, (a >> 8) & 0xFFu, (a >> 16) & 0xFFu);
    int3 gv = int3(g & 0xFFu, (g >> 8) & 0xFFu, (g >> 16) & 0xFFu);
    return float3(av - gv);
}

float3 residual_at(uint2 q)
{
    uint off = (q.y * other_size.x + q.x) * 4;
    return residual_raw(answer.Load(off), given.Load(off)) * (1.0 / 255.0);
}

/* linear [0, 1] to sRGB-encoded and back, the curves of nr_xess.c `srgb8` and `linear8` */
float3 srgb_of(float3 v)
{
    return v < 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055;
}

float3 linear_from(float3 s)
{
    float3 tail = ((((0.064936041f * s - 0.255962829f) * s + 0.626668284f) * s
                    + 0.532061019f) * s + 0.031345923f) * s + 0.000959813f;
    return s < 0.04045 ? s * (1.0 / 12.92) : tail;
}

groupshared float3 gs_res[100];

/* `shrink`: the upscaler's output (t0, at this pass's extent) with NR's change laid on as mode=after
 * makes it: the daemon adds its residual to the frame in display levels (nr_frame.py `compose`), and
 * COMPOSE lays the difference that makes in linear light. Here the residual of the smaller frame is
 * read bilinearly at each output pixel's place on it, as the daemon enlarges its head, and added to
 * the pixel's own display level, so that each pixel's change follows its own level as it does after
 * XeSS (added in linear light instead, the change lost half its fine detail: 2026-11-22). The output
 * as it was where the daemon did not answer. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    bool active = id.x < width && id.y < height;
#ifdef SPREAD_TEXTURE
    if (!answered_in(other_size.x * other_size.y) || strength <= 0)
        return;
    float4 c = active ? scene_output[output_base + id.xy] : 0;
#else
    uint at = id.y * pitch + id.x * (kind == 0 ? 8 : 4);
    /* Only for this pass's own pixels: `active ? load_texel(at) : 0` evaluates both sides, and
     * the threads past the last row read up to seven rows beyond the buffer, which a root
     * descriptor does not bound. */
    float4 c = 0;
    [branch]
    if (active)
        c = load_texel(at);
    if (!answered_in(other_size.x * other_size.y) || strength <= 0) {
        if (active)
            store_texel(at, c);
        return;
    }
#endif

    uint2 g_min = gid.xy * 8;
    uint2 g_max = min(g_min + 7, uint2(width - 1, height - 1));
    uint2 q_min = uint2(clamp((float2(g_min) + 0.5) * other_scale - 0.5, 0, float2(other_size - 1)));
    uint2 r_max = min(uint2(clamp((float2(g_max) + 0.5) * other_scale - 0.5,
                                  0, float2(other_size - 1))) + 1, other_size - 1);
    uint2 tdim = r_max - q_min + 1;
    bool tiled = all(tdim <= 10);

    float2 u = clamp((float2(id.xy) + 0.5) * other_scale - 0.5, 0, float2(other_size - 1));
    uint2 q = uint2(u);
    uint2 r = min(q + 1, other_size - 1);

    float3 residual = 0;
    bool changed = false;
    if (tiled) {
        uint n_tile = tdim.x * tdim.y;
        for (uint idx = gi; idx < n_tile; idx += 64) {
            uint ty = idx / tdim.x;
            uint tx = idx - ty * tdim.x;
            uint p = ((q_min.y + ty) * other_size.x + (q_min.x + tx)) * 4;
            uint a = answer.Load(p), g = given.Load(p);
            gs_res[ty * 10u + tx] = ((a ^ g) & 0x00FFFFFFu) ? residual_raw(a, g) : 0;
        }
        GroupMemoryBarrierWithGroupSync();
        if (!active)
            return;
        uint2 lq = q - q_min;
        uint2 lr = r - q_min;
        float3 r00 = gs_res[lq.y * 10u + lq.x];
        float3 r10 = gs_res[lq.y * 10u + lr.x];
        float3 r01 = gs_res[lr.y * 10u + lq.x];
        float3 r11 = gs_res[lr.y * 10u + lr.x];
        changed = any(r00 != 0) || any(r10 != 0) || any(r01 != 0) || any(r11 != 0);
        if (changed) {
            float2 t = u - float2(q);
            residual = lerp(lerp(r00, r10, t.x), lerp(r01, r11, t.x), t.y) * (1.0 / 255.0);
        }
    } else {
        if (!active)
            return;
        float2 t = u - float2(q);
        residual = lerp(lerp(residual_at(q), residual_at(uint2(r.x, q.y)), t.x),
                        lerp(residual_at(uint2(q.x, r.y)), residual_at(r), t.x), t.y);
        changed = any(residual != 0);
    }

    if (changed) {
        float3 p = max(c.rgb, 0) * rcp(white);
        float lit = dot(p, float3(0.2126, 0.7152, 0.0722));
        float gain = 1;
        if (lit > 0.75) {
            float rolled = 0.75 + 0.25 * (1 - exp(-(lit - 0.75) * 4));
            p *= rolled * rcp(lit);
            gain = lit * rcp(rolled);
        }
        p = saturate(p);
        float3 delta = linear_from(saturate(srgb_of(p) + residual)) - p;
        c.rgb = max(c.rgb + (white * strength * gain) * delta, 0);
    } else {
        c.rgb = max(c.rgb, 0);
    }
#ifdef SPREAD_TEXTURE
    // One thread owns each output pixel. All neighbour reads are from the
    // two immutable low-resolution buffers, never from other output pixels.
    // Skip redundant UAV writes on unchanged non-negative pixels.
    if (changed || any(c.rgb < 0))
        scene_output[output_base + id.xy] = f16tof32(f32tof16(c));
#else
    store_texel(at, c);
#endif
}

#endif

#ifdef HARVEST_ASYNC

ByteAddressBuffer in_given : register(t0);
ByteAddressBuffer in_answer : register(t1);
ByteAddressBuffer in_tracker : register(t2);
RWByteAddressBuffer ready_given : register(u0);
RWByteAddressBuffer ready_answer : register(u1);
RWByteAddressBuffer ready_meta : register(u2);
RWByteAddressBuffer tracker_ready : register(u3);

/* Promote a completed daemon frame from the shared buffers into the persistent async
 * anchor buffers. Left untouched if the daemon declined the frame or a cut intervened. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    uint pixels = width * height;
    uint4 stamp = in_answer.Load4(pixels * 4u);
    bool valid = !(options & OPTION_ASYNC_DISCARD)
                 && stamp.x == STAMP_MAGIC && stamp.y == frame.x && stamp.z == frame.y;
    if (!valid)
        return;
    uint p = (id.y * width + id.x) * 4u;
    ready_given.Store(p, in_given.Load(p));
    ready_answer.Store(p, in_answer.Load(p));
    float2 off = 0;
    [branch]
    if (options & OPTION_TRACKED)
        off = asfloat(in_tracker.Load2(p * 2u));
    tracker_ready.Store2(p * 2u, asuint(off));
    if (id.x == 0 && id.y == 0)
        ready_meta.Store(0, 1u);
}

#endif

#ifdef TRACK_ASYNC

ByteAddressBuffer motion : register(t0);
ByteAddressBuffer src_ready : register(t1);
ByteAddressBuffer src_inflight : register(t2);
RWByteAddressBuffer dst_ready : register(u0);
RWByteAddressBuffer dst_inflight : register(u1);
RWByteAddressBuffer ready_meta : register(u2);

float2 step_async_tracker(ByteAddressBuffer src, uint2 xy, float2 m)
{
    float2 result = float2(UNKNOWN, UNKNOWN);
    float2 prev = float2(xy) + m;
    if (prev.x >= -0.5 && prev.y >= -0.5 && prev.x <= float(width) - 0.5 && prev.y <= float(height) - 0.5) {
        int2 pq = clamp(int2(round(prev)), 0, int2(int(width) - 1, int(height) - 1));
        float2 off = asfloat(src.Load2((uint(pq.y) * width + uint(pq.x)) * 8u));
        if (abs(off.x) <= 1e20 && abs(off.y) <= 1e20)
            result = m + off;
    }
    return result;
}

/* Advance persistent async motion trackers in shrink-pixel units, zero the inflight
 * tracker when starting a new launch, and/or invalidate ready_meta on a scene cut. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    if ((options & OPTION_ASYNC_RESET_READY) && id.x == 0 && id.y == 0)
        ready_meta.Store(0, 0u);
    uint at = (id.y * width + id.x) * 8u;
    float2 m = 0;
    [branch]
    if (options & (OPTION_ASYNC_STEP_READY | OPTION_ASYNC_STEP_INFLIGHT))
        m = vector_in(motion, float2(id.xy));
    [branch]
    if (options & OPTION_ASYNC_STEP_READY)
        dst_ready.Store2(at, asuint(step_async_tracker(src_ready, id.xy, m)));
    else if (options & OPTION_ASYNC_ZERO_READY)
        dst_ready.Store2(at, uint2(0u, 0u));
    [branch]
    if (options & OPTION_ASYNC_STEP_INFLIGHT)
        dst_inflight.Store2(at, asuint(step_async_tracker(src_inflight, id.xy, m)));
    else if (options & OPTION_ASYNC_ZERO_INFLIGHT)
        dst_inflight.Store2(at, uint2(0u, 0u));
}

#endif

#ifdef SPREAD_ASYNC

ByteAddressBuffer ready_given : register(t1);
ByteAddressBuffer ready_answer : register(t2);
ByteAddressBuffer ready_meta : register(t3);
ByteAddressBuffer tracker_ready : register(t4);

float3 unpack_rgb8(uint v)
{
    return float3(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu) * (1.0 / 255.0);
}

float3 srgb_of_async(float3 v)
{
    return v < 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055;
}

float3 linear_from_async(float3 s)
{
    float3 tail = ((((0.064936041f * s - 0.255962829f) * s + 0.626668284f) * s
                    + 0.532061019f) * s + 0.031345923f) * s + 0.000959813f;
    return s < 0.04045 ? s * (1.0 / 12.92) : tail;
}

/* Non-blocking async residual application: warps the latest completed shrink-res
 * answer along `tracker_ready` and releases smoothly on color mismatch / disocclusion. */
[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    bool active = id.x < width && id.y < height;
    if (!active)
        return;
#ifdef SPREAD_ASYNC_TEXTURE
    if (ready_meta.Load(0) == 0u || strength <= 0)
        return;
    float4 c = scene_output[output_base + id.xy];
#else
    uint at = id.y * pitch + id.x * (kind == 0 ? 8u : 4u);
    float4 c = load_texel(at);
    if (ready_meta.Load(0) == 0u || strength <= 0) {
        store_texel(at, c);
        return;
    }
#endif
    float2 u = clamp((float2(id.xy) + 0.5) * other_scale - 0.5, 0, float2(other_size - 1));
    bool valid = true;
    [branch]
    if (options & OPTION_TRACKED) {
        uint2 near_q = uint2(clamp(round(u), 0, float2(other_size - 1)));
        float2 off = asfloat(tracker_ready.Load2((near_q.y * other_size.x + near_q.x) * 8u));
        if (abs(off.x) > 1e20 || abs(off.y) > 1e20) {
            valid = false;
        } else {
            u += off;
            if (u.x < -0.5 || u.y < -0.5 || u.x > float(other_size.x) - 0.5 || u.y > float(other_size.y) - 0.5)
                valid = false;
            else
                u = clamp(u, 0, float2(other_size - 1));
        }
    }
    bool wrote = false;
    if (valid) {
        uint2 q = uint2(u);
        uint2 r = min(q + 1, other_size - 1);
        float2 t = u - float2(q);
        uint o00 = (q.y * other_size.x + q.x) * 4u;
        uint o10 = (q.y * other_size.x + r.x) * 4u;
        uint o01 = (r.y * other_size.x + q.x) * 4u;
        uint o11 = (r.y * other_size.x + r.x) * 4u;
        uint gw00 = ready_given.Load(o00), gw10 = ready_given.Load(o10);
        uint gw01 = ready_given.Load(o01), gw11 = ready_given.Load(o11);
        uint aw00 = ready_answer.Load(o00), aw10 = ready_answer.Load(o10);
        uint aw01 = ready_answer.Load(o01), aw11 = ready_answer.Load(o11);
        bool changed = (((gw00 ^ aw00) | (gw10 ^ aw10) | (gw01 ^ aw01) | (gw11 ^ aw11)) & 0x00FFFFFFu) != 0u;
        if (changed) {
            float3 g_rgb = lerp(lerp(unpack_rgb8(gw00), unpack_rgb8(gw10), t.x),
                                lerp(unpack_rgb8(gw01), unpack_rgb8(gw11), t.x), t.y);
            float3 a_rgb = lerp(lerp(unpack_rgb8(aw00), unpack_rgb8(aw10), t.x),
                                lerp(unpack_rgb8(aw01), unpack_rgb8(aw11), t.x), t.y);
            float3 residual = a_rgb - g_rgb;
            float3 p = max(c.rgb, 0) * rcp(white);
            float lit = dot(p, float3(0.2126, 0.7152, 0.0722));
            float gain = 1;
            if (lit > 0.75) {
                float rolled = 0.75 + 0.25 * (1 - exp(-(lit - 0.75) * 4));
                p *= rolled * rcp(lit);
                gain = lit * rcp(rolled);
            }
            p = saturate(p);
            float3 cur_srgb = srgb_of_async(p);
            float diff = max(abs(cur_srgb.r - g_rgb.r),
                             max(abs(cur_srgb.g - g_rgb.g), abs(cur_srgb.b - g_rgb.b)));
            float trust = 1.0 - smoothstep(async_match_from, async_match_to, diff);
            if (trust > 0) {
                float3 delta = linear_from_async(saturate(cur_srgb + residual * trust)) - p;
                c.rgb = max(c.rgb + (white * strength * gain) * delta, 0);
                wrote = true;
            }
        }
    }
#ifdef SPREAD_ASYNC_TEXTURE
    if (wrote || any(c.rgb < 0)) {
        c.rgb = max(c.rgb, 0);
        scene_output[output_base + id.xy] = f16tof32(f32tof16(c));
    }
#else
    c.rgb = max(c.rgb, 0);
    store_texel(at, c);
#endif
}

#endif
