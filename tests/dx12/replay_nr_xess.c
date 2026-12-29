/* replay_nr_xess.c — a recording of what a game handed XeSS (nr_xess.c, `record=N`), run
 * again through the proxy, the daemon and Intel's own XeSS, without the game.
 *
 *   replay_nr_xess <recording> <out> <Intel's libxess.dll> [options]
 *     --pipe P          the daemon (default \\.\pipe\nr-xess-replay); for mode=after, before or
 *                       deferred it runs with NR_GPU_IMAGE=1 and NR_GPU_TRANSPORT=1
 *     --mode after|before|deferred|carry  the proxy's mode (default after: NR answers XeSS's
 *                       output of each frame between the halves of a list cut after XeSS; before,
 *                       or cut: the colour XeSS upscales, cut before it; deferred: that colour,
 *                       XeSS given the clean one and NR's edit enlarged by an XeSS context of the
 *                       proxy's own; carry: its change to an earlier frame carried along motion)
 *     --interval MS     at least this long a frame, as the game ran (default 28)
 *     --strength S      NR's strength (default 1; 0 runs the whole path and adds nothing)
 *     --off             XeSS alone: the proxy hands every frame straight on
 *     --warp 0|1, --match FROM TO, --history 0|1   mode=carry's own settings
 *     --sync            mode=carry: each frame waits for the answer to the one before (`sync=1`)
 *     --answers DIR     each frame NR was given and its answer, DIR\given_%04u.ppm and
 *                       answer_%04u.ppm by frame: in mode=after or before (at XeSS's output
 *                       or input extent), or in mode=carry with --sync, NR on every frame as it
 *                       is; after or before, also DIR\motion_%04u.bin, each pixel's offset to
 *                       the frame before as the daemon was told it (two float32 a pixel), for
 *                       frames whose history followed it
 *     --every N         write every Nth frame (default 1)
 *     --answers-every N --answers every Nth frame (default: --every's N)
 *     --span A B        also write every frame from A up to B
 *     --env FILE        a release's nr-env.txt, as Install NR names it in nr-xess.txt (`env=`):
 *                       no daemon need be running, the proxy starts one, and the file's
 *                       NR_LAYER_TRIGGER turns NR on and off
 *     --cache N         mode=after's edit cache, NR on one frame in up to N (`cache=N`)
 *     --cache-profile   its carried frames' steps timed on the GPU, in the log (`cache_profile=1`)
 *     --inputs DIR      also the colour XeSS was handed, the proxy's change in it, to
 *                       DIR\%04u.ppm: whether something in the output came in with the
 *                       change or grew in XeSS's own history
 *     --times FILE      each frame's milliseconds from the upscaler's call to its list done,
 *                       NR's wait included, and whether NR's answer reached it
 *     --settings FILE   the daemon's settings file, as NR_SETTINGS names it in a game: mode=after
 *                       shrinks the output to the daemon's frame at its render scale (`shrink`)
 *     --no-shrink       mode=after's `shrink=0`: the daemon given the whole output
 *     --shrink-buffer   keep shrink but use the original full-resolution copies
 *     --no-prime        the session's first frame waited for, as before `prime`
 *     --output-format N XeSS's output in this DXGI format (default 10, R16G16B16A16_FLOAT; 26,
 *                       R11G11B10_FLOAT, is what Dead or Alive 6 Last Round gives it)
 *     --show WHITE      the pictures written at this white rather than the recording's: runs at
 *                       different whites compared on one scale
 *
 * Writes <out>\%04u.ppm: XeSS's output for each frame through the proxy's display encode,
 * so a change to the proxy can be seen, and compared with XeSS alone, without anyone
 * playing. The daemon runs at its own pace beside the frames, as it does in the game.
 */
#define NR_XESS_TEST
#include "nr_xess.c"

typedef xess_result_t (*create_fn)(ID3D12Device *, xess_context_handle_t *);

static float show_white;   /* --show */
static DXGI_FORMAT output_format = DXGI_FORMAT_R16G16B16A16_FLOAT;   /* --output-format */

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

