/* test_nr_xess.c â€” the XeSS proxy's GPU work on this machine's D3D12 device, without a
 * game. A colour texture goes through two executes: the first is captured for NR, the
 * second is handed NR's change. Both are checked against the CPU, for each colour format
 * the proxy takes, and with the strength at 0 the pass must give the colour back exactly.
 * Then the change is followed through motion â€” a uniform motion with the picture moving
 * along, a half-pixel jitter, and a block whose vectors say it moved while the picture did
 * not, where the change is not trusted and is filled from around it â€” and one change fades into the
 * next over three executes. Every expected value comes from a CPU transcription of
 * nr_xess.hlsl below. Last, FSR 3.1's dispatch through nr_ffx.c, with a stand-in for AMD's DLL:
 * the cut after it as after XeSS, from the states the game names, and the calls it hands on whole;
 * and the FidelityFX DLL this build made, loaded as OptiScaler v10 loads a custom upscaler, in front
 * of test_ffx_original.dll, a stand-in for one, both from beside this test.
 *
 *   test_nr_xess              a stand-in daemon
 *   test_nr_xess <pipe>       the daemon listening at <pipe>, for the whole round trip
 */
#define NR_XESS_TEST
#include "nr_ffx.c"                     /* which includes nr_xess.c */
#include "test_ffx_original.h"

static xess_d3d12_execute_params_t seen;

/* mode=deferred's own context as the stand-in makes it. Its output is the colour's extent in
 * these cases, so its "upscale" is the carrier copied as it is. */
#define OWN_CONTEXT ((xess_context_handle_t)2)
static xess_d3d12_execute_params_t seen_own;
static int own_made, own_runs;

static xess_result_t stub_execute(xess_context_handle_t context, ID3D12GraphicsCommandList *list,
				  const xess_d3d12_execute_params_t *params)
{
	if (context == OWN_CONTEXT) {
		seen_own = *params;
		own_runs++;
		D3D12_RESOURCE_BARRIER b[2] = {
			transition(params->pColorTexture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				   D3D12_RESOURCE_STATE_COPY_SOURCE),
			transition(params->pOutputTexture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
				   D3D12_RESOURCE_STATE_COPY_DEST),
		};
		ID3D12GraphicsCommandList_ResourceBarrier(list, 2, b);
		ID3D12GraphicsCommandList_CopyResource(list, params->pOutputTexture, params->pColorTexture);
		b[0] = transition(params->pColorTexture, D3D12_RESOURCE_STATE_COPY_SOURCE,
				  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		b[1] = transition(params->pOutputTexture, D3D12_RESOURCE_STATE_COPY_DEST,
				  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		ID3D12GraphicsCommandList_ResourceBarrier(list, 2, b);
		return 0;
	}
	(void)list;
	seen = *params;
	return 0;
}

static xess_result_t stub_create(ID3D12Device *device, xess_context_handle_t *context)
{
	(void)device;
	own_made++;
	*context = OWN_CONTEXT;
	return 0;
}

static xess_result_t stub_destroy(xess_context_handle_t context)
{
	(void)context;
	return 0;
}

static xess_result_t stub_init(xess_context_handle_t context, const xess_d3d12_init_params_t *params)
{
	(void)context;
	(void)params;
	return 0;
}

/* What the stand-in daemons were told about motion: the sum and count of the known
 * offsets, over every request that carried any. */
static double motion_sum[2];
static size_t motion_known;

static void note_motion(const float *motion, uint32_t width, uint32_t height)
{
	for (size_t i = 0; motion && i < (size_t)width * height; i++)
		if (!isnan(motion[2 * i])) {
			motion_sum[0] += motion[2 * i];
			motion_sum[1] += motion[2 * i + 1];
			motion_known++;
		}
}

/* Every byte brightened by 20. */
static int brighten(const uint8_t *frame, const float *motion, uint8_t *answer, uint32_t width,
		    uint32_t height)
{
	note_motion(motion, width, height);
	for (size_t i = 0; i < (size_t)width * height * 4; i++)
		answer[i] = (uint8_t)(frame[i] > 235 ? 255 : frame[i] + 20);
	return 0;
}

/* Unchanged but for one square, brightened by `spot_level`, so where a change lands is plain
 * to see and two answers can differ. */
#define SPOT_X 30
#define SPOT_Y 18
static int spot_level = 60;

static int spot(const uint8_t *frame, const float *motion, uint8_t *answer, uint32_t width,
		uint32_t height)
{
	note_motion(motion, width, height);
	memcpy(answer, frame, (size_t)width * height * 4);
	for (uint32_t y = SPOT_Y; y < SPOT_Y + 6; y++)
		for (uint32_t x = SPOT_X; x < SPOT_X + 6; x++)
			for (int c = 0; c < 3; c++) {
				uint8_t *b = answer + ((size_t)y * width + x) * 4 + c;
				*b = (uint8_t)(*b + spot_level > 255 ? 255 : *b + spot_level);
			}
	return 0;
}

static struct {
	ID3D12Device *device;
	ID3D12CommandQueue *queue;
	ID3D12CommandAllocator *allocator;
	ID3D12GraphicsCommandList *list;
	ID3D12Fence *fence;
	UINT64 value;
	HANDLE event;
} gpu;

static int submit(void)
{
	ID3D12GraphicsCommandList_Close(gpu.list);
	ID3D12CommandList *lists[] = { (ID3D12CommandList *)gpu.list };
	ID3D12CommandQueue_ExecuteCommandLists(gpu.queue, 1, lists);
	ID3D12CommandQueue_Signal(gpu.queue, gpu.fence, ++gpu.value);
	ID3D12Fence_SetEventOnCompletion(gpu.fence, gpu.value, gpu.event);
	if (WaitForSingleObject(gpu.event, 10000) != WAIT_OBJECT_0) {
		printf("FAIL: the GPU did not finish (device removed: 0x%lx)\n",
		       (unsigned long)ID3D12Device_GetDeviceRemovedReason(gpu.device));
		return -1;
	}
	ID3D12CommandAllocator_Reset(gpu.allocator);
	ID3D12GraphicsCommandList_Reset(gpu.list, gpu.allocator, NULL);
	return 0;
}

#define W 80
#define H 50
#define BASE_X 5
#define BASE_Y 3
#define IN_W 70
#define IN_H 45
#define MOTION_W (2 * IN_W)    /* high-resolution vectors, twice the colour's extent */
#define MOTION_H (2 * IN_H)

static void pattern(int x, int y, float *rgba)
{
	rgba[0] = x / 40.0f;               /* to 2: past the knee, so the gain is exercised */
	rgba[1] = y / 25.0f;
	rgba[2] = ((x + y) % 7) / 3.0f;
	rgba[3] = 0.5f;
}

/* The unsigned-normalised kinds hold half the pattern, which then spans [0, 1]. */
static float unorm_of(float v)
{
	return v <= 0 ? 0 : v >= 1 ? 1 : v;
}

static void pack(int kind, const float *c, uint8_t *out)
{
	if (kind == KIND_RGBA16F) {
		uint16_t h[4] = { to_half(c[0]), to_half(c[1]), to_half(c[2]), to_half(c[3]) };
		memcpy(out, h, 8);
		return;
	}
	if (kind == KIND_R10G10B10A2) {
		uint32_t v = (uint32_t)(unorm_of(c[0] / 2) * 1023 + 0.5f) | (uint32_t)(unorm_of(c[1] / 2) * 1023 + 0.5f) << 10
			     | (uint32_t)(unorm_of(c[2] / 2) * 1023 + 0.5f) << 20 | (uint32_t)(unorm_of(c[3]) * 3 + 0.5f) << 30;
		memcpy(out, &v, 4);
		return;
	}
	if (display_kind(kind)) {   /* display-encoded, as a game's picture after its tone map */
		int red = kind == KIND_BGRA8 ? 2 : 0;
		for (int i = 0; i < 3; i++)
			out[i == 0 ? red : i == 2 ? 2 - red : 1] = srgb8[(int)(unorm_of(c[i] / 2) * SRGB_STEPS + 0.5f)];
		out[3] = (uint8_t)(unorm_of(c[3]) * 255 + 0.5f);
		return;
	}
	uint32_t r = (uint32_t)((to_half(c[0]) + 0x8) >> 4), g = (uint32_t)((to_half(c[1]) + 0x8) >> 4);
	uint32_t b = (uint32_t)((to_half(c[2]) + 0x10) >> 5);
	uint32_t v = (r > 0x7BF ? 0x7BF : r) | (g > 0x7BF ? 0x7BF : g) << 11 | (b > 0x3DF ? 0x3DF : b) << 22;
	memcpy(out, &v, 4);
}

/* A block of the picture that moved by (dx, dy) colour pixels on the second frame of
 * `run_uncovered`: its pixels show what was (dx, dy) behind them, and the strip it left
 * shows the background â€” the same as the block showed there, so the picture alone cannot
 * tell them apart. Empty outside that case. */
static struct { int x0, y0, x1, y1, dx, dy; } moved;

/* The pattern at texel (x, y) of the colour texture, the moved block in it. */
static void scene(int x, int y, float *rgba)
{
	int cx = x - BASE_X, cy = y - BASE_Y;
	int inside = cx >= moved.x0 && cy >= moved.y0 && cx < moved.x1 && cy < moved.y1;
	pattern(x - (inside ? moved.dx : 0), y - (inside ? moved.dy : 0), rgba);
}

/* The colour of input pixel (x, y) as the format holds it, the picture moved so that the
 * pixel shows the pattern at (x + sx, y + sy). */
static void colour_at(int kind, int x, int y, int sx, int sy, float *rgba)
{
	uint8_t packed[8];
	scene(x + BASE_X + sx, y + BASE_Y + sy, rgba);
	pack(kind, rgba, packed);
	load_texel(packed, kind, rgba);
}

/* What NR is given for input pixel (x, y), as the CPU makes it (`give_texel`). */
static void given_at(int kind, int x, int y, uint8_t *out)
{
	float rgba[4];
	uint8_t packed[8];
	scene(x + BASE_X, y + BASE_Y, rgba);
	pack(kind, rgba, packed);
	give_texel(packed, kind, 1 / config.white, out);
}

/* A texel's alpha as its format holds it; -1 for a format with none. */
static int alpha_of(int kind, const uint8_t *t)
{
	if (kind == KIND_RGBA16F) return t[6] | t[7] << 8;
	if (kind == KIND_R11G11B10F) return -1;
	if (kind == KIND_R10G10B10A2) return t[3] >> 6;
	return t[3];
}

/* A texture of the given texels, in NON_PIXEL_SHADER_RESOURCE as XeSS's inputs are. */
/* A texture filled by `fill`, left in `state`; `flags` for one XeSS writes its output into. */
static ID3D12Resource *texture_as(DXGI_FORMAT format, UINT width, UINT height, UINT texel,
				  void (*fill)(int x, int y, uint8_t *out, const void *how), const void *how,
				  D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = { 1, 0 }, .Flags = flags,
	};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	UINT rows;
	UINT64 row_bytes, bytes;
	ID3D12Device_GetCopyableFootprints(gpu.device, &desc, 0, 1, 0, &footprint, &rows, &row_bytes, &bytes);
	D3D12_HEAP_PROPERTIES local = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	ID3D12Resource *tex = NULL, *upload;
	if (FAILED(ID3D12Device_CreateCommittedResource(gpu.device, &local, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&tex)))
		return NULL;
	ID3D12Device *keep = nr.device;         /* make_buffer works on nr's device */
	nr.device = gpu.device;
	upload = make_buffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE,
			     D3D12_RESOURCE_STATE_GENERIC_READ);
	nr.device = keep;
	uint8_t *mapped;
	ID3D12Resource_Map(upload, 0, NULL, (void **)&mapped);
	for (UINT y = 0; y < height; y++)
		for (UINT x = 0; x < width; x++)
			fill((int)x, (int)y, mapped + footprint.Offset + (size_t)y * footprint.Footprint.RowPitch
			     + (size_t)x * texel, how);
	ID3D12Resource_Unmap(upload, 0, NULL);
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = tex, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = upload, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					     .PlacedFootprint = footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
	D3D12_RESOURCE_BARRIER b = transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, state);
	if (state != D3D12_RESOURCE_STATE_COPY_DEST) ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	if (submit()) return NULL;
	ID3D12Resource_Release(upload);
	return tex;
}

static ID3D12Resource *texture(DXGI_FORMAT format, UINT width, UINT height, UINT texel,
			       void (*fill)(int x, int y, uint8_t *out, const void *how), const void *how)
{
	return texture_as(format, width, height, texel, fill, how, D3D12_RESOURCE_FLAG_NONE,
			  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

/* `exposure`: the light as a game that applies an exposure after XeSS hands it, the scene over it
 * (0 for 1) */
struct colour_how { int kind, sx, sy; float exposure; };

static void fill_colour(int x, int y, uint8_t *out, const void *how)
{
	const struct colour_how *c = how;
	float rgba[4];
	scene(x + c->sx, y + c->sy, rgba);
	if (c->exposure > 0)
		for (int i = 0; i < 3; i++) rgba[i] /= c->exposure;
	pack(c->kind, rgba, out);
}

/* A texture of one float: a game's 1x1 exposure */
static void fill_float(int x, int y, uint8_t *out, const void *how)
{
	(void)x;
	(void)y;
	memcpy(out, how, sizeof(float));
}

/* Motion in texels: `how` is { x, y } everywhere, or { x, y, x0, y0, x1, y1 } inside a block
 * of texels and nothing outside it. */
static void fill_motion(int x, int y, uint8_t *out, const void *how)
{
	const float *m = how;
	int inside = m[2] == 0 && m[4] == 0 ? 1 : x >= m[2] && y >= m[3] && x < m[4] && y < m[5];
	uint16_t v[2] = { to_half(inside ? m[0] : 0), to_half(inside ? m[1] : 0) };
	memcpy(out, v, 4);
}

/* fill_motion's vectors in R16G16B16A16_FLOAT, as Cyberpunk 2077 hands XeSS its vectors: the
 * vector in the first two channels, the other two holding something else */
static void fill_motion4(int x, int y, uint8_t *out, const void *how)
{
	fill_motion(x, y, out, how);
	uint16_t rest[2] = { to_half(1000.0f), to_half(-7.5f) };
	memcpy(out + 4, rest, 4);
}

/* Until the worker has published a change from a capture after `after` and is idle again. */
static int wait_change(uint32_t after)
{
	for (ULONGLONG until = GetTickCount64() + 60000; GetTickCount64() < until; Sleep(5)) {
		AcquireSRWLockExclusive(&nr.lock);
		int done = nr.ready >= 0 && nr.change_anchor[nr.ready] > after && nr.capture == 0;
		ReleaseSRWLockExclusive(&nr.lock);
		if (done) return 0;
	}
	printf("FAIL: no change was published within 60 s (daemon failures: %u)\n", nr.failed);
	return -1;
}

/* The colour an execute handed XeSS, as XeSS would read it. */
static uint8_t *read_mixed(void)
{
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes,
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_BARRIER b = transition(nr.mixed, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
					      D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = nr.mixed, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
	b = transition(nr.mixed, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	if (submit()) return NULL;
	uint8_t *raw, *copy = malloc((size_t)nr.bytes);
	D3D12_RANGE all = { 0, (SIZE_T)nr.bytes }, none = { 0, 0 };
	ID3D12Resource_Map(readback, 0, &all, (void **)&raw);
	memcpy(copy, raw, (size_t)nr.bytes);
	ID3D12Resource_Unmap(readback, 0, &none);
	ID3D12Resource_Release(readback);
	return copy;
}

/* ---- nr_xess.hlsl's MATCH, REDUCE and APPLY on the CPU ---- */

/* A capture's change as the worker published it: what NR was given and what it answered. */
struct snapshot {
	uint8_t given[IN_W * IN_H * 4], answer[IN_W * IN_H * 4];
};

static void take(struct snapshot *s)
{
	memcpy(s->given, nr.frame, sizeof s->given);
	memcpy(s->answer, nr.answer, sizeof s->answer);
}

/* The change (c < 3), or what NR was given as `likeness` measures it (c 3-5), as published. */
static float fine_value(const struct snapshot *s, int x, int y, int c)
{
	const uint8_t *g = s->given + ((size_t)y * IN_W + x) * 4, *a = s->answer + ((size_t)y * IN_W + x) * 4;
	if (c < 3) return half_value[change_half[a[c] << 8 | g[c]]];
	return half_value[likeness_half[g[c - 3]]];
}

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static void fine_at(const struct snapshot *s, float gx, float gy, float *out)
{
	float cx = clampf(gx, 0, IN_W - 1), cy = clampf(gy, 0, IN_H - 1);
	int ix = (int)floorf(cx), iy = (int)floorf(cy);
	int jx = ix + 1 < IN_W ? ix + 1 : IN_W - 1, jy = iy + 1 < IN_H ? iy + 1 : IN_H - 1;
	float fx = cx - floorf(cx), fy = cy - floorf(cy);
	for (int c = 0; c < 6; c++) {
		float top = fine_value(s, ix, iy, c) * (1 - fx) + fine_value(s, jx, iy, c) * fx;
		float bottom = fine_value(s, ix, jy, c) * (1 - fx) + fine_value(s, jx, jy, c) * fx;
		out[c] = top * (1 - fy) + bottom * fy;
	}
}

static void likeness(const float *rgb, float *out)
{
	float d[3], white = config.white;
	for (int c = 0; c < 3; c++) d[c] = (rgb[c] > 0 ? rgb[c] : 0) / white;
	float lit = 0.2126f * d[0] + 0.7152f * d[1] + 0.0722f * d[2];
	if (lit > 0.75f)
		for (int c = 0; c < 3; c++) d[c] *= (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) / lit;
	for (int c = 0; c < 3; c++) out[c] = sqrtf(clampf(d[c], 0, 1));
}

/* Where the tracker sends pixel (x, y) on the change's grid, jitter included. NULL for an
 * execute without motion vectors: the change is read in place, wholly trusted. */
typedef void (*place_fn)(int x, int y, float *gx, float *gy);

static void trusted(const struct snapshot *s, place_fn place, int x, int y, const float *low,
		    const float *high, float *out)
{
	if (!place) {
		for (int c = 0; c < 3; c++) out[c] = fine_value(s, x, y, c);
		out[3] = 1;
		return;
	}
	float gx, gy, d[6];
	place(x, y, &gx, &gy);
	out[0] = out[1] = out[2] = out[3] = 0;
	if (gx >= -0.5f && gy >= -0.5f && gx <= IN_W - 0.5f && gy <= IN_H - 0.5f) {
		fine_at(s, gx, gy, d);
		float outside = -1e30f;
		for (int c = 0; c < 3; c++) {
			float o = low[c] - d[3 + c] > d[3 + c] - high[c] ? low[c] - d[3 + c] : d[3 + c] - high[c];
			outside = o > outside ? o : outside;
		}
		for (int c = 0; c < 3; c++) out[c] = d[c];
		out[3] = clampf((config.match_to - outside) / (config.match_to - config.match_from), 0, 1);
	}
}

#define CELLS_W ((IN_W + CELL - 1) / CELL)
#define CELLS_H ((IN_H + CELL - 1) / CELL)

/* The vectors of the frame a change is applied to, as the test drew them (`fill_motion`'s
 * `how`), and the last frame's (NULL when it had none), with both frames' jitter: what CLAIM,
 * TRACK, REDUCE and APPLY read of them. */
struct field {
	const float *how, *previous_how;
	float jitter[2], previous_jitter[2];
};

/* nr_xess.hlsl's `vector_in`: the nearest texel to an unjittered position, in colour pixels. */
static void field_vector(const float *how, float ux, float uy, float *m)
{
	int tx = (int)floorf((ux + 0.5f) * ((float)MOTION_W / IN_W));
	int ty = (int)floorf((uy + 0.5f) * ((float)MOTION_H / IN_H));
	tx = tx < 0 ? 0 : tx > MOTION_W - 1 ? MOTION_W - 1 : tx;
	ty = ty < 0 ? 0 : ty > MOTION_H - 1 ? MOTION_H - 1 : ty;
	uint8_t texel[4];
	uint16_t h[2];
	fill_motion(tx, ty, texel, how);
	memcpy(h, texel, 4);
	m[0] = half_value[h[0]] * ((float)IN_W / MOTION_W);
	m[1] = half_value[h[1]] * ((float)IN_H / MOTION_H);
}

static float spread(const float *m)
{
	return 1.5f + 0.15f * sqrtf(m[0] * m[0] + m[1] * m[1]);
}

/* CLAIM, then TRACK's `contested`, for every pixel: 1 where the tracker gives up. */
static void contested_map(const struct field *f, uint8_t *out)
{
	static float low[IN_H][IN_W][2], high[IN_H][IN_W][2];
	static uint8_t claimed_at[IN_H][IN_W];
	memset(claimed_at, 0, sizeof claimed_at);
	float m[2];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			float ux = x - f->jitter[0], uy = y - f->jitter[1];
			field_vector(f->how, ux, uy, m);
			int ix = (int)floorf(ux + m[0] + f->previous_jitter[0] + 0.5f);
			int iy = (int)floorf(uy + m[1] + f->previous_jitter[1] + 0.5f);
			if (ix < 0 || iy < 0 || ix >= IN_W || iy >= IN_H) continue;
			for (int c = 0; c < 2; c++) {
				if (!claimed_at[iy][ix] || m[c] < low[iy][ix][c]) low[iy][ix][c] = m[c];
				if (!claimed_at[iy][ix] || m[c] > high[iy][ix][c]) high[iy][ix][c] = m[c];
			}
			claimed_at[iy][ix] = 1;
		}
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			float ux = x - f->jitter[0], uy = y - f->jitter[1];
			field_vector(f->how, ux, uy, m);
			int nx = (int)floorf(ux + m[0] + f->previous_jitter[0] + 0.5f);
			int ny = (int)floorf(uy + m[1] + f->previous_jitter[1] + 0.5f);
			nx = nx < 0 ? 0 : nx > IN_W - 1 ? IN_W - 1 : nx;
			ny = ny < 0 ? 0 : ny > IN_H - 1 ? IN_H - 1 : ny;
			float lo[2] = { m[0], m[1] }, hi[2] = { m[0], m[1] }, apart = 0;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					int qx = nx + dx < 0 ? 0 : nx + dx > IN_W - 1 ? IN_W - 1 : nx + dx;
					int qy = ny + dy < 0 ? 0 : ny + dy > IN_H - 1 ? IN_H - 1 : ny + dy;
					if (!claimed_at[qy][qx]) continue;
					for (int c = 0; c < 2; c++) {
						lo[c] = low[qy][qx][c] < lo[c] ? low[qy][qx][c] : lo[c];
						hi[c] = high[qy][qx][c] > hi[c] ? high[qy][qx][c] : hi[c];
					}
				}
			for (int c = 0; c < 2; c++) {
				apart = m[c] - lo[c] > apart ? m[c] - lo[c] : apart;
				apart = hi[c] - m[c] > apart ? hi[c] - m[c] : apart;
			}
			int lost = apart > spread(m);
			if (lost && f->previous_how) {       /* the surface that was there keeps it */
				float then[2], bar = spread(m) > 0.5f * apart ? spread(m) : 0.5f * apart;
				field_vector(f->previous_how, ux + m[0], uy + m[1], then);
				lost = !(sqrtf((then[0] - m[0]) * (then[0] - m[0]) + (then[1] - m[1]) * (then[1] - m[1])) < bar);
			}
			out[(size_t)y * IN_W + x] = (uint8_t)lost;
		}
}

/* The change each pixel of a frame whose picture moved by (sx, sy) takes: the newest change
 * through `place`, the one before it through `old_place` given way `fade` of the way, and the
 * fill where neither was trusted. `f`, the frame's vectors, NULL for an execute without:
 * where they contest the trackers, and how alike the fill's cells move. */
static void expected(const struct snapshot *newest, place_fn place, const struct snapshot *old,
		     place_fn old_place, float fade, int kind, int sx, int sy, const struct field *f,
		     float *delta)
{
	static float matched[IN_W * IN_H * 7], sums[CELLS_W * CELLS_H * 9], velocity[IN_W * IN_H * 2];
	static uint8_t contested[IN_W * IN_H];
	memset(contested, 0, sizeof contested);
	if (f) {
		if (place) contested_map(f, contested);
		for (int y = 0; y < IN_H; y++)
			for (int x = 0; x < IN_W; x++)
				field_vector(f->how, x - f->jitter[0], y - f->jitter[1], velocity + ((size_t)y * IN_W + x) * 2);
	}
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			float low[3] = { 1, 1, 1 }, high[3] = { 0, 0, 0 }, rgba[4], own[3] = { 0 }, l[3];
			float now[4], then[4];
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					int qx = x + dx < 0 ? 0 : x + dx > IN_W - 1 ? IN_W - 1 : x + dx;
					int qy = y + dy < 0 ? 0 : y + dy > IN_H - 1 ? IN_H - 1 : y + dy;
					colour_at(kind, qx, qy, sx, sy, rgba);
					likeness(rgba, l);
					for (int c = 0; c < 3; c++) {
						low[c] = l[c] < low[c] ? l[c] : low[c];
						high[c] = l[c] > high[c] ? l[c] : high[c];
						if (!dx && !dy) own[c] = l[c];
					}
				}
			trusted(newest, place, x, y, low, high, now);
			int lost = contested[(size_t)y * IN_W + x];    /* the trackers hold UNKNOWN */
			if (lost) now[0] = now[1] = now[2] = now[3] = 0;
			float *m = matched + ((size_t)y * IN_W + x) * 7;
			for (int c = 0; c < 3; c++) m[c] = now[c] * now[3];
			m[3] = now[3];
			if (old) {
				trusted(old, old_place, x, y, low, high, then);
				if (lost && old_place) then[0] = then[1] = then[2] = then[3] = 0;
				for (int c = 0; c < 3; c++) m[c] = then[c] * then[3] + fade * (m[c] - then[c] * then[3]);
				m[3] = then[3] + fade * (m[3] - then[3]);
			}
			for (int c = 0; c < 3; c++) m[4 + c] = own[c];
		}
	for (int cy = 0; cy < CELLS_H; cy++)
		for (int cx = 0; cx < CELLS_W; cx++) {
			float *s = sums + ((size_t)cy * CELLS_W + cx) * 9;
			for (int c = 0; c < 9; c++) s[c] = 0;
			for (int y = cy * CELL; y < (cy + 1) * CELL && y < IN_H; y++)
				for (int x = cx * CELL; x < (cx + 1) * CELL && x < IN_W; x++) {
					const float *m = matched + ((size_t)y * IN_W + x) * 7;
					for (int c = 0; c < 4; c++) s[c] += m[c];
					for (int c = 4; c < 7; c++) s[c] += m[3] * m[c];
					for (int c = 0; c < 2 && f; c++) s[7 + c] += m[3] * velocity[((size_t)y * IN_W + x) * 2 + c];
				}
		}
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			const float *m = matched + ((size_t)y * IN_W + x) * 7;
			const float *mine = velocity + ((size_t)y * IN_W + x) * 2;
			float *out = delta + ((size_t)y * IN_W + x) * 3;
			float fill[3] = { 0, 0, 0 }, total = 0, reach = f ? spread(mine) : 1;
			for (int c = 0; c < 3; c++) out[c] = m[c];
			if (m[3] >= 1) continue;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					int cx = x / CELL + dx, cy = y / CELL + dy;
					if (cx < 0 || cy < 0 || cx >= CELLS_W || cy >= CELLS_H) continue;
					const float *s = sums + ((size_t)cy * CELLS_W + cx) * 9;
					if (s[3] < 1e-3f) continue;
					float apart = 0;
					for (int c = 0; c < 3; c++) {
						float alike = s[4 + c] / s[3] - m[4 + c];
						apart += alike * alike;
					}
					float ex = x - ((cx + 0.5f) * CELL - 0.5f), ey = y - ((cy + 0.5f) * CELL - 0.5f);
					float closeness = clampf(1.5f - sqrtf(ex * ex + ey * ey) / CELL, 0, 1);
					float weight = s[3] * closeness * expf(-apart / (0.04f * 0.04f));
					if (f) {
						float vx = s[7] / s[3] - mine[0], vy = s[8] / s[3] - mine[1];
						weight *= expf(-(vx * vx + vy * vy) / (reach * reach));
					}
					for (int c = 0; c < 3; c++) fill[c] += weight * s[c] / s[3];
					total += weight;
				}
			for (int c = 0; c < 3; c++) out[c] += (1 - m[3]) * fill[c] / (total > 8 ? total : 8);
		}
}

