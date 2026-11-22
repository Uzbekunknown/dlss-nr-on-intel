/* proto_deferred_xess.c — a prototype, offline: the deferred private-XeSS scheme on a recording.
 *
 *   proto_deferred_xess <recording> <answers> <out> <Intel's libxess.dll> [options]
 *
 * <answers> is what `replay_nr_xess --mode before --answers DIR` wrote for the same recording:
 * given_%04u.ppm and answer_%04u.ppm at the colour's extent, NR's answer to the clean colour of
 * each frame, its history following the game's motion. For each frame here:
 *   1. the game's XeSS (a context as the game made it) upscales the CLEAN colour;
 *   2. NR's edit at the render extent becomes a carrier (RGBA16F) and a second XeSS context, our
 *      own, upscales it with the game's vectors and jitter, at unit exposure;
 *   3. the carrier decoded is laid on the clean output, as COMPOSE (additive) or APPLY (ratio)
 *      lay a change on a colour, on the CPU here.
 * Writes <out>\clean_%04u.ppm (XeSS alone) and <out>\deferred_%04u.ppm through the proxy's display
 * encode, as replay_nr_xess writes its frames, and <out>\timing.csv: each execute's GPU time from
 * timestamps around it in the frame's one submit.
 *
 * options:
 *   --carrier add|ratio|zero   add (default): the edit in the proxy's linear light, x = edit * gain,
 *                              carried as 0.5 + 0.5 x / (1 + |x|); ratio: log2 of answer over given,
 *                              each over RATIO_EPS as CAPTURE has it, carried as 0.5 + 0.5 r / range;
 *                              zero: a neutral carrier, to see what XeSS does to it
 *   --gain G                   add's gain (default 64)
 *   --range R                  ratio's half range in stops (default 4)
 *   --enlarge xess|bilinear    the carrier enlarged by our XeSS (default), or the edit bilinearly
 *                              on the CPU, each output pixel reading the render pixel that showed its
 *                              scene (pixel c drawn with jitter J shows c - J, nr_xess.hlsl)
 *   --jitter-sign S            bilinear only: +1 (default) or -1, to check the convention
 *   --flags F                  our context's init flags (default: the game's, auto exposure off)
 *   --every N                  write the PPMs every Nth frame (default 10; 0 writes none)
 *   --interval MS              each frame at least this long (default 0)
 *   --first A, --count N       a span of the recording
 *   --edit-view                also <out>\edit_%04u.ppm: the decoded edit at the output, 0.5 grey
 *                              and the change x8 in the proxy's light
 *   --span A B                 also write every frame from A up to B
 */
#define NR_XESS_TEST
#include "nr_xess.c"

#define XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE 256u

typedef xess_result_t (*create_fn)(ID3D12Device *, xess_context_handle_t *);
typedef xess_result_t (*destroy_fn)(xess_context_handle_t);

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
		printf("the GPU did not finish (device removed: 0x%lx)\n",
		       (unsigned long)ID3D12Device_GetDeviceRemovedReason(gpu.device));
		return -1;
	}
	ID3D12CommandAllocator_Reset(gpu.allocator);
	ID3D12GraphicsCommandList_Reset(gpu.list, gpu.allocator, NULL);
	return 0;
}

static ID3D12Resource *make_texture(DXGI_FORMAT format, UINT width, UINT height,
				    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
	D3D12_RESOURCE_DESC desc = {
		.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height,
		.DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = { 1, 0 },
		.Flags = flags,
	};
	D3D12_HEAP_PROPERTIES local = { .Type = D3D12_HEAP_TYPE_DEFAULT };
	ID3D12Resource *texture = NULL;
	if (FAILED(ID3D12Device_CreateCommittedResource(gpu.device, &local, D3D12_HEAP_FLAG_NONE, &desc,
			state, NULL, &IID_ID3D12Resource, (void **)&texture)))
		return NULL;
	return texture;
}

static D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_of(ID3D12Resource *texture, UINT64 *bytes)
{
	D3D12_RESOURCE_DESC desc;
	ID3D12Resource_GetDesc(texture, &desc);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	UINT rows;
	UINT64 row_bytes;
	ID3D12Device_GetCopyableFootprints(gpu.device, &desc, 0, 1, 0, &footprint, &rows, &row_bytes, bytes);
	return footprint;
}

