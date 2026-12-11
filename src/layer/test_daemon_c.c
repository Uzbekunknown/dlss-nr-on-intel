#if !defined(_WIN32)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS
#  endif
#  include <windows.h>
#  include <direct.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include "nr_daemon_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

static void check(int cond, const char *msg)
{
	if (!cond) {
		fprintf(stderr, "FAIL: %s\n", msg);
		g_failures++;
	}
}

static unsigned long self_pid_ul(void)
{
#ifdef _WIN32
	return (unsigned long)GetCurrentProcessId();
#else
	return (unsigned long)getpid();
#endif
}

static void make_temp_dir(char *out, size_t cap, const char *tag)
{
#ifdef _WIN32
	char tmp[512];
	DWORD n = GetTempPathA(sizeof(tmp), tmp);
	if (n == 0 || n >= sizeof(tmp)) snprintf(tmp, sizeof(tmp), ".");
	size_t len = strlen(tmp);
	while (len > 0 && (tmp[len - 1] == '\\' || tmp[len - 1] == '/')) tmp[--len] = '\0';
	snprintf(out, cap, "%s\\nr_daemon_c_test_%s_%lu", tmp, tag, self_pid_ul());
	CreateDirectoryA(out, NULL);
#else
	snprintf(out, cap, "/tmp/nr_daemon_c_test_%s_%lu", tag, self_pid_ul());
	(void)mkdir(out, 0700);
#endif
}

static void remove_file_quiet(const char *path)
{
#ifdef _WIN32
	DeleteFileA(path);
#else
	unlink(path);
#endif
}

static void remove_dir_quiet(const char *dir)
{
#ifdef _WIN32
	RemoveDirectoryA(dir);
#else
	rmdir(dir);
#endif
}

static void write_text_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "FAIL: could not write %s\n", path);
		g_failures++;
		return;
	}
	fwrite(text, 1, strlen(text), f);
	fclose(f);
}

static void test_sha256_and_endpoint_keys(void)
{
	char hex[65];
	nr_sha256_hex((const uint8_t *)"", 0, hex);
	check(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
	      "sha256 empty string");

	nr_sha256_hex((const uint8_t *)"abc", 3, hex);
	check(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
	      "sha256 abc");

	char k1[65], k2[65];
	char n1[1024], n2[1024];
#ifdef _WIN32
	check(nr_endpoint_normalize("\\\\.\\PIPE\\DLSS_Test", n1, sizeof(n1)) == 0,
	      "normalize win32 pipe 1");
	check(nr_endpoint_normalize("\\\\.\\pipe\\dlss_test", n2, sizeof(n2)) == 0,
	      "normalize win32 pipe 2");
	check(strcmp(n1, n2) == 0, "win32 endpoint normalization case invariant");
	check(nr_endpoint_key("\\\\.\\PIPE\\DLSS_Test", k1) == 0, "endpoint key 1");
	check(nr_endpoint_key("\\\\.\\pipe\\dlss_test", k2) == 0, "endpoint key 2");
	check(strcmp(k1, k2) == 0, "win32 endpoint key parity");
	check(nr_endpoint_mutex_name("\\\\.\\pipe\\dlss_test", n1, sizeof(n1)) == 0,
	      "mutex name");
	check(strncmp(n1, "Global\\DLSS-NR-owner-v1-", 24) == 0 && strlen(n1) == 24 + 64,
	      "mutex name format");
#else
	check(nr_endpoint_normalize("/tmp/./nr_test.sock", n1, sizeof(n1)) == 0,
	      "normalize posix socket 1");
	check(nr_endpoint_normalize("/tmp/nr_test.sock", n2, sizeof(n2)) == 0,
	      "normalize posix socket 2");
	check(strcmp(n1, n2) == 0, "posix endpoint canonical equality");
	check(nr_endpoint_key("/tmp/./nr_test.sock", k1) == 0 &&
	      nr_endpoint_key("/tmp/nr_test.sock", k2) == 0 &&
	      strcmp(k1, k2) == 0,
	      "posix endpoint key parity");
#endif
	printf("test_daemon_c: sha256 & endpoint keys ok\n");
}