/* ---- the cases ---- */

/* The colour an execute handed XeSS, against its own colour plus `delta`. */
static int compare(const char *name, int kind, UINT texel, const uint8_t *mixed, int sx, int sy,
		   float strength, const float *delta, int exact_where_zero)
{
	int failures = 0, display = display_kind(kind);
	double worst = 0, added = 0;
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			float o[4], got[4] = { 0 }, white = display ? 1 : config.white, rgba[4];
			colour_at(kind, x, y, sx, sy, o);
			const uint8_t *texel_at = mixed + nr.footprint.Offset + (size_t)y * nr.footprint.Footprint.RowPitch
						  + (size_t)x * texel;
			load_texel(texel_at, kind, got);
			/* the game's alpha, as it was */
			uint8_t own[8];
			scene(x + BASE_X + sx, y + BASE_Y + sy, rgba);
			pack(kind, rgba, own);
			if (alpha_of(kind, texel_at) != alpha_of(kind, own) && failures++ < 3)
				printf("FAIL %s: (%d, %d) alpha is %d, not the colour's %d\n", name, x, y,
				       alpha_of(kind, texel_at), alpha_of(kind, own));
			/* a display picture has no knee: its change goes in as it is */
			float lit = (0.2126f * o[0] + 0.7152f * o[1] + 0.0722f * o[2]) / white;
			float gain = !display && lit > 0.75f ? lit / (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) : 1;
			for (int c = 0; c < 3; c++) {
				float d = delta[((size_t)y * IN_W + x) * 3 + c];
				float want = o[c] + white * strength * gain * d;
				if (want < 0) want = 0;
				if (want > 1 && (display || kind == KIND_R10G10B10A2)) want = 1;   /* the format's ceiling */
				/* A display picture is the answer's own bytes at strength 1 and the colour's at 0 (two
				 * bytes' light is 3e-4 apart at the least), and otherwise half a level of 8-bit sRGB at
				 * most, 0.0045 in linear light near white. */
				double tolerance = display ? (strength == 0 || strength == 1 ? 1e-5 : 6e-3)
						   : kind == KIND_RGBA16F ? 2e-3 * (1 + fabs(want)) : 4e-2 * (1 + fabs(want));
				double error = fabs(got[c] - want);
				if (exact_where_zero && (strength == 0 || d == 0) && got[c] != o[c]) error = 1e9;
				if (error > worst) worst = error;
				added += fabs(got[c] - o[c]);
				if (error > tolerance && failures++ < 3)
					printf("FAIL %s: (%d, %d) channel %d is %.5f, expected %.5f\n",
					       name, x, y, c, got[c], want);
			}
		}
	printf("%s %s: the colour moved by %.4f on average; worst error %.2g\n",
	       failures ? "FAIL" : "ok  ", name, added / (IN_W * IN_H * 3), worst);
	return failures;
}

static xess_d3d12_execute_params_t params_for(ID3D12Resource *tex, ID3D12Resource *motion,
					      const float *jitter)
{
	xess_d3d12_execute_params_t p = { .pColorTexture = tex, .pVelocityTexture = motion,
		.exposureScale = 1, .inputWidth = IN_W, .inputHeight = IN_H,
		.inputColorBase = { BASE_X, BASE_Y },
		.jitterOffsetX = jitter ? jitter[0] : 0, .jitterOffsetY = jitter ? jitter[1] : 0 };
	return p;
}

/* One case: execute on the first frame, wait for NR, execute on the second â€” the picture
 * moved by (sx, sy), with its own vectors (`how2`, as `motion2` was drawn) and jitter â€” and
 * compare what XeSS was handed with the CPU's apply pass. */
static int run(DXGI_FORMAT format, const char *name, float strength, int sx, int sy,
	       ID3D12Resource *motion1, ID3D12Resource *motion2, const float *how1, const float *how2,
	       const float *jitter1, const float *jitter2, place_fn place)
{
	UINT texel;
	int kind = kind_of(format, &texel), failures = 0;
	struct colour_how first = { kind, 0, 0 }, second = { kind, sx, sy };
	ID3D12Resource *tex1 = texture(format, W, H, texel, fill_colour, &first);
	ID3D12Resource *tex2 = sx || sy ? texture(format, W, H, texel, fill_colour, &second) : tex1;
	if (!tex1 || !tex2) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	nr.width = 0;                       /* start over: a rebuild, as at a resolution change */
	config.strength = strength;

	/* first execute: captured, and XeSS gets the game's own colour */
	xess_d3d12_execute_params_t params = params_for(tex1, motion1, jitter1);
	uint32_t before = nr.sequence;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit() || wait_change(before)) return 1;
	if (seen.pColorTexture != tex1 || seen.inputColorBase.x != BASE_X) {
		printf("FAIL %s: the first execute did not hand XeSS the game's colour\n", name);
		failures++;
	}
	uint8_t *raw;
	D3D12_RANGE all = { 0, (SIZE_T)nr.bytes }, none = { 0, 0 };
	ID3D12Resource_Map(nr.readback, 0, &all, (void **)&raw);
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			float c[4];
			uint8_t want[8];
			pattern(x + BASE_X, y + BASE_Y, c);
			pack(kind, c, want);
			if (memcmp(raw + nr.footprint.Offset + (size_t)y * nr.footprint.Footprint.RowPitch
				   + (size_t)x * texel, want, texel) && failures++ < 3)
				printf("FAIL %s: captured texel (%d, %d) differs\n", name, x, y);
		}
	ID3D12Resource_Unmap(nr.readback, 0, &none);
	static struct snapshot change;
	take(&change);

	/* second execute: XeSS gets the colour with the change added */
	params = params_for(tex2, motion2, jitter2);
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (seen.pColorTexture != nr.mixed || seen.inputColorBase.x || seen.inputColorBase.y) {
		printf("FAIL %s: the second execute did not hand XeSS the changed colour\n", name);
		return 1;
	}
	uint8_t *mixed = read_mixed();
	if (!mixed) return 1;
	static float delta[IN_W * IN_H * 3];
	struct field f = { how2, motion1 ? how1 : NULL, { jitter2 ? jitter2[0] : 0, jitter2 ? jitter2[1] : 0 },
			   { jitter1 ? jitter1[0] : 0, jitter1 ? jitter1[1] : 0 } };
	expected(&change, place, NULL, NULL, 1, kind, sx, sy, motion2 ? &f : NULL, delta);
	failures += compare(name, kind, texel, mixed, sx, sy, strength, delta, !place);
	free(mixed);
	if (tex2 != tex1) ID3D12Resource_Release(tex2);
	ID3D12Resource_Release(tex1);
	return failures != 0;
}

/* The surface at p was at p + (3, -2), and the picture moved so: its change is read there. */
static void moved_uniformly(int x, int y, float *gx, float *gy)
{
	*gx = x + 3.0f;
	*gy = y - 2.0f;
}

/* No motion, the first frame drawn half a pixel left of the second: its grid is read half a
 * pixel to the right. */
static void jittered(int x, int y, float *gx, float *gy)
{
	*gx = x + 0.5f;
	*gy = (float)y;
}

/* A block of texels whose vectors say it moved by 10 colour pixels, over a picture that did
 * not move: its pixels look where it says, see something else, and are filled from around. */
#define BLOCK_X0 50
#define BLOCK_Y0 30
#define BLOCK_X1 66     /* through the middle of the spot: half of it takes the change */
#define BLOCK_Y1 60
static void claimed(int x, int y, float *gx, float *gy)
{
	int tx = 2 * x + 1, ty = 2 * y + 1;           /* the texel nearest the pixel's centre */
	int inside = tx >= BLOCK_X0 && ty >= BLOCK_Y0 && tx < BLOCK_X1 && ty < BLOCK_Y1;
	*gx = x + (inside ? 10.0f : 0.0f);
	*gy = (float)y;
}

static void still(int x, int y, float *gx, float *gy)
{
	*gx = (float)x;
	*gy = (float)y;
}

/* Two answers that differ, and the third execute shows the first giving way to the second:
 * a third of the way, since a change came every execute or so. */
static int run_fade(ID3D12Resource *motion)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	nr.width = 0;
	config.strength = 1;
	static struct snapshot first, second;
	xess_d3d12_execute_params_t params = params_for(tex, motion, NULL);

	spot_level = 60;
	uint32_t before = nr.sequence;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit() || wait_change(before)) return 1;
	take(&first);

	spot_level = 20;
	before = nr.sequence;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit() || wait_change(before)) return 1;
	take(&second);

	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	float fade = (float)(nr.sequence - nr.fade_start + 1) / (nr.period > 1 ? nr.period : 1);
	if (nr.fading < 0 || fade >= 1) {
		printf("FAIL fade: the first change is not fading (fade %.2f)\n", fade);
		return 1;
	}
	uint8_t *mixed = read_mixed();
	if (!mixed) return 1;
	static float delta[IN_W * IN_H * 3];
	static const float none_drawn[6] = { 0 };
	struct field f = { none_drawn, none_drawn, { 0, 0 }, { 0, 0 } };
	expected(&second, still, &first, still, fade, kind, 0, 0, &f, delta);
	char name[80];
	snprintf(name, sizeof name, "one answer giving way to the next, %.0f%% of the way", 100 * fade);
	failures += compare(name, kind, texel, mixed, 0, 0, 1, delta, 0);
	free(mixed);
	ID3D12Resource_Release(tex);
	spot_level = 60;
	return failures != 0;
}

/* Where the second frame of `run_uncovered` sends its pixels: the moved block's by the
 * texel nearest each pixel's centre, as `claimed`. */
static void uncovered_place(int x, int y, float *gx, float *gy)
{
	int tx = 2 * x + 1, ty = 2 * y + 1;
	int inside = tx >= 2 * moved.x0 && ty >= 2 * moved.y0 && tx < 2 * moved.x1 && ty < 2 * moved.y1;
	*gx = x - (inside ? (float)moved.dx : 0.0f);
	*gy = (float)y;
}

/* A block of the picture moves on and uncovers background that looks just as the block did
 * there â€” as hair can look like dark wood. The vectors trace the uncovered background back
 * to the block, whose change the tracker used to carry onto it: the trail behind a moving
 * character. Now the background's pixels and the block's that came from the same place are
 * contested and filled, each from the surfaces round it that move as it does, and the strip
 * the block left takes nothing of the block's spot. */
static int run_uncovered(void)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *first = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	moved.x0 = 32;          /* from 26-41 to 32-47, the spot's 30-35 on it */
	moved.y0 = 14;
	moved.x1 = 48;
	moved.y1 = 28;
	moved.dx = 6;
	moved.dy = 0;
	ID3D12Resource *second = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	/* In texels: the block's pixels were 6 pixels to their left, on both frames â€” it was
	 * moving already, as a character walking on is. */
	float drawn1[6] = { -12, 0, (float)(2 * (moved.x0 - moved.dx)), (float)(2 * moved.y0),
			    (float)(2 * (moved.x1 - moved.dx)), (float)(2 * moved.y1) };
	float drawn[6] = { -12, 0, (float)(2 * moved.x0), (float)(2 * moved.y0), (float)(2 * moved.x1),
			   (float)(2 * moved.y1) };
	ID3D12Resource *motion1 = texture(DXGI_FORMAT_R16G16_FLOAT, MOTION_W, MOTION_H, 4, fill_motion, drawn1);
	ID3D12Resource *motion = texture(DXGI_FORMAT_R16G16_FLOAT, MOTION_W, MOTION_H, 4, fill_motion, drawn);
	if (!first || !second || !motion1 || !motion) {
		printf("FAIL uncovered: no texture\n");
		memset(&moved, 0, sizeof moved);
		return 1;
	}
	nr.width = 0;
	config.strength = 1;
	spot_level = 60;
	xess_d3d12_execute_params_t params = params_for(first, motion1, NULL);
	uint32_t before = nr.sequence;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	uint8_t *mixed = NULL;
	static struct snapshot change;
	if (!submit() && !wait_change(before)) {
		take(&change);
		params = params_for(second, motion, NULL);
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		mixed = read_mixed();
	}
	if (!mixed) {
		memset(&moved, 0, sizeof moved);
		return 1;
	}
	static float delta[IN_W * IN_H * 3];
	struct field f = { drawn, drawn1, { 0, 0 }, { 0, 0 } };
	expected(&change, uncovered_place, NULL, NULL, 1, kind, 0, 0, &f, delta);
	failures += compare("a block moving on over background that looks as it did", kind, texel, mixed,
			    0, 0, 1, delta, 0);
	double leaked = 0;
	for (int y = SPOT_Y; y < SPOT_Y + 6; y++)
		for (int x = moved.x0 - moved.dx; x < moved.x0; x++) {
			float o[4], got[4];
			colour_at(kind, x, y, 0, 0, o);
			load_texel(mixed + nr.footprint.Offset + (size_t)y * nr.footprint.Footprint.RowPitch
				   + (size_t)x * texel, kind, got);
			for (int c = 0; c < 3; c++) leaked = fmax(leaked, fabs(got[c] - o[c]));
		}
	printf("%s the strip it uncovered takes %.4f of its spot\n", leaked < 0.01 ? "ok  " : "FAIL", leaked);
	failures += leaked >= 0.01;
	free(mixed);
	memset(&moved, 0, sizeof moved);
	ID3D12Resource_Release(motion);
	ID3D12Resource_Release(motion1);
	ID3D12Resource_Release(second);
	ID3D12Resource_Release(first);
	return failures != 0;
}

/* A cut, and the first change after it comes in over the period a change takes to come
 * rather than all at once. */
static int run_rise(ID3D12Resource *still_motion)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel);
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	if (!tex) {
		printf("FAIL rise: no texture\n");
		return 1;
	}
	nr.width = 0;
	config.strength = 1;
	spot_level = 60;
	xess_d3d12_execute_params_t params = params_for(tex, still_motion, NULL);
	params.resetHistory = 1;
	uint32_t before = nr.sequence;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit() || wait_change(before)) return 1;
	static struct snapshot change;
	take(&change);
	params.resetHistory = 0;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	float rise = (float)(nr.sequence - nr.rise_start + 1) / (nr.period > 1 ? nr.period : 1);
	if (!(rise < 1)) {
		printf("FAIL rise: the first change after a cut came in whole (%.2f)\n", rise);
		return 1;
	}
	uint8_t *mixed = read_mixed();
	if (!mixed) return 1;
	static float delta[IN_W * IN_H * 3];
	static const float none_drawn[6] = { 0 };
	struct field f = { none_drawn, none_drawn, { 0, 0 }, { 0, 0 } };
	expected(&change, still, NULL, NULL, 1, kind, 0, 0, &f, delta);
	char name[80];
	snprintf(name, sizeof name, "after a cut, the first change %.0f%% of the way in", 100 * rise);
	int failures = compare(name, kind, texel, mixed, 0, 0, rise, delta, 0);
	free(mixed);
	ID3D12Resource_Release(tex);
	return failures != 0;
}

/* `record=2`: two frames on disk as the game handed them, the colour's rows and then the
 * vectors' rows, packed tight. In R11G11B10, whose rows a copy pads: the game's format, and
 * the one whose colour went missing from the first recording out of Hogwarts. Vectors handed
 * in R16G16B16A16_FLOAT are written as R16G16_FLOAT, their first two channels. */
static int run_record(ID3D12Resource *motion, const char *vectors_format)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R11G11B10_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R11G11B10_FLOAT, W, H, texel, fill_colour, &how);
	if (!tex) {
		printf("FAIL recording: no texture\n");
		return 1;
	}
	nr.width = 0;
	snprintf(config.record_dir, sizeof config.record_dir, "test_nr_xess_recording");
	InterlockedExchange(&record_asked, 2);
	xess_d3d12_execute_params_t params = params_for(tex, motion, NULL);
	for (int i = 0; i < 2; i++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
	}
	/* every slot: a second recording in the same run goes on from the slots the first used */
	for (ULONGLONG until = GetTickCount64() + 10000; GetTickCount64() < until; Sleep(5)) {
		int busy = rec.left != 0;
		for (int s = 0; s < RECORD_SLOTS; s++) busy |= rec.slot[s].full != 0;
		if (!busy) break;
	}

	size_t colour_bytes = (size_t)IN_W * IN_H * texel, motion_bytes = (size_t)MOTION_W * MOTION_H * 4;
	uint8_t *data = malloc(colour_bytes + motion_bytes + 1);
	uint16_t vector[2] = { to_half(6), to_half(-4) };
	wchar_t path[MAX_PATH + 32];
	for (int frame = 0; frame < 2; frame++) {
		_snwprintf(path, MAX_PATH + 32, L"%ls\\%04d.bin", rec.dir, frame);
		FILE *file = _wfopen(path, L"rb");
		size_t got = file ? fread(data, 1, colour_bytes + motion_bytes + 1, file) : 0;
		if (file) fclose(file);
		if (got != colour_bytes + motion_bytes) {
			printf("FAIL recording: frame %d holds %zu bytes, not %zu\n", frame, got,
			       colour_bytes + motion_bytes);
			failures++;
			continue;
		}
		for (int y = 0; y < IN_H; y++)
			for (int x = 0; x < IN_W; x++) {
				float c[4];
				uint8_t want[8];
				pattern(x + BASE_X, y + BASE_Y, c);
				pack(kind, c, want);
				if (memcmp(data + ((size_t)y * IN_W + x) * texel, want, texel) && failures++ < 3)
					printf("FAIL recording: frame %d's texel (%d, %d) differs\n", frame, x, y);
			}
		for (size_t i = 0; i < (size_t)MOTION_W * MOTION_H; i++)
			if (memcmp(data + colour_bytes + i * 4, vector, 4) && failures++ < 3)
				printf("FAIL recording: frame %d's vector %zu differs\n", frame, i);
	}
	free(data);
	char line[160] = "";
	_snwprintf(path, MAX_PATH + 32, L"%ls\\meta.txt", rec.dir);
	FILE *meta = _wfopen(path, L"r");
	if (meta) {
		if (!fgets(line, sizeof line, meta)) line[0] = '\0';
		fclose(meta);
	}
	char want[64];
	snprintf(want, sizeof want, "colour %d %d %d %u\n", IN_W, IN_H, (int)DXGI_FORMAT_R11G11B10_FLOAT, texel);
	if (strcmp(line, want) && failures++ < 3) printf("FAIL recording: meta.txt begins \"%s\"\n", line);

	const wchar_t *names[] = { L"0000.bin", L"0001.bin", L"frames.txt", L"meta.txt" };
	for (int i = 0; i < 4; i++) {
		_snwprintf(path, MAX_PATH + 32, L"%ls\\%ls", rec.dir, names[i]);
		DeleteFileW(path);
	}
	RemoveDirectoryW(rec.dir);
	RemoveDirectoryW(L"test_nr_xess_recording");
	config.record_dir[0] = '\0';
	ID3D12Resource_Release(tex);
	printf("%s recording: two frames of %dx%d R11G11B10 colour and %dx%d %s vectors, as handed\n",
	       failures ? "FAIL" : "ok  ", IN_W, IN_H, MOTION_W, MOTION_H, vectors_format);
	return failures != 0;
}

/* ---- mode=cut ---- */

/* The cut on its own: what the list had bound before it holds after it, and the work handed to
 * the queue between the halves runs after the first and before the second. */
struct between {
	ID3D12GraphicsCommandList *list;
	int ran, discarded;
};

/* mode=carry and a display picture, 8 bits a channel: its passes work in scene light, so XeSS is
 * handed the game's colour as it is, nothing is set up, and the proxy goes on. */
static int run_carry_display(void)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R8G8B8A8_UNORM, &texel);
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, texel, fill_colour, &how);
	if (!tex) {
		printf("FAIL mode=carry, R8G8B8A8_UNORM: no texture\n");
		return 1;
	}
	DXGI_FORMAT before = nr.format;
	xess_d3d12_execute_params_t params = params_for(tex, NULL, NULL);
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	int failed = submit() != 0 || seen.pColorTexture != tex || nr.broken || nr.format != before;
	printf("%s mode=carry, R8G8B8A8_UNORM: XeSS handed the game's colour as it is\n", failed ? "FAIL" : "ok  ");
	ID3D12Resource_Release(tex);
	return failed;
}

static void between_run(void *user, ID3D12CommandQueue *queue)
{
	struct between *b = user;
	ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&b->list);
	b->ran++;
}

static void between_discard(void *user)
{
	((struct between *)user)->discarded++;
}

static ID3D12Resource *word_buffer(D3D12_HEAP_TYPE heap, uint32_t value)
{
	ID3D12Resource *buffer = make_buffer(heap, 256, D3D12_RESOURCE_FLAG_NONE,
					     heap == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ
					     : D3D12_RESOURCE_STATE_COPY_DEST);
	uint32_t *mapped;
	if (buffer && heap == D3D12_HEAP_TYPE_UPLOAD && SUCCEEDED(ID3D12Resource_Map(buffer, 0, NULL, (void **)&mapped))) {
		*mapped = value;
		ID3D12Resource_Unmap(buffer, 0, NULL);
	}
	return buffer;
}

static int run_split(void)
{
	char why[160];
	/* The first call hooks the classes; the list's state is followed from its next Reset. */
	nr_split_prepare(gpu.list, why, sizeof why);
	if (submit()) return 1;
	if (!nr_split_prepare(gpu.list, why, sizeof why)) {
		printf("FAIL cut: the list cannot be cut: %s\n", why);
		return 1;
	}
	/* What ENCODE reads: an 8x8 RGBA16F picture below the knee, and where it writes. */
	enum { SIDE = 8 };
	ID3D12Resource *picture = make_buffer(D3D12_HEAP_TYPE_UPLOAD, SIDE * SIDE * 8, D3D12_RESOURCE_FLAG_NONE,
					      D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12Resource *out = make_buffer(D3D12_HEAP_TYPE_DEFAULT, SIDE * SIDE * 4,
					  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	ID3D12Resource *marker = make_buffer(D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_NONE,
					     D3D12_RESOURCE_STATE_COMMON);
	ID3D12Resource *one = word_buffer(D3D12_HEAP_TYPE_UPLOAD, 1), *two = word_buffer(D3D12_HEAP_TYPE_UPLOAD, 2);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, SIDE * SIDE * 4 + 256,
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	if (!picture || !out || !marker || !one || !two || !readback) {
		printf("FAIL cut: no buffers\n");
		return 1;
	}
	uint16_t *texels;
	ID3D12Resource_Map(picture, 0, NULL, (void **)&texels);
	for (int i = 0; i < SIDE * SIDE; i++) {
		float c[4] = { (i % SIDE) / 16.0f, (i / SIDE) / 16.0f, 0.25f, 1 };
		for (int k = 0; k < 4; k++) texels[4 * i + k] = to_half(c[k]);
	}
	ID3D12Resource_Unmap(picture, 0, NULL);
	struct between b = { .ran = 0 };
	ID3D12CommandAllocator *allocator;
	ID3D12Device_CreateCommandAllocator(gpu.device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
					    (void **)&allocator);
	ID3D12Device_CreateCommandList(gpu.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
				       &IID_ID3D12GraphicsCommandList, (void **)&b.list);
	ID3D12GraphicsCommandList_CopyBufferRegion(b.list, marker, 0, two, 0, 4);
	ID3D12GraphicsCommandList_Close(b.list);

	/* Bound before the cut, used after it with nothing bound again. */
	struct cut_constants k = { .width = SIDE, .height = SIDE, .pitch = SIDE * 8, .kind = KIND_RGBA16F, .white = 1 };
	ID3D12GraphicsCommandList_SetComputeRootSignature(gpu.list, nr.signature);
	ID3D12GraphicsCommandList_SetPipelineState(gpu.list, nr.encode_pipeline);
	ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(gpu.list, 0, sizeof k / 4, &k, 0);
	/* nr_xess.hlsl's root signature: the constants, t0-t6, u0-u1 */
	ID3D12Resource *reads[7] = { picture, nr.srgb_table, picture, picture, picture, picture, picture };
	for (UINT i = 0; i < 7; i++)
		ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(gpu.list, 1 + i,
			ID3D12Resource_GetGPUVirtualAddress(reads[i]));
	for (UINT i = 0; i < 2; i++)
		ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(gpu.list, 8 + i,
			ID3D12Resource_GetGPUVirtualAddress(out));
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, marker, 0, one, 0, 4);
	nr_split_snapshot *state = nr_split_snapshot_take(gpu.list);
	if (!state || !nr_split_cut(gpu.list, between_run, between_discard, &b, state, why, sizeof why)) {
		printf("FAIL cut: %s\n", state ? why : "no snapshot");
		return 1;
	}
	nr_split_snapshot_free(state);
	D3D12_RESOURCE_BARRIER barrier = transition(out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &barrier);
	ID3D12GraphicsCommandList_Dispatch(gpu.list, 1, 1, 1);
	barrier = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &barrier);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, 0, out, 0, SIDE * SIDE * 4);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, SIDE * SIDE * 4, marker, 0, 4);
	if (submit()) return 1;

	int failures = 0;
	uint8_t *got;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&got);
	uint32_t mark;
	memcpy(&mark, got + SIDE * SIDE * 4, 4);
	if (mark != 2 || b.ran != 1 || b.discarded) {
		printf("FAIL cut: the work between the halves %s (marker %u, ran %d, discarded %d)\n",
		       mark == 1 ? "ran before the first half" : "did not run between them", mark, b.ran, b.discarded);
		failures++;
	}
	for (int i = 0; i < SIDE * SIDE; i++) {
		float rgb[3] = { half_value[to_half((i % SIDE) / 16.0f)], half_value[to_half((i / SIDE) / 16.0f)],
				 half_value[to_half(0.25f)] };
		uint8_t want[4];
		encode_proxy(rgb, 1, want);
		if (memcmp(got + 4 * i, want, 4) && failures++ < 3)
			printf("FAIL cut: after it, pixel %d is %02x%02x%02x, not %02x%02x%02x: the list's state was "
			       "not carried over\n", i, got[4 * i], got[4 * i + 1], got[4 * i + 2], want[0], want[1], want[2]);
	}
	ID3D12Resource_Unmap(readback, 0, NULL);
	printf("%s cut: the state bound before it holds after it, and the work between the halves runs "
	       "between them\n", failures ? "FAIL" : "ok  ");
	ID3D12GraphicsCommandList_Release(b.list);
	ID3D12CommandAllocator_Release(allocator);
	ID3D12Resource *made[] = { picture, out, marker, one, two, readback };
	for (int i = 0; i < 6; i++) ID3D12Resource_Release(made[i]);
	return failures != 0;
}