/* Rows packed tight in `data` into the texture, which is left in NON_PIXEL_SHADER_RESOURCE. */
static void upload(ID3D12Resource *texture, ID3D12Resource *staging, const uint8_t *data,
		   UINT row_bytes, UINT rows)
{
	UINT64 bytes;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = footprint_of(texture, &bytes);
	uint8_t *mapped;
	ID3D12Resource_Map(staging, 0, NULL, (void **)&mapped);
	for (UINT y = 0; y < rows; y++)
		memcpy(mapped + footprint.Offset + (size_t)y * footprint.Footprint.RowPitch,
		       data + (size_t)y * row_bytes, row_bytes);
	ID3D12Resource_Unmap(staging, 0, NULL);
	D3D12_RESOURCE_BARRIER b = transition(texture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
					      D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = staging, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					     .PlacedFootprint = footprint };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
	b = transition(texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
}

/* An output (UNORDERED_ACCESS) copied to its readback buffer, and left as it was. */
static void read_back(ID3D12Resource *output, ID3D12Resource *readback, D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout)
{
	D3D12_RESOURCE_BARRIER b = transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
					      D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
	D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
					   .PlacedFootprint = layout };
	D3D12_TEXTURE_COPY_LOCATION from = { .pResource = output, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
	b = transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
}

static int read_file(const char *path, uint8_t *data, size_t bytes)
{
	FILE *file = fopen(path, "rb");
	if (!file) return -1;
	size_t got = fread(data, 1, bytes, file);
	fclose(file);
	return got == bytes ? 0 : -1;
}

/* A P6 of exactly width x height into rgb (3 bytes a pixel); -1 when absent or another size. */
static int read_ppm(const char *path, uint8_t *rgb, UINT width, UINT height)
{
	FILE *file = fopen(path, "rb");
	if (!file) return -1;
	unsigned w = 0, h = 0, top = 0;
	int ok = fscanf(file, "P6 %u %u %u", &w, &h, &top) == 3 && w == width && h == height && top == 255;
	if (ok) {
		fgetc(file);
		ok = fread(rgb, 1, (size_t)width * height * 3, file) == (size_t)width * height * 3;
	}
	fclose(file);
	return ok ? 0 : -1;
}

static void write_ppm(const char *path, const uint8_t *rgb, UINT width, UINT height)
{
	FILE *file = fopen(path, "wb");
	if (!file) return;
	fprintf(file, "P6\n%u %u\n255\n", width, height);
	fwrite(rgb, 1, (size_t)width * height * 3, file);
	fclose(file);
}

/* nr_xess.hlsl `knee_gain`, over `white` */
static float knee_gain_of(const float *c, float white)
{
	float r = c[0] > 0 ? c[0] / white : 0, g = c[1] > 0 ? c[1] / white : 0, b = c[2] > 0 ? c[2] / white : 0;
	float lit = 0.2126f * r + 0.7152f * g + 0.0722f * b;
	if (lit <= 0.75f) return 1;
	return lit / (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f)));
}

/* nr_xess.hlsl `proxy_of`, saturated */
static void proxy_sat(const float *c, float white, float *p)
{
	float d[3];
	for (int k = 0; k < 3; k++) d[k] = c[k] > 0 ? c[k] / white : 0;
	float lit = 0.2126f * d[0] + 0.7152f * d[1] + 0.0722f * d[2];
	float scale = lit > 0.75f ? (0.75f + 0.25f * (1 - expf(-(lit - 0.75f) / 0.25f))) / lit : 1;
	for (int k = 0; k < 3; k++) {
		float v = d[k] * scale;
		p[k] = v < 0 ? 0 : v > 1 ? 1 : v;
	}
}

#define CARRIER_ADD 0
#define CARRIER_RATIO 1
#define CARRIER_ZERO 2
#define EPS_RATIO (1.0f / 512)