static void test_endpoint_owner_self(void)
{
	char dir[512];
	make_temp_dir(dir, sizeof(dir), "own");
	char ep[1024];
#ifdef _WIN32
	snprintf(ep, sizeof(ep), "\\\\.\\pipe\\nr-c-owner-test-%lu", self_pid_ul());
#else
	snprintf(ep, sizeof(ep), "%s/owner.sock", dir);
#endif
	struct nr_endpoint_owner own;
	char err[256] = "";
	check(nr_endpoint_owner_init(&own, ep, err, sizeof(err)) == 0, "owner init");
	check(nr_endpoint_owner_acquire(&own, err, sizeof(err)) == 1, "owner first acquire");
	check(own.owned == 1, "owner owned flag set");
	nr_endpoint_owner_release(&own);
	check(own.owned == 0, "owner release clears flag");
	check(nr_endpoint_owner_acquire(&own, err, sizeof(err)) == 1, "owner re-acquire after release");
	nr_endpoint_owner_release(&own);
#ifndef _WIN32
	char lockfile[1100];
	snprintf(lockfile, sizeof(lockfile), "%s", own.lock_name);
	remove_file_quiet(lockfile);
#endif
	remove_dir_quiet(dir);
	printf("test_daemon_c: endpoint owner lifecycle ok\n");
}

static void test_settings_watcher(void)
{
	char dir[512], saved[600], live[600];
	make_temp_dir(dir, sizeof(dir), "cfg");
	snprintf(saved, sizeof(saved), "%s/nr_settings.json", dir);
	snprintf(live, sizeof(live), "%s/nr_settings.json.live", dir);
	remove_file_quiet(saved);
	remove_file_quiet(live);

	struct nr_live_settings defs;
	nr_live_settings_default(&defs);
	struct nr_settings_watcher sw;
	nr_settings_watcher_init(&sw, &defs, 'A', saved);

	write_text_file(saved,
		"{\"profile\":\"cinematic\",\"intensity\":1.25,\"temporal\":0.75,"
		"\"cut_limit\":0.25,\"hold\":0.1,\"release\":12,\"min_extent\":640,"
		"\"weights\":\"ignored.safetensors\",\"extra\":[1,{\"x\":true}]}");
	check(nr_settings_watcher_refresh(&sw, 1) == 1, "settings saved refresh");
	check(strcmp(sw.live.profile, "cinematic") == 0, "settings profile parsed");
	check(fabsf(sw.live.intensity - 1.25f) < 1e-5f, "settings intensity parsed");
	check(fabsf(sw.live.temporal - 0.75f) < 1e-5f, "settings temporal parsed");
	check(sw.live.min_extent == 640, "settings min_extent parsed");
	check(sw.said_weights_gone == 1, "weights warning latched");
	check(sw.preset == 'A', "preset defaults A");

	/* Active live preview with alive PID + preset B */
	char live_json[256];
	snprintf(live_json, sizeof(live_json),
		 "{\"preset\":\"B\",\"intensity\":0.5,\"menu_pid\":%lu,\"menu_confirmed\":false}",
		 self_pid_ul());
	write_text_file(live, live_json);
	check(nr_settings_watcher_refresh(&sw, 1) == 1, "live preview refresh");
	check(fabsf(sw.live.intensity - 0.5f) < 1e-5f, "live preview intensity overlay");
	check(sw.preset == 'B', "live preview preset B");

	/* Removing unconfirmed preview reverts to saved & default preset */
	remove_file_quiet(live);
	check(nr_settings_watcher_refresh(&sw, 1) == 1, "removing live preview triggers refresh");
	check(fabsf(sw.live.intensity - 1.25f) < 1e-5f, "reverted intensity to saved");
	check(sw.preset == 'A', "reverted preset to A");

	/* Dead PID unconfirmed preview is ignored; confirmed preview is kept */
	write_text_file(live, "{\"intensity\":0.25,\"menu_pid\":99999999,\"menu_confirmed\":false}");
	(void)nr_settings_watcher_refresh(&sw, 1);
	check(fabsf(sw.live.intensity - 1.25f) < 1e-5f, "dead unconfirmed preview ignored");

	write_text_file(live, "{\"intensity\":0.85,\"menu_pid\":99999999,\"menu_confirmed\":true}");
	check(nr_settings_watcher_refresh(&sw, 1) == 1, "dead confirmed preview applied");
	check(fabsf(sw.live.intensity - 0.85f) < 1e-5f, "confirmed preview intensity");

	/* Malformed preview JSON leaves active state intact rather than crashing */
	write_text_file(live, "{broken_json");
	(void)nr_settings_watcher_refresh(&sw, 1);
	check(fabsf(sw.live.intensity - 0.85f) < 1e-5f || fabsf(sw.live.intensity - 1.25f) < 1e-5f,
	      "invalid JSON handled gracefully");

	/* Removing both files restores defaults */
	remove_file_quiet(live);
	remove_file_quiet(saved);
	check(nr_settings_watcher_refresh(&sw, 1) == 1, "deleting saved restores defaults");
	check(strcmp(sw.live.profile, defs.profile) == 0 &&
	      fabsf(sw.live.intensity - defs.intensity) < 1e-5f,
	      "restored default live settings");

	nr_settings_watcher_free(&sw);
	remove_dir_quiet(dir);
	printf("test_daemon_c: settings watcher ok\n");
}