static void nothing_between(void *user, ID3D12CommandQueue *queue)
{
	(void)queue;
	++*(int *)user;
}

/* An upscaler binds a descriptor heap of its own, and after it a game may bind its heap again and
 * nothing else, its tables taken to be where it set them, as drivers leave them. A list cut after the
 * upscaler has to keep them too: left out, the game drew with no tables, black here and a crash in
 * Shadow of the Tomb Raider (#66). The same dispatch three times: its table set last; set before
 * another heap was bound for a while; and that again with the list cut under the other heap. */
static int run_split_heaps(void)
{
	enum { SIDE = 16, BYTES = SIDE * SIDE * 4, SLOTS = 8, SLOT = 5 };
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), ran = 0;
	struct colour_how how = { kind, 0, 0 };
	if (!texture_pipelines()) {
		printf("skip cut under another heap: no typed UAV loads here\n");
		return 0;
	}
	ID3D12Resource *tex = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12Resource *out = make_buffer(D3D12_HEAP_TYPE_DEFAULT, BYTES, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					  D3D12_RESOURCE_STATE_COMMON);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, 3 * BYTES, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_COPY_DEST);
	/* the game's heap and the upscaler's; every slot but the game's view is a view of nothing */
	ID3D12DescriptorHeap *heap[2] = { NULL, NULL };
	D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, .NumDescriptors = SLOTS,
		.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
	UINT step = ID3D12Device_GetDescriptorHandleIncrementSize(gpu.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav = { .Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
		.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D };
	for (int h = 0; h < 2; h++) {
		if (FAILED(ID3D12Device_CreateDescriptorHeap(gpu.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap[h]))) break;
		for (UINT i = 0; i < SLOTS; i++) {
			D3D12_CPU_DESCRIPTOR_HANDLE at;
			ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap[h], &at);
			at.ptr += (SIZE_T)i * step;
			ID3D12Device_CreateUnorderedAccessView(gpu.device, h == 0 && i == SLOT ? tex : NULL, NULL, &uav, at);
		}
	}
	if (!tex || !out || !readback || !heap[1]) {
		printf("FAIL cut under another heap: no texture, buffers or heaps\n");
		return 1;
	}
	D3D12_GPU_DESCRIPTOR_HANDLE table;
	ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap[0], &table);
	table.ptr += (UINT64)SLOT * step;
	struct cut_constants k = { .width = SIDE, .height = SIDE, .kind = KIND_RGBA16F, .white = 1,
		.other_size = { IN_W, IN_H }, .other_scale = { (float)IN_W / SIDE, (float)IN_H / SIDE },
		.output_base = { BASE_X, BASE_Y } };
	for (int way = 0; way < 3; way++) {
		ID3D12GraphicsCommandList *l = gpu.list;
		ID3D12GraphicsCommandList_SetDescriptorHeaps(l, 1, &heap[0]);
		ID3D12GraphicsCommandList_SetComputeRootSignature(l, texture_pair.root[0]);
		ID3D12GraphicsCommandList_SetPipelineState(l, texture_pair.pipeline[0]);
		ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 0, sizeof k / 4, &k, 0);
		ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(l, 1, table);
		ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(l, 2, ID3D12Resource_GetGPUVirtualAddress(out));
		if (way) ID3D12GraphicsCommandList_SetDescriptorHeaps(l, 1, &heap[1]);
		if (way == 2) {
			char why[160] = "no snapshot";
			nr_split_snapshot *state = nr_split_prepare(l, why, sizeof why) ? nr_split_snapshot_take(l) : NULL;
			if (!state || !nr_split_cut(l, nothing_between, NULL, &ran, state, why, sizeof why)) {
				printf("FAIL cut under another heap: %s\n", why);
				return 1;
			}
			nr_split_snapshot_free(state);
		}
		if (way) ID3D12GraphicsCommandList_SetDescriptorHeaps(l, 1, &heap[0]);
		D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &b);
		ID3D12GraphicsCommandList_Dispatch(l, SIDE / 8, SIDE / 8, 1);
		b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &b);
		ID3D12GraphicsCommandList_CopyBufferRegion(l, readback, (UINT64)way * BYTES, out, 0, BYTES);
		b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
		ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &b);
		if (submit()) return 1;
	}
	const uint8_t *got;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&got);
	int lit = 0, kept = memcmp(got, got + BYTES, BYTES) == 0, carried = memcmp(got, got + 2 * BYTES, BYTES) == 0;
	for (int i = 0; i < BYTES; i++) lit += i % 4 != 3 && got[i] != 0;
	ID3D12Resource_Unmap(readback, 0, NULL);
	int failed = lit < BYTES / 2 || ran != 1 || (kept && !carried);
	if (!failed && !kept)
		printf("skip cut under another heap: this driver drops the tables of a heap no longer bound\n");
	else
		printf("%s cut under another heap: a table set before it is there when the game's heap is back%s\n",
		       failed ? "FAIL" : "ok  ", ran != 1 ? " (the list was not cut)" : lit < BYTES / 2 ? " (no picture)"
		       : !carried ? " (it is not)" : "");
	ID3D12DescriptorHeap_Release(heap[0]);
	ID3D12DescriptorHeap_Release(heap[1]);
	ID3D12Resource_Release(readback);
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	return failed;
}

/* A stand-in for the daemon's protocol 3, on its own queue: it waits there for a frame's V,
 * puts `answer` and the stamp naming V into the shared output â€” nothing when declining â€” and
 * signals V + 1. A frame of a session it has not taken fails, as the daemon's does, with the
 * fence left where it is; `down` answers nothing, as no daemon at all; `dies` ends it with the
 * next frame, unanswered and the fence at UINT64_MAX, as a daemon's process ending left it
 * with Intel's driver. */
static struct {
	ID3D12CommandQueue *queue;
	ID3D12CommandAllocator *allocator;
	ID3D12GraphicsCommandList *list;
	ID3D12Resource *upload;
	/* the answer, at the colour's extent, or at `shrink`'s frame (run_shrink's, up to 192x128) */
	uint8_t answer[192 * 128 * 4];
	uint32_t shrunk_bytes;            /* a frame of the test's own size, which a HELLO may name too */
	uint32_t bytes;                   /* the session's frame */
	int decline, down, dies, frames, hellos;
	int delay_ms;                     /* how long the stand-in takes over a frame */
	int reset;                        /* the last FRAME's reset (nr_gpu_wire.h) */
	uint64_t input_alloc, previous;   /* the HELLO's input, the last FRAME's motion */
	uint64_t session, released;       /* the session taken, the last one released */
} stand;

static int stand_in_gpu(const struct nr_gpu_packet *p, struct nr_gpu_reply *reply)
{
	memset(reply, 0, sizeof *reply);
	reply->session_low = (uint32_t)p->session;
	reply->session_high = (uint32_t)(p->session >> 32);
	if (p->action == NR_GPU_RELEASE) stand.released = p->session;
	if (stand.down) return 0;
	if (p->action == NR_GPU_HELLO) {
		stand.hellos++;
		stand.input_alloc = p->input_alloc;
		reply->detail = GetCurrentProcessId();
		int taken = (p->bytes == IN_W * IN_H * 4 || (stand.shrunk_bytes && p->bytes == stand.shrunk_bytes))
			    && p->version == NR_GPU_D3D12_VERSION;
		if (taken) {
			stand.session = p->session;
			stand.bytes = (uint32_t)p->bytes;
		}
		return taken;
	}
	if (p->action != NR_GPU_FRAME) {
		if (p->session == stand.session) stand.session = 0;
		return 1;
	}
	if (stand.dies) {
		stand.dies = 0;
		stand.session = 0;
		HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
		ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, p->done_sem, event);
		WaitForSingleObject(event, 10000);
		CloseHandle(event);
		ID3D12Fence_Signal(cut.gpu.fence, UINT64_MAX);
		return 0;
	}
	if (p->session != stand.session) {
		reply->status = NR_GPU_FAILURE;
		return 1;
	}
	uint64_t value = p->done_sem;
	memcpy(&stand.previous, p->driver_uuid, sizeof stand.previous);
	stand.reset = p->driver_uuid[8];
	ID3D12CommandAllocator_Reset(stand.allocator);
	ID3D12GraphicsCommandList_Reset(stand.list, stand.allocator, NULL);
	if (!stand.decline) {
		uint8_t *mapped;
		ID3D12Resource_Map(stand.upload, 0, NULL, (void **)&mapped);
		memcpy(mapped, stand.answer, stand.bytes);
		struct nr_gpu_stamp stamp = { NR_GPU_STAMP_MAGIC, (uint32_t)value, (uint32_t)(value >> 32), 0 };
		memcpy(mapped + stand.bytes, &stamp, sizeof stamp);
		ID3D12Resource_Unmap(stand.upload, 0, NULL);
		ID3D12GraphicsCommandList_CopyBufferRegion(stand.list, cut.gpu.output, 0, stand.upload, 0,
							   stand.bytes + sizeof stamp);
	}
	ID3D12GraphicsCommandList_Close(stand.list);
	if (stand.delay_ms) Sleep(stand.delay_ms);
	ID3D12CommandQueue_Wait(stand.queue, cut.gpu.fence, value);
	ID3D12CommandQueue_ExecuteCommandLists(stand.queue, 1, (ID3D12CommandList **)&stand.list);
	ID3D12CommandQueue_Signal(stand.queue, cut.gpu.fence, value + 1);
	HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
	ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, value + 1, event);
	int done = WaitForSingleObject(event, 10000) == WAIT_OBJECT_0;
	CloseHandle(event);
	stand.frames++;
	reply->status = stand.decline ? NR_GPU_UNSUPPORTED : NR_GPU_SUCCESS;
	return done;
}

/* An execute in mode=cut with the stand-in: the frame NR is given as the CPU encodes it, the
 * stamp naming the frame's V, and the colour XeSS is handed against the colour plus NR's change
 * to this very frame â€” or the colour unchanged, declined or at strength 0. */
static int run_cut(DXGI_FORMAT format, const char *name, float strength, int decline)
{
	UINT texel;
	int kind = kind_of(format, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(format, W, H, texel, fill_colour, &how);
	if (!tex) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	nr.width = 0;                       /* start over: a new session, as at a resolution change */
	config.strength = strength;
	stand.decline = decline;
	static uint8_t given[IN_W * IN_H * 4];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++)
			given_at(kind, x, y, given + ((size_t)y * IN_W + x) * 4);
	brighten(given, NULL, stand.answer, IN_W, IN_H);
	xess_d3d12_execute_params_t params = params_for(tex, NULL, NULL);
	/* The first execute of a colour closes the last session, opens one and goes to XeSS whole. */
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		return 1;
	}
	int before = stand.frames;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	uint64_t value = cut.last;
	if (seen.pColorTexture != nr.mixed || seen.inputColorBase.x || seen.inputColorBase.y) {
		printf("FAIL %s: XeSS was not handed the composed colour (%s)\n", name, cut.said);
		return 1;
	}
	/* Read back, in the continuation: the colour XeSS got, and the two shared buffers. */
	UINT64 shared = (UINT64)IN_W * IN_H * 4;
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes + 2 * shared + 16,
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_BARRIER b = transition(nr.mixed, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
					      D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = nr.mixed, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
	b = transition(nr.mixed, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes, cut.gpu.input, 0, shared);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes + shared, cut.gpu.output, 0, shared + 16);
	if (submit()) return 1;
	if (stand.frames != before + 1) {
		printf("FAIL %s: the stand-in was handed %d frames, not one\n", name, stand.frames - before);
		failures++;
	}
	uint8_t *raw;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&raw);
	const uint8_t *gpu_given = raw + nr.bytes, *answer = raw + nr.bytes + shared;
	/* The GPU's exp is not the CPU's to the last bit: a level apart now and then, no more. */
	int off = 0;
	for (size_t i = 0; i < shared; i++) {
		if (i % 4 == 3) continue;
		int d = abs((int)gpu_given[i] - (int)given[i]);
		off += d != 0;
		if (d > (display_kind(kind) ? 0 : 1) && failures++ < 3)   /* a display picture's bytes, exactly */
			printf("FAIL %s: the GPU encoded byte %zu as %u, the CPU as %u\n", name, i, gpu_given[i], given[i]);
	}
	struct nr_gpu_stamp stamp;
	memcpy(&stamp, answer + shared, sizeof stamp);
	if (nr_gpu_d3d12_answered(&stamp, value) == decline) {
		printf("FAIL %s: the stamp %s frame %llu\n", name, decline ? "names the declined" : "does not name",
		       (unsigned long long)value);
		failures++;
	}
	static float delta[IN_W * IN_H * 3];
	for (int i = 0; i < IN_W * IN_H; i++)
		for (int c = 0; c < 3; c++)
			delta[3 * i + c] = decline ? 0 : linear8[answer[4 * i + c]] - linear8[gpu_given[4 * i + c]];
	uint8_t *mixed = malloc((size_t)nr.bytes);
	memcpy(mixed, raw, (size_t)nr.bytes);
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	if (off) printf("     %s: %d of %zu channels the GPU encoded a level away from the CPU\n", name, off, shared / 4 * 3);
	failures += compare(name, kind, texel, mixed, 0, 0, strength, delta, 1);
	free(mixed);
	ID3D12Resource_Release(tex);
	return failures != 0;
}

/* mode=cut's motion: of two executes in a row, the second hands the daemon, after the frame,
 * each pixel's offset to where its surface was on the first â€” the game's vector, (3, -2)
 * pixels here, and the two frames' jitter â€” NaN where that was off screen, and names the first
 * frame in its FRAME. The first names none. */
static int run_cut_motion(ID3D12Resource *motion, const char *name)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	if (!tex) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	nr.width = 0;
	config.strength = 1;
	stand.decline = 0;
	float first[2] = { 0.25f, -0.25f }, second[2] = { -0.25f, 0.5f };
	xess_d3d12_execute_params_t params = params_for(tex, motion, first);
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		return 1;
	}
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	uint64_t earlier = cut.last, named_first = stand.previous;
	params = params_for(tex, motion, second);
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	UINT64 bytes = NR_GPU_MOTION_BYTES(IN_W, IN_H);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, 0, cut.gpu.input, cut.gpu.motion, bytes);
	if (submit()) return 1;
	if (stand.input_alloc != (UINT64)IN_W * IN_H * 4 + bytes) {
		printf("FAIL %s: the session's input is %llu bytes, with no room for the offsets\n", name,
		       (unsigned long long)stand.input_alloc);
		failures++;
	}
	if (named_first != 0 || !earlier || stand.previous != earlier) {
		printf("FAIL %s: the frames named %llu and %llu, not 0 and %llu\n", name,
		       (unsigned long long)named_first, (unsigned long long)stand.previous,
		       (unsigned long long)earlier);
		failures++;
	}
	float *offsets;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&offsets);
	float dx = 3 + first[0] - second[0], dy = -2 + first[1] - second[1];
	int wrong = 0, known = 0;
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			const float *o = offsets + 2 * ((size_t)y * IN_W + x);
			int off = x + dx < -0.5f || y + dy < -0.5f || x + dx > IN_W - 0.5f || y + dy > IN_H - 0.5f;
			int right = off ? isnan(o[0]) && isnan(o[1]) : o[0] == dx && o[1] == dy;
			known += !off;
			if (!right && wrong++ < 3)
				printf("FAIL %s: pixel (%d, %d) has (%g, %g)\n", name, x, y, o[0], o[1]);
		}
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	failures += wrong != 0;
	/* The game's own word on its resets, in every frame (2), and that its history starts over (3)
	 * on that frame alone, which then names no motion to follow (nr_gpu_wire.h). */
	int said_before = stand.reset;
	params.resetHistory = 1;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	int said = stand.reset;
	uint64_t named_at_reset = stand.previous;
	params.resetHistory = 0;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	if (said_before != 2 || said != 3 || named_at_reset != 0 || stand.reset != 2) {
		printf("FAIL %s: the resets said %d, %d, %d over three frames (2, 3, 2), and the reset "
		       "frame named %llu\n", name, said_before, said, stand.reset, (unsigned long long)named_at_reset);
		failures++;
	}
	ID3D12Resource_Release(tex);
	printf("%s %s: (%.2f, %.2f) to the frame before over %d pixels, the rest off screen; "
	       "the game's reset said on its frame alone\n", failures ? "FAIL" : "ok  ", name, dx, dy, known);
	return failures != 0;
}

/* The GPU's address space left so that the next buffer of `own` bytes, a whole number of 64 KiB
 * pages, goes to `*at` with `*behind` right after its last page: a buffer that took just that much
 * is let go. Intel's driver takes twice a buffer's pages (32.0.101.9261), so half the size is
 * tried first. 0 where the driver leaves no such place. */
static ID3D12Resource *tight_filler[96];
static int tight_fillers;

static int tight_place(UINT64 own, UINT64 *at, ID3D12Resource **behind)
{
	enum { FILLERS = 96 };
	ID3D12Resource *filler[FILLERS], *hole = NULL;
	int count = 0;
	*behind = NULL;
	for (UINT64 size = own / 2; size <= own && !*behind; size += own / 2)
		for (int i = 0; i < FILLERS / 4 && !*behind && count + 2 <= FILLERS; i++) {
			hole = make_buffer(D3D12_HEAP_TYPE_DEFAULT, size - BUFFER_TAIL, D3D12_RESOURCE_FLAG_NONE,
					   D3D12_RESOURCE_STATE_COMMON);
			ID3D12Resource *next = make_buffer(D3D12_HEAP_TYPE_DEFAULT, 1u << 22, D3D12_RESOURCE_FLAG_NONE,
							   D3D12_RESOURCE_STATE_COMMON);
			if (!hole || !next) break;
			*at = ID3D12Resource_GetGPUVirtualAddress(hole);
			if (ID3D12Resource_GetGPUVirtualAddress(next) == *at + own) {
				*behind = next;
				break;
			}
			filler[count++] = hole;
			filler[count++] = next;
		}
	if (*behind) ID3D12Resource_Release(hole);
	/* the fillers hold every hole before this one, so they stay until the buffer is made: the caller's
	 * next make_buffer takes the lowest that fits */
	for (int i = 0; i < count; i++) tight_filler[tight_fillers++] = filler[i];
	return *behind != NULL;
}

/* MOTION with nothing mapped behind the game's vectors. The pass has two sources for the offsets,
 * the vectors and the edit cache's tracker, eight bytes a pixel of the frame. It read both and took
 * one, which ran past the vectors' copy; a root descriptor does not bound a read, and one where
 * nothing is mapped resets the GPU (Dead or Alive 6 Last Round, 2026-12-22). In most runs something
 * is mapped there, so the copy goes where nothing is. */
static int run_cut_motion_edge(void)
{
	const char *name = "cut, motion with nothing mapped behind the vectors";
	enum { EDGE_W = 192, EDGE_H = 128 };
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	const float vector[6] = { 3, -2 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, EDGE_W, EDGE_H, texel, fill_colour, &how);
	ID3D12Resource *motion = texture(DXGI_FORMAT_R16G16_FLOAT, EDGE_W, EDGE_H, 4, fill_motion, vector);
	if (!tex || !motion) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	xess_d3d12_init_params_t init = { .outputResolution = { 2 * EDGE_W, 2 * EDGE_H } };   /* vectors at the colour's extent */
	xessD3D12Init((xess_context_handle_t)1, &init);
	const float velocity[2] = { xess.velocity[0], xess.velocity[1] };
	xess.velocity[0] = xess.velocity[1] = 1;
	nr.width = 0;
	config.strength = 1;
	stand.decline = 0;
	stand.shrunk_bytes = EDGE_W * EDGE_H * 4;
	float first[2] = { 0.25f, -0.25f }, second[2] = { -0.25f, 0.5f };
	xess_d3d12_execute_params_t params = params_for(tex, NULL, first);
	params.inputColorBase.x = params.inputColorBase.y = 0;
	params.inputWidth = EDGE_W;
	params.inputHeight = EDGE_H;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		return 1;
	}
	params.pVelocityTexture = motion;
	const UINT64 copy = (UINT64)EDGE_W * 4 * EDGE_H + BUFFER_TAIL, own = (copy + 65535) & ~65535ull;
	UINT64 at = 0;
	ID3D12Resource *behind;
	release_motion();
	int tight = tight_place(own, &at, &behind);
	ensure_motion(EDGE_W, EDGE_H, DXGI_FORMAT_R16G16_FLOAT);
	tight = tight && nr.motion[0] && ID3D12Resource_GetGPUVirtualAddress(nr.motion[0]) == at
		&& (UINT64)EDGE_W * EDGE_H * 8 > own;
	if (behind) ID3D12Resource_Release(behind);
	for (int i = 0; i < tight_fillers; i++) ID3D12Resource_Release(tight_filler[i]);
	tight_fillers = 0;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	params.jitterOffsetX = second[0];
	params.jitterOffsetY = second[1];
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	UINT64 bytes = NR_GPU_MOTION_BYTES(EDGE_W, EDGE_H);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_COPY_DEST);
	if (cut.gpu.motion) ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, 0, cut.gpu.input, cut.gpu.motion, bytes);
	if (submit()) return 1;
	const HRESULT removed = ID3D12Device_GetDeviceRemovedReason(gpu.device);
	if (FAILED(removed)) {
		printf("FAIL %s: the device was removed (0x%08lx)\n", name, (unsigned long)removed);
		return 1;
	}
	float *offsets;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&offsets);
	const float dx = 3 + first[0] - second[0], dy = -2 + first[1] - second[1];
	int wrong = 0, known = 0;
	for (int y = 0; y < EDGE_H; y++)
		for (int x = 0; x < EDGE_W; x++) {
			const float *o = offsets + 2 * ((size_t)y * EDGE_W + x);
			int off = x + dx < -0.5f || y + dy < -0.5f || x + dx > EDGE_W - 0.5f || y + dy > EDGE_H - 0.5f;
			known += !off;
			if (!(off ? isnan(o[0]) && isnan(o[1]) : o[0] == dx && o[1] == dy) && wrong++ < 3)
				printf("FAIL %s: pixel (%d, %d) has (%g, %g)\n", name, x, y, o[0], o[1]);
		}
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	failures += wrong != 0;
	stand.shrunk_bytes = 0;
	xess.velocity[0] = velocity[0];
	xess.velocity[1] = velocity[1];
	ID3D12Resource_Release(motion);
	ID3D12Resource_Release(tex);
	printf("%s %s: (%.2f, %.2f) over %d pixels%s\n", failures ? "FAIL" : "ok  ", name, dx, dy, known,
	       tight ? "" : "; this driver left no such place, so the edge went untested");
	return failures != 0;
}

/* `prime`: the session's first frame goes to the daemon without the game's queue waiting for its
 * answer, and frames go to XeSS whole until the daemon is done with it; the first one handed over
 * after those starts the daemon's history again, and its answer is laid on. The stand-in takes
 * 400 ms over each frame while it is told to. */
static int run_prime(void)
{
	const char *name = "prime";
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	if (!tex || !out) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	xess_d3d12_init_params_t init = { .outputResolution = { IN_W, IN_H } };
	xessD3D12Init((xess_context_handle_t)1, &init);
	nr.width = 0;
	config.strength = 1;
	config.prime = 1;
	stand.decline = 0;
	static uint8_t given[IN_W * IN_H * 4];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++)
			given_at(kind, x, y, given + ((size_t)y * IN_W + x) * 4);
	brighten(given, NULL, stand.answer, IN_W, IN_H);
	xess_d3d12_execute_params_t params = params_for(tex, NULL, NULL);
	params.pOutputTexture = out;
	params.outputColorBase.x = BASE_X;
	params.outputColorBase.y = BASE_Y;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		config.prime = 0;
		return 1;
	}
	stand.delay_ms = 400;
	int before = stand.frames;
	ULONGLONG start = GetTickCount64();
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	int primed = cut.primed, laid = cut_now;
	uint64_t first = cut.prime_value;
	if (submit()) return 1;
	ULONGLONG took = GetTickCount64() - start;
	if (primed != 1 || laid || took >= 300) {
		printf("FAIL %s: the first frame handed over %d, laid on %d, the game's queue took %llu ms (the "
		       "stand-in 400)\n", name, primed, laid, took);
		failures++;
	}
	/* while the stand-in is at it, a frame goes whole */
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (cut_now || cut.primed != 1 || !strstr(cut.said, "preparing")) {
		printf("FAIL %s: a frame was cut while the daemon made its first (%s)\n", name, cut.said);
		failures++;
	}
	if (submit()) return 1;
	for (ULONGLONG until = GetTickCount64() + 5000;
	     GetTickCount64() < until && ID3D12Fence_GetCompletedValue(cut.gpu.fence) < first + 1; Sleep(5)) {}
	stand.delay_ms = 0;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	int laid_next = cut_now, state = cut.primed;
	if (submit()) return 1;
	int reset_next = stand.reset;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	if (!laid_next || state != 2 || stand.frames != before + 3 || reset_next != 3 || stand.reset != 2) {
		printf("FAIL %s: after it, laid on %d, state %d, %d frames to the stand-in (3), resets told %d "
		       "and %d (3 and 2)\n", name, laid_next, state, stand.frames - before, reset_next, stand.reset);
		failures++;
	}
	config.prime = 0;
	ID3D12Resource_Release(tex);
	ID3D12Resource_Release(out);
	printf("%s %s: the session's first frame handed over in %llu ms with the stand-in taking 400, frames "
	       "whole until its answer, then NR on with the history started again\n", failures ? "FAIL" : "ok  ",
	       name, took);
	return failures != 0;
}

