#ifndef NR_DAEMON_CORE_H
#define NR_DAEMON_CORE_H

#include "nr_gpu_wire.h"
#include "nr_image_c.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* src into dst[cap], cut short where it does not fit, as snprintf's "%s" cuts it: for copies
 * between buffers whose sizes gcc sees, where snprintf would warn of the cut. */
void nr_copy_cut(char *dst, size_t cap, const char *src);

/* Pure crypto / endpoint key helpers matching src/layer/nr_daemon_owner.py */
void nr_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);
int nr_endpoint_normalize(const char *endpoint, char *out, size_t cap);
int nr_endpoint_key(const char *endpoint, char out_hex[65]);
int nr_endpoint_mutex_name(const char *endpoint, char *out, size_t cap);

struct nr_endpoint_owner {
	char endpoint[1024];
	char canonical[1024];
	char key[65];
	char lock_name[1100];
	int owned;
	int abandoned;
#ifdef _WIN32
	void *handle; /* HANDLE */
#else
	int fd;
#endif
};

int nr_endpoint_owner_init(struct nr_endpoint_owner *own, const char *endpoint,
			   char *err, size_t err_cap);
/* Returns 1 if acquired, 0 if busy (held by another daemon), -1 on OS error. */
int nr_endpoint_owner_acquire(struct nr_endpoint_owner *own, char *err, size_t err_cap);
void nr_endpoint_owner_release(struct nr_endpoint_owner *own);

/* Settings watcher mirroring nr_daemon.py Settings (saved + .live preview overlay) */
struct nr_settings_file_state {
	char path[1024];
	int has_path;
	int has_stamp;
	int64_t stamp_ns;
	int settled;
	char *last_bytes;
	size_t last_len;
	int has_values;
	/* Parsed fields (only present flags are active) */
	int has_profile;       char profile[32];
	int has_intensity;     float intensity;
	int has_detail;        float detail_strength;
	int has_colour;        float colour_strength;
	int has_render_scale;  float render_scale;
	int has_temporal;      float temporal;
	int has_cut_limit;     float cut_limit;
	int has_hold;          float hold;
	int has_release;       float release;
	int has_min_extent;    int min_extent;
	int has_preset;        char preset;
	int has_weights_key;
	int has_menu_pid;      int64_t menu_pid;
	int menu_confirmed;
};

struct nr_settings_watcher {
	struct nr_live_settings defaults;
	struct nr_live_settings live;
	char default_preset;
	char preset;
	struct nr_settings_file_state saved;
	struct nr_settings_file_state preview;
	int said_weights_gone;
	int has_active_preview;
	struct nr_settings_file_state active_preview;
};

void nr_settings_watcher_init(struct nr_settings_watcher *sw,
			      const struct nr_live_settings *defaults,
			      char default_preset, const char *settings_path);
void nr_settings_watcher_free(struct nr_settings_watcher *sw);
/* Poll saved & .live files; updates sw->live and sw->preset, logs changes.
 * Returns 1 if anything changed, 0 otherwise. */
int nr_settings_watcher_refresh(struct nr_settings_watcher *sw, int quiet);
/* Populates settled paths/stamps for xmx_serve; returns 1 if both files are settled (or absent), 0 if unsettled. */
int nr_settings_watcher_settled_stamps(const struct nr_settings_watcher *sw,
				       const char *out_paths[2], int64_t out_stamps[2]);

/* Parse a raw UTF-8 JSON object string into `out` file state fields (used internally & by tests). */
int nr_parse_settings_json(const char *raw, size_t len,
			   struct nr_settings_file_state *out,
			   const char *source_name, int quiet);

/* Wire packet validation matching nr_gpu_transport.unpack_packet */
int nr_gpu_packet_validate(const struct nr_gpu_header *hdr,
			   const struct nr_gpu_packet *pkt,
			   char *err, size_t err_cap);
uint64_t nr_gpu_motion_from(const struct nr_gpu_packet *pkt);
int nr_gpu_tells_resets(const struct nr_gpu_packet *pkt);
int nr_gpu_reset_at(const struct nr_gpu_packet *pkt);
int nr_gpu_shrunk(const struct nr_gpu_packet *pkt);
int nr_gpu_carries_motion(const struct nr_gpu_packet *pkt);

const char *nr_format_name(int vk_format);

/* `transport=` as the Python daemon's `gpu_frame_done` names it, by the client's protocol. */
const char *nr_transport_name(uint32_t version);

/* A frame's line as the Python daemon's `print_gpu_frame` writes it, word for word: setup's
 * status (`windows_wizard_core._parse_log_line`) and Save report's digest
 * (`player_reports.FRAME`) read it. */
struct nr_frame_line {
	unsigned width, height;
	int vk_format;
	double total_s;
	int has_change;
	double change;
	double cut;
	double network_ms;
	int network_w, network_h;
	double render_scale;      /* the settings' own, also for a frame run at scale 1 (SHRUNK) */
	const char *transport;
	double prep_ms, compose_ms;
	int history, motion, game_reset, cut_over, shrunk, joined, in_c;
	/* The interface mask held `interface_share` of the active region, and was used (not dropped
	 * as the scene standing still): "  interface N% left alone", as the CPU path's line. */
	int has_interface;
	double interface_share;
	/* The rows and columns the letterbox left out of the frame's passes: "  letterbox Npx of rows
	 * and Mpx of columns skipped" after the network's time where either is not 0, as every frame
	 * line has it (`letterbox_note`), and first in `middle` for the steady frames' lines. */
	int rows_skipped, columns_skipped;
};
/* The whole line, without its newline; the length written, or -1 when `cap` is too small. */
int nr_format_frame_line(const struct nr_frame_line *f, char *out, size_t cap);
/* `gpu_line`: the line's two parts around its numbers, which the steady frames answered in C
 * (`xmx_serve`) write with their own; 0, or -1 when a part does not fit. */
int nr_format_line_parts(const struct nr_frame_line *f, char *head, size_t head_cap,
			 char *middle, size_t middle_cap);

#ifdef __cplusplus
}
#endif

#endif /* NR_DAEMON_CORE_H */