static void fill_valid_vk(struct nr_gpu_header *h, struct nr_gpu_packet *p,
			  uint32_t action, uint32_t version)
{
	memset(h, 0, sizeof(*h));
	memset(p, 0, sizeof(*p));
	h->magic = NR_GPU_MAGIC;
	h->width = 1280u;
	h->height = 720u;
	h->format = NR_VK_FORMAT_B8G8R8A8_UNORM;

	p->action = action;
	p->pid = 42u;
	p->width = h->width;
	p->height = h->height;
	p->format = h->format;
	p->input_memory_type = 1u;
	p->output_memory_type = 2u;
	p->version = version;
	p->session = 0x9876543210203040ULL;
	p->bytes = 1280ULL * 720ULL * 4ULL;
	p->input_alloc = p->bytes + 256ULL;
	p->output_alloc = p->bytes + 256ULL;
	p->input_memory = 100ULL;
	p->output_memory = 101ULL;
	if (version == NR_GPU_VERSION) {
		p->ready_sem = 102ULL;
		p->done_sem = 103ULL;
	}
}

static void fill_valid_d3d12(struct nr_gpu_header *h, struct nr_gpu_packet *p,
			     uint32_t action, uint64_t val)
{
	fill_valid_vk(h, p, action, NR_GPU_D3D12_VERSION);
	p->input_memory_type = 0u;
	p->output_memory_type = 0u;
	p->input_alloc = p->bytes;
	p->output_alloc = p->bytes + sizeof(struct nr_gpu_stamp);
	p->ready_sem = 102ULL;
	p->done_sem = val;
	memset(p->device_uuid + 8, 0, 8);
}