/* mode=after: XeSS's output, as XeSS left it, goes to the stand-in between the halves, and the
 * output the game goes on with is it plus NR's change to it, while XeSS still got the game's
 * colour. Here the output is the colour's extent and the stand-in XeSS leaves it as the test
 * filled it, so the CPU's answer is run_cut's. */
static int run_after(DXGI_FORMAT format, const char *name)
{
	UINT texel;
	int kind = kind_of(format, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(format, W, H, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(format, W, H, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	if (!tex || !out) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	xess_d3d12_init_params_t init = { .outputResolution = { IN_W, IN_H } };
	xessD3D12Init((xess_context_handle_t)1, &init);
	nr.width = 0;
	config.strength = 1;
	stand.decline = 0;
	static uint8_t given[IN_W * IN_H * 4];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++)
			given_at(kind, x, y, given + ((size_t)y * IN_W + x) * 4);
	brighten(given, NULL, stand.answer, IN_W, IN_H);
	xess_d3d12_execute_params_t params = params_for(tex, NULL, NULL);
	params.pOutputTexture = out;
	params.outputColorBase.x = BASE_X;
	params.outputColorBase.y = BASE_Y;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		return 1;
	}
	int before = stand.frames;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	uint64_t value = cut.last;
	if (seen.pColorTexture != tex || seen.pOutputTexture != out || !cut_now) {
		printf("FAIL %s: XeSS was not handed the game's own textures, or the frame went on without NR (%s)\n",
		       name, cut.said);
		return 1;
	}
	/* Read back, after the continuation: XeSS's output as the game goes on with it, and the two
	 * shared buffers. */
	UINT64 shared = (UINT64)IN_W * IN_H * 4;
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes + 2 * shared + 16,
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
					      D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_BOX box = { BASE_X, BASE_Y, 0, BASE_X + IN_W, BASE_Y + IN_H, 1 };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = out, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, &box);
	b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes, cut.gpu.input, 0, shared);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes + shared, cut.gpu.output, 0, shared + 16);
	if (submit()) return 1;
	if (stand.frames != before + 1) {
		printf("FAIL %s: the stand-in was handed %d frames, not one\n", name, stand.frames - before);
		failures++;
	}
	uint8_t *raw;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&raw);
	const uint8_t *gpu_given = raw + nr.bytes, *answer = raw + nr.bytes + shared;
	int off = 0;
	for (size_t i = 0; i < shared; i++) {
		if (i % 4 == 3) continue;
		int d = abs((int)gpu_given[i] - (int)given[i]);
		off += d != 0;
		if (d > (display_kind(kind) ? 0 : 1) && failures++ < 3)   /* a display picture's bytes, exactly */
			printf("FAIL %s: the GPU encoded byte %zu as %u, the CPU as %u\n", name, i, gpu_given[i], given[i]);
	}
	struct nr_gpu_stamp stamp;
	memcpy(&stamp, answer + shared, sizeof stamp);
	if (!nr_gpu_d3d12_answered(&stamp, value)) {
		printf("FAIL %s: the stamp does not name frame %llu\n", name, (unsigned long long)value);
		failures++;
	}
	static float delta[IN_W * IN_H * 3];
	for (int i = 0; i < IN_W * IN_H; i++)
		for (int c = 0; c < 3; c++)
			delta[3 * i + c] = linear8[answer[4 * i + c]] - linear8[gpu_given[4 * i + c]];
	uint8_t *mixed = malloc((size_t)nr.bytes);
	memcpy(mixed, raw, (size_t)nr.bytes);
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	if (off) printf("     %s: %d of %zu channels the GPU encoded a level away from the CPU\n", name, off, shared / 4 * 3);
	failures += compare(name, kind, texel, mixed, 0, 0, 1, delta, 1);
	free(mixed);
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	return failures != 0;
}

/* mode=deferred: XeSS is handed the game's own colour, and so is the stand-in daemon; our own
 * context (the stand-in, which copies its input) is handed NR's edit as a carrier, with the game's
 * jitter at unit exposure, its history going on from the frame before; and the output the game goes
 * on with is XeSS's (as the test filled it) with that edit laid on as a ratio. The CPU's answer:
 * the carrier rounded to half as CARRIER writes it, decoded as LAY does, laid on as APPLY does. */
static int run_deferred(DXGI_FORMAT format, const char *name)
{
	UINT texel;
	int kind = kind_of(format, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(format, W, H, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(format, W, H, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	if (!tex || !out) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	xess_d3d12_init_params_t init = { .outputResolution = { IN_W, IN_H } };
	xessD3D12Init((xess_context_handle_t)1, &init);
	nr.width = 0;
	config.strength = 1;
	float neutral = config.deferred_neutral;
	config.deferred_neutral = 0;            /* the stand-in hands its input back exactly */
	stand.decline = 0;
	static uint8_t given[IN_W * IN_H * 4];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++)
			given_at(kind, x, y, given + ((size_t)y * IN_W + x) * 4);
	brighten(given, NULL, stand.answer, IN_W, IN_H);
	const float jitter[2] = { 0.25f, -0.375f };
	xess_d3d12_execute_params_t params = params_for(tex, NULL, jitter);
	params.pOutputTexture = out;
	params.outputColorBase.x = BASE_X;
	params.outputColorBase.y = BASE_Y;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		return 1;
	}
	int before = stand.frames, runs = own_runs, made = own_made;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	uint64_t value = cut.last;
	if (seen.pColorTexture != tex || seen.pOutputTexture != out || !cut_now || own_runs != runs + 1) {
		printf("FAIL %s: XeSS was not handed the game's own textures, our XeSS ran %d times, or the frame "
		       "went on without NR (%s)\n", name, own_runs - runs, cut.said);
		return 1;
	}
	if (seen_own.pColorTexture != own_xess.carrier || seen_own.pOutputTexture != own_xess.enlarged
	    || seen_own.jitterOffsetX != jitter[0] || seen_own.jitterOffsetY != jitter[1]
	    || seen_own.exposureScale != 1 || seen_own.inputWidth != IN_W || seen_own.inputHeight != IN_H
	    || seen_own.inputColorBase.x || seen_own.inputColorBase.y || seen_own.outputColorBase.x
	    || seen_own.pVelocityTexture != params.pVelocityTexture) {
		printf("FAIL %s: our XeSS was not handed the carrier with the game's guides and jitter\n", name);
		failures++;
	}
	UINT64 shared = (UINT64)IN_W * IN_H * 4;
	UINT carrier_pitch = own_xess.carrier_footprint.Footprint.RowPitch;
	UINT64 carried = (UINT64)carrier_pitch * (IN_H - 1) + IN_W * 8;
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes + 2 * shared + 16 + carried,
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
					      D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_BOX box = { BASE_X, BASE_Y, 0, BASE_X + IN_W, BASE_Y + IN_H, 1 };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = out, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, &box);
	b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes, cut.gpu.input, 0, shared);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes + shared, cut.gpu.output, 0, shared + 16);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes + 2 * shared + 16, own_xess.carrier_buffer,
						   0, carried);
	if (submit()) return 1;
	if (stand.frames != before + 1) {
		printf("FAIL %s: the stand-in was handed %d frames, not one\n", name, stand.frames - before);
		failures++;
	}
	uint8_t *raw;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&raw);
	const uint8_t *gpu_given = raw + nr.bytes, *answer = raw + nr.bytes + shared;
	const uint8_t *gpu_carrier = raw + nr.bytes + 2 * shared + 16;
	for (size_t i = 0; i < shared; i++)
		if (i % 4 != 3 && abs((int)gpu_given[i] - (int)given[i]) > 1 && failures++ < 3)
			printf("FAIL %s: the GPU encoded byte %zu as %u, the CPU as %u\n", name, i, gpu_given[i], given[i]);
	struct nr_gpu_stamp stamp;
	memcpy(&stamp, answer + shared, sizeof stamp);
	if (!nr_gpu_d3d12_answered(&stamp, value)) {
		printf("FAIL %s: the stamp does not name frame %llu\n", name, (unsigned long long)value);
		failures++;
	}
	/* CARRIER against the CPU, a half-float step allowed (the GPU's log2 and division are not the
	 * CPU's; and without CARRIER's own rounding to nearest, Intel's f32tof16 put a third of the
	 * channels a step below, toward zero); then what LAY adds to each channel of XeSS's output,
	 * in compare's terms, from the carrier the GPU wrote */
	static float delta[IN_W * IN_H * 3];
	const float eps = 1.0f / 512;
	int stepped = 0, worst_steps = 0, below = 0;
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			float o[4], d[3];
			colour_at(kind, x, y, 0, 0, o);
			float white = config.white;
			for (int c = 0; c < 3; c++) d[c] = o[c] > 0 ? o[c] / white : 0;
			float lit = 0.2126f * d[0] + 0.7152f * d[1] + 0.0722f * d[2];
			float roll = lit > 0.75f ? (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) / lit : 1;
			size_t i = (size_t)y * IN_W + x;
			const uint16_t *h = (const uint16_t *)(gpu_carrier + (size_t)y * carrier_pitch + (size_t)x * 8);
			for (int c = 0; c < 3; c++) {
				float g = linear8[gpu_given[4 * i + c]], a = linear8[answer[4 * i + c]];
				float carrier = 0.5f + 0.5f * clampf(log2f((a + eps) / (g + eps)) / 4, -1, 1);
				int steps = abs((int)to_half(carrier) - (int)h[c]);
				below += (int)h[c] < (int)to_half(carrier);
				stepped += steps != 0;
				if (steps > worst_steps) worst_steps = steps;
				float ratio = clampf(half_value[h[c]] - 0.5f, -0.5f, 0.5f) * 8;
				float p = clampf(d[c] * roll, 0, 1);
				delta[3 * i + c] = (p + eps) * exp2f(ratio) - eps - p;
			}
			if (h[3] != to_half(1) && failures++ < 3)
				printf("FAIL %s: the carrier's alpha at (%d, %d) is 0x%04x\n", name, x, y, h[3]);
		}
	if (worst_steps > 1) {
		printf("FAIL %s: CARRIER wrote a channel %d half-float steps from the CPU's\n", name, worst_steps);
		failures++;
	}
	if (stepped) printf("     %s: %d of %d carrier channels a half-float step from the CPU's, %d of them below\n",
			    name, stepped, IN_W * IN_H * 3, below);
	uint8_t *mixed = malloc((size_t)nr.bytes);
	memcpy(mixed, raw, (size_t)nr.bytes);
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	failures += compare(name, kind, texel, mixed, 0, 0, 1, delta, 0);
	free(mixed);
	/* the frame after: our XeSS's history goes on, on the same context */
	int reset_first = seen_own.resetHistory;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	if (own_runs != runs + 2 || own_made != made || seen_own.resetHistory) {
		printf("FAIL %s: on the next frame our XeSS ran %d times, was made %d times more, history %s\n", name,
		       own_runs - runs - 1, own_made - made, seen_own.resetHistory ? "started over" : "went on");
		failures++;
	} else if (!reset_first) {
		printf("FAIL %s: our XeSS's history did not start over on the first frame it ran\n", name);
		failures++;
	}
	config.deferred_neutral = neutral;
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	return failures != 0;
}

/* The daemon's settings file for the cases below, as NR_SETTINGS names it in a game, and the panel's
 * preview beside it: each text the whole file, NULL for none. Read at once, as the cut's worker reads
 * them once a second. */
static wchar_t settings_file[MAX_PATH];

static void put_file(const wchar_t *path, const char *text)
{
	if (!text) {
		DeleteFileW(path);
		return;
	}
	FILE *file = _wfopen(path, L"wb");
	if (file) {
		fputs(text, file);
		fclose(file);
	}
}

static void daemon_settings(const char *saved, const char *preview)
{
	if (!settings_file[0]) {
		wchar_t dir[MAX_PATH];
		GetTempPathW(MAX_PATH, dir);
		_snwprintf(settings_file, MAX_PATH, L"%lsnr_xess_test_%lu.json", dir, GetCurrentProcessId());
	}
	wchar_t live[MAX_PATH];
	_snwprintf(live, MAX_PATH, L"%ls.live", settings_file);
	put_file(settings_file, saved);
	put_file(live, preview);
	wcscpy(daemon_scale.path, settings_file);
	read_daemon_scale(1);
}

/* No settings, as a test script's game has none: the daemon's defaults, render scale 1, so no shrink */
static void daemon_settings_gone(void)
{
	daemon_settings(NULL, NULL);
	daemon_scale.path[0] = L'\0';
	daemon_scale.saved_scale = daemon_scale.saved_minimum = 0;
	daemon_scale.refused = 0;
	daemon_scale.scale = 1.0;
	daemon_scale.minimum = 320.0;
}

/* render_frame and field_area against nr_frame.py's render_extent and network_geometry, which made
 * this table (2026-11-22): the frame the daemon hands the network for a picture at a render scale and
 * minimum extent, and its field */
static int run_render_frame(void)
{
	static const struct { unsigned width, height; double scale; unsigned minimum, w, h, fw, fh; } table[] = {
		{ 1920, 1080, 0.4348, 320, 896, 504, 896, 512 },
		{ 1920, 1200, 0.45, 320, 896, 560, 896, 576 },
		{ 2560, 1440, 0.4348, 320, 1138, 640, 1152, 640 },
		{ 3840, 2160, 0.4348, 320, 1707, 960, 1728, 960 },
		{ 1280, 720, 0.4, 320, 512, 288, 512, 320 },
		{ 1920, 1080, 0.5, 320, 960, 540, 960, 576 },
		{ 2560, 1440, 0.25, 320, 640, 360, 640, 384 },
		{ 3840, 2160, 0.1087, 320, 448, 252, 448, 320 },
		{ 640, 360, 0.35, 320, 320, 180, 320, 320 },
		{ 800, 450, 0.35, 320, 320, 180, 320, 320 },
		{ 384, 256, 0.5, 128, 192, 128, 192, 128 },
		{ 300, 200, 0.45, 128, 192, 128, 192, 128 },
		{ 1366, 768, 0.6, 200, 832, 468, 832, 512 },
		{ 3440, 1440, 0.33, 320, 1152, 482, 1152, 512 },
		{ 1920, 1080, 0.95, 320, 1849, 1040, 1856, 1088 },
		{ 1600, 900, 0.75, 256, 1216, 684, 1216, 704 },
		{ 2560, 1080, 0.4, 320, 1024, 432, 1024, 448 },
		{ 1280, 800, 0.05, 128, 120, 75, 128, 128 },
		{ 1526, 2091, 0.1918, 128, 315, 432, 320, 448 },
		{ 496, 1831, 0.5537, 256, 286, 1056, 320, 1088 },
		{ 2587, 268, 0.9051, 200, 2368, 245, 2368, 256 },
		{ 353, 326, 0.4576, 128, 191, 176, 192, 192 },
		{ 1185, 335, 0.568, 128, 680, 192, 768, 192 },
		{ 3586, 1308, 0.1664, 200, 640, 233, 640, 256 },
		{ 2783, 1434, 0.598, 128, 1664, 858, 1664, 896 },
		{ 2563, 1349, 0.4229, 200, 1088, 573, 1088, 576 },
		{ 390, 1290, 0.857, 256, 348, 1151, 384, 1152 },
		{ 1916, 445, 0.5582, 512, 1088, 253, 1088, 512 },
		{ 1463, 1297, 0.8172, 200, 1209, 1072, 1216, 1088 },
		{ 622, 1341, 0.5869, 200, 384, 828, 384, 832 },
		{ 1725, 349, 0.5649, 128, 991, 200, 1024, 256 },
		{ 2511, 272, 0.6319, 320, 1600, 173, 1600, 320 },
	};
	const size_t count = sizeof table / sizeof table[0];
	int failures = 0;
	for (size_t i = 0; i < count; i++) {
		unsigned got[2], field[2];
		render_frame(table[i].width, table[i].height, table[i].scale, table[i].minimum, got);
		field_area(got[0], got[1], table[i].minimum, field);
		if ((got[0] != table[i].w || got[1] != table[i].h || field[0] != table[i].fw || field[1] != table[i].fh)
		    && failures++ < 5)
			printf("FAIL the daemon's frame for %ux%u at %g, minimum %u: %ux%u on %ux%u, nr_frame.py's "
			       "%ux%u on %ux%u\n", table[i].width, table[i].height, table[i].scale, table[i].minimum,
			       got[0], got[1], field[0], field[1], table[i].w, table[i].h, table[i].fw, table[i].fh);
	}
	printf("%s the daemon's frame and field for %zu pictures, scales and minimums, as nr_frame.py's\n",
	       failures ? "FAIL" : "ok  ", count);
	return failures != 0;
}

/* read_daemon_scale as nr_daemon.py's Settings.refresh reads them: the saved file, the panel's preview
 * over it while its menu runs or a Save confirmed it, a value out of the daemon's range leaving the
 * one before, and the last saved values standing while the file does not read */
static int run_daemon_scale(void)
{
	char ours[160], dead[160];
	snprintf(ours, sizeof ours, "{\"render_scale\": 0.7, \"menu_pid\": %lu, \"menu_confirmed\": 0}",
		 GetCurrentProcessId());
	/* a process that has ended, held open so that its id is no other's */
	STARTUPINFOW si = { .cb = sizeof si };
	PROCESS_INFORMATION pi = { 0 };
	wchar_t command[] = L"cmd.exe /c exit 0";
	int ended = CreateProcessW(NULL, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)
		    && WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0;
	snprintf(dead, sizeof dead, "{\"render_scale\": 0.3, \"menu_pid\": %lu}", ended ? pi.dwProcessId : 0ul);
	const char *saved = "{\n  \"render_scale\": 0.5,\n  \"min_extent\": 200\n}\n";
	const struct { const char *saved, *preview; double scale, minimum; const char *what; } steps[] = {
		{ saved, NULL, 0.5, 200, "the saved file" },
		{ saved, ours, 0.7, 200, "this game's panel's preview over it" },
		{ saved, "{\"render_scale\": 0.3}", 0.5, 200, "a preview no menu stands behind" },
		{ saved, "{\"render_scale\": 0.3, \"menu_pid\": 0}", 0.5, 200, "a preview of no process" },
		{ saved, dead, 0.5, 200, "a preview of a process that has ended" },
		{ saved, "{\"render_scale\": 0.3, \"menu_pid\": 0, \"menu_confirmed\": 1}", 0.3, 200,
		  "a preview a Save confirmed" },
		{ "{\"render_scale\": 7}", NULL, 0.3, 200, "a scale out of range, which leaves the one before" },
		{ "{\"render_scale\": 0.6, \"min_extent\": 50}", NULL, 0.6, 200,
		  "a minimum out of range, which leaves the one before" },
		{ "not an object", NULL, 0.6, 200, "a file that is not an object: the last saved values stand" },
		{ "\xEF\xBB\xBF{\"render_scale\": 0.45}", NULL, 0.45, 200, "a byte-order mark, and no minimum" },
		{ NULL, NULL, 0.45, 200, "no file: the last saved values stand" },
	};
	int failures = ended ? 0 : 1;
	if (!ended) printf("FAIL the daemon's scale: no process to end\n");
	for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
		daemon_settings(steps[i].saved, steps[i].preview);
		if ((daemon_scale.scale != steps[i].scale || daemon_scale.minimum != steps[i].minimum) && failures++ < 5)
			printf("FAIL the daemon's scale, %s: %g and %g, not %g and %g\n", steps[i].what, daemon_scale.scale,
			       daemon_scale.minimum, steps[i].scale, steps[i].minimum);
	}
	if (pi.hProcess) CloseHandle(pi.hProcess);
	if (pi.hThread) CloseHandle(pi.hThread);
	daemon_settings_gone();
	printf("%s the daemon's render scale and minimum read as the daemon reads them, in %zu steps\n",
	       failures ? "FAIL" : "ok  ", sizeof steps / sizeof steps[0]);
	return failures != 0;
}

/* An output pixel's display level, as ENCODE gives it to NR: the game's light `dark` times under the
 * scene, NR shown it at `exposure` */
static void output_level(int kind, UINT x, UINT y, float dark, float exposure, uint8_t level[4])
{
	float rgba[4];
	uint8_t packed[8];
	scene(BASE_X + (int)x, BASE_Y + (int)y, rgba);
	for (int i = 0; i < 3; i++) rgba[i] /= dark;
	pack(kind, rgba, packed);
	give_texel(packed, kind, exposure / config.white, level);
}

/* ---- The light's own scale (XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE) ---- */

/* A slot's rows of grey light whose logarithm runs over a stop either way of `level`, `black` in every
 * 100 texels without any. */
static void light_rows(uint8_t *rows, int kind, UINT texel, UINT texels, float level, int black)
{
	for (UINT r = 0; r < LIGHT_ROWS; r++)
		for (UINT x = 0; x < texels; x++) {
			const uint32_t dice = (x * 7919u + r * 104729u) % 1000u;
			const float v = (int)((x * 31u + r * 17u) % 100u) < black ? 0 : level * powf(2, dice / 499.5f - 1);
			const float rgba[4] = { v, v, v, 1 };
			pack(kind, rgba, rows + (size_t)r * LIGHT_PITCH + (size_t)x * texel);
		}
}

/* The measure reads a slot's light in each format NR takes, over the white it was copied at; a mostly
 * black screen and numbers that are none say nothing. Then what the measures decide: a picture stays
 * at exposure 1 through a short dark spell, and light far from one is shown at the exposure that makes
 * it one, which follows the light slowly and a cut at once. */
static int run_light(void)
{
	int failures = 0;
	uint8_t *rows = calloc(1, LIGHT_ROWS * LIGHT_PITCH);
	if (!rows) return 1;
	const struct { DXGI_FORMAT format; const char *name; } formats[] = {
		{ DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT" }, { DXGI_FORMAT_R11G11B10_FLOAT, "R11G11B10_FLOAT" } };
	const struct { float level, base; UINT texels; } cases[] = {
		{ 0.0003f, 1, 1920 }, { 0.045f, 1, 960 }, { 0.09f, 2, 100 }, { 40, 1, LIGHT_TEXELS }, { 0.0003f, 1.0f / 128, 256 } };
	for (int f = 0; f < 2; f++) {
		UINT texel;
		const int kind = kind_of(formats[f].format, &texel);
		for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++)
			for (int black = 0; black <= 60; black += 60) {
				float mean = 0, bright = 0;
				light_rows(rows, kind, texel, cases[c].texels, cases[c].level, black);
				const int told = light_measure(rows, kind, texel, cases[c].texels, cases[c].base, &mean, &bright);
				const float want = cases[c].level / cases[c].base;
				if (!told || fabsf(mean / want - 1) > 0.05f || (want < 0.01f && bright > 0) || (want > 1 && bright < 1)) {
					printf("FAIL light, %s: %g over %g measured as %g, bright %g\n", formats[f].name,
					       cases[c].level, cases[c].base, mean, bright);
					failures++;
				}
			}
		float mean, bright;
		light_rows(rows, kind, texel, 960, 0.045f, 90);
		if (light_measure(rows, kind, texel, 960, 1, &mean, &bright)) {
			printf("FAIL light, %s: a black screen was measured\n", formats[f].name);
			failures++;
		}
		memset(rows, 0xFF, LIGHT_ROWS * LIGHT_PITCH);   /* not a number, in every channel */
		if (light_measure(rows, kind, texel, 960, 1, &mean, &bright)) {
			printf("FAIL light, %s: no numbers were measured\n", formats[f].name);
			failures++;
		}
	}
	free(rows);

#define LIGHT_IS(what, wanted) do { if (!(wanted)) { printf("FAIL light, %s: state %d, exposure %g, target %g\n", what, \
			light.state, light.exposure, light.target); failures++; } } while (0)
	light.state = light.streak = 0;
	light_judge(0.045f, 0.4f, 0);
	LIGHT_IS("a picture at the first measure", light.state == 1);
	for (int i = 1; i < LIGHT_STREAK; i++) light_judge(0.0003f, 0, 0);
	LIGHT_IS("a dark spell", light.state == 1);
	light_judge(0.02f, 0.05f, 0);
	for (int i = 1; i < LIGHT_STREAK; i++) light_judge(0.0003f, 0, 0);
	LIGHT_IS("a dark spell after another", light.state == 1);
	light_judge(0.0003f, 0, 0);
	LIGHT_IS("dark for good", light.state == 2 && fabsf(light.exposure - LIGHT_KEY / 0.0003f) < 0.1f);
	light.state = light.streak = 0;
	light_judge(0.002f, 0.02f, 0);
	LIGHT_IS("a night with lamps", light.state == 1);
	light.state = light.streak = 0;
	light_judge(0.0003f, 0, 0);
	LIGHT_IS("dark at the first measure", light.state == 2 && fabsf(light.exposure - LIGHT_KEY / 0.0003f) < 0.1f);
	light_judge(0.0006f, 0, 0);
	const float before = light.exposure;
	light_follow();
	LIGHT_IS("light twice as bright, one frame on", light.exposure < before && light.exposure > before * 0.95f);
	for (int i = 0; i < 100; i++) light_follow();
	LIGHT_IS("... and a hundred", fabsf(light.exposure / light.target - 1) < 0.01f);
	light_judge(0.0002f, 0, 1);
	LIGHT_IS("a cut", light.exposure == light.target);
	light_judge(0.00001f, 0, 0);
	light_follow();
	LIGHT_IS("light 20 times darker", light.exposure == light.target);
	for (int i = 0; i < LIGHT_STREAK; i++) light_judge(0.04f, 0.3f, 0);
	LIGHT_IS("a picture for good", light.state == 1);
	light.state = light.streak = 0;
	light_judge(500, 1, 0);
	LIGHT_IS("light in candelas", light.state == 2 && light.exposure < 1e-3f);