static int read_file(const char *path, uint8_t *data, size_t bytes)
{
	FILE *file = fopen(path, "rb");
	if (!file) return -1;
	size_t got = fread(data, 1, bytes, file);
	fclose(file);
	return got == bytes ? 0 : -1;
}

/* XeSS's output, or the colour it was handed, through the proxy's encode, as a PPM. */
static void write_frame(const char *path, const uint8_t *mapped, D3D12_PLACED_SUBRESOURCE_FOOTPRINT f,
			UINT width, UINT height, int kind, UINT texel)
{
	FILE *file = fopen(path, "wb");
	if (!file) return;
	fprintf(file, "P6\n%u %u\n255\n", width, height);
	uint8_t *row = malloc((size_t)width * 3);
	float inverse_white = 1 / (show_white > 0 ? show_white : config.white);
	uint8_t px[4];
	for (UINT y = 0; y < height; y++) {
		const uint8_t *line = mapped + f.Offset + (size_t)y * f.Footprint.RowPitch;
		for (UINT x = 0; x < width; x++) {
			give_texel(line + (size_t)x * texel, kind, inverse_white, px);
			memcpy(row + (size_t)x * 3, px, 3);
		}
		fwrite(row, 1, (size_t)width * 3, file);
	}
	free(row);
	fclose(file);
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		printf("usage: replay_nr_xess <recording> <out> <Intel's libxess.dll> [options]\n");
		return 2;
	}
	const char *recording = argv[1], *out = argv[2], *intel = argv[3], *inputs = NULL, *times_path = NULL;
	int interval = 28, every = 1, answers_every = 0, off = 0;
	size_t span_from = 0, span_to = 0;
	snprintf(config.pipe, sizeof config.pipe, "\\\\.\\pipe\\nr-xess-replay");
	for (int i = 4; i < argc; i++) {
		if (!strcmp(argv[i], "--pipe") && i + 1 < argc) snprintf(config.pipe, sizeof config.pipe, "%s", argv[++i]);
		else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--strength") && i + 1 < argc) config.strength = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--every") && i + 1 < argc) every = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--answers-every") && i + 1 < argc) answers_every = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--span") && i + 2 < argc) {
			span_from = (size_t)atoll(argv[++i]);
			span_to = (size_t)atoll(argv[++i]);
		}
		else if (!strcmp(argv[i], "--off")) off = 1;
		else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
			const char *mode = argv[++i];
			config.cut = !strcmp(mode, "carry") ? CARRY : !strcmp(mode, "after") ? AFTER
				   : !strcmp(mode, "deferred") ? DEFERRED : BEFORE;
		}
		else if (!strcmp(argv[i], "--sync")) config.sync = 1;
		else if (!strcmp(argv[i], "--answers") && i + 1 < argc) {
			answers_dir = argv[++i];
			CreateDirectoryA(answers_dir, NULL);
		}
		else if (!strcmp(argv[i], "--inputs") && i + 1 < argc) inputs = argv[++i];
		else if (!strcmp(argv[i], "--times") && i + 1 < argc) times_path = argv[++i];
		else if (!strcmp(argv[i], "--no-shrink")) config.shrink = 0;
		else if (!strcmp(argv[i], "--shrink-buffer")) config.shrink_texture = 0;
		else if (!strcmp(argv[i], "--no-prime")) config.prime = 0;
		else if (!strcmp(argv[i], "--show") && i + 1 < argc) show_white = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--output-format") && i + 1 < argc) output_format = (DXGI_FORMAT)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--settings") && i + 1 < argc
			 && MultiByteToWideChar(CP_UTF8, 0, argv[++i], -1, daemon_scale.path, MAX_PATH))
			read_daemon_scale(1);
		else if (!strcmp(argv[i], "--warp") && i + 1 < argc) config.warp = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--history") && i + 1 < argc) config.motion_history = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--match") && i + 2 < argc) {
			config.match_from = (float)atof(argv[++i]);
			config.match_to = (float)atof(argv[++i]);
		}
		else if (!strcmp(argv[i], "--env") && i + 1 < argc) snprintf(config.env, sizeof config.env, "%s", argv[++i]);
		else if (!strcmp(argv[i], "--cache") && i + 1 < argc) config.cache = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--cache-profile")) config.cache_profile = 1;
		else if (!strcmp(argv[i], "--async") && i + 1 < argc) config.async_cadence = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--async-max-lag") && i + 1 < argc) config.async_max_lag = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--inproc")) config.inproc = 1;
		else if (!strcmp(argv[i], "--root") && i + 1 < argc)
			snprintf(config.inproc_root, sizeof config.inproc_root, "%s", argv[++i]);
	}
	if (every < 1) every = 1;
	if (answers_every < 1) answers_every = every;
	CreateDirectoryA(out, NULL);
	char path[MAX_PATH + 64];
	snprintf(path, sizeof path, "%s\\replay.log", out);
	MultiByteToWideChar(CP_UTF8, 0, path, -1, log_path, MAX_PATH + 16);
	/* As a release's nr-xess.txt names it: the proxy starts the daemon itself, and the trigger
	 * in it turns NR on and off */
	if (config.env[0]) read_env_file();
	build_tables();
	nr_split_set_log(say_line);
	config.enabled = !off;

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
	printf("%zu frames of %ux%u colour (format %d), %ux%u vectors, to %ux%u, quality %d, flags 0x%x\n",
	       count, width, height, format, motion_width, motion_height, out_width, out_height, quality, flags);
	if (!count || !width || !motion_width || !out_width) return 1;

	/* the device, and Intel's XeSS on it */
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
	real_create_context = create;   /* mode=deferred makes its own context, as the proxy does */
	real_destroy_context = (destroy_context_fn)(void *)GetProcAddress(xess_dll, "xessDestroyContext");
	xess_context_handle_t context = NULL;
	if (!create || !real_init || !real_execute || create(gpu.device, &context) != 0) {
		printf("XeSS would not make a context on this device\n");
		return 1;
	}
	xess_d3d12_init_params_t init = { .outputResolution = { out_width, out_height },
		.qualitySetting = quality, .initFlags = flags };
	xess_result_t result = xessD3D12Init(context, &init);
	if (result != 0) {
		printf("XeSS init failed (%d)\n", result);
		return 1;
	}
	if (velocity[0] != 1 || velocity[1] != 1) xessSetVelocityScale(context, velocity[0], velocity[1]);
	if (jitter_scale[0] != 1 || jitter_scale[1] != 1) xessSetJitterScale(context, jitter_scale[0], jitter_scale[1]);

	/* the frame's three textures, and what moves the data */
	ID3D12Resource *colour = make_texture((DXGI_FORMAT)format, width, height, D3D12_RESOURCE_FLAG_NONE,
					      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12Resource *motion = make_texture(DXGI_FORMAT_R16G16_FLOAT, motion_width, motion_height,
					      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	UINT output_texel;
	const int output_kind = kind_of(output_format, &output_texel);
	if (output_kind < 0) {
		printf("NR takes no output in DXGI format %d\n", (int)output_format);
		return 1;
	}
	ID3D12Resource *output = make_texture(output_format, out_width, out_height,
					      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
					      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	/* a recording holds no depth, which XeSS asks for with vectors at the render extent: a flat one */
	ID3D12Resource *depth = flags & XESS_INIT_FLAG_HIGH_RES_MV ? NULL
		: make_texture(DXGI_FORMAT_R32_FLOAT, width, height, D3D12_RESOURCE_FLAG_NONE,
			       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (!colour || !motion || !output || (!depth && !(flags & XESS_INIT_FLAG_HIGH_RES_MV))) {
		printf("could not make the textures\n");
		return 1;
	}
	nr.device = gpu.device;                 /* make_buffer's device for what follows */
	UINT64 colour_bytes, motion_bytes, output_bytes;
	footprint_of(colour, &colour_bytes);
	footprint_of(motion, &motion_bytes);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT output_layout = footprint_of(output, &output_bytes);
	ID3D12Resource *colour_up = make_buffer(D3D12_HEAP_TYPE_UPLOAD, colour_bytes, D3D12_RESOURCE_FLAG_NONE,
						D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12Resource *motion_up = make_buffer(D3D12_HEAP_TYPE_UPLOAD, motion_bytes, D3D12_RESOURCE_FLAG_NONE,
						D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12Resource *readback = make_buffer(D3D12_HEAP_TYPE_READBACK, output_bytes, D3D12_RESOURCE_FLAG_NONE,
					       D3D12_RESOURCE_STATE_COPY_DEST);
	UINT64 input_bytes;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT input_layout = footprint_of(colour, &input_bytes);
	ID3D12Resource *input_readback = inputs ? make_buffer(D3D12_HEAP_TYPE_READBACK, input_bytes,
				D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST) : NULL;
	UINT input_texel;
	int input_kind = kind_of((DXGI_FORMAT)format, &input_texel);
	if (inputs) CreateDirectoryA(inputs, NULL);
	nr.device = NULL;                       /* the hook takes it from the command list */
	size_t colour_size = (size_t)width * height * texel, motion_size = (size_t)motion_width * motion_height * 4;
	uint8_t *data = malloc(colour_size + motion_size);
	ID3D12Resource *answers_readback = NULL;

	LARGE_INTEGER frequency, start, now;
	QueryPerformanceFrequency(&frequency);
	FILE *times = times_path ? fopen(times_path, "w") : NULL;
	if (config.inproc) (void)inproc_ensure();
	for (size_t i = 0; i < count; i++) {
		QueryPerformanceCounter(&start);
		snprintf(path, sizeof path, "%s\\%04u.bin", recording, frames[i].index);
		if (read_file(path, data, colour_size + motion_size)) {
			printf("cannot read %s\n", path);
			return 1;
		}
		upload(colour, colour_up, data, width * texel, height);
		upload(motion, motion_up, data + colour_size, motion_width * 4, motion_height);
		xess_d3d12_execute_params_t params = {
			.pColorTexture = colour, .pVelocityTexture = motion, .pDepthTexture = depth,
			.pOutputTexture = output,
			.jitterOffsetX = frames[i].jitter[0], .jitterOffsetY = frames[i].jitter[1],
			.exposureScale = frames[i].exposure, .resetHistory = frames[i].reset,
			.inputWidth = width, .inputHeight = height,
		};
		LARGE_INTEGER executed;
		QueryPerformanceCounter(&executed);
		result = xessD3D12Execute(context, gpu.list, &params);
		if (result != 0) printf("frame %zu: XeSS said %d\n", i, result);
		D3D12_RESOURCE_BARRIER b = transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
						      D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
		D3D12_TEXTURE_COPY_LOCATION to = { .pResource = readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
						   .PlacedFootprint = output_layout };
		D3D12_TEXTURE_COPY_LOCATION from = { .pResource = output, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
		ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &to, 0, 0, 0, &from, NULL);
		b = transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
		/* what the hook handed XeSS: its own colour when it changed the frame, else the game's */
		int input = inputs && i % every == 0;
		ID3D12Resource *given_xess = handed ? handed : colour;
		if (input) {
			b = transition(given_xess, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
			ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
			D3D12_TEXTURE_COPY_LOCATION into = { .pResource = input_readback,
				.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = input_layout };
			D3D12_TEXTURE_COPY_LOCATION taken = { .pResource = given_xess, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
			ID3D12GraphicsCommandList_CopyTextureRegion(gpu.list, &into, 0, 0, 0, &taken, NULL);
			b = transition(given_xess, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			ID3D12GraphicsCommandList_ResourceBarrier(gpu.list, 1, &b);
		}
		/* mode=after's and before's --answers: the frame NR was given and its answer, out of the
		 * shared buffers, read after the continuation's COMPOSE; at the session's extent, which
		 * after XeSS is its output's */
		int cut_frame = config.cut != CARRY && answers_dir && cut_now && i % answers_every == 0;
		uint32_t shared_width = cut.gpu.width, shared_height = cut.gpu.height;
		UINT64 shared = (UINT64)shared_width * shared_height * 4;
		UINT64 moved = cut.gpu.motion ? NR_GPU_MOTION_BYTES(shared_width, shared_height) : 0;
		if (cut_frame) {
			if (!answers_readback)
				answers_readback = make_buffer(D3D12_HEAP_TYPE_READBACK, 2 * shared + 16 + moved,
							       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
			ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, answers_readback, 0, cut.gpu.input, 0, shared);
			ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, answers_readback, shared, cut.gpu.output, 0,
								   shared + 16);
			if (moved)
				ID3D12GraphicsCommandList_CopyBufferRegion(gpu.list, answers_readback, 2 * shared + 16,
									   cut.gpu.input, cut.gpu.motion, moved);
		}
		uint64_t cut_value = cut.last;
		int followed = cut.followed;
		if (submit()) return 1;
		/* a session's first frame (`prime`) goes on without its answer: the replay waits for the
		 * daemon here, so that every run hands it the same frames */
		if (cut.primed == 1) {
			HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
			if (event && SUCCEEDED(ID3D12Fence_SetEventOnCompletion(cut.gpu.fence, cut.prime_value + 1, event)))
				WaitForSingleObject(event, 30000);
			if (event) CloseHandle(event);
		}
		if (times) {
			LARGE_INTEGER done;
			QueryPerformanceCounter(&done);
			fprintf(times, "%zu %.3f %d\n", i, (double)(done.QuadPart - executed.QuadPart) * 1000 / frequency.QuadPart,
				cut_now);
		}
		if (cut_frame) {
			uint8_t *mapped;
			D3D12_RANGE all = { 0, (SIZE_T)(2 * shared + 16 + moved) }, none = { 0, 0 };
			ID3D12Resource_Map(answers_readback, 0, &all, (void **)&mapped);
			struct nr_gpu_stamp stamp;
			memcpy(&stamp, mapped + 2 * shared, sizeof stamp);
			if (nr_gpu_d3d12_answered(&stamp, cut_value)) {
				const char *names[2] = { "given", "answer" };
				for (int k = 0; k < 2; k++) {
					snprintf(path, sizeof path, "%s\\%s_%04zu.ppm", answers_dir, names[k], i);
					FILE *file = fopen(path, "wb");
					if (!file) continue;
					fprintf(file, "P6\n%u %u\n255\n", shared_width, shared_height);
					for (size_t p = 0; p < (size_t)shared_width * shared_height; p++)
						fwrite(mapped + k * shared + p * 4, 1, 3, file);
					fclose(file);
				}
				/* and, when its history was told, each pixel's offset to the frame before */
				snprintf(path, sizeof path, "%s\\motion_%04zu.bin", answers_dir, i);
				FILE *file = moved && followed ? fopen(path, "wb") : NULL;
				if (file) {
					fwrite(mapped + 2 * shared + 16, 1, (size_t)moved, file);
					fclose(file);
				}
			}
			ID3D12Resource_Unmap(answers_readback, 0, &none);
		}
		if (i % every == 0 || (i >= span_from && i < span_to)) {
			uint8_t *mapped;
			D3D12_RANGE all = { 0, (SIZE_T)output_bytes }, none = { 0, 0 };
			ID3D12Resource_Map(readback, 0, &all, (void **)&mapped);
			snprintf(path, sizeof path, "%s\\%04zu.ppm", out, i);
			write_frame(path, mapped, output_layout, out_width, out_height, output_kind, output_texel);
			ID3D12Resource_Unmap(readback, 0, &none);
		}
		if (input) {
			uint8_t *mapped;
			D3D12_RANGE all = { 0, (SIZE_T)input_bytes }, none = { 0, 0 };
			ID3D12Resource_Map(input_readback, 0, &all, (void **)&mapped);
			snprintf(path, sizeof path, "%s\\%04zu.ppm", inputs, i);
			write_frame(path, mapped, input_layout, width, height, input_kind, input_texel);
			ID3D12Resource_Unmap(input_readback, 0, &none);
		}
		/* the game's own pace, so the daemon keeps up with the frames as it did there */
		do {
			QueryPerformanceCounter(&now);
		} while ((now.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart < interval && (Sleep(1), 1));
	}
	if (times) fclose(times);
	if (inproc.engine) {
		cut_close();
		for (int w = 0; w < 200 && cut.releasing; w++) Sleep(10);
		if (cut.thread) {
			TerminateThread(cut.thread, 0);
			CloseHandle(cut.thread);
			cut.thread = NULL;
		}
		inproc_shutdown();
	}
	printf("replayed %zu frames into %s\n", count, out);
	return 0;
}