static void test_gpu_packet_validation(void)
{
	struct nr_gpu_header h;
	struct nr_gpu_packet p;
	char err[256] = "";

	fill_valid_vk(&h, &p, NR_GPU_HELLO, NR_GPU_VERSION);
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) == 0, "valid vk1 HELLO");

	fill_valid_vk(&h, &p, NR_GPU_FRAME, NR_GPU_FENCED_VERSION);
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) == 0, "valid vk2 FRAME");

	fill_valid_d3d12(&h, &p, NR_GPU_HELLO, 0ULL);
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) == 0, "valid d3d12 HELLO");

	fill_valid_d3d12(&h, &p, NR_GPU_FRAME, 5ULL);
	p.input_alloc = p.bytes + NR_GPU_MOTION_BYTES(p.width, p.height);
	p.driver_uuid[0] = 3u; /* motion_from = 3 */
	p.driver_uuid[8] = 7u; /* tells resets (2) + reset_at (1) + shrunk (4) */
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) == 0, "valid d3d12 FRAME w/ motion+flags");
	check(nr_gpu_motion_from(&p) == 3ULL && nr_gpu_tells_resets(&p) &&
	      nr_gpu_reset_at(&p) && nr_gpu_shrunk(&p) && nr_gpu_carries_motion(&p),
	      "d3d12 bitfield helpers match");

	/* Reject cases */
	fill_valid_vk(&h, &p, NR_GPU_HELLO, NR_GPU_VERSION);
	h.magic = 0x12345678u;
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject bad magic");

	fill_valid_vk(&h, &p, NR_GPU_HELLO, NR_GPU_VERSION);
	p.version = 4u;
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject unknown version");

	fill_valid_vk(&h, &p, NR_GPU_HELLO, NR_GPU_VERSION);
	p.session = 0ULL;
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject zero session");

	fill_valid_vk(&h, &p, NR_GPU_HELLO, NR_GPU_VERSION);
	p.width = 640u;
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject header/packet mismatch");

	fill_valid_vk(&h, &p, NR_GPU_HELLO, NR_GPU_VERSION);
	h.format = 64u;
	p.format = 64u;
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject unsupported format");

	fill_valid_vk(&h, &p, NR_GPU_HELLO, NR_GPU_VERSION);
	p.output_memory = p.input_memory;
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject aliased buffers");

	fill_valid_d3d12(&h, &p, NR_GPU_FRAME, 0ULL);
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject d3d12 FRAME without fence value");

	fill_valid_d3d12(&h, &p, NR_GPU_FRAME, 5ULL);
	p.output_alloc = p.bytes;
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject d3d12 missing stamp room");

	fill_valid_d3d12(&h, &p, NR_GPU_FRAME, 5ULL);
	p.driver_uuid[0] = 5ULL; /* >= done_sem */
	p.input_alloc = p.bytes + NR_GPU_MOTION_BYTES(p.width, p.height);
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject d3d12 future motion_from");

	fill_valid_d3d12(&h, &p, NR_GPU_FRAME, 5ULL);
	p.driver_uuid[0] = 2ULL; /* motion without room in input_alloc */
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject d3d12 motion without room");

	fill_valid_d3d12(&h, &p, NR_GPU_FRAME, 5ULL);
	p.driver_uuid[8] = 1u; /* reset_at without tells_resets */
	check(nr_gpu_packet_validate(&h, &p, err, sizeof(err)) != 0, "reject d3d12 invalid reset flag 1");

	printf("test_daemon_c: packet validation ok\n");
}

/* `--frame-lines`: the C daemon's frame lines for test_daemon_c.py, which holds them to the Python
 * daemon's own (`print_gpu_frame`, `gpu_line`) and feeds them to setup's and Save report's parsers.
 * Each line is "name<TAB>text". */