#undef LIGHT_IS
	light.state = light.streak = 0;
	light.exposure = light.target = light.said = 0;
	printf("%s the light's scale measured, and what it decides\n", failures ? "FAIL" : "ok  ");
	return failures != 0;
}

/* mode=after with `shrink`, the daemon's settings at render scale `scale` and minimum `minimum`, and an
 * output of `out_w` x `out_h`: the stand-in is handed the output made smaller, to the daemon's own
 * frame for it, `want_w` x `want_h` (nr_frame.py's), on the display levels ENCODE gives: each block's
 * mean where the output divides evenly, a bilinear sample at the pixel's centre otherwise, as the
 * daemon's `resample` makes them; and the FRAME says SHRUNK. The output the game goes on with is the
 * upscaler's (as the test filled it) with the stand-in's residual, read bilinearly at each output
 * pixel's place on the smaller frame, added to the pixel's own display level and the difference laid
 * on in linear light. The CPU's answer is made from the GPU's own frame and answer.
 *
 * `exposure` other than 1: the game hands XeSS its exposure in a 1x1 texture
 * (XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE) and its light over it, as Spider-Man Remastered does
 * (#59). NR is given the same frame as at exposure 1 and lays its change on at the game's scale; the
 * first frame, before the texture is read back, goes to XeSS without NR. With `untold` the game tells XeSS
 * no exposure (XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE), as Dead or Alive 6 Last Round does: NR is shown the
 * light at the exposure measured from the output, once it is. */
static int run_shrink(DXGI_FORMAT format, const char *name, UINT out_w, UINT out_h, double scale,
		      unsigned minimum, UINT want_w, UINT want_h, float exposure, int untold)
{
	UINT texel;
	int kind = kind_of(format, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0, exposure };
	ID3D12Resource *tex = texture(format, W, H, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(format, out_w + 2 * BASE_X, out_h + 2 * BASE_Y, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const int handed_one = exposure != 1 && !untold;
	ID3D12Resource *exposure_texture = handed_one ? texture(DXGI_FORMAT_R32_FLOAT, 1, 1, 4, fill_float, &exposure)
						      : NULL;
	if (!tex || !out || (handed_one && !exposure_texture)) {
		printf("FAIL %s: no texture\n", name);
		return 1;
	}
	char settings[128];
	snprintf(settings, sizeof settings, "{\"render_scale\": %.6f, \"min_extent\": %u}", scale, minimum);
	daemon_settings(settings, NULL);
	unsigned frame_at_scale[2];
	render_frame(out_w, out_h, daemon_scale.scale, (unsigned)daemon_scale.minimum, frame_at_scale);
	if (frame_at_scale[0] != want_w || frame_at_scale[1] != want_h
	    || (size_t)want_w * want_h * 4 > sizeof stand.answer) {
		printf("FAIL %s: the daemon's frame is %ux%u, not %ux%u\n", name, frame_at_scale[0], frame_at_scale[1],
		       want_w, want_h);
		return 1;
	}
	xess_d3d12_init_params_t init = { .outputResolution = { out_w, out_h },
					  .initFlags = untold ? XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE
						: exposure_texture ? XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE : 0 };
	light.state = light.streak = 0;
	light.newest = light.copies;
	xessD3D12Init((xess_context_handle_t)1, &init);
	nr.width = 0;
	config.strength = 1;
	stand.decline = 0;
	stand.shrunk_bytes = want_w * want_h * 4;
	xess_d3d12_execute_params_t params = params_for(tex, NULL, NULL);
	params.pOutputTexture = out;
	params.outputColorBase.x = BASE_X;
	params.outputColorBase.y = BASE_Y;
	params.pExposureScaleTexture = exposure_texture;
	float shown_at = exposure;              /* what NR is shown the game's light at */
	if (exposure_texture || untold) {
		/* nothing read back yet: this frame goes on without NR, its texel or rows copied for the next */
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		if (cut_now || !strstr(cut.said, untold ? "light" : "exposure")) {
			printf("FAIL %s: a frame was cut before the game's exposure was known (%s)\n", name, cut.said);
			return 1;
		}
	}
	if (untold) {
		double sum = 0;
		int lit = 0;
		for (UINT y = 0; y < out_h; y++)
			for (UINT x = 0; x < out_w; x++) {
				float rgba[4];
				uint8_t packed[8];
				scene(BASE_X + (int)x, BASE_Y + (int)y, rgba);
				for (int i = 0; i < 3; i++) rgba[i] /= exposure;
				pack(kind, rgba, packed);
				load_texel(packed, kind, rgba);
				const float light_at = 0.2126f * rgba[0] + 0.7152f * rgba[1] + 0.0722f * rgba[2];
				if (light_at > 1e-7f) sum += log(light_at), lit++;
			}
		const float whole_mean = lit ? (float)exp(sum / lit) : 0;
		light_harvest();
		/* the copied rows stand for the whole output, to a fifth */
		if (light.state != 2 || fabsf(light.exposure * whole_mean / LIGHT_KEY - 1) > 0.2f) {
			printf("FAIL %s: the light's exposure is %g (state %d); the whole output asks for %g\n", name,
			       light.exposure, light.state, LIGHT_KEY / whole_mean);
			return 1;
		}
		shown_at = light.exposure;
	}
	const UINT fx = out_w / want_w, fy = out_h / want_h;
	const int whole = fx * want_w == out_w && fy * want_h == out_h && fx > 1 && fy > 1;
	const float sx = (float)((double)out_w / want_w), sy = (float)((double)out_h / want_h);
	static uint8_t given[sizeof stand.answer];
	for (UINT y = 0; y < want_h; y++)
		for (UINT x = 0; x < want_w; x++) {
			float v[3] = { 0, 0, 0 };
			uint8_t a[4], b[4], c[4], d[4];
			if (whole) {
				for (UINT dy = 0; dy < fy; dy++)
					for (UINT dx = 0; dx < fx; dx++) {
						output_level(kind, x * fx + dx, y * fy + dy, exposure, shown_at, a);
						for (int i = 0; i < 3; i++) v[i] += a[i];
					}
				for (int i = 0; i < 3; i++) v[i] /= (float)(fx * fy);
			} else {
				/* SHRINK's bilinear sample: down the columns, then across */
				float cx = (x + 0.5f) * sx - 0.5f, cy = (y + 0.5f) * sy - 0.5f;
				UINT lx = (UINT)clampf(floorf(cx), 0, (float)(out_w - 1));
				UINT ly = (UINT)clampf(floorf(cy), 0, (float)(out_h - 1));
				UINT hx = lx + 1 < out_w ? lx + 1 : out_w - 1, hy = ly + 1 < out_h ? ly + 1 : out_h - 1;
				float wx = clampf(cx - (float)lx, 0, 1), wy = clampf(cy - (float)ly, 0, 1);
				output_level(kind, lx, ly, exposure, shown_at, a);
				output_level(kind, lx, hy, exposure, shown_at, b);
				output_level(kind, hx, ly, exposure, shown_at, c);
				output_level(kind, hx, hy, exposure, shown_at, d);
				for (int i = 0; i < 3; i++) {
					float left = a[i] + wy * ((float)b[i] - a[i]), right = c[i] + wy * ((float)d[i] - c[i]);
					v[i] = left + wx * (right - left);
				}
			}
			uint8_t *g = given + ((size_t)y * want_w + x) * 4;
			for (int i = 0; i < 3; i++) g[i] = (uint8_t)(v[i] > 255 ? 255 : lrintf(v[i]));
			g[3] = 255;
		}
	brighten(given, NULL, stand.answer, want_w, want_h);
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		return 1;
	}
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	uint64_t value = cut.last;
	if (exposure_texture && (game_exposure.state != 1 || game_exposure.value != exposure)) {
		printf("FAIL %s: the game's exposure was read as %g (state %d), not %g\n", name, game_exposure.value,
		       game_exposure.state, exposure);
		failures++;
	}
	if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
		D3D12_FEATURE_DATA_FORMAT_SUPPORT caps = { .Format = format };
		UINT needed = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
		int direct = config.shrink_texture &&
			SUCCEEDED(ID3D12Device_CheckFeatureSupport(gpu.device, D3D12_FEATURE_FORMAT_SUPPORT,
							       &caps, sizeof caps)) && (caps.Support2 & needed) == needed;
		if (direct) {
			D3D12_RESOURCE_DESC desc;
			ID3D12Resource_GetDesc(out, &desc);
			ID3D12DescriptorHeap *view = texture_view(out, &desc);
			if (!texture_pair.announced || !view || texture_view(out, &desc) != view) {
				printf("FAIL %s: missing or unstable FP16 texture descriptor\n", name);
				failures++;
			}
		} else if (!shrunk.copy || !shrunk.result) {
			printf("FAIL %s: missing FP16 copy buffers\n", name);
			failures++;
		}
	}
	if (seen.pOutputTexture != out || !cut_now || shrunk.width != out_w || shrunk.height != out_h
	    || nr.width != want_w || nr.height != want_h) {
		printf("FAIL %s: NR was not given the output made smaller (%ux%u from %ux%u; %s)\n", name, nr.width,
		       nr.height, shrunk.width, shrunk.height, cut.said);
		return 1;
	}
	UINT64 region = (UINT64)shrunk.footprint.Footprint.RowPitch * (out_h - 1) + (UINT64)out_w * texel;
	UINT64 shared = (UINT64)want_w * want_h * 4;
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, region + 2 * shared + 16,
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
					      D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_BOX box = { BASE_X, BASE_Y, 0, BASE_X + out_w, BASE_Y + out_h, 1 };
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = shrunk.footprint;
	layout.Offset = 0;
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = layout };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = out, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, &box);
	b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	UINT64 shared_at = region;      /* buffer-to-buffer copies need no alignment */
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, shared_at, cut.gpu.input, 0, shared);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, shared_at + shared, cut.gpu.output, 0, shared + 16);
	if (submit()) return 1;
	if (!(stand.reset & 4)) {
		printf("FAIL %s: the FRAME does not say SHRUNK (%d)\n", name, stand.reset);
		failures++;
	}
	uint8_t *raw;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&raw);
	const uint8_t *gpu_given = raw + shared_at, *answer = raw + shared_at + shared;
	int off = 0;
	for (size_t i = 0; i < shared; i++) {
		if (i % 4 == 3) continue;
		int d = abs((int)gpu_given[i] - (int)given[i]);
		off += d != 0;
		if (d > 1 && failures++ < 3)
			printf("FAIL %s: SHRINK made byte %zu %u, the CPU %u\n", name, i, gpu_given[i], given[i]);
	}
	struct nr_gpu_stamp stamp;
	memcpy(&stamp, answer + shared, sizeof stamp);
	if (!nr_gpu_d3d12_answered(&stamp, value)) {
		printf("FAIL %s: the stamp does not name frame %llu\n", name, (unsigned long long)value);
		failures++;
	}
	const float su = (float)((double)want_w / out_w), sv = (float)((double)want_h / out_h);
	double worst = 0, added = 0;
	for (UINT y = 0; y < out_h; y++)
		for (UINT x = 0; x < out_w; x++) {
			float o[4], got[4], rgba[4];
			uint8_t packed[8];
			scene(BASE_X + (int)x, BASE_Y + (int)y, rgba);
			for (int c = 0; c < 3; c++) rgba[c] /= exposure;
			pack(kind, rgba, packed);
			load_texel(packed, kind, o);
			load_texel(raw + (size_t)y * layout.Footprint.RowPitch + (size_t)x * texel, kind, got);
			float u = clampf((x + 0.5f) * su - 0.5f, 0, (float)(want_w - 1));
			float v = clampf((y + 0.5f) * sv - 0.5f, 0, (float)(want_h - 1));
			int qx = (int)u, qy = (int)v;
			int rx = qx + 1 < (int)want_w ? qx + 1 : qx, ry = qy + 1 < (int)want_h ? qy + 1 : qy;
			float tx = u - qx, ty = v - qy, white = config.white / shown_at;
			float lit = (0.2126f * (o[0] > 0 ? o[0] : 0) + 0.7152f * (o[1] > 0 ? o[1] : 0)
				     + 0.0722f * (o[2] > 0 ? o[2] : 0)) / white;
			float roll = lit > 0.75f ? (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) / lit : 1;
			float gain = 1 / roll;
			for (int c = 0; c < 3; c++) {
				size_t i00 = ((size_t)qy * want_w + qx) * 4 + c, i10 = ((size_t)qy * want_w + rx) * 4 + c;
				size_t i01 = ((size_t)ry * want_w + qx) * 4 + c, i11 = ((size_t)ry * want_w + rx) * 4 + c;
				float r00 = ((float)answer[i00] - gpu_given[i00]) / 255, r10 = ((float)answer[i10] - gpu_given[i10]) / 255;
				float r01 = ((float)answer[i01] - gpu_given[i01]) / 255, r11 = ((float)answer[i11] - gpu_given[i11]) / 255;
				float residual = (r00 * (1 - tx) + r10 * tx) * (1 - ty) + (r01 * (1 - tx) + r11 * tx) * ty;
				/* the pixel's own display level, the residual added to it, the difference in light */
				float p = clampf((o[c] > 0 ? o[c] / white : 0) * roll, 0, 1);
				float shown = p < 0.0031308f ? p * 12.92f : 1.055f * powf(p, 1 / 2.4f) - 0.055f;
				float level = clampf(shown + residual, 0, 1);
				float delta = (level < 0.04045f ? level / 12.92f : powf((level + 0.055f) / 1.055f, 2.4f))
					      - (shown < 0.04045f ? shown / 12.92f : powf((shown + 0.055f) / 1.055f, 2.4f));
				float want = o[c] + white * gain * delta;
				if (want < 0) want = 0;
				if (want > 1 && kind == KIND_R10G10B10A2) want = 1;
				/* judged at the scene's scale: the game's light is the scene over its exposure */
				double seen_want = (double)want * exposure;
				double tolerance = kind == KIND_RGBA16F ? 2e-3 * (1 + fabs(seen_want)) : 4e-2 * (1 + fabs(seen_want));
				double error = fabs(got[c] - want) * exposure;
				if (error > worst) worst = error;
				added += fabs(got[c] - o[c]) * exposure;
				if (error > tolerance && failures++ < 3)
					printf("FAIL %s: (%u, %u) channel %d is %.5f, expected %.5f\n", name, x, y, c, got[c], want);
			}
		}
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	if (off) printf("     %s: %d of %zu channels SHRINK made a level away from the CPU\n", name, off, shared / 4 * 3);
	printf("%s %s: %ux%u made %ux%u; the output moved by %.4f on average; worst error %.2g\n",
	       failures ? "FAIL" : "ok  ", name, out_w, out_h, want_w, want_h, added / ((double)out_w * out_h * 3),
	       worst);
	daemon_settings_gone();
	stand.shrunk_bytes = 0;
	init.outputResolution.x = IN_W;         /* the cases after this one take XeSS's output at the colour's extent */
	init.outputResolution.y = IN_H;
	init.initFlags = 0;                     /* ... and no exposure texture */
	xessD3D12Init((xess_context_handle_t)1, &init);
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	if (exposure_texture) ID3D12Resource_Release(exposure_texture);
	return failures != 0;
}

/* ---- The edit cache (`cache=N`) after XeSS ---- */

static void fill_constant(int x, int y, uint8_t *out, const void *how)
{
	(void)x;
	(void)y;
	memcpy(out, how, 4);
}

/* The proxy's linear light of a colour, held to [0, 1], as nr_xess.hlsl's APPLY takes it. */
static void proxy_value(const float *c, float *p)
{
	float d[3], white = config.white;
	for (int i = 0; i < 3; i++) d[i] = (c[i] > 0 ? c[i] : 0) / white;
	float lit = 0.2126f * d[0] + 0.7152f * d[1] + 0.0722f * d[2];
	float scale = lit > 0.75f ? (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) / lit : 1;
	for (int i = 0; i < 3; i++) p[i] = clampf(d[i] * scale, 0, 1);
}

/* The output region of `out` after the list so far, as the game goes on with it. */
static int read_output(ID3D12Resource *out, uint8_t *mixed)
{
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_BOX box = { BASE_X, BASE_Y, 0, BASE_X + IN_W, BASE_Y + IN_H, 1 };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = out, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, &box);
	b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	if (submit()) return 1;
	uint8_t *raw;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&raw);
	memcpy(mixed, raw, (size_t)nr.bytes);
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	return 0;
}

/* A frame of the moving picture (its colour shifted by `sx`, `sy`) against its colour with A's edit
 * `weight` of the way in, read where its surface was on A, (`back_x`, `back_y`) away: inside the
 * part of the frame that was on screen then. */
static int compare_carried(const char *name, int kind, UINT texel, const uint8_t *mixed, int sx, int sy,
			   const float *edit, float weight, int back_x, int back_y)
{
	int failures = 0, checked = 0;
	double worst = 0, added = 0;
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			int fx = x + back_x, fy = y + back_y;
			if (fx < 0 || fy < 0 || fx >= IN_W || fy >= IN_H) continue;
			float o[4], got[4] = { 0 }, p[3], white = config.white;
			colour_at(kind, x, y, sx, sy, o);
			proxy_value(o, p);
			load_texel(mixed + nr.footprint.Offset + (size_t)y * nr.footprint.Footprint.RowPitch
				   + (size_t)x * texel, kind, got);
			float lit = (0.2126f * o[0] + 0.7152f * o[1] + 0.0722f * o[2]) / white;
			float gain = lit > 0.75f ? lit / (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) : 1;
			for (int c = 0; c < 3; c++) {
				float e = weight * edit[((size_t)fy * IN_W + fx) * 3 + c];
				float d = (p[c] + 1.0f / 512) * exp2f(e) - 1.0f / 512 - p[c];
				float want = o[c] + white * gain * d;
				if (want < 0) want = 0;
				double error = fabs(got[c] - want);
				if (error > worst) worst = error;
				added += fabs(got[c] - o[c]);
				if (error > 3e-3 * (1 + fabs(want)) && failures++ < 3)
					printf("FAIL %s: (%d, %d) channel %d is %.5f, expected %.5f\n", name, x, y, c, got[c], want);
			}
			checked++;
		}
	printf("%s %s: the colour moved by %.4f on average over %d pixels; worst error %.2g\n",
	       failures ? "FAIL" : "ok  ", name, added / (checked * 3.0), checked, worst);
	return failures;
}

/* `cache=2` after XeSS, on a picture moving (2, 1) pixels a frame with the vectors saying so, a
 * constant depth beside it. A refreshes: NR's answer whole. B is carried: A's edit along the
 * vectors, the daemon not asked. C refreshes and the stand-in declines it, so its edit is none and
 * A's, two frames old, gives way half of it; the daemon is told the tracker's offsets back to A. D is
 * carried: C's edit alone, none. */
static int run_cache(void)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	enum { FRAMES = 4, DX = 2, DY = 1 };
	float m[6] = { -DX, -DY };
	ID3D12Resource *vectors = texture(DXGI_FORMAT_R16G16_FLOAT, IN_W, IN_H, 4, fill_motion, m);
	float depth_value = 0.25f;
	ID3D12Resource *depth = texture(DXGI_FORMAT_R32_FLOAT, IN_W, IN_H, 4, fill_constant, &depth_value);
	/* each frame XeSS's output of its own, as a game's is drawn afresh each frame; and one for the
	 * executes that open the session, whose answer lands in it */
	ID3D12Resource *out[FRAMES + 1];
	for (int f = 0; f <= FRAMES; f++) {
		struct colour_how how = { kind, f < FRAMES ? -DX * f : 0, f < FRAMES ? -DY * f : 0 };
		out[f] = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how,
				    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (!out[f] || !vectors || !depth) {
			printf("FAIL edit cache: no texture\n");
			return 1;
		}
	}
	xess_d3d12_init_params_t init = { .outputResolution = { IN_W, IN_H }, .initFlags = XESS_INIT_FLAG_INVERTED_DEPTH };
	xessD3D12Init((xess_context_handle_t)1, &init);
	config.strength = 1;
	config.cache = 2;
	config.cache_fade = 1;
	stand.decline = 0;
	static uint8_t given[IN_W * IN_H * 4];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			float o[4];
			colour_at(kind, x, y, 0, 0, o);
			encode_proxy(o, 1 / config.white, given + ((size_t)y * IN_W + x) * 4);
		}
	brighten(given, NULL, stand.answer, IN_W, IN_H);
	static float edit[IN_W * IN_H * 3], whole[IN_W * IN_H * 3];
	xess_d3d12_execute_params_t params = params_for(out[FRAMES], vectors, NULL);
	params.pDepthTexture = depth;
	params.pOutputTexture = out[FRAMES];
	params.outputColorBase.x = BASE_X;
	params.outputColorBase.y = BASE_Y;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL edit cache: the session was not opened\n");
		return 1;
	}
	uint8_t *mixed = malloc((size_t)nr.bytes);
	uint64_t values[FRAMES] = { 0 };
	int asked[FRAMES];
	UINT64 bytes = NR_GPU_MOTION_BYTES(IN_W, IN_H);
	ID3D12Resource *offsets_back = make_buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE,
						   D3D12_RESOURCE_STATE_COPY_DEST);
	uint64_t previous_at_c = 0;
	const LONG64 counted_before = InterlockedCompareExchange64(&panel_frames, 0, 0);
	for (int f = 0; f < FRAMES; f++) {
		params.pColorTexture = out[f];
		params.pOutputTexture = out[f];
		params.resetHistory = f == 0;          /* A starts the cache afresh, whatever came before */
		stand.decline = f == 2;
		int before = stand.frames;
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		values[f] = cut.last;
		if (f == 2)
			ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, offsets_back, 0, cut.gpu.input, cut.gpu.motion, bytes);
		if (read_output(out[f], mixed)) return 1;
		asked[f] = stand.frames - before;
		if (f == 2) previous_at_c = stand.previous;
		if (f == 0) {
			/* A's edit as CAPTURE takes it: from what the GPU encoded, which may lie a level
			 * from the CPU's, to the stand-in's answer */
			UINT64 shared = (UINT64)IN_W * IN_H * 4;
			ID3D12Resource *back = make_buffer(D3D12_HEAP_TYPE_READBACK, shared, D3D12_RESOURCE_FLAG_NONE,
							   D3D12_RESOURCE_STATE_COPY_DEST);
			ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, back, 0, cut.gpu.input, 0, shared);
			if (submit()) return 1;
			const uint8_t *g8;
			ID3D12Resource_Map(back, 0, NULL, (void **)&g8);
			for (int i = 0; i < IN_W * IN_H; i++)
				for (int c = 0; c < 3; c++) {
					float a = linear8[stand.answer[4 * i + c]], g = linear8[g8[4 * i + c]];
					edit[3 * i + c] = log2f((a + 1.0f / 512) / (g + 1.0f / 512));
					whole[3 * i + c] = a - g;
				}
			ID3D12Resource_Unmap(back, 0, NULL);
			ID3D12Resource_Release(back);
		}
		char name[96];
		static const char *what[FRAMES] = { "A, a refresh", "B, carried", "C, a refresh, declined, A fading out",
						    "D, carried" };
		snprintf(name, sizeof name, "edit cache, %s", what[f]);
		if (f == 0) failures += compare(name, kind, texel, mixed, 0, 0, 1, whole, 1);
		else failures += compare_carried(name, kind, texel, mixed, -DX * f, -DY * f, edit,
						 f == 1 ? 1.0f : f == 2 ? 0.5f : 0.0f, -DX * f, -DY * f);
	}
	stand.decline = 0;
	free(mixed);
	int cadence = asked[0] == 1 && asked[1] == 0 && asked[2] == 1 && asked[3] == 0;
	printf("%s edit cache: the stand-in was asked for %d, %d, %d and %d of the four frames\n",
	       cadence ? "ok  " : "FAIL", asked[0], asked[1], asked[2], asked[3]);
	failures += !cadence;
	/* The panel's NR rate (panel_count_answer, panel_count_carried): A's answer and the two carried
	 * frames, B and D, and not C, which the stand-in declined. An answer is counted on the worker
	 * once the reply is read, which may be after the GPU has finished the frame, so it is waited
	 * for a moment, and read again after, so a count past three is seen too. */
	LONG64 counted = 0;
	for (int tries = 0; tries < 100 && counted < 3; tries++) {
		counted = InterlockedCompareExchange64(&panel_frames, 0, 0) - counted_before;
		if (counted < 3) Sleep(10);
	}
	Sleep(50);
	counted = InterlockedCompareExchange64(&panel_frames, 0, 0) - counted_before;
	printf("%s edit cache: the panel counts %lld frames with NR in them for A answered, B and D carried "
	       "and C declined (3)\n", counted == 3 ? "ok  " : "FAIL", (long long)counted);
	failures += counted != 3;
	/* C's offsets lead back to A, (-4, -2), where A had the surface on screen */
	float *o;
	ID3D12Resource_Map(offsets_back, 0, NULL, (void **)&o);
	int wrong = 0, known = 0;
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			const float *d = o + 2 * ((size_t)y * IN_W + x);
			int off = x - 2 * DX < 0 || y - 2 * DY < 0;
			int right = off ? isnan(d[0]) && isnan(d[1]) : d[0] == -2 * DX && d[1] == -2 * DY;
			known += !off;
			if (!right && wrong++ < 3)
				printf("FAIL edit cache: C's offset at (%d, %d) is (%g, %g)\n", x, y, d[0], d[1]);
		}
	ID3D12Resource_Unmap(offsets_back, 0, NULL);
	ID3D12Resource_Release(offsets_back);
	int named = previous_at_c == values[0] && values[0] != 0;
	printf("%s edit cache: C's offsets lead back to A over %d pixels, the frame named %llu (A was %llu)\n",
	       wrong || !named ? "FAIL" : "ok  ", known, (unsigned long long)previous_at_c,
	       (unsigned long long)values[0]);
	failures += wrong != 0 || !named;
	config.cache = 0;
	for (int f = 0; f <= FRAMES; f++) ID3D12Resource_Release(out[f]);
	ID3D12Resource_Release(vectors);
	ID3D12Resource_Release(depth);
	return failures != 0;
}

/* The edit cache and a display picture, 8 bits a channel: the cache's passes work in scene light,
 * so with `cache=2` such an output gets NR on every frame and the answer's own bytes, as with the
 * cache off, though the frames have vectors and depth to carry an edit along. */