int main(int argc, char **argv)
{
	if (argc < 5) {
		printf("usage: proto_deferred_xess <recording> <answers> <out> <Intel's libxess.dll> [options]\n");
		return 2;
	}
	const char *recording = argv[1], *answers = argv[2], *out = argv[3], *intel = argv[4];
	int carrier = CARRIER_ADD, bilinear = 0, every = 10, interval = 0, edit_view = 0;
	float gain = 64, range = 4, jitter_sign = 1;
	long long our_flags = -1;
	size_t first = 0, wanted = (size_t)-1, span_from = 0, span_to = 0;
	for (int i = 5; i < argc; i++) {
		if (!strcmp(argv[i], "--carrier") && i + 1 < argc) {
			const char *c = argv[++i];
			carrier = !strcmp(c, "ratio") ? CARRIER_RATIO : !strcmp(c, "zero") ? CARRIER_ZERO : CARRIER_ADD;
		}
		else if (!strcmp(argv[i], "--gain") && i + 1 < argc) gain = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--range") && i + 1 < argc) range = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--enlarge") && i + 1 < argc) bilinear = !strcmp(argv[++i], "bilinear");
		else if (!strcmp(argv[i], "--jitter-sign") && i + 1 < argc) jitter_sign = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--flags") && i + 1 < argc) our_flags = atoll(argv[++i]);
		else if (!strcmp(argv[i], "--every") && i + 1 < argc) every = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--first") && i + 1 < argc) first = (size_t)atoll(argv[++i]);
		else if (!strcmp(argv[i], "--count") && i + 1 < argc) wanted = (size_t)atoll(argv[++i]);
		else if (!strcmp(argv[i], "--edit-view")) edit_view = 1;
		else if (!strcmp(argv[i], "--span") && i + 2 < argc) {
			span_from = (size_t)atoll(argv[++i]);
			span_to = (size_t)atoll(argv[++i]);
		}
		else {
			printf("unknown option %s\n", argv[i]);
			return 2;
		}
	}
	CreateDirectoryA(out, NULL);
	char path[MAX_PATH + 64];
	snprintf(path, sizeof path, "%s\\proto.log", out);
	MultiByteToWideChar(CP_UTF8, 0, path, -1, log_path, MAX_PATH + 16);
	build_tables();

	/* what the recording says */
	UINT width = 0, height = 0, texel = 0, motion_width = 0, motion_height = 0, out_width = 0, out_height = 0;
	int format = 0, quality = 0;
	unsigned flags = 0;
	float velocity[2] = { 1, 1 }, jitter_scale[2] = { 1, 1 };
	snprintf(path, sizeof path, "%s\\meta.txt", recording);
	FILE *meta = fopen(path, "r");
	if (!meta) {
		printf("no %s\n", path);
		return 1;
	}
	char key[64];
	while (fscanf(meta, "%63s", key) == 1) {
		if (!strcmp(key, "colour")) fscanf(meta, "%u %u %d %u", &width, &height, &format, &texel);
		else if (!strcmp(key, "motion")) fscanf(meta, "%u %u", &motion_width, &motion_height);
		else if (!strcmp(key, "output")) fscanf(meta, "%u %u", &out_width, &out_height);
		else if (!strcmp(key, "quality")) fscanf(meta, "%d", &quality);
		else if (!strcmp(key, "flags")) fscanf(meta, "%u", &flags);
		else if (!strcmp(key, "velocity_scale")) fscanf(meta, "%f %f", &velocity[0], &velocity[1]);
		else if (!strcmp(key, "jitter_scale")) fscanf(meta, "%f %f", &jitter_scale[0], &jitter_scale[1]);
		else if (!strcmp(key, "white")) fscanf(meta, "%f", &config.white);
	}
	fclose(meta);
	struct { unsigned index, sequence, reset; float jitter[2], exposure; } *frames = NULL;
	size_t count = 0, room = 0;
	snprintf(path, sizeof path, "%s\\frames.txt", recording);
	FILE *list = fopen(path, "r");
	if (!list) {
		printf("no %s\n", path);
		return 1;
	}
	unsigned index, sequence, reset;
	float jx, jy, exposure;
	while (fscanf(list, "%u %u %f %f %f %u", &index, &sequence, &jx, &jy, &exposure, &reset) == 6) {
		if (count == room) frames = realloc(frames, (room = room ? room * 2 : 256) * sizeof *frames);
		frames[count].index = index;
		frames[count].sequence = sequence;
		frames[count].reset = reset;
		frames[count].jitter[0] = jx;
		frames[count].jitter[1] = jy;
		frames[count].exposure = exposure;
		count++;
	}
	fclose(list);
	unsigned flags_ours = our_flags >= 0 ? (unsigned)our_flags : flags & ~XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
	printf("%zu frames of %ux%u colour (format %d), %ux%u vectors, to %ux%u, quality %d, flags 0x%x; ours 0x%x\n",
	       count, width, height, format, motion_width, motion_height, out_width, out_height, quality, flags,
	       flags_ours);
	if (!count || !width || !motion_width || !out_width) return 1;
	UINT colour_texel;
	int colour_kind = kind_of((DXGI_FORMAT)format, &colour_texel);
	if (colour_kind < 0 || display_kind(colour_kind)) {
		printf("the colour's format %d is not scene light this prototype reads\n", format);
		return 1;
	}

	/* the device, and Intel's XeSS on it: the game's context and ours */
	if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&gpu.device))) {
		printf("no D3D12 device\n");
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
	HMODULE xess_dll = LoadLibraryA(intel);
	if (!xess_dll) {
		printf("cannot load %s (%lu)\n", intel, GetLastError());
		return 1;
	}
	create_fn create = (create_fn)(void *)GetProcAddress(xess_dll, "xessD3D12CreateContext");
	real_init = (init_fn)(void *)GetProcAddress(xess_dll, "xessD3D12Init");
	real_execute = (execute_fn)(void *)GetProcAddress(xess_dll, "xessD3D12Execute");
	real_velocity_scale = (scale_fn)(void *)GetProcAddress(xess_dll, "xessSetVelocityScale");
	real_jitter_scale = (scale_fn)(void *)GetProcAddress(xess_dll, "xessSetJitterScale");
	xess_context_handle_t game = NULL, ours = NULL;
	if (!create || !real_init || !real_execute || create(gpu.device, &game) != 0
	    || (!bilinear && create(gpu.device, &ours) != 0)) {
		printf("XeSS would not make its contexts on this device\n");
		return 1;
	}
	xess_d3d12_init_params_t init = { .outputResolution = { out_width, out_height },
		.qualitySetting = quality, .initFlags = flags };
	xess_result_t result = real_init(game, &init);
	if (result != 0) {
		printf("XeSS init failed (%d)\n", result);
		return 1;
	}
	if (!bilinear) {
		init.initFlags = flags_ours;
		result = real_init(ours, &init);
		if (result != 0) {
			printf("our XeSS init failed (%d)\n", result);
			return 1;
		}
	}
	if (velocity[0] != 1 || velocity[1] != 1) {
		real_velocity_scale(game, velocity[0], velocity[1]);
		if (ours) real_velocity_scale(ours, velocity[0], velocity[1]);
	}
	if (jitter_scale[0] != 1 || jitter_scale[1] != 1) {
		real_jitter_scale(game, jitter_scale[0], jitter_scale[1]);
		if (ours) real_jitter_scale(ours, jitter_scale[0], jitter_scale[1]);
	}

	/* the textures, and what moves the data */
	ID3D12Resource *colour = make_texture((DXGI_FORMAT)format, width, height, D3D12_RESOURCE_FLAG_NONE,
					      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12Resource *carried = make_texture(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12Resource *motion = make_texture(DXGI_FORMAT_R16G16_FLOAT, motion_width, motion_height,
					      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12Resource *output = make_texture(DXGI_FORMAT_R16G16B16A16_FLOAT, out_width, out_height,
					      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	ID3D12Resource *output_ours = make_texture(DXGI_FORMAT_R16G16B16A16_FLOAT, out_width, out_height,
						   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
						   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	if (!colour || !carried || !motion || !output || !output_ours) {
		printf("could not make the textures\n");
		return 1;
	}
	nr.device = gpu.device;                 /* make_buffer's device */
	UINT64 colour_bytes, carried_bytes, motion_bytes, output_bytes;
	footprint_of(colour, &colour_bytes);
	footprint_of(carried, &carried_bytes);
	footprint_of(motion, &motion_bytes);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT output_layout = footprint_of(output, &output_bytes);
	ID3D12Resource *colour_up = make_buffer(D3D12_HEAP_TYPE_UPLOAD, colour_bytes, D3D12_RESOURCE_FLAG_NONE,
						D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12Resource *carried_up = make_buffer(D3D12_HEAP_TYPE_UPLOAD, carried_bytes, D3D12_RESOURCE_FLAG_NONE,
						 D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12Resource *motion_up = make_buffer(D3D12_HEAP_TYPE_UPLOAD, motion_bytes, D3D12_RESOURCE_FLAG_NONE,
						D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, output_bytes, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12Resource *readback_ours = make_buffer(D3D12_HEAP_TYPE_READBACK, output_bytes, D3D12_RESOURCE_FLAG_NONE,
						    D3D12_RESOURCE_STATE_COPY_DEST);
	/* four timestamps a frame: the game's execute, then ours */
	D3D12_QUERY_HEAP_DESC query_desc = { .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 4 };
	ID3D12QueryHeap *queries = NULL;
	ID3D12Device_CreateQueryHeap(gpu.device, &query_desc, &IID_ID3D12QueryHeap, (void **)&queries);
	ID3D12Resource *stamps = make_buffer(D3D12_HEAP_TYPE_READBACK, 4 * sizeof(UINT64), D3D12_RESOURCE_FLAG_NONE,
					     D3D12_RESOURCE_STATE_COPY_DEST);
	UINT64 ticks = 1;
	ID3D12CommandQueue_GetTimestampFrequency(gpu.queue, &ticks);
	nr.device = NULL;
	if (!colour_up || !carried_up || !motion_up || !readback || !readback_ours || !queries || !stamps) {
		printf("could not make the buffers\n");
		return 1;
	}

	size_t colour_size = (size_t)width * height * texel, motion_size = (size_t)motion_width * motion_height * 4;
	size_t render_pixels = (size_t)width * height, out_pixels = (size_t)out_width * out_height;
	uint8_t *data = malloc(colour_size + motion_size);
	uint8_t *given = malloc(render_pixels * 3), *answer = malloc(render_pixels * 3);
	uint16_t *carrier_half = malloc(render_pixels * 8);
	float *edit = malloc(render_pixels * 3 * sizeof(float));     /* bilinear: the edit itself */
	uint8_t *picture = malloc(out_pixels * 3), *composed = malloc(out_pixels * 3), *view = malloc(out_pixels * 3);
	if (!data || !given || !answer || !carrier_half || !edit || !picture || !composed || !view) {
		printf("out of memory\n");
		return 1;
	}
	snprintf(path, sizeof path, "%s\\timing.csv", out);
	FILE *timing = fopen(path, "w");
	if (timing) fprintf(timing, "frame,game_ms,ours_ms,answered\n");

	size_t last = count;
	if (wanted != (size_t)-1 && first + wanted < count) last = first + wanted;
	size_t answered_frames = 0, missing = 0;
	double neutral_worst = 0, neutral_sum = 0;
	size_t neutral_n = 0;
	LARGE_INTEGER frequency, start, now;
	QueryPerformanceFrequency(&frequency);
	for (size_t i = first; i < last; i++) {
		QueryPerformanceCounter(&start);
		snprintf(path, sizeof path, "%s\\%04u.bin", recording, frames[i].index);
		if (read_file(path, data, colour_size + motion_size)) {
			printf("cannot read %s\n", path);
			return 1;
		}
		/* NR's answer to this frame's clean colour; none, and the frame keeps the clean output */
		int have = 0;
		if (carrier != CARRIER_ZERO) {
			char g[MAX_PATH + 64], a[MAX_PATH + 64];
			snprintf(g, sizeof g, "%s\\given_%04zu.ppm", answers, i);
			snprintf(a, sizeof a, "%s\\answer_%04zu.ppm", answers, i);
			have = read_ppm(g, given, width, height) == 0 && read_ppm(a, answer, width, height) == 0;
		}
		answered_frames += have;
		missing += carrier != CARRIER_ZERO && !have;
		/* the carrier at the render extent; with bilinear, the edit kept on the CPU */
		const uint16_t neutral = to_half(0.5f), one = to_half(1);
		for (size_t p = 0; p < render_pixels; p++) {
			uint16_t *h = carrier_half + p * 4;
			for (int k = 0; k < 3; k++) {
				float v = 0;
				if (have) {
					float lg = linear8[given[p * 3 + k]], la = linear8[answer[p * 3 + k]];
					if (carrier == CARRIER_RATIO) {
						v = log2f((la + EPS_RATIO) / (lg + EPS_RATIO));
					} else {
						v = la - lg;
					}
				}
				edit[p * 3 + k] = v;
				float c;
				if (carrier == CARRIER_RATIO) {
					float r = v / range;
					c = 0.5f + 0.5f * (r < -1 ? -1 : r > 1 ? 1 : r);
				} else {
					float x = v * gain;
					c = 0.5f + 0.5f * x / (1 + fabsf(x));
				}
				h[k] = have || carrier == CARRIER_ZERO ? to_half(c) : neutral;
			}
			h[3] = one;
		}
		upload(colour, colour_up, data, width * texel, height);
		upload(motion, motion_up, data + colour_size, motion_width * 4, motion_height);
		if (!bilinear) upload(carried, carried_up, (const uint8_t *)carrier_half, width * 8, height);
		xess_d3d12_execute_params_t params = {
			.pColorTexture = colour, .pVelocityTexture = motion, .pOutputTexture = output,
			.jitterOffsetX = frames[i].jitter[0], .jitterOffsetY = frames[i].jitter[1],
			.exposureScale = frames[i].exposure, .resetHistory = frames[i].reset || i == first,
			.inputWidth = width, .inputHeight = height,
		};
		ID3D12GraphicsCommandList_EndQuery(gpu.list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 0);
		result = real_execute(game, gpu.list, &params);
		ID3D12GraphicsCommandList_EndQuery(gpu.list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 1);
		if (result != 0) printf("frame %zu: the game's XeSS said %d\n", i, result);
		if (!bilinear) {
			xess_d3d12_execute_params_t mine = params;
			mine.pColorTexture = carried;
			mine.pOutputTexture = output_ours;
			mine.exposureScale = 1;
			ID3D12GraphicsCommandList_EndQuery(gpu.list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 2);
			result = real_execute(ours, gpu.list, &mine);
			ID3D12GraphicsCommandList_EndQuery(gpu.list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 3);
			if (result != 0) printf("frame %zu: our XeSS said %d\n", i, result);
		}
		ID3D12GraphicsCommandList_ResolveQueryData(gpu.list, queries, D3D12_QUERY_TYPE_TIMESTAMP, 0,
							   bilinear ? 2 : 4, stamps, 0);
		read_back(output, readback, output_layout);
		if (!bilinear) read_back(output_ours, readback_ours, output_layout);
		if (submit()) return 1;
		UINT64 *t;
		D3D12_RANGE stamp_range = { 0, 4 * sizeof(UINT64) }, none = { 0, 0 };
		ID3D12Resource_Map(stamps, 0, &stamp_range, (void **)&t);
		double game_ms = (double)(t[1] - t[0]) * 1000.0 / (double)ticks;
		double ours_ms = bilinear ? 0 : (double)(t[3] - t[2]) * 1000.0 / (double)ticks;
		ID3D12Resource_Unmap(stamps, 0, &none);
		if (timing) fprintf(timing, "%zu,%.4f,%.4f,%d\n", i, game_ms, ours_ms, have);

		int write = (every > 0 && (i - first) % (size_t)every == 0) || (i >= span_from && i < span_to);
		if (write || carrier == CARRIER_ZERO) {
			uint8_t *mapped, *mapped_ours = NULL;
			D3D12_RANGE all = { 0, (SIZE_T)output_bytes };
			ID3D12Resource_Map(readback, 0, &all, (void **)&mapped);
			if (!bilinear) ID3D12Resource_Map(readback_ours, 0, &all, (void **)&mapped_ours);
			float white = config.white;
			if (frames[i].exposure > 0) white /= frames[i].exposure;
			float inverse_white = 1 / config.white;   /* the picture as replay_nr_xess writes it */
			float sx = (float)width / out_width, sy = (float)height / out_height;
			for (UINT y = 0; y < out_height; y++) {
				const uint16_t *line = (const uint16_t *)(mapped + output_layout.Offset
									  + (size_t)y * output_layout.Footprint.RowPitch);
				const uint16_t *line_ours = mapped_ours ? (const uint16_t *)(mapped_ours + output_layout.Offset
						+ (size_t)y * output_layout.Footprint.RowPitch) : NULL;
				for (UINT x = 0; x < out_width; x++) {
					float c[3] = { half_value[line[x * 4]], half_value[line[x * 4 + 1]],
						       half_value[line[x * 4 + 2]] };
					size_t o = ((size_t)y * out_width + x) * 3;
					encode_proxy(c, inverse_white, picture + o);
					float e[3] = { 0, 0, 0 };
					if (carrier == CARRIER_ZERO && line_ours) {
						for (int k = 0; k < 3; k++) {
							double d = fabs(half_value[line_ours[x * 4 + k]] - 0.5);
							if (d > neutral_worst) neutral_worst = d;
							neutral_sum += d;
							neutral_n++;
						}
						continue;
					}
					if (!have) {
						memcpy(composed + o, picture + o, 3);
						continue;
					}
					if (line_ours) {
						for (int k = 0; k < 3; k++) {
							float v = half_value[line_ours[x * 4 + k]];
							if (carrier == CARRIER_RATIO) {
								float r = 2 * v - 1;
								e[k] = (r < -1 ? -1 : r > 1 ? 1 : r) * range;
							} else {
								float s = 2 * v - 1;
								if (s > 0.999f) s = 0.999f;
								if (s < -0.999f) s = -0.999f;
								e[k] = s / (1 - fabsf(s)) / gain;
							}
						}
					} else {
						/* the render pixel that showed this output pixel's scene: c - J = u */
						float u = (x + 0.5f) * sx - 0.5f + jitter_sign * frames[i].jitter[0] * xess.jitter[0];
						float v = (y + 0.5f) * sy - 0.5f + jitter_sign * frames[i].jitter[1] * xess.jitter[1];
						if (u < 0) u = 0;
						if (v < 0) v = 0;
						if (u > width - 1) u = (float)(width - 1);
						if (v > height - 1) v = (float)(height - 1);
						UINT x0 = (UINT)u, y0 = (UINT)v;
						UINT x1 = x0 + 1 < width ? x0 + 1 : x0, y1 = y0 + 1 < height ? y0 + 1 : y0;
						float fx = u - x0, fy = v - y0;
						for (int k = 0; k < 3; k++) {
							float a = edit[((size_t)y0 * width + x0) * 3 + k], b = edit[((size_t)y0 * width + x1) * 3 + k];
							float cc = edit[((size_t)y1 * width + x0) * 3 + k], d = edit[((size_t)y1 * width + x1) * 3 + k];
							e[k] = (a * (1 - fx) + b * fx) * (1 - fy) + (cc * (1 - fx) + d * fx) * fy;
						}
					}
					float gainc = knee_gain_of(c, white), mixed[3];
					if (carrier == CARRIER_RATIO) {
						float pr[3];
						proxy_sat(c, white, pr);
						for (int k = 0; k < 3; k++) {
							float delta = (pr[k] + EPS_RATIO) * exp2f(e[k]) - EPS_RATIO - pr[k];
							float m = c[k] + white * gainc * delta;
							mixed[k] = m > 0 ? m : 0;
						}
					} else {
						for (int k = 0; k < 3; k++) {
							float m = c[k] + white * gainc * e[k];
							mixed[k] = m > 0 ? m : 0;
						}
					}
					encode_proxy(mixed, inverse_white, composed + o);
					if (edit_view) {
						for (int k = 0; k < 3; k++) {
							float shown = 0.5f + 8 * (carrier == CARRIER_RATIO ? e[k] / 8 : e[k]);
							view[o + k] = (uint8_t)(shown <= 0 ? 0 : shown >= 1 ? 255 : shown * 255 + 0.5f);
						}
					}
				}
			}
			ID3D12Resource_Unmap(readback, 0, &none);
			if (mapped_ours) ID3D12Resource_Unmap(readback_ours, 0, &none);
			if (write) {
				snprintf(path, sizeof path, "%s\\clean_%04zu.ppm", out, i);
				write_ppm(path, picture, out_width, out_height);
				if (carrier != CARRIER_ZERO) {
					snprintf(path, sizeof path, "%s\\deferred_%04zu.ppm", out, i);
					write_ppm(path, have ? composed : picture, out_width, out_height);
					if (edit_view && have) {
						snprintf(path, sizeof path, "%s\\edit_%04zu.ppm", out, i);
						write_ppm(path, view, out_width, out_height);
					}
				}
			}
		}
		do {
			QueryPerformanceCounter(&now);
		} while ((now.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart < interval && (Sleep(1), 1));
	}
	if (timing) fclose(timing);
	if (carrier == CARRIER_ZERO && neutral_n)
		printf("a neutral carrier through our XeSS: worst |c - 0.5| %.6f, mean %.7f\n", neutral_worst,
		       neutral_sum / neutral_n);
	printf("ran %zu frames into %s: %zu with NR's answer, %zu without\n", last - first, out, answered_frames, missing);
	return 0;
}