static void print_frame_lines(void)
{
	struct nr_frame_line f;
	char line[640], head[160], middle[224];

	/* A D3D12 frame in C, along the game's motion. */
	memset(&f, 0, sizeof f);
	f.width = 1920; f.height = 1080; f.vk_format = NR_VK_FORMAT_R8G8B8A8_UNORM;
	f.total_s = 0.0544; f.cut = 0.00108; f.network_ms = 42.4;
	f.network_w = 768; f.network_h = 448; f.render_scale = 0.4f;
	f.transport = nr_transport_name(NR_GPU_D3D12_VERSION);
	f.prep_ms = 4.3734; f.compose_ms = 0.0702;
	f.history = 1; f.motion = 1; f.joined = 1; f.in_c = 1;
	if (nr_format_frame_line(&f, line, sizeof line) < 0) { printf("error\tformat\n"); return; }
	printf("d3d12\t%s\n", line);
	nr_format_line_parts(&f, head, sizeof head, middle, sizeof middle);
	printf("head\t%s\n", head);
	printf("middle\t%s\n", middle);
	/* The same frame as libxmx's `xmx_serve` writes a steady one, its numbers between the parts. */
	printf("steady\t%s%.3fs  change off  cut %.4f  gpu 0+%.0f+0ms  %s%.3fms compose=%.3fms history=%s%s%s%s joined c\n",
	       head, 0.0551, 0.00112, 43.0, middle, 4.391, 0.069, "moved", "", "", "");
	/* The same frame pillarboxed, 120 columns either side: the letterbox's words first in the
	 * second part, so that the steady frames say them where the line does. */
	f.columns_skipped = 240;
	nr_format_line_parts(&f, head, sizeof head, middle, sizeof middle);
	printf("boxed_middle\t%s\n", middle);
	printf("boxed_steady\t%s%.3fs  change off  cut %.4f  gpu 0+%.0f+0ms  %s%.3fms compose=%.3fms history=%s%s%s%s joined c\n",
	       head, 0.0551, 0.00112, 43.0, middle, 4.391, 0.069, "moved", "", "", "");
	nr_format_frame_line(&f, line, sizeof line);
	printf("boxed_d3d12\t%s\n", line);

	/* A shrunk frame at the game's reset, its cut past the limit, at a scale float rounds. */
	memset(&f, 0, sizeof f);
	f.width = 768; f.height = 432; f.vk_format = NR_VK_FORMAT_B8G8R8A8_UNORM;
	f.total_s = 0.0249; f.cut = 0.21875; f.network_ms = 9.5;
	f.network_w = 768; f.network_h = 448; f.render_scale = 0.45f;
	f.transport = nr_transport_name(NR_GPU_D3D12_VERSION);
	f.prep_ms = 0.606; f.compose_ms = 0.185;
	f.history = 1; f.game_reset = 1; f.cut_over = 1; f.shrunk = 1; f.joined = 1; f.in_c = 1;
	nr_format_frame_line(&f, line, sizeof line);
	printf("shrunk\t%s\n", line);

	/* A Vulkan client's frame with the change metric on, no history, six submissions. */
	memset(&f, 0, sizeof f);
	f.width = 1280; f.height = 720; f.vk_format = 64;
	f.total_s = 0.0171; f.has_change = 1; f.change = 0.0123456; f.cut = 0.0;
	f.network_ms = 12.0; f.network_w = 512; f.network_h = 320; f.render_scale = 1.0f;
	f.transport = nr_transport_name(NR_GPU_VERSION);
	f.prep_ms = 1.2125; f.compose_ms = 1.5;
	nr_format_frame_line(&f, line, sizeof line);
	printf("vulkan\t%s\n", line);
	f.transport = nr_transport_name(NR_GPU_FENCED_VERSION);
	nr_format_frame_line(&f, line, sizeof line);
	printf("fenced\t%s\n", line);
	f.transport = "gpu-image-host";
	nr_format_frame_line(&f, line, sizeof line);
	printf("host\t%s\n", line);
	/* A host frame with an interface mask that held 6.25 % of the active region: a share that
	 * rounds half to even in both daemons' "%.0f". */
	f.has_interface = 1; f.interface_share = 57600.0 / 921600.0;
	nr_format_frame_line(&f, line, sizeof line);
	printf("masked\t%s\n", line);
	/* A letterboxed host frame, 80 rows of bars, as Dead or Alive 5 draws in a 4:3 window. */
	f.has_interface = 0;
	f.rows_skipped = 80;
	nr_format_frame_line(&f, line, sizeof line);
	printf("boxed\t%s\n", line);
}

/* `--live-defaults`: the live settings a C daemon starts from, which test_daemon_c.py holds to
 * `nr_knobs.KNOBS`' defaults. */
static void print_live_defaults(void)
{
	struct nr_live_settings live;
	nr_live_settings_default(&live);
	printf("render_scale %.9g\nmin_extent %d\nprofile %s\nintensity %.9g\ndetail_strength %.9g\n"
	       "colour_strength %.9g\ntemporal %.9g\nhold %.9g\nrelease %.9g\ncut_limit %.9g\n",
	       live.render_scale, live.min_extent, live.profile, live.intensity, live.detail_strength,
	       live.colour_strength, live.temporal, live.hold, live.release, live.cut_limit);
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "--frame-lines") == 0) {
		print_frame_lines();
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "--live-defaults") == 0) {
		print_live_defaults();
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "--endpoint-key") == 0) {
		char key[65], mname[1100];
		if (nr_endpoint_key(argv[2], key) != 0 ||
		    nr_endpoint_mutex_name(argv[2], mname, sizeof(mname)) != 0)
			return 1;
		printf("%s %s\n", key, mname);
		return 0;
	}

	test_sha256_and_endpoint_keys();
	test_endpoint_owner_self();
	test_settings_watcher();
	test_gpu_packet_validation();

	if (g_failures > 0) {
		fprintf(stderr, "%d checks failed\n", g_failures);
		return 1;
	}
	printf("test_daemon_c: ALL HOST TESTS PASSED\n");
	return 0;
}