static int run_cache_display(void)
{
	const DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
	UINT texel;
	int kind = kind_of(format, &texel);
	enum { FRAMES = 3 };
	float m[6] = { -2, -1 };
	ID3D12Resource *vectors = texture(DXGI_FORMAT_R16G16_FLOAT, IN_W, IN_H, 4, fill_motion, m);
	float depth_value = 0.25f;
	ID3D12Resource *depth = texture(DXGI_FORMAT_R32_FLOAT, IN_W, IN_H, 4, fill_constant, &depth_value);
	ID3D12Resource *out[FRAMES + 1];
	struct colour_how how = { kind, 0, 0 };
	for (int f = 0; f <= FRAMES; f++) {
		out[f] = texture_as(format, W, H, texel, fill_colour, &how, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (!out[f] || !vectors || !depth) {
			printf("FAIL edit cache, R8G8B8A8_UNORM: no texture\n");
			return 1;
		}
	}
	xess_d3d12_init_params_t init = { .outputResolution = { IN_W, IN_H }, .initFlags = XESS_INIT_FLAG_INVERTED_DEPTH };
	xessD3D12Init((xess_context_handle_t)1, &init);
	config.strength = 1;
	config.cache = 2;
	stand.decline = 0;
	static uint8_t given[IN_W * IN_H * 4];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++)
			given_at(kind, x, y, given + ((size_t)y * IN_W + x) * 4);
	brighten(given, NULL, stand.answer, IN_W, IN_H);
	xess_d3d12_execute_params_t params = params_for(out[FRAMES], vectors, NULL);
	params.pDepthTexture = depth;
	params.pOutputTexture = out[FRAMES];
	params.outputColorBase.x = BASE_X;
	params.outputColorBase.y = BASE_Y;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL edit cache, R8G8B8A8_UNORM: the session was not opened\n");
		return 1;
	}
	uint8_t *mixed = malloc((size_t)nr.bytes);
	int asked = 0, wrong = 0;
	for (int f = 0; f < FRAMES; f++) {
		params.pColorTexture = out[f];
		params.pOutputTexture = out[f];
		params.resetHistory = f == 0;
		int before = stand.frames;
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (read_output(out[f], mixed)) return 1;
		asked += stand.frames - before;
		for (int y = 0; y < IN_H; y++)
			for (int x = 0; x < IN_W; x++) {
				const uint8_t *t = mixed + nr.footprint.Offset + (size_t)y * nr.footprint.Footprint.RowPitch
						   + (size_t)x * texel;
				const uint8_t *a = stand.answer + ((size_t)y * IN_W + x) * 4;
				wrong += t[0] != a[0] || t[1] != a[1] || t[2] != a[2];
			}
	}
	int failed = asked != FRAMES || wrong != 0;
	printf("%s edit cache, R8G8B8A8_UNORM: the stand-in asked for %d of %d frames; %d pixels not the "
	       "answer's\n", failed ? "FAIL" : "ok  ", asked, FRAMES, wrong);
	config.cache = 0;
	free(mixed);
	for (int f = 0; f <= FRAMES; f++) ID3D12Resource_Release(out[f]);
	ID3D12Resource_Release(vectors);
	ID3D12Resource_Release(depth);
	return failed;
}

/* The daemon restarting under the game: it ends with the frame it is sent, unanswered and the
 * fence at UINT64_MAX, and the game's queue goes on all the same; for 5 s frames go on without
 * NR; then the next session, on the same buffers with a new fence: the old one released, its
 * HELLO unanswered while no daemon is there and taken once one is, and its frames answered, V
 * still rising, the first naming no frame of the old session's and the second the first. */
static int run_reopen(ID3D12Resource *motion)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, sizeof(struct nr_gpu_stamp),
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	if (!tex || !out || !readback) {
		printf("FAIL reopen: no texture\n");
		return 1;
	}
	nr.width = 0;
	config.strength = 1;
	stand.decline = 0;
	xess_d3d12_execute_params_t params = params_for(tex, motion, NULL);
	params.pOutputTexture = out;
	params.outputColorBase.x = BASE_X;
	params.outputColorBase.y = BASE_Y;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL reopen: the session was not opened\n");
		return 1;
	}
	uint64_t old = cut.session;
	int frames = stand.frames;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	uint64_t first = cut.last;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	if (stand.frames != frames + 2 || stand.previous != first) {
		printf("FAIL reopen: before the restart %d frames were answered, the second naming %llu, not %llu\n",
		       stand.frames - frames, (unsigned long long)stand.previous, (unsigned long long)first);
		failures++;
	}

	stand.dies = 1;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	uint64_t lost = cut.last;
	if (submit()) {
		printf("FAIL reopen: the game's queue was left waiting for the unanswered frame\n");
		return 1;
	}
	if (!cut.broken || stand.frames != frames + 2) {
		printf("FAIL reopen: the unanswered frame %llu did not end the session\n", (unsigned long long)lost);
		failures++;
	}
	int hellos = stand.hellos;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	int paused = !cut_now;
	if (submit()) return 1;
	if (!paused || stand.hellos != hellos || stand.frames != frames + 2) {
		printf("FAIL reopen: within the pause a frame was cut, or the daemon was asked (%s)\n", cut.said);
		failures++;
	}

	stand.down = 1;                     /* the pause over, and no daemon yet */
	cut.retry = 0;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	for (ULONGLONG until = GetTickCount64() + 5000; GetTickCount64() < until && (cut.hello == 1 || cut.releasing);
	     Sleep(5)) {}
	if (stand.released != old || !cut.session || cut.session == old || cut.hello != 0
	    || cut.retry <= GetTickCount64()) {
		printf("FAIL reopen: with no daemon, the old session was %sreleased, and the next one (%s) %s\n",
		       stand.released == old ? "" : "not ", cut.session && cut.session != old ? "new" : "not new",
		       cut.hello == 0 && cut.retry > GetTickCount64() ? "is asked for again later" : "is not asked for again");
		failures++;
	}
	UINT64 fence = ID3D12Fence_GetCompletedValue(cut.gpu.fence);
	if (fence != lost + 1) {
		printf("FAIL reopen: the next session's fence is at %llu, not where the last one left off (%llu)\n",
		       (unsigned long long)fence, (unsigned long long)lost + 1);
		failures++;
	}

	stand.down = 0;                     /* a daemon there again */
	cut.retry = 0;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2 || stand.session != cut.session || stand.hellos != hellos + 1) {
		printf("FAIL reopen: the next session was not taken\n");
		return 1;
	}
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	uint64_t next = cut.last;
	int answered = cut_now;
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, 0, cut.gpu.output, cut.gpu.bytes,
						   sizeof(struct nr_gpu_stamp));
	if (submit()) return 1;
	uint64_t named = stand.previous;
	xessD3D12Execute((xess_context_handle_t)1, gpu.list, &params);
	if (submit()) return 1;
	struct nr_gpu_stamp *stamp;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&stamp);
	answered = answered && nr_gpu_d3d12_answered(stamp, next);
	ID3D12Resource_Unmap(readback, 0, NULL);
	if (!answered || stand.frames != frames + 4 || next <= lost || named != 0 || stand.previous != next) {
		printf("FAIL reopen: in the next session frame %llu was %sanswered (%d frames), naming %llu, and the "
		       "one after it naming %llu\n", (unsigned long long)next, answered ? "" : "not ",
		       stand.frames - frames, (unsigned long long)named, (unsigned long long)stand.previous);
		failures++;
	}
	ID3D12Resource_Release(readback);
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	printf("%s after XeSS, the daemon restarting: frame %llu unanswered, the next session taken after "
	       "the pause on a new fence, frame %llu answered\n", failures ? "FAIL" : "ok  ", (unsigned long long)lost,
	       (unsigned long long)next);
	return failures != 0;
}

/* ---- FSR 3.1, through the FidelityFX API (nr_ffx.c) ---- */

/* A stand-in for AMD's DLL: a context it makes is `ffx_context`, and a dispatch leaves the output
 * as the test filled it, as the stand-in XeSS does. */
#define FFX_CONTEXT ((ffxContext)(uintptr_t)0x5eed)
static int ffx_dispatches;
static struct ffx_dispatch_upscale ffx_seen;

static ffxReturnCode_t stub_ffx_create(ffxContext *context, ffxApiHeader *desc, const ffxAllocationCallbacks *memory)
{
	(void)desc;
	(void)memory;
	*context = FFX_CONTEXT;
	return FFX_API_RETURN_OK;
}

static ffxReturnCode_t stub_ffx_destroy(ffxContext *context, const ffxAllocationCallbacks *memory)
{
	(void)memory;
	*context = NULL;
	return FFX_API_RETURN_OK;
}

static ffxReturnCode_t stub_ffx_dispatch(ffxContext *context, const ffxApiHeader *desc)
{
	(void)context;
	ffx_dispatches++;
	if (desc->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE) ffx_seen = *(const struct ffx_dispatch_upscale *)desc;
	return FFX_API_RETURN_OK;
}

/* An upscale context as a game makes one: the DX12 backend's description first, then the
 * upscaler's, output IN_W x IN_H. */
static ffxContext ffx_make(uint32_t flags)
{
	struct { ffxApiHeader header; ID3D12Device *device; } backend = { { 0x2u, NULL }, gpu.device };
	struct ffx_create_upscale upscale = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, NULL }, flags,
					      { IN_W, IN_H }, { IN_W, IN_H }, NULL };
	backend.header.pNext = &upscale.header;
	ffxContext context = NULL;
	if (ffxCreateContext(&context, &backend.header, NULL) != FFX_API_RETURN_OK) return NULL;
	return context;
}

/* The upscale dispatch of `colour` into `out`, its output in `state` (FfxApiResourceState) and its
 * vectors, when there are any, in COMPUTE_READ. */
static struct ffx_dispatch_upscale ffx_upscale(ID3D12Resource *colour, ID3D12Resource *motion, ID3D12Resource *out,
					       uint32_t state, int sized)
{
	struct ffx_dispatch_upscale d = { .header = { FFX_API_DISPATCH_DESC_TYPE_UPSCALE, NULL },
		.command_list = gpu.list, .colour = { colour, { 0 }, 1u << 2 },
		.motion = { motion, { 0 }, 1u << 2 }, .output = { out, { 0 }, state },
		.motion_scale = { 1, 1 }, .render_size = { IN_W, IN_H }, .pre_exposure = 1 };
	if (sized) d.upscale_size = (struct ffx_dimensions){ IN_W, IN_H };
	return d;
}

/* What the game's FSR output is read as afterwards: from its own state, as the cut left it. */
static void ffx_read_output(ID3D12Resource *out, D3D12_RESOURCE_STATES held, ID3D12Resource *readback)
{
	D3D12_RESOURCE_BARRIER b = transition(out, held, D3D12_RESOURCE_STATE_COPY_SOURCE);
	if (held != D3D12_RESOURCE_STATE_COPY_SOURCE) ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_BOX box = { 0, 0, 0, IN_W, IN_H, 1 };
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = nr.footprint };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = out, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, &box);
	b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, held);
	if (held != D3D12_RESOURCE_STATE_COPY_SOURCE) ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
}

/* After FSR 3.1: as run_after, through ffxDispatch, with the output where FSR writes it, at (0, 0),
 * left by FSR in the state the game named, which the cut takes it from and gives it back in. Its
 * size from the dispatch, or from the context where the dispatch gives none. FSR is handed the
 * game's description as it was. The context made with `flags`, the dispatch with `dispatch_flags`:
 * an 8-bit output is NR's with non-linear colour, said at the context or as sRGB at the dispatch,
 * and, display-encoded all the same, with linear. */
static int run_ffx(DXGI_FORMAT format, const char *name, uint32_t state, int sized, uint32_t flags,
		   uint32_t dispatch_flags)
{
	UINT texel;
	int kind = kind_of(format, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 }, shifted = { kind, BASE_X, BASE_Y };
	D3D12_RESOURCE_STATES held = ffx_state(state);
	ID3D12Resource *tex = texture(format, W, H, texel, fill_colour, &how);
	/* output pixel (x, y) is the colour's (x, y) of compare's, at its base */
	ID3D12Resource *out = texture_as(format, W, H, texel, fill_colour, &shifted,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, held);
	ffxContext context = ffx_make(flags);
	if (!tex || !out || context != FFX_CONTEXT) {
		printf("FAIL %s: no texture, or no context\n", name);
		return 1;
	}
	nr.width = 0;
	config.strength = 1;
	stand.decline = 0;
	static uint8_t given[IN_W * IN_H * 4];
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++)
			given_at(kind, x, y, given + ((size_t)y * IN_W + x) * 4);
	brighten(given, NULL, stand.answer, IN_W, IN_H);
	struct ffx_dispatch_upscale d = ffx_upscale(tex, NULL, out, state, sized);
	d.flags = dispatch_flags;
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		ffxDispatch(&context, &d.header);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL %s: the session was not opened\n", name);
		return 1;
	}
	int before = stand.frames;
	ffxDispatch(&context, &d.header);
	uint64_t value = cut.last;
	if (memcmp(&ffx_seen, &d, sizeof d) || !cut_now) {
		printf("FAIL %s: FSR was not handed the game's description as it was, or the frame went on without "
		       "NR (%s)\n", name, cut.said);
		return 1;
	}
	if (xess.output.x != IN_W || xess.output.y != IN_H) {
		printf("FAIL %s: the output was taken as %ux%u\n", name, xess.output.x, xess.output.y);
		failures++;
	}
	UINT64 shared = (UINT64)IN_W * IN_H * 4;
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, nr.bytes + 2 * shared + 16,
					       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	ffx_read_output(out, held, readback);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes, cut.gpu.input, 0, shared);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, nr.bytes + shared, cut.gpu.output, 0, shared + 16);
	if (submit()) return 1;
	if (stand.frames != before + 1) {
		printf("FAIL %s: the stand-in was handed %d frames, not one\n", name, stand.frames - before);
		failures++;
	}
	uint8_t *raw;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&raw);
	const uint8_t *gpu_given = raw + nr.bytes, *answer = raw + nr.bytes + shared;
	for (size_t i = 0; i < shared; i++)
		if (i % 4 != 3 && abs((int)gpu_given[i] - (int)given[i]) > (display_kind(kind) ? 0 : 1) && failures++ < 3)
			printf("FAIL %s: the GPU encoded byte %zu as %u, the CPU as %u\n", name, i, gpu_given[i], given[i]);
	struct nr_gpu_stamp stamp;
	memcpy(&stamp, answer + shared, sizeof stamp);
	if (!nr_gpu_d3d12_answered(&stamp, value)) {
		printf("FAIL %s: the stamp does not name frame %llu\n", name, (unsigned long long)value);
		failures++;
	}
	static float delta[IN_W * IN_H * 3];
	for (int i = 0; i < IN_W * IN_H; i++)
		for (int c = 0; c < 3; c++)
			delta[3 * i + c] = linear8[answer[4 * i + c]] - linear8[gpu_given[4 * i + c]];
	uint8_t *mixed = malloc((size_t)nr.bytes);
	memcpy(mixed, raw, (size_t)nr.bytes);
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	failures += compare(name, kind, texel, mixed, 0, 0, 1, delta, 1);
	free(mixed);
	ffxDestroyContext(&context, NULL);
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	return failures != 0;
}

/* FSR 3.1's vectors at the output's resolution (FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS),
 * scaled by the dispatch's motionVectorScale: of two dispatches in a row, the second hands the
 * daemon each pixel's offset to the first, the vectors' (6, -4) at a scale of 0.5, (3, -2) output
 * pixels, with no jitter, as after XeSS. */
static int run_ffx_motion(ID3D12Resource *motion)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ffxContext context = ffx_make(FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE
				      | FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS);
	if (!tex || !out || !context) {
		printf("FAIL FSR 3.1, motion: no texture, or no context\n");
		return 1;
	}
	nr.width = 0;
	config.strength = 1;
	stand.decline = 0;
	struct ffx_dispatch_upscale d = ffx_upscale(tex, motion, out, 1u << 1, 1);
	d.motion_scale = (struct ffx_coords){ 0.5f, 0.5f };
	d.jitter = (struct ffx_coords){ 0.25f, -0.25f };
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		ffxDispatch(&context, &d.header);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL FSR 3.1, motion: the session was not opened\n");
		return 1;
	}
	ffxDispatch(&context, &d.header);
	if (submit()) return 1;
	uint64_t earlier = cut.last;
	d.jitter = (struct ffx_coords){ -0.25f, 0.5f };
	ffxDispatch(&context, &d.header);
	UINT64 bytes = NR_GPU_MOTION_BYTES(IN_W, IN_H);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, readback, 0, cut.gpu.input, cut.gpu.motion, bytes);
	if (submit()) return 1;
	if (!cut.followed || stand.previous != earlier || nr.motion_width != IN_W || nr.motion_height != IN_H
	    || xess.velocity[0] != 0.5f || !(xess.flags & XESS_INIT_FLAG_HIGH_RES_MV)) {
		printf("FAIL FSR 3.1, motion: followed %d, naming %llu not %llu, vectors %ux%u, scale (%g, %g), "
		       "flags 0x%x\n", cut.followed, (unsigned long long)stand.previous, (unsigned long long)earlier,
		       nr.motion_width, nr.motion_height, xess.velocity[0], xess.velocity[1], xess.flags);
		failures++;
	}
	float *offsets;
	ID3D12Resource_Map(readback, 0, NULL, (void **)&offsets);
	float dx = 3, dy = -2;
	int wrong = 0, known = 0;
	for (int y = 0; y < IN_H; y++)
		for (int x = 0; x < IN_W; x++) {
			const float *o = offsets + 2 * ((size_t)y * IN_W + x);
			int off = x + dx < -0.5f || y + dy < -0.5f || x + dx > IN_W - 0.5f || y + dy > IN_H - 0.5f;
			int right = off ? isnan(o[0]) && isnan(o[1]) : o[0] == dx && o[1] == dy;
			known += !off;
			if (!right && wrong++ < 3)
				printf("FAIL FSR 3.1, motion: pixel (%d, %d) has (%g, %g)\n", x, y, o[0], o[1]);
		}
	ID3D12Resource_Unmap(readback, 0, NULL);
	ID3D12Resource_Release(readback);
	failures += wrong != 0;
	printf("%s FSR 3.1, motion: (%.2f, %.2f) to the frame before over %d pixels, the rest off screen\n",
	       failures ? "FAIL" : "ok  ", dx, dy, known);
	ffxDestroyContext(&context, NULL);
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	return failures != 0;
}

/* What goes to FSR whole, with nothing recorded: a dispatch of another kind (frame generation's),
 * an upscale of a context this proxy did not see made, one made with non-linear colour, one whose
 * output is in a state the proxy does not know, and two whose dispatch says the colour is not
 * linear, PQ, or sRGB above 8 bits a channel (OptiScaler's FsrNonLinearPQ and FsrNonLinearSRGB).
 * FSR is called once each. */
static int run_ffx_whole(void)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	if (!tex || !out) {
		printf("FAIL FSR 3.1, handed on whole: no texture\n");
		return 1;
	}
	struct { const char *what, *said; } cases[] = {
		{ "frame generation's dispatch", NULL },
		{ "a context not seen made", "did not see made" },
		{ "non-linear colour", "non-linear" },
		{ "an output state not known", "state 0x400" },
		{ "PQ colour", "PQ-encoded" },
		{ "sRGB colour above 8 bits", "(FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB)" },
	};
	for (int i = 0; i < 6; i++) {
		ffxContext context = i == 1 ? (ffxContext)(uintptr_t)0x7777
			: ffx_make(i == 2 ? FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE : 0);
		struct ffx_dispatch_upscale d = ffx_upscale(tex, NULL, out, i == 3 ? 1u << 10 : 1u << 1, 1);
		if (i == 0) d.header.type = 0x00020001u;   /* FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION */
		if (i == 4) d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ;
		if (i == 5) d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
		uint64_t calls = cut.calls;
		int dispatches = ffx_dispatches;
		cut_now = 0;                             /* the last dispatch's, which a whole one leaves */
		ffxDispatch(&context, &d.header);
		int recorded = cut.calls != calls || cut_now;
		int said = !cases[i].said || strstr(cut.said, cases[i].said) != NULL;
		if (ffx_dispatches != dispatches + 1 || recorded || !said) {
			printf("FAIL FSR 3.1, %s: FSR called %d times, %s, said \"%s\"\n", cases[i].what,
			       ffx_dispatches - dispatches, recorded ? "a cut recorded" : "nothing recorded", cut.said);
			failures++;
		}
		if (i != 1) ffxDestroyContext(&context, NULL);
	}
	if (submit()) return 1;
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	printf("%s FSR 3.1, handed on whole: another kind of dispatch, a context not seen made, non-linear "
	       "colour, an output state not known, PQ colour, sRGB colour above 8 bits\n", failures ? "FAIL" : "ok  ");
	return failures != 0;
}

/* ---- OptiScaler v10's custom upscalers (nr_ffx.c) ---- */

/* `text` holds `part`; else a line naming what was looked for, and 1. */
static int lacks(const char *text, const char *part, const char *where)
{
	if (strstr(text, part)) return 0;
	printf("FAIL OptiScaler's custom upscaler: %s does not say \"%s\"\n", where, part);
	return 1;
}

/* `bytes` into a new file at `path`; 0 when it cannot be written. */
static int write_file(const wchar_t *path, const char *bytes)
{
	FILE *file = _wfopen(path, L"wb");
	if (!file) return 0;
	size_t length = strlen(bytes), wrote = fwrite(bytes, 1, length, file);
	return !fclose(file) && wrote == length;
}

/* The file at `path` into `text`, `size` bytes with its NUL at most; 0 when there is none. */
static int read_text(const wchar_t *path, char *text, size_t size)
{
	FILE *file = _wfopen(path, L"rb");
	if (!file) return 0;
	size_t length = fread(text, 1, size - 1, file);
	text[length] = '\0';
	fclose(file);
	return 1;
}

/* The FidelityFX DLL this build made, as OptiScaler v10 loads a custom upscaler: amd_fidelityfx_dx12.dll
 * and the stand-in test_ffx_original.dll from beside this test, put in a custom upscaler's folder,
 * optiscaler-custom\OptiScaler\custom\xmxsr\ffx beside it, NR's as amd_fidelityfx_upscaler_dx12.dll
 * and the stand-in beside it as amd_fidelityfx_upscaler_dx12_nr_orig.dll with a file of its own. NR's
 * is loaded by its full path with no flags, as OptiScaler's LdrLoadDll loads one, with enabled=0, so
 * that its dispatch goes on whole (the cut after it is the cases above). Then OptiScaler's calls in
 * its order: the versions, a context from its chain (the upscaler's description first, the DX12
 * backend's, the version picked), a configure, a dispatch, its plugin API, the context destroyed.
 * Each reaches the stand-in with what OptiScaler handed it, the versions come back as it listed them,
 * it finds its own file, and the log names the custom upscaler. Last, NR's alone in a folder of its
 * own: it refuses to load, and its log says what goes beside it. Before all that, which folders are
 * a custom upscaler's. */
/* Decoupled shrink-async tests:
 *  1) non-blocking launch (queue finishes while mock daemon delays V+1 by 250 ms)
 *  2) harvest + carried frames apply residual warped along pVelocityTexture
 *  3) color-mismatch disocclusion releases residual to 0
 *  4) resetHistory clears stale edit and discards pre-cut in-flight answer
 *  5) unexecuted discarded launch list clears async.inflight_value via drop_handover
 *  6) FSR 3.1 ffxDispatch async direct UAV in UNORDERED_ACCESS and PIXEL_COMPUTE_READ */
static int run_async_tests(ID3D12Resource *moving)
{
	UINT texel;
	int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel), failures = 0;
	const UINT out_w = 384, out_h = 256, sm_w = 192, sm_h = 128;
	struct colour_how how = { kind, 0, 0 };
	ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, out_w, out_h, texel, fill_colour, &how);
	ID3D12Resource *out = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, out_w, out_h, texel, fill_colour, &how,
					 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12Resource *out2 = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, out_w, out_h, texel, fill_colour, &how,
					  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	/* Black texture for color-mismatch disocclusion check */
	UINT64 row_bytes = (UINT64)out_w * texel;
	D3D12_RESOURCE_DESC ddesc;
	ID3D12Resource_GetDesc(out, &ddesc);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
	UINT rows;
	UINT64 rb_min, bytes;
	ID3D12Device_GetCopyableFootprints(gpu.device, &ddesc, 0, 1, 0, &fp, &rows, &rb_min, &bytes);
	ID3D12Resource *rb_orig = make_buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12Resource *rb_after = make_buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	if (!tex || !out || !out2 || !rb_orig || !rb_after) {
		printf("FAIL async: could not allocate test resources\n");
		return 1;
	}
	/* Read original output texels */
	{
		D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
		D3D12_TEXTURE_COPY_LOCATION from = { .pResource = out, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
		D3D12_TEXTURE_COPY_LOCATION to = { .pResource = rb_orig, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = fp };
		ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
		b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
		if (submit()) return 1;
	}
	/* Make a bright constant answer (+40 sRGB levels) so edit application is unmistakable */
	memset(stand.answer, 0, sm_w * sm_h * 4);
	for (UINT i = 0; i < sm_w * sm_h; i++) {
		stand.answer[4 * i + 0] = 220;
		stand.answer[4 * i + 1] = 220;
		stand.answer[4 * i + 2] = 220;
		stand.answer[4 * i + 3] = 255;
	}
	stand.decline = 0;
	stand.shrunk_bytes = sm_w * sm_h * 4;
	stand.delay_ms = 0;
	daemon_settings("{\"render_scale\": 0.5, \"min_extent\": 128}", NULL);
	upscaler = "XeSS";
	config.cut = AFTER;
	config.shrink = 1;
	config.shrink_texture = 1;
	config.strength = 1;
	config.async_cadence = 4;
	config.async_max_lag = 0;
	config.async_match_from = 0.06f;
	config.async_match_to = 0.18f;
	xess.output = (xess_2d_t){ out_w, out_h };
	xess.velocity[0] = xess.velocity[1] = 0.5f;
	xess.flags = 0;
	nr.width = 0;
	xess_d3d12_execute_params_t p = params_for(tex, moving, NULL);
	p.inputWidth = out_w;
	p.inputHeight = out_h;
	p.pOutputTexture = out;
	p.outputColorBase = (xess_2d_t){ 0, 0 };

	/* Open session */
	for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
		after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
		if (submit()) return 1;
		Sleep(20);
	}
	if (cut.hello != 2) {
		printf("FAIL async: session did not open\n");
		return 1;
	}
	/* Wait for any initial launch from session-open */
	if (async.inflight_value) {
		HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, async.inflight_value + 1, ev);
		WaitForSingleObject(ev, 5000);
		CloseHandle(ev);
	}

	/* 1) Non-blocking launch: delay mock daemon by 250 ms; queue submit must return quickly */
	stand.delay_ms = 250;
	async.frames_since_launch = 4;
	LARGE_INTEGER t0, t1, fq;
	QueryPerformanceFrequency(&fq);
	QueryPerformanceCounter(&t0);
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	QueryPerformanceCounter(&t1);
	double launch_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
	uint64_t inflight_v = async.inflight_value;
	if (!inflight_v || launch_ms > 150.0) {
		printf("FAIL async non-blocking: inflight=%llu submit=%.1f ms (expected <150 ms while daemon delays 250 ms)\n",
		       (unsigned long long)inflight_v, launch_ms);
		failures++;
	} else {
		printf("ok   async non-blocking launch: submit finished in %.1f ms while daemon delayed 250 ms\n", launch_ms);
	}

	/* Wait for delayed daemon answer to complete */
	{
		HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, inflight_v + 1, ev);
		WaitForSingleObject(ev, 5000);
		CloseHandle(ev);
	}
	stand.delay_ms = 0;

	/* 2) Harvest + carry on next frame (cadence=4 so this is carried, no new launch) */
	cut_now = 0;
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	{
		D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
		D3D12_TEXTURE_COPY_LOCATION from = { .pResource = out, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
		D3D12_TEXTURE_COPY_LOCATION to = { .pResource = rb_after, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = fp };
		ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
		b = transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
		if (submit()) return 1;
	}
	uint8_t *orig_m = NULL, *aft_m = NULL;
	ID3D12Resource_Map(rb_orig, 0, NULL, (void **)&orig_m);
	ID3D12Resource_Map(rb_after, 0, NULL, (void **)&aft_m);
	int edited = 0;
	for (UINT y = 0; y < out_h; y++)
		for (UINT x = 0; x < out_w; x++)
			if (memcmp(orig_m + (size_t)y * fp.Footprint.RowPitch + (size_t)x * texel,
				   aft_m + (size_t)y * fp.Footprint.RowPitch + (size_t)x * texel, 6) != 0)
				edited++;
	ID3D12Resource_Unmap(rb_orig, 0, NULL);
	ID3D12Resource_Unmap(rb_after, 0, NULL);
	if (!cut_now || !async.ready_valid || edited < (int)(out_w * out_h / 2)) {
		printf("FAIL async harvest/apply: cut_now=%d ready=%d edited=%d/%u\n", cut_now, async.ready_valid, edited, out_w * out_h);
		failures++;
	} else {
		printf("ok   async harvest + motion-warped carry: %d/%u pixels edited\n", edited, out_w * out_h);
	}
	(void)row_bytes;

	/* 3) Color mismatch disocclusion: default-heap black texture (CreateCommittedResource zero-inits) */
	{
		D3D12_RESOURCE_DESC bd = {
			.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = out_w, .Height = out_h,
			.DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 }, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		};
		ID3D12Resource *black = own_make(gpu.device, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (black) {
			xess_d3d12_execute_params_t pm = p;
			pm.pOutputTexture = black;
			after_upscale(gpu.list, &pm, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
				      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
			D3D12_RESOURCE_BARRIER b = transition(black, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
			D3D12_TEXTURE_COPY_LOCATION from = { .pResource = black, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
			D3D12_TEXTURE_COPY_LOCATION to = { .pResource = rb_after, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = fp };
			ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
			if (submit()) return 1;
			ID3D12Resource_Map(rb_after, 0, NULL, (void **)&aft_m);
			int leaked = 0;
			for (UINT y = 0; y < out_h; y++)
				for (UINT x = 0; x < out_w; x++) {
					float rgb[3];
					load_texel(aft_m + (size_t)y * fp.Footprint.RowPitch + (size_t)x * texel, kind, rgb);
					if (rgb[0] > 0.001f || rgb[1] > 0.001f || rgb[2] > 0.001f) leaked++;
				}
			ID3D12Resource_Unmap(rb_after, 0, NULL);
			ID3D12Resource_Release(black);
			if (leaked) {
				printf("FAIL async disocclusion: %d black pixels leaked stale residual\n", leaked);
				failures++;
			} else {
				printf("ok   async disocclusion release: 0 leaked pixels on mismatched surface\n");
			}
		}
	}

	/* 4) resetHistory clears ready_valid and discards pre-cut in-flight answer */
	p.resetHistory = 1;
	async.frames_since_launch = 4;
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	if (async.ready_valid) {
		printf("FAIL async resetHistory: ready_valid stayed set\n");
		failures++;
	}
	if (async.inflight_value) {
		HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, async.inflight_value + 1, ev);
		WaitForSingleObject(ev, 5000);
		CloseHandle(ev);
	}
	p.resetHistory = 0;
	/* Next frame harvests & starts clean */
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	printf("ok   async resetHistory: cleared stale edit and reset cleanly\n");

	/* 5) FSR 3.1 async direct UAV in UNORDERED_ACCESS and PIXEL_COMPUTE_READ */
	upscaler = "FSR 3.1";
	uint32_t states[2] = { 1u << 1, (1u << 3) | (1u << 2) };
	int fsr_launched = 0;
	for (int si = 0; si < 2; si++) {
		D3D12_RESOURCE_STATES held = ffx_state(states[si]);
		ID3D12Resource *fout = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, out_w, out_h, texel, fill_colour, &how,
						  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, held);
		ffxContext ctx = ffx_make(FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE);
		struct ffx_dispatch_upscale d = ffx_upscale(tex, moving, fout, states[si], 1);
		d.render_size = (struct ffx_dimensions){ out_w, out_h };
		d.upscale_size = (struct ffx_dimensions){ out_w, out_h };
		async.frames_since_launch = 4;
		if (async.inflight_value) {
			HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
			ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, async.inflight_value + 1, ev);
			WaitForSingleObject(ev, 5000);
			CloseHandle(ev);
		}
		ffxDispatch(&ctx, &d.header);
		if (submit()) return 1;
		if (async.inflight_value) fsr_launched++;
		if (async.inflight_value) {
			HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
			ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, async.inflight_value + 1, ev);
			WaitForSingleObject(ev, 5000);
			CloseHandle(ev);
		}
		ffxDispatch(&ctx, &d.header);
		if (submit()) return 1;
		if (async.inflight_value) {
			HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
			ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, async.inflight_value + 1, ev);
			WaitForSingleObject(ev, 5000);
			CloseHandle(ev);
		}
		ffxDestroyContext(&ctx, NULL);
		ID3D12Resource_Release(fout);
	}
	if (fsr_launched != 2) {
		printf("FAIL async FSR 3.1 direct UAV: launched %d/2\n", fsr_launched);
		failures++;
	} else {
		printf("ok   async FSR 3.1 direct UAV (UNORDERED_ACCESS + PIXEL_COMPUTE_READ)\n");
	}

	/* 6) Bounded async_max_lag wait: launch (0), carry (1), wait+harvest (2), clean re-launch (3) */
	upscaler = "XeSS";
	xess.output = (xess_2d_t){ out_w, out_h };
	xess.velocity[0] = xess.velocity[1] = 0.5f;
	xess.flags = 0;
	config.async_cadence = 1;
	config.async_max_lag = 2;
	async.bounded_waits = 0;
	async.wait_queued = 0;
	async.harvested_value = 0;
	async.frames_since_launch = 10;
	stand.delay_ms = 120;
	/* Frame 0: non-blocking launch */
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	uint64_t lv = async.inflight_value;
	if (!lv) {
		printf("FAIL async_max_lag: frame 0 did not launch (hello=%ld broken=%ld nr_broken=%d inflight=%llu said=%s)\n",
		       cut.hello, cut.broken, nr.broken, (unsigned long long)async.inflight_value, cut.said);
		failures++;
	}
	/* Frame 1: carried non-blocking (frames_since_launch == 1 < 2) */
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	/* Frame 2: bounded wait (frames_since_launch == 2 >= 2), waits for V+1 and harvests */
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	if (async.bounded_waits < 1 || async.harvested_value != lv) {
		printf("FAIL async_max_lag: waits=%llu harvested_value=%llu expected=%llu\n",
		       (unsigned long long)async.bounded_waits, (unsigned long long)async.harvested_value,
		       (unsigned long long)lv);
		failures++;
	}
	/* Frame 3: sees lv completed and launches next frame cleanly without duplicate harvest */
	uint64_t h_before = async.harvested;
	stand.delay_ms = 0;
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	if (async.harvested != h_before) {
		printf("FAIL async_max_lag: duplicate harvest after bounded wait (%llu -> %llu)\n",
		       (unsigned long long)h_before, (unsigned long long)async.harvested);
		failures++;
	} else {
		printf("ok   async bounded max_lag wait: waits=%llu, no duplicate harvest\n",
		       (unsigned long long)async.bounded_waits);
	}
	if (async.inflight_value) {
		HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, async.inflight_value + 1, ev);
		WaitForSingleObject(ev, 5000);
		CloseHandle(ev);
	}

	/* 7) Discarded unexecuted launch list cleans up async.inflight_value via drop_handover
	 * (run last because nr_xess_split disables further cuts after an unexecuted Reset). */
	async.frames_since_launch = 4;
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	if (async.inflight_value) {
		HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, async.inflight_value + 1, ev);
		WaitForSingleObject(ev, 5000);
		CloseHandle(ev);
	}
	async.inflight_value = 0;
	async.frames_since_launch = 4;
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	uint64_t pending_v = async.inflight_value;
	ID3D12GraphicsCommandList_Close(gpu.list);
	ID3D12CommandAllocator_Reset(gpu.allocator);
	ID3D12GraphicsCommandList_Reset(gpu.list, gpu.allocator, NULL);
	if (!pending_v || async.inflight_value != 0) {
		printf("FAIL async drop_handover: pending=%llu after_reset=%llu\n",
		       (unsigned long long)pending_v, (unsigned long long)async.inflight_value);
		failures++;
	} else {
		printf("ok   async drop_handover: discarded launch cleared inflight_value cleanly\n");
	}

	/* Reset back to sync cleanly */
	config.async_cadence = 0;
	config.async_max_lag = 3;
	after_upscale(gpu.list, &p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, (D3D12_RESOURCE_STATES)-1, 0);
	if (submit()) return 1;
	stand.shrunk_bytes = 0;
	stand.delay_ms = 0;
	daemon_settings_gone();
	ID3D12Resource_Release(rb_after);
	ID3D12Resource_Release(rb_orig);
	ID3D12Resource_Release(out2);
	ID3D12Resource_Release(out);
	ID3D12Resource_Release(tex);
	return failures != 0;
}

static int run_ffx_custom(void)
{
	int failures = 0;
	static const struct { const wchar_t *path; const char *name; } folders[] = {
		{ L"C:\\Games\\Game\\OptiScaler\\custom\\xmxsr\\ffx\\amd_fidelityfx_upscaler_dx12.dll", "xmxsr" },
		{ L"D:\\G\\OptiScaler\\CUSTOM\\My Upscaler\\FFX\\any.dll", "My Upscaler" },
		{ L"C:\\custom\\x\\ffx\\a.dll", "x" },
		{ L"C:\\Games\\Game\\amd_fidelityfx_dx12.dll", NULL },
		{ L"C:\\Games\\Game\\OptiScaler\\custom\\xmxsr\\ffx_vk\\a.dll", NULL },
		{ L"C:\\Games\\customs\\xmxsr\\ffx\\a.dll", NULL },
		{ L"C:\\custom\\ffx\\a.dll", NULL },
	};
	for (size_t i = 0; i < sizeof folders / sizeof folders[0]; i++) {
		custom_name[0] = '\0';
		int found = custom_folder(folders[i].path);
		if (found != (folders[i].name != NULL) || (found && strcmp(custom_name, folders[i].name))) {
			printf("FAIL OptiScaler's custom upscaler: %ls read as %s\n", folders[i].path,
			       found ? custom_name : "no custom upscaler's");
			failures++;
		}
	}
	wchar_t exe[MAX_PATH], custom[MAX_PATH], folder[MAX_PATH + 16], built[MAX_PATH + 32], stand_in[MAX_PATH + 32];
	DWORD length = GetModuleFileNameW(NULL, exe, MAX_PATH);
	wchar_t *slash = length && length < MAX_PATH - 64 ? wcsrchr(exe, L'\\') : NULL;
	if (!slash) {
		printf("FAIL OptiScaler's custom upscaler: this test's own path\n");
		return 1;
	}
	*slash = L'\0';
	_snwprintf(built, MAX_PATH + 32, L"%ls\\amd_fidelityfx_dx12.dll", exe);
	_snwprintf(stand_in, MAX_PATH + 32, L"%ls\\test_ffx_original.dll", exe);
	/* <here>\optiscaler-custom\OptiScaler\custom, OptiScaler v10's custom root beside its files */
	static const wchar_t *const levels[] = { L"optiscaler-custom", L"OptiScaler", L"custom" };
	_snwprintf(custom, MAX_PATH, L"%ls", exe);
	for (int i = 0; i < 3; i++) {
		size_t at = wcslen(custom);
		_snwprintf(custom + at, MAX_PATH - at, L"\\%ls", levels[i]);
		CreateDirectoryW(custom, NULL);
	}
	_snwprintf(folder, MAX_PATH + 16, L"%ls\\xmxsr", custom);
	CreateDirectoryW(folder, NULL);
	_snwprintf(folder, MAX_PATH + 16, L"%ls\\xmxsr\\ffx", custom);
	CreateDirectoryW(folder, NULL);
	wchar_t path[MAX_PATH + 64], log_file[MAX_PATH + 32];
	_snwprintf(path, MAX_PATH + 64, L"%ls\\amd_fidelityfx_upscaler_dx12.dll", folder);
	int placed = CopyFileW(built, path, FALSE);
	_snwprintf(path, MAX_PATH + 64, L"%ls\\amd_fidelityfx_upscaler_dx12_nr_orig.dll", folder);
	placed = placed && CopyFileW(stand_in, path, FALSE);
	_snwprintf(path, MAX_PATH + 64, L"%ls\\test_ffx_own.txt", folder);
	placed = placed && write_file(path, "a file of the custom upscaler's own\n");
	_snwprintf(path, MAX_PATH + 64, L"%ls\\nr-xess.txt", folder);
	placed = placed && write_file(path, "enabled=0\n");
	_snwprintf(log_file, MAX_PATH + 32, L"%ls\\nr-xess.log", folder);
	DeleteFileW(log_file);
	if (!placed) {
		printf("FAIL OptiScaler's custom upscaler: cannot place amd_fidelityfx_dx12.dll and test_ffx_original.dll "
		       "from beside this test in %ls (error %lu)\n", folder, GetLastError());
		return 1;
	}
	SetEnvironmentVariableW(L"NR_MENU", L"0");   /* no panel in a test */
	_snwprintf(path, MAX_PATH + 64, L"%ls\\amd_fidelityfx_upscaler_dx12.dll", folder);
	HMODULE nr_dll = LoadLibraryExW(path, NULL, 0);
	HMODULE original = GetModuleHandleW(L"amd_fidelityfx_upscaler_dx12_nr_orig.dll");
	test_ffx_seen_fn seen_by = original
		? (test_ffx_seen_fn)(void *)GetProcAddress(original, "test_ffx_original_seen") : NULL;
	ffx_create_fn create = NULL;
	ffx_destroy_fn destroy = NULL;
	ffx_configure_fn configure = NULL;
	ffx_query_fn query = NULL;
	ffx_dispatch_fn dispatch = NULL;
	opti_plugin_init_fn plugin_init = NULL;
	if (nr_dll) {
		create = (ffx_create_fn)(void *)GetProcAddress(nr_dll, "ffxCreateContext");
		destroy = (ffx_destroy_fn)(void *)GetProcAddress(nr_dll, "ffxDestroyContext");
		configure = (ffx_configure_fn)(void *)GetProcAddress(nr_dll, "ffxConfigure");
		query = (ffx_query_fn)(void *)GetProcAddress(nr_dll, "ffxQuery");
		dispatch = (ffx_dispatch_fn)(void *)GetProcAddress(nr_dll, "ffxDispatch");
		plugin_init = (opti_plugin_init_fn)(void *)GetProcAddress(nr_dll, "OptiPluginInit");
	}
	if (!nr_dll || !seen_by || !create || !destroy || !configure || !query || !dispatch || !plugin_init) {
		printf("FAIL OptiScaler's custom upscaler: NR's DLL %s, the stand-in %s, exports %d %d %d %d %d %d\n",
		       nr_dll ? "loaded" : "not loaded", seen_by ? "behind it" : "not behind it", !!create, !!destroy,
		       !!configure, !!query, !!dispatch, !!plugin_init);
		return 1;
	}
	/* every export is NR's own, not one forwarded to the stand-in's */
	void *exports[] = { (void *)create, (void *)destroy, (void *)configure, (void *)query, (void *)dispatch,
			    (void *)plugin_init };
	for (int i = 0; i < 6; i++) {
		HMODULE owner = NULL;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				   (LPCWSTR)exports[i], &owner);
		if (owner != nr_dll && failures++ < 3)
			printf("FAIL OptiScaler's custom upscaler: export %d is not in NR's DLL\n", i);
	}
	const struct test_ffx_seen *saw = seen_by();
	/* the versions, as OptiScaler asks: the count first, then the ids and names */
	struct {
		ffxApiHeader header;
		uint64_t create_type;
		void *device;
		uint64_t *count, *ids;
		const char **names;
	} versions = { { 4u, NULL }, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, NULL, NULL, NULL, NULL };
	uint64_t count = 0, id = 0;
	const char *version = NULL;
	versions.count = &count;
	ffxReturnCode_t asked = query(NULL, &versions.header);
	versions.ids = &id;
	versions.names = &version;
	asked |= count == 1 ? query(NULL, &versions.header) : 1u;
	if (asked != FFX_API_RETURN_OK || count != 1 || id != TEST_FFX_VERSION_ID || !version
	    || strcmp(version, TEST_FFX_VERSION_NAME) || saw->query != 2 || saw->query_desc != &versions.header) {
		printf("FAIL OptiScaler's custom upscaler: the versions came back as %llu, %llx, %s (the stand-in asked %d "
		       "times)\n", (unsigned long long)count, (unsigned long long)id, version ? version : "none", saw->query);
		failures++;
	}
	/* the context, from OptiScaler's chain */
	struct { ffxApiHeader header; uint64_t version; } override = { { 5u, NULL }, TEST_FFX_VERSION_ID };
	struct { ffxApiHeader header; void *device; } backend = { { 0x2u, &override.header }, gpu.device };
	struct ffx_create_upscale upscale = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.header },
					      FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE, { IN_W, IN_H }, { IN_W, IN_H }, NULL };
	ffxContext context = NULL;
	ffxReturnCode_t made = create(&context, &upscale.header, NULL);
	ffxApiHeader configured = { 0x00010002u, NULL };
	ffxReturnCode_t set = configure(&context, &configured);
	struct ffx_dispatch_upscale d = { .header = { FFX_API_DISPATCH_DESC_TYPE_UPSCALE, NULL },
		.render_size = { IN_W, IN_H }, .upscale_size = { IN_W, IN_H }, .motion_scale = { 1, 1 },
		.pre_exposure = 1 };
	ffxReturnCode_t dispatched = dispatch(&context, &d.header);
	int api = 0, plugin = 0;
	bool taken = plugin_init(&api, &plugin);
	ffxContext was = context;
	ffxReturnCode_t gone = destroy(&context, NULL);
	if (made || set || dispatched || gone || was != TEST_FFX_CONTEXT || context || !taken
	    || saw->create != 1 || saw->create_desc != &upscale.header || saw->configure != 1
	    || saw->configure_desc != &configured || saw->dispatch != 1 || saw->dispatch_desc != &d.header
	    || saw->dispatch_context != TEST_FFX_CONTEXT || saw->plugin != 1 || saw->api != &api
	    || saw->plugin_handle != &plugin || saw->destroy != 1 || saw->destroy_context != TEST_FFX_CONTEXT) {
		printf("FAIL OptiScaler's custom upscaler: the stand-in saw create %d (%s), configure %d, dispatch %d (%s), "
		       "plugin %d (%s), destroy %d; returned %u %u %u %u\n", saw->create,
		       saw->create_desc == &upscale.header ? "the chain" : "another", saw->configure, saw->dispatch,
		       saw->dispatch_desc == &d.header ? "the description" : "another", saw->plugin,
		       taken ? "taken" : "declined", saw->destroy, made, set, dispatched, gone);
		failures++;
	}
	if (!saw->own_file || !saw->beside_standard_name) {
		printf("FAIL OptiScaler's custom upscaler: the stand-in at %ls found %s, and %s the standard name\n",
		       saw->self, saw->own_file ? "its own file" : "no file of its own",
		       saw->beside_standard_name ? "is beside" : "is not beside");
		failures++;
	}
	static char said[16384];
	if (!read_text(log_file, said, sizeof said)) {
		printf("FAIL OptiScaler's custom upscaler: no %ls\n", log_file);
		failures++;
	} else {
		failures += lacks(said, "NR in front of xmxsr, OptiScaler's custom upscaler "
				  "(amd_fidelityfx_upscaler_dx12_nr_orig.dll)", "its log");
		failures += lacks(said, "xmxsr upscale context", "its log");
		failures += lacks(said, "handed to xmxsr's own OptiPluginInit, which took it", "its log");
	}
	/* NR's alone in a custom upscaler's folder: no load, and a log that says what goes beside it */
	_snwprintf(folder, MAX_PATH + 16, L"%ls\\lone", custom);
	CreateDirectoryW(folder, NULL);
	_snwprintf(folder, MAX_PATH + 16, L"%ls\\lone\\ffx", custom);
	CreateDirectoryW(folder, NULL);
	_snwprintf(path, MAX_PATH + 64, L"%ls\\amd_fidelityfx_upscaler_dx12.dll", folder);
	_snwprintf(log_file, MAX_PATH + 32, L"%ls\\nr-xess.log", folder);
	DeleteFileW(log_file);
	HMODULE lone = CopyFileW(built, path, FALSE) ? LoadLibraryExW(path, NULL, 0) : NULL;
	DWORD refused = lone ? 0 : GetLastError();
	if (lone || refused != ERROR_DLL_INIT_FAILED || !read_text(log_file, said, sizeof said)) {
		printf("FAIL OptiScaler's custom upscaler: NR's DLL alone %s (error %lu)\n",
		       lone ? "loaded" : "did not load", refused);
		failures++;
	} else {
		failures += lacks(said, "cannot load amd_fidelityfx_upscaler_dx12_nr_orig.dll beside this one", "the lone log");
		failures += lacks(said, "lone is unavailable: in a custom upscaler's folder NR's DLL takes the upscaler's "
				  "name", "the lone log");
	}
	printf("%s OptiScaler's custom upscaler: NR's DLL loaded as OptiScaler loads custom\\xmxsr\\ffx, every call "
	       "handed on, the versions and the plugin API too, the upscaler's own file found beside it; alone, "
	       "refused with its reason\n", failures ? "FAIL" : "ok  ");
	return failures != 0;
}

/* With Install NR's environment, a missing pipe must send the worker straight
 * to start_daemon(), even on the very first HELLO. No process is launched here. */
static int test_missing_pipe(void)
{
	char saved[sizeof config.pipe];
	memcpy(saved, config.pipe, sizeof saved);
	snprintf(config.pipe, sizeof config.pipe, "\\\\.\\pipe\\nr-test-missing-%lu", GetCurrentProcessId());
	struct nr_gpu_packet packet = { .version = NR_GPU_D3D12_VERSION, .action = NR_GPU_HELLO, .session = 1 };
	struct nr_gpu_reply reply;
	env_count = 1;
	ULONGLONG start = GetTickCount64();
	int ok = exchange_rpc(&packet, &reply);
	DWORD error = GetLastError();
	ULONGLONG elapsed = GetTickCount64() - start;
	env_count = 0;
	memcpy(config.pipe, saved, sizeof saved);
	int failed = ok || error != ERROR_FILE_NOT_FOUND || elapsed >= 1000;
	printf("%s autostart HELLO with no pipe: %llu ms, error %lu\n", failed ? "FAIL" : "ok  ", elapsed, error);
	return failed;
}

/* nr-env.txt's lines that reach the engine inside the game's process: all of its own flags, and none
 * that say where things are or are another's. Setup's "Measure how much NR changes each frame" was
 * among those it did not hear. */
static int run_inproc_env(void)
{
	static const wchar_t *const heard[] = {
		L"NR_CHANGE_METRIC", L"NR_WIDE_E4M3", L"NR_C32_BY_COLUMN", L"NR_BATCH_FFN", L"NR_QKV_EPILOGUE",
		L"NR_WINDOW_MERGED", L"NR_RAW_PREVIOUS", L"NR_HISTORY_SWAP", L"NR_FOLLOW_IN_COMPOSE", L"NR_ONE_SUBMIT",
		L"NR_FRAME_C", L"NR_FUSE_FFN", L"NR_FRAME_MODE", L"NR_SKIP_SHAPE_CHECK", L"NR_DX12_CUT_TEST",
		L"NR_PRESET", L"NR_SCRATCH_ARENA", L"XMX_OPENCL", L"XMX_PREFER_TILED", L"XMX_CL_IMAGE",
	};
	static const wchar_t *const kept_out[] = {
		L"NR_ROOT", L"NR_SETTINGS", L"NR_PYTHON", L"NR_DAEMON", L"NR_DAEMON_NATIVE", L"NR_LAYER_LOG",
		L"NR_LAYER_SPAWN", L"NR_GPU_IMAGE", L"NR_GAME_EXE", L"NR_REAL_VULKAN", L"VK_LAYER_PATH", L"PATH",
	};
	int failures = 0;
	for (size_t i = 0; i < sizeof heard / sizeof *heard; i++)
		if (!inproc_env_allowed(heard[i]) && ++failures) printf("FAIL in-process: %ls does not reach the engine\n", heard[i]);
	for (size_t i = 0; i < sizeof kept_out / sizeof *kept_out; i++)
		if (inproc_env_allowed(kept_out[i]) && ++failures) printf("FAIL in-process: %ls is put into the game's environment\n", kept_out[i]);
	printf("%s in-process: the engine's own lines of nr-env.txt reach it, and no others\n", failures ? "FAIL" : "ok  ");
	return failures != 0;
}

/* An in-process engine that answers so many requests and then has no GPU any more. */
static int engine_left;

static int engine_until_lost(nr_inproc_engine *engine, const struct nr_gpu_packet *packet, struct nr_gpu_reply *reply)
{
	(void)engine;
	memset(reply, 0, sizeof *reply);
	reply->session_low = (uint32_t)packet->session;
	reply->status = engine_left > 0 ? NR_GPU_SUCCESS : NR_GPU_FAILURE;
	return engine_left-- > 0;
}

/* The engine loses the GPU: it is asked nothing more, its session's RELEASE is no daemon's business,
 * and the next HELLO goes to the daemon's pipe, where the proxy starts one. Kept, it took a session
 * every 5 s and failed its first frame, until the game was closed. */
static int run_inproc_lost(void)
{
	char pipe[sizeof config.pipe];
	int lines = env_count;
	memcpy(pipe, config.pipe, sizeof pipe);
	snprintf(config.pipe, sizeof config.pipe, "\\\\.\\pipe\\nr-test-lost-%lu", GetCurrentProcessId());
	env_count = 1;          /* a launcher's: a HELLO at a pipe nobody has is answered at once */
	config.inproc = 1;
	inproc.engine = (nr_inproc_engine *)&engine_left;
	inproc.exchange = engine_until_lost;
	engine_left = 2;
	struct nr_gpu_packet packet = { .action = NR_GPU_HELLO, .session = 77 };
	struct nr_gpu_reply reply;
	int hello = exchange_rpc(&packet, &reply) && reply.status == NR_GPU_SUCCESS;
	packet.action = NR_GPU_FRAME;
	int frame = exchange_rpc(&packet, &reply) && reply.status == NR_GPU_SUCCESS;
	int lost = !exchange_rpc(&packet, &reply), dropped = !inproc.engine && inproc.failed;
	ULONGLONG started = GetTickCount64();
	packet.action = NR_GPU_RELEASE;
	int release = !exchange_rpc(&packet, &reply);
	packet.action = NR_GPU_HELLO;
	packet.session = 78;
	int next = !exchange_rpc(&packet, &reply) && engine_left == -1;
	ULONGLONG took = GetTickCount64() - started;
	memset(&inproc, 0, sizeof inproc);
	config.inproc = 0;
	env_count = lines;
	memcpy(config.pipe, pipe, sizeof pipe);
	int failed = !hello || !frame || !lost || !dropped || !release || !next || took > 1000;
	printf("%s in-process: after the GPU is lost the engine is asked nothing more, and a daemon is (%d%d%d%d%d%d, %llu ms)\n",
	       failed ? "FAIL" : "ok  ", hello, frame, lost, dropped, release, next, took);
	return failed;
}

#include "test_xess_watch.h"

int main(int argc, char **argv)
{
	config.prime = 0;   /* every case but run_prime's waits for its first frame, as each case expects */
	if (test_missing_pipe()) return 1;
	_snwprintf(log_path, MAX_PATH + 16, L"test_nr_xess.log");
	build_tables();
	nr_split_set_log(say_line);
	config.cut = CARRY;                 /* mode=carry first, then before and after XeSS */
	real_execute = stub_execute;
	real_init = stub_init;
	real_create_context = stub_create;
	real_destroy_context = stub_destroy;
	if (argc > 1) {
		snprintf(config.pipe, sizeof config.pipe, "%s", argv[1]);
		exchange = exchange_pipe;
	} else {
		exchange = brighten;
	}
	/* A stand-in never sets `last_answer_us`, so its frames must read as "not reported". The
	 * variable is a module static (this file includes nr_xess.c), and with a pipe argument the
	 * real exchange has already run by the time a stand-in is installed - leaving its time behind
	 * for the first stand-in frame to inherit. */
	InterlockedExchange64(&last_answer_us, 0);
	if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&gpu.device))) {
		printf("FAIL: no D3D12 device\n");
		return 1;
	}
	D3D12_COMMAND_QUEUE_DESC queue = { .Type = D3D12_COMMAND_LIST_TYPE_DIRECT };
	ID3D12Device_CreateCommandQueue(gpu.device, &queue, &IID_ID3D12CommandQueue, (void **)&gpu.queue);
	ID3D12Device_CreateCommandAllocator(gpu.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
					    &IID_ID3D12CommandAllocator, (void **)&gpu.allocator);
	ID3D12Device_CreateCommandList(gpu.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator, NULL,
				       &IID_ID3D12GraphicsCommandList, (void **)&gpu.list);
	ID3D12Device_CreateFence(gpu.device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&gpu.fence);
	gpu.event = CreateEventW(NULL, FALSE, FALSE, NULL);

	if (argc >= 3 && !strcmp(argv[1], "--inproc")) {
		config.inproc = 1;
		snprintf(config.inproc_root, sizeof config.inproc_root, "%s", argv[2]);
		/* as nr-env.txt has them: a flag of the engine's own, and its log */
		wchar_t engine_log[MAX_PATH];
		GetFullPathNameW(L"test_nr_xess_inproc.log", MAX_PATH, engine_log, NULL);
		DeleteFileW(engine_log);
		wcscpy(env_lines[0].name, L"NR_CHANGE_METRIC");
		wcscpy(env_lines[0].value, L"1");
		wcscpy(env_lines[1].name, L"NR_LAYER_LOG");
		wcscpy(env_lines[1].value, engine_log);
		env_count = 2;
		nr.device = gpu.device;
		struct nr_gpu_d3d12 s;
		HRESULT hr = nr_gpu_d3d12_open(&s, gpu.device, 384, 256, 37, new_session(), 1);
		if (FAILED(hr)) {
			printf("FAIL inproc: nr_gpu_d3d12_open 0x%08lx\n", (unsigned long)hr);
			return 1;
		}
		struct nr_gpu_packet pkt;
		struct nr_gpu_reply rep;
		nr_gpu_d3d12_packet(&s, NR_GPU_HELLO, 0, &pkt);
		if (!exchange_rpc(&pkt, &rep) || rep.status != NR_GPU_SUCCESS || !inproc.engine) {
			printf("FAIL inproc: HELLO failed (status=%u eng=%p)\n", rep.status, (void *)inproc.engine);
			nr_gpu_d3d12_close(&s);
			inproc_shutdown();
			return 1;
		}
		uint64_t v = nr_gpu_d3d12_next(&s);
		ID3D12CommandQueue_Signal(gpu.queue, s.fence, v);
		nr_gpu_d3d12_packet(&s, NR_GPU_FRAME, v, &pkt);
		nr_gpu_d3d12_tell_reset(&pkt, 1);
		if (!exchange_rpc(&pkt, &rep) || rep.status != NR_GPU_SUCCESS) {
			printf("FAIL inproc: FRAME failed (status=%u)\n", rep.status);
			nr_gpu_d3d12_close(&s);
			inproc_shutdown();
			return 1;
		}
		ID3D12Resource *rb = make_buffer(D3D12_HEAP_TYPE_READBACK, sizeof(struct nr_gpu_stamp),
						 D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, rb, 0, s.output, s.bytes, sizeof(struct nr_gpu_stamp));
		if (submit()) {
			ID3D12Resource_Release(rb);
			nr_gpu_d3d12_close(&s);
			inproc_shutdown();
			return 1;
		}
		struct nr_gpu_stamp stamp;
		memset(&stamp, 0, sizeof stamp);
		void *mapped = NULL;
		if (SUCCEEDED(ID3D12Resource_Map(rb, 0, NULL, &mapped)) && mapped) {
			memcpy(&stamp, mapped, sizeof stamp);
			ID3D12Resource_Unmap(rb, 0, NULL);
		}
		ID3D12Resource_Release(rb);
		int stamped = nr_gpu_d3d12_answered(&stamp, v);
		nr_gpu_d3d12_packet(&s, NR_GPU_RELEASE, 0, &pkt);
		int rel_ok = exchange_rpc(&pkt, &rep) && rep.status == NR_GPU_SUCCESS;
		nr_gpu_d3d12_close(&s);
		inproc_shutdown();
		if (!stamped || !rel_ok) {
			printf("FAIL inproc: stamped=%d rel_ok=%d\n", stamped, rel_ok);
			return 1;
		}
		static char text[65536];
		FILE *file = _wfopen(engine_log, L"rb");
		size_t length = file ? fread(text, 1, sizeof text - 1, file) : 0;
		if (file) fclose(file);
		text[length] = '\0';
		int measured = strstr(text, "change ") && !strstr(text, "change off"), checked = strstr(text, "matrix shape: ") != NULL;
		const char *backend = getenv("XMX_OPENCL");
		int told = !backend || !strcmp(backend, "0") || strstr(text, "libxmx: ");
		if (!measured || !checked || !told) {
			printf("FAIL inproc: %s%s%s\n", measured ? "" : "NR_CHANGE_METRIC did not reach the engine; ",
			       checked ? "" : "the GPU was not checked before the engine was made; ",
			       told ? "" : "libxmx's own lines are not in the log");
			return 1;
		}
		printf("ok   in-process D3D12 HELLO/FRAME/RELEASE round-trip (%s)\n", inproc.device_name);
		printf("all passed\n");
		return 0;
	}
	/* The edit cache asked before the cut has made anything, as with `cache=2` from the start
	 * (Install NR writes it): the first execute read the GPU's marker before there was one, and
	 * the replay crashed on it (11-15). */
	config.cache = 2;
	uint32_t first_interval = cache_interval();
	config.cache = 0;
	printf("%s the edit cache before the cut has made its marker: an interval of %u\n",
	       first_interval == 2 ? "ok  " : "FAIL", first_interval);
	int failed = first_interval != 2;
	failed += run_inproc_env();
	failed += run_inproc_lost();
	failed += run_watch();
	failed += run(DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", 1, 0, 0, NULL, NULL,
		      NULL, NULL, NULL, NULL, NULL);
	failed += run(DXGI_FORMAT_R11G11B10_FLOAT, "R11G11B10_FLOAT", 1, 0, 0, NULL, NULL, NULL, NULL, NULL,
		      NULL, NULL);
	failed += run(DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT, strength 0", 0, 0, 0, NULL,
		      NULL, NULL, NULL, NULL, NULL, NULL);
	if (argc > 1) {
		printf(failed ? "FAILED\n" : "all passed\n");
		return failed != 0;
	}

	xess_d3d12_init_params_t init = { .outputResolution = { MOTION_W, MOTION_H },
					  .initFlags = XESS_INIT_FLAG_HIGH_RES_MV };
	xessD3D12Init((xess_context_handle_t)1, &init);
	exchange = spot;
	InterlockedExchange64(&last_answer_us, 0);   /* see above: a stand-in reports nothing */
	/* fill_motion reads six: the block's corners are left zero, for vectors everywhere */
	float rest[6] = { 0, 0 }, uniform[6] = { 6, -4 };             /* texels: (3, -2) pixels */
	float block[6] = { 20, 0, BLOCK_X0, BLOCK_Y0, BLOCK_X1, BLOCK_Y1 }; /* 10 pixels, in it only */
	ID3D12Resource *none = texture(DXGI_FORMAT_R16G16_FLOAT, MOTION_W, MOTION_H, 4, fill_motion, rest);
	ID3D12Resource *moving = texture(DXGI_FORMAT_R16G16_FLOAT, MOTION_W, MOTION_H, 4, fill_motion, uniform);
	ID3D12Resource *moving4 = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, MOTION_W, MOTION_H, 8, fill_motion4, uniform);
	ID3D12Resource *moving_as = texture(DXGI_FORMAT_R16G16_TYPELESS, MOTION_W, MOTION_H, 4, fill_motion, uniform);
	ID3D12Resource *moving4_as = texture(DXGI_FORMAT_R16G16B16A16_TYPELESS, MOTION_W, MOTION_H, 8, fill_motion4, uniform);
	ID3D12Resource *partly = texture(DXGI_FORMAT_R16G16_FLOAT, MOTION_W, MOTION_H, 4, fill_motion, block);
	float half_left[2] = { 0.5f, 0 };
	failed += run(DXGI_FORMAT_R16G16B16A16_FLOAT, "motion (3, -2), the picture with it", 1, 3, -2,
		      moving, moving, uniform, uniform, NULL, NULL, moved_uniformly);
	/* The second execute captured too, with the first frame's tracker: the daemon is told
	 * each pixel's offset back to the first frame NR was given, (3, -2) where it is known. */
	for (ULONGLONG until = GetTickCount64() + 5000; GetTickCount64() < until && !motion_known; Sleep(5)) {}
	for (ULONGLONG until = GetTickCount64() + 5000; GetTickCount64() < until && nr.capture; Sleep(5)) {}
	double mean_x = motion_known ? motion_sum[0] / motion_known : 0;
	double mean_y = motion_known ? motion_sum[1] / motion_known : 0;
	int told = motion_known > IN_W * IN_H / 2 && fabs(mean_x - 3) < 1e-6 && fabs(mean_y + 2) < 1e-6;
	printf("%s the daemon is told the motion: (%.3f, %.3f) over %zu pixels\n", told ? "ok  " : "FAIL",
	       mean_x, mean_y, motion_known);
	failed += !told;
	failed += run(DXGI_FORMAT_R16G16B16A16_FLOAT, "jitter (0.5, 0) then (0, 0)", 1, 0, 0, none, none,
		      rest, rest, half_left, rest, jittered);
	failed += run(DXGI_FORMAT_R16G16B16A16_FLOAT, "vectors claiming a move the picture did not make",
		      1, 0, 0, none, partly, rest, block, NULL, NULL, claimed);
	failed += run_fade(none);
	failed += run_uncovered();
	failed += run_rise(none);
	failed += run_record(moving, "R16G16_FLOAT");
	failed += run_record(moving4, "R16G16B16A16_FLOAT");
	failed += run_record(moving_as, "R16G16_TYPELESS");
	failed += run_carry_display();
	failed += run_light();

	/* mode=cut, with the stand-in for the daemon on a queue of its own */
	config.cut = BEFORE;
	exchange_gpu = stand_in_gpu;
	D3D12_COMMAND_QUEUE_DESC other = { .Type = D3D12_COMMAND_LIST_TYPE_DIRECT };
	ID3D12Device_CreateCommandQueue(gpu.device, &other, &IID_ID3D12CommandQueue, (void **)&stand.queue);
	ID3D12Device_CreateCommandAllocator(gpu.device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
					    (void **)&stand.allocator);
	ID3D12Device_CreateCommandList(gpu.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, stand.allocator, NULL,
				       &IID_ID3D12GraphicsCommandList, (void **)&stand.list);
	ID3D12GraphicsCommandList_Close(stand.list);
	stand.upload = make_buffer(D3D12_HEAP_TYPE_UPLOAD, sizeof stand.answer + 16, D3D12_RESOURCE_FLAG_NONE,
				   D3D12_RESOURCE_STATE_GENERIC_READ);
	failed += run_split();
	failed += run_split_heaps();
	failed += run_cut(DXGI_FORMAT_R16G16B16A16_FLOAT, "cut, R16G16B16A16_FLOAT", 1, 0);
	failed += run_cut(DXGI_FORMAT_R11G11B10_FLOAT, "cut, R11G11B10_FLOAT", 1, 0);
	failed += run_cut(DXGI_FORMAT_R16G16B16A16_FLOAT, "cut, strength 0", 0, 0);
	failed += run_cut(DXGI_FORMAT_R16G16B16A16_FLOAT, "cut, declined by the daemon", 1, 1);
	failed += run_cut(DXGI_FORMAT_R10G10B10A2_UNORM, "cut, R10G10B10A2_UNORM", 1, 0);
	/* a display picture, 8 bits a channel: its own bytes to NR, the answer's back */
	failed += run_cut(DXGI_FORMAT_R8G8B8A8_UNORM, "cut, R8G8B8A8_UNORM", 1, 0);
	failed += run_cut(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "cut, B8G8R8A8_UNORM_SRGB", 1, 0);
	failed += run_cut(DXGI_FORMAT_R8G8B8A8_UNORM, "cut, R8G8B8A8_UNORM, strength 0.5", 0.5f, 0);
	failed += run_cut(DXGI_FORMAT_R8G8B8A8_UNORM, "cut, R8G8B8A8_UNORM, strength 0", 0, 0);
	failed += run_cut(DXGI_FORMAT_B8G8R8A8_UNORM, "cut, B8G8R8A8_UNORM, declined by the daemon", 1, 1);
	failed += run_cut_motion(moving, "cut, motion");
	failed += run_cut_motion(moving4, "cut, motion in R16G16B16A16_FLOAT");
	failed += run_cut_motion(moving_as, "cut, motion in R16G16_TYPELESS");
	failed += run_cut_motion(moving4_as, "cut, motion in R16G16B16A16_TYPELESS");
	failed += run_cut_motion_edge();
	if (FAILED(ID3D12Device_GetDeviceRemovedReason(gpu.device))) {
		printf("FAILED: the tests after this one need the device\n");
		return 1;
	}
	xessD3D12Init((xess_context_handle_t)1, &init);
	config.cut = AFTER;
	failed += run_after(DXGI_FORMAT_R16G16B16A16_FLOAT, "after XeSS, R16G16B16A16_FLOAT");
	failed += run_after(DXGI_FORMAT_R11G11B10_FLOAT, "after XeSS, R11G11B10_FLOAT");
	failed += run_after(DXGI_FORMAT_R10G10B10A2_UNORM, "after XeSS, R10G10B10A2_UNORM");
	failed += run_after(DXGI_FORMAT_R8G8B8A8_UNORM, "after XeSS, R8G8B8A8_UNORM");
	failed += run_after(DXGI_FORMAT_B8G8R8A8_UNORM, "after XeSS, B8G8R8A8_UNORM");
	failed += run_after(DXGI_FORMAT_R8G8B8A8_TYPELESS, "after XeSS, R8G8B8A8_TYPELESS");
	failed += run_prime();
	config.cut = DEFERRED;
	failed += run_deferred(DXGI_FORMAT_R16G16B16A16_FLOAT, "deferred, R16G16B16A16_FLOAT");
	failed += run_deferred(DXGI_FORMAT_R11G11B10_FLOAT, "deferred, R11G11B10_FLOAT");
	failed += run_deferred(DXGI_FORMAT_R10G10B10A2_UNORM, "deferred, R10G10B10A2_UNORM");
	/* an 8-bit output is a display picture, which LAY does not write: mode=after's answer */
	failed += run_after(DXGI_FORMAT_R8G8B8A8_UNORM, "deferred, R8G8B8A8_UNORM, taken as mode=after");
	config.cut = AFTER;
	/* `shrink`, on by default, and the frame it makes, the daemon's own at its render scale: with no
	 * settings (every case above) the scale is 1 and nothing is shrunk; an 8-bit output takes the
	 * plain cut whatever the scale; then outputs the daemon's frame divides evenly, by 2, and not, by
	 * 1.5625, as 1920x1080's 896x504 does not */
	failed += run_render_frame();
	failed += run_daemon_scale();
	daemon_settings("{\"render_scale\": 0.5, \"min_extent\": 128}", NULL);
	failed += run_after(DXGI_FORMAT_R8G8B8A8_UNORM, "after XeSS, shrink, R8G8B8A8_UNORM taken plain");
	if (stand.reset & 4) {
		printf("FAIL after XeSS, shrink, R8G8B8A8_UNORM taken plain: its FRAME says SHRUNK\n");
		failed++;
	}
	daemon_settings_gone();
	failed += run_shrink(DXGI_FORMAT_R16G16B16A16_FLOAT, "after XeSS, shrink by 2, R16G16B16A16_FLOAT",
			     384, 256, 0.5, 128, 192, 128, 1, 0);
	config.shrink_texture = 0;
	failed += run_shrink(DXGI_FORMAT_R16G16B16A16_FLOAT, "after XeSS, shrink by 2, FP16 buffer fallback",
			     384, 256, 0.5, 128, 192, 128, 1, 0);
	config.shrink_texture = 1;
	failed += run_shrink(DXGI_FORMAT_R11G11B10_FLOAT, "after XeSS, shrink by 2, R11G11B10_FLOAT",
			     384, 256, 0.5, 128, 192, 128, 1, 0);
	failed += run_shrink(DXGI_FORMAT_R16G16B16A16_FLOAT, "after XeSS, shrink by 1.5625, R16G16B16A16_FLOAT",
			     300, 200, 0.45, 128, 192, 128, 1, 0);
	failed += run_shrink(DXGI_FORMAT_R10G10B10A2_UNORM, "after XeSS, shrink by 1.5625, R10G10B10A2_UNORM",
			     300, 200, 0.45, 128, 192, 128, 1, 0);
	/* #59: the game's exposure in a texture, its light 4 times darker than the scene */
	failed += run_shrink(DXGI_FORMAT_R11G11B10_FLOAT, "after XeSS, shrink by 2, R11G11B10_FLOAT, exposure 4 in a "
			     "texture", 384, 256, 0.5, 128, 192, 128, 4, 0);
	failed += run_shrink(DXGI_FORMAT_R16G16B16A16_FLOAT, "after XeSS, shrink by 1.5625, R16G16B16A16_FLOAT, exposure "
			     "4 in a texture", 300, 200, 0.45, 128, 192, 128, 4, 0);
	/* the game leaves the exposure to XeSS, its light 5000 times darker than the scene */
	failed += run_shrink(DXGI_FORMAT_R11G11B10_FLOAT, "after XeSS, shrink by 2, R11G11B10_FLOAT, dark light and no "
			     "exposure told", 384, 256, 0.5, 128, 192, 128, 5000, 1);
	failed += run_shrink(DXGI_FORMAT_R16G16B16A16_FLOAT, "after XeSS, shrink by 1.5625, R16G16B16A16_FLOAT, dark light "
			     "and no exposure told", 300, 200, 0.45, 128, 192, 128, 5000, 1);
	failed += run_reopen(moving);
	failed += run_cache();
	failed += run_cache_display();

	/* FSR 3.1 through the FidelityFX API, on the same stand-in for the daemon */
	ffx.create = stub_ffx_create;
	ffx.destroy = stub_ffx_destroy;
	ffx.dispatch = stub_ffx_dispatch;
	upscaler = "FSR 3.1";
	failed += run_ffx(DXGI_FORMAT_R16G16B16A16_FLOAT, "after FSR 3.1, R16G16B16A16_FLOAT, output in "
			  "PIXEL_COMPUTE_READ, its size the context's", (1u << 3) | (1u << 2), 0,
			  FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE, 0);
	failed += run_ffx(DXGI_FORMAT_R11G11B10_FLOAT, "after FSR 3.1, R11G11B10_FLOAT, output in UNORDERED_ACCESS",
			  1u << 1, 1, FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE, 0);
	failed += run_ffx(DXGI_FORMAT_R16G16B16A16_FLOAT, "after FSR 3.1, output in COPY_DEST", 1u << 5, 1,
			  FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE, 0);
	/* FSR 3.1 shrink: direct typed FP16 UAV path in both UNORDERED_ACCESS and PIXEL_COMPUTE_READ */
	daemon_settings("{\"render_scale\": 0.5, \"min_extent\": 128}", NULL);
	{
		UINT texel;
		int kind = kind_of(DXGI_FORMAT_R16G16B16A16_FLOAT, &texel);
		struct colour_how how = { kind, 0, 0 };
		uint32_t states[2] = { 1u << 1, (1u << 3) | (1u << 2) };
		const char *snames[2] = { "after FSR 3.1, shrink direct UAV (UNORDERED_ACCESS)",
					  "after FSR 3.1, shrink direct UAV (PIXEL_COMPUTE_READ)" };
		for (int si = 0; si < 2; si++) {
			D3D12_RESOURCE_STATES held = ffx_state(states[si]);
			ID3D12Resource *tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, 384, 256, texel, fill_colour, &how);
			ID3D12Resource *out = texture_as(DXGI_FORMAT_R16G16B16A16_FLOAT, 384, 256, texel, fill_colour, &how,
							 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, held);
			ffxContext ctx = ffx_make(FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE);
			nr.width = 0;
			config.strength = 1;
			config.shrink = 1;
			config.shrink_texture = 1;
			stand.decline = 0;
			stand.shrunk_bytes = 192 * 128 * 4;
			struct ffx_dispatch_upscale d = ffx_upscale(tex, NULL, out, states[si], 1);
			d.render_size = (struct ffx_dimensions){ 384, 256 };
			d.upscale_size = (struct ffx_dimensions){ 384, 256 };
			for (int tries = 0; tries == 0 || (tries < 250 && cut.hello != 2); tries++) {
				ffxDispatch(&ctx, &d.header);
				if (submit()) { failed++; break; }
				Sleep(20);
			}
			int before = stand.frames;
			ffxDispatch(&ctx, &d.header);
			if (submit()) failed++;
			stand.shrunk_bytes = 0;
			D3D12_FEATURE_DATA_FORMAT_SUPPORT caps = { .Format = DXGI_FORMAT_R16G16B16A16_FLOAT };
			UINT needed = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
			int direct = SUCCEEDED(ID3D12Device_CheckFeatureSupport(gpu.device, D3D12_FEATURE_FORMAT_SUPPORT,
										&caps, sizeof caps))
				&& (caps.Support2 & needed) == needed;
			if (!cut_now || stand.frames != before + 1 || nr.width != 192 || nr.height != 128
			    || (direct && shrunk.copy != NULL)) {
				printf("FAIL %s: cut_now=%d frames=%d nr=%ux%u direct=%d copy=%p (%s)\n",
				       snames[si], cut_now, stand.frames - before, nr.width, nr.height,
				       direct, (void *)shrunk.copy, cut.said);
				failed++;
			} else {
				printf("ok   %s: %ux%u direct=%d\n", snames[si], nr.width, nr.height, direct);
			}
			ffxDestroyContext(&ctx, NULL);
			ID3D12Resource_Release(out);
			ID3D12Resource_Release(tex);
		}
	}
	daemon_settings_gone();
	failed += run_ffx(DXGI_FORMAT_R8G8B8A8_UNORM, "after FSR 3.1, R8G8B8A8_UNORM, non-linear colour", 1u << 1, 1,
			  FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE, 0);
	failed += run_ffx(DXGI_FORMAT_B8G8R8A8_UNORM, "after FSR 3.1, B8G8R8A8_UNORM, LDR told linear", 1u << 1, 1, 0, 0);
	failed += run_ffx(DXGI_FORMAT_R8G8B8A8_UNORM, "after FSR 3.1, R8G8B8A8_UNORM, sRGB at the dispatch", 1u << 1, 1, 0,
			  FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB);
	failed += run_ffx_motion(moving);
	failed += run_ffx_whole();
	failed += run_ffx_custom();
	failed += run_async_tests(moving);
	printf(failed ? "FAILED\n" : "all passed\n");
	return failed != 0;
}
