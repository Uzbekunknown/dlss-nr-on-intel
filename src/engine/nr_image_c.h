#ifndef NR_IMAGE_C_H
#define NR_IMAGE_C_H

#include "nr_net_c.h"
#include "xmx.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* VkFormat constants accepted by the GPU image path */
enum {
	NR_VK_FORMAT_R8G8B8A8_UNORM = 37,
	NR_VK_FORMAT_R8G8B8A8_SRGB  = 43,
	NR_VK_FORMAT_B8G8R8A8_UNORM = 44,
	NR_VK_FORMAT_B8G8R8A8_SRGB  = 50,
	NR_VK_FORMAT_A2B10G10R10_UNORM_PACK32 = 64
};

/* nr_daemon.MASK_COVERAGE_LIMIT: an interface mask holding more of the active region is the scene
 * standing still, and is dropped. */
#define NR_MASK_COVERAGE_LIMIT 0.55

/* image_preprocess.comp push flags */
enum {
	NR_IMG_PREP_BGRA         = 1u,
	NR_IMG_PREP_HISTORY      = 2u,
	NR_IMG_PREP_SOURCE_RGB32 = 4u,
	NR_IMG_PREP_OUTPUT_RGB32 = 8u,
	NR_IMG_PREP_TEN          = 16u
};

/* image_compose.comp push flags */
enum {
	NR_IMG_COMP_BGRA           = 1u,
	NR_IMG_COMP_HISTORY        = 2u,
	NR_IMG_COMP_PREVIOUS       = 4u,
	NR_IMG_COMP_KEEP           = 8u,
	NR_IMG_COMP_GRADE          = 16u,
	NR_IMG_COMP_COMPOSED       = 32u,
	NR_IMG_COMP_MOVED          = 64u,
	NR_IMG_COMP_PREVIOUS_RAW   = 512u,
	NR_IMG_COMP_DETAIL_ROWS    = 1024u,
	NR_IMG_COMP_DETAIL_COLUMNS = 2048u,
	NR_IMG_COMP_DETAIL_CHANGE  = 4096u,
	NR_IMG_COMP_TEN            = 8192u,
	NR_IMG_COMP_MASK           = 16384u,
	NR_IMG_COMP_SAVE_PREV_RAW  = 32768u
};

/* image_history.comp modes */
enum {
	NR_IMG_HIST_ACTIVE = 0u,
	NR_IMG_HIST_INNER  = 1u
};

#define NR_IMG_DETAIL_RADIUS 4.0f
#define NR_IMG_DETAIL_TAPS   64
#define NR_IMG_STALE         0.12f
#define NR_IMG_HOLD_RAMP     4.0f
#define NR_IMG_BLEND_SCALE   0.73974609375f

struct nr_profile_desc {
	const char *name;
	float normalized_style;
	float local_tone_strength;
	float local_structure_strength;
	int has_automatic_mask;
	float skin_structure_strength;
	float automatic_mask_structure_strength;
};

struct nr_live_settings {
	char profile[32];
	float intensity;
	float detail_strength;
	float colour_strength;
	float render_scale;
	float temporal;
	float cut_limit;
	float hold;
	float release;
	int min_extent;
};

struct nr_crop {
	int top;
	int bottom;
	int left;
	int right;
};

/* Pure helpers (host-testable without Vulkan) */
void nr_live_settings_default(struct nr_live_settings *live);
const struct nr_profile_desc *nr_profile_find(const char *name);
int nr_format_supported(int vk_format);
/* The most held pixels an interface mask may count in an active region of `area` pixels and still
 * be used: nr_daemon's `held.mean() > MASK_COVERAGE_LIMIT`, in double, false up to it. */
uint32_t nr_interface_limit(uint64_t area);
int nr_format_is_bgra(int vk_format);

uint16_t nr_float_to_half_bits(float f);
float nr_half_quantize_f32(float f);
void nr_feature_lanes(float normalized_style, float local_tone_strength,
		      float local_structure_strength, int has_automatic_mask,
		      float skin_structure_strength,
		      float automatic_mask_structure_strength,
		      float out_lanes[5]);
int nr_grade_for(float normalized_style, float local_tone_strength, float out_grade[3]);
float nr_release_slope(float levels);
void nr_gate_table(float blend_scale, float out_table[65536]);
int nr_gaussian_kernel(float sigma, float *out_weights, int max_taps);
int nr_deterministic_noise_f16(int height, int width, int frame_index, uint16_t *out_f16);
void nr_render_extent(int width, int height, double scale, int minimum,
		      int *out_w, int *out_h);
void nr_linear_grid(uint32_t workgroups, uint32_t *out_gx, uint32_t *out_gy);
int nr_image_spv_path(const struct nr_rt *rt, const char *env_name, const char *filename,
		      char *out, size_t cap);

int nr_stats_bounds_hold(const uint32_t checks[8]);
void nr_stats_scan_letterbox(const uint32_t *maxima, int width, int height,
			     struct nr_crop *out_crop);
int nr_stats_delta_eval(const uint32_t words[3], int width, int height, int channels,
			int has_threshold, double threshold,
			double *out_value, double *out_error_bound, int *out_needs_exact);

/* GPU Image Resampler & Preprocessor (`image_preprocess.spv`) */
struct nr_img_prep {
	int pipeline_id;
	int width;
	int height;
	int vk_format; /* -1 for RGB32 source */
	struct nr_crop crop;
	int active_h;
	int active_w;
	int inner_h;
	int inner_w;
	int network_h;
	int network_w;
	float ratio_x;
	float ratio_y;
	uint64_t source_nbytes;
	uint64_t output_nbytes;
	uint64_t feature_nbytes;
	uint64_t history_nbytes;
	int has_noise;
	int frame_index;
	int noise_buf;
};

int nr_img_prep_init(struct nr_img_prep *p, const struct nr_rt *rt,
		     int width, int height, int vk_format,
		     int inner_w, int inner_h, int network_w, int network_h,
		     const struct nr_crop *crop, int with_noise, int frame_index,
		     char *err, size_t err_cap);
/* As nr_img_prep_init with the noise, its halves made before at this field and frame index
 * (nr_deterministic_noise_f16); NULL makes them, as nr_img_prep_init does. */
int nr_img_prep_init_noise(struct nr_img_prep *p, const struct nr_rt *rt,
			   int width, int height, int vk_format,
			   int inner_w, int inner_h, int network_w, int network_h,
			   const struct nr_crop *crop, int frame_index, const uint16_t *noise_f16,
			   char *err, size_t err_cap);
int nr_img_prep_record_resample(const struct nr_img_prep *p, int source_buf, int target_buf,
				char *err, size_t err_cap);
int nr_img_prep_record(const struct nr_img_prep *p, int raw_buf, int target_buf,
		       int history_buf, float normalized_style,
		       float local_tone_strength, float local_structure_strength,
		       int has_automatic_mask, float skin_structure_strength,
		       float automatic_mask_structure_strength,
		       char *err, size_t err_cap);
void nr_img_prep_free(struct nr_img_prep *p);

/* GPU Image Composer (`image_compose.spv`) */
struct nr_img_compose {
	int pipeline_id;
	int frame_h;
	int frame_w;
	int head_h;
	int head_w;
	int head_row_width;
	int head_channels;
	struct nr_crop crop;
	int height;
	int width;
	int bgra;
	int ten;             /* A2B10G10R10 (NR_IMG_COMP_TEN) */
	int masked;          /* the next record holds the interface mask (`nr_img_compose_set_mask`) */
	uint32_t mask_words[3];
	int encoded_buf;
	int neural_buf;
	int composed_buf;
	int rows_buf;
	int weights_buf;
	int settings_buf;
	float settings[16];
	float uploaded_settings[16];
	int has_uploaded_settings;
	float uploaded_blend_scale;
	int has_uploaded_blend_scale;
	int keep_neural;
	int has_grade;
	float detail_strength;
	float colour_strength;
	float radius;
	int has_radius;
	int taps;
};

int nr_img_compose_fallback_reason(int vk_format, float detail_strength,
				   float colour_strength, int has_interface,
				   char *reason, size_t reason_cap);
int nr_img_compose_init(struct nr_img_compose *c, const struct nr_rt *rt,
			int frame_w, int frame_h, int head_w, int head_h,
			int vk_format, const struct nr_crop *crop,
			int head_row_width, int head_channels,
			char *err, size_t err_cap);
int nr_img_compose_configure(struct nr_img_compose *c, float intensity,
			     float history_confidence, float history_hold,
			     float history_release, float blend_scale,
			     const float *grade3, int keep_neural,
			     float detail_strength, float colour_strength,
			     float detail_radius, char *err, size_t err_cap);
int nr_img_compose_record(struct nr_img_compose *c, int raw_buf, int head_buf,
			  int history_buf, int previous_buf, int target_buf,
			  int composed, uint64_t motion_addr, float stale,
			  int previous_raw, int *out_encoded_buf,
			  char *err, size_t err_cap);
/* The interface mask for records made with `masked` set: its buffer (image_mask.glsl), counted
 * into by `nr_img_stats_record_interface`, and the count past which it is dropped. Uploads the
 * settings' first words, so outside a recording, and only when either changed. */
int nr_img_compose_set_mask(struct nr_img_compose *c, int mask_buf, uint32_t limit,
			    char *err, size_t err_cap);
void nr_img_compose_free(struct nr_img_compose *c);

/* GPU Image Stats (`image_stats.spv`) */
#define NR_STATS_MAX_SLOTS 8

struct nr_stats_slot {
	char name[24];
	int partials_buf;
	uint64_t partials_bytes;
	int scalars_buf;
};

struct nr_img_stats {
	int pipeline_id;
	int output_buf;
	uint64_t output_bytes;
	int partials_buf;
	uint64_t partials_bytes;
	int scalars_buf;
	int key_valid;
	int key_width;
	int key_height;
	int key_vk_format;
	struct nr_crop bounds;
	double last_delta_error_bound;
	int last_delta_fallback;
	struct nr_stats_slot slots[NR_STATS_MAX_SLOTS];
	int slot_count;
};

int nr_img_stats_init(struct nr_img_stats *s, const struct nr_rt *rt,
		      char *err, size_t err_cap);
int nr_img_stats_ensure_output(struct nr_img_stats *s, uint32_t count,
			       char *err, size_t err_cap);
struct nr_stats_slot *nr_img_stats_ensure_slot(struct nr_img_stats *s, const char *slot_name,
					       uint32_t count, char *err, size_t err_cap);
int nr_img_stats_cached_region(const struct nr_img_stats *s, int width, int height,
			       int vk_format, struct nr_crop *out_crop);
int nr_img_stats_find_region(struct nr_img_stats *s, int raw_buf, int width, int height,
			     int vk_format, struct nr_crop *out_crop,
			     char *err, size_t err_cap);
int nr_img_stats_region(struct nr_img_stats *s, int raw_buf, int width, int height,
			int vk_format, struct nr_crop *out_crop,
			char *err, size_t err_cap);
/* The interface mask's held pixels inside `bounds`, counted into its buffer's first word, which the
 * host left at zero (image_stats.comp mode 6), recorded into the caller's commands. */
int nr_img_stats_record_interface(struct nr_img_stats *s, int mask_buf, int width, int height,
				  const struct nr_crop *bounds, char *err, size_t err_cap);
int nr_img_stats_record_region_check(struct nr_img_stats *s, int raw_buf, int width, int height,
				     char *err, size_t err_cap);
int nr_img_stats_eval_region_check(const struct nr_img_stats *s, int *out_holds,
				   char *err, size_t err_cap);
int nr_img_stats_record_delta(struct nr_img_stats *s, int a_buf, int b_buf,
			      int width, int height, int channels, const char *slot_name,
			      char *err, size_t err_cap);
int nr_img_stats_record_raw_delta(struct nr_img_stats *s, int a_buf, int b_buf,
				  int width, int height, const struct nr_crop *bounds,
				  int vk_format, const char *slot_name,
				  char *err, size_t err_cap);
int nr_img_stats_eval_delta(struct nr_img_stats *s, int width, int height, int channels,
			    const char *slot_name, int has_threshold, double threshold,
			    double *out_val, char *err, size_t err_cap);
int nr_img_stats_eval_raw_delta(struct nr_img_stats *s, int active_w, int active_h,
				const char *slot_name, int has_threshold, double threshold,
				double *out_val, char *err, size_t err_cap);
int nr_img_stats_delta(struct nr_img_stats *s, int a_buf, int b_buf,
		       int width, int height, int channels,
		       int has_threshold, double threshold, double *out_val,
		       char *err, size_t err_cap);
int nr_img_stats_exact_delta(struct nr_img_stats *s, uint64_t elements, uint32_t count,
			     int partials_buf, double *out_val,
			     char *err, size_t err_cap);
int nr_img_stats_record_nonfinite(struct nr_img_stats *s, int a_buf, int width, int height,
				  int channels, const char *slot_name,
				  char *err, size_t err_cap);
int nr_img_stats_eval_nonfinite(const struct nr_img_stats *s, const char *slot_name,
				uint32_t *out_bad, char *err, size_t err_cap);
int nr_img_stats_nonfinite(struct nr_img_stats *s, int a_buf, int width, int height,
			   int channels, uint32_t *out_bad, char *err, size_t err_cap);
void nr_img_stats_free(struct nr_img_stats *s);

/* GPU Image Follower (`image_history.spv`) */
struct nr_img_follow {
	int pipeline_id;
	int frame_h;
	int frame_w;
	struct nr_crop crop;
	int height;
	int width;
	int inner_h;
	int inner_w;
	int full_buf;
	int pixels_buf;
	int known_buf;
	int resampled_buf;
	int inner_buf;
	int moved_buf;
	int known_inner_buf;
	int zeros_buf;
	/* Deferred active pass state when active_pass=0 and cut fallback needs active_known */
	uint64_t pending_motion;
	int pending_neural;
	int pending_previous;
	int pending_active;
	int active_done;
};

int nr_img_follow_init(struct nr_img_follow *fl, const struct nr_rt *rt,
		       int frame_w, int frame_h, const struct nr_crop *crop,
		       int inner_w, int inner_h, char *err, size_t err_cap);
int nr_img_follow_record(struct nr_img_follow *fl, uint64_t motion_addr,
			 int neural_buf, int previous_buf, int active_buf,
			 int previous_inner_buf, int inner_buf, int active_pass,
			 char *err, size_t err_cap);
int nr_img_follow_record_direct(struct nr_img_follow *fl, uint64_t motion_addr,
				int neural_buf, int previous_buf, int active_buf,
				int history_inner_buf, int previous_inner_buf, int inner_buf,
				int active_pass, char *err, size_t err_cap);
int nr_img_follow_record_cut(const struct nr_img_follow *fl, struct nr_img_stats *stats,
			     int inner_buf, char *err, size_t err_cap);
int nr_img_follow_eval_cut(struct nr_img_follow *fl, struct nr_img_stats *stats,
			   double limit, int *out_has_cut, double *out_cut,
			   char *err, size_t err_cap);
int nr_img_follow_cut(struct nr_img_follow *fl, struct nr_img_stats *stats,
		      int inner_buf, double limit, int *out_has_cut, double *out_cut,
		      char *err, size_t err_cap);
void nr_img_follow_free(struct nr_img_follow *fl);

/* External buffer hand-over / submission joining descriptor */
struct nr_gpu_ownership {
	int enabled;          /* 0 = standalone unjoined submission */
	int taken_only;       /* 1 = already acquired before fallback (_Taken) */
	int external_a;       /* -1 for LocalSubmits */
	int external_b;       /* -1 for LocalSubmits */
	int wait_sem;         /* -1 if none */
	int signal_sem;       /* -1 if none */
	uint64_t wait_value;
	uint64_t signal_value;
	uint64_t stamp_offset;
	uint32_t stamp_bytes;
	uint8_t stamp[64];
	int acquired;
	int released;
};

struct nr_img_last {
	double preprocess_ms;
	double network_ms;
	double compose_ms;
	double metadata_history_ms;
	int network_w;
	int network_h;
	int has_change;
	double change;
	double cut;
	int history;
	int motion;
	struct nr_crop crop;
	int cut_over;
	int joined;
	int in_c;
};

/* Cached pre-recorded submissions (`first`, `pre`, `post`) keyed by parity and mode */
#define NR_FG_MAX_GRAPHS 16

enum {
	NR_FG_FIRST = 0,
	NR_FG_PRE   = 1,
	NR_FG_POST  = 2
};

struct nr_fg_entry {
	int valid;
	int kind;          /* NR_FG_FIRST / PRE / POST */
	int parity;        /* 0 or 1 */
	int flag;          /* cut (for first) or history (for pre/post) */
	uint64_t motion;   /* motion address (for first/post) or 0/1 (for pre) */
	int graph_id;
};

#define NR_NOISE_KEPT 4

struct nr_img_pipe {
	struct nr_rt *rt;
	const struct nr_safetensors *st;
	struct nr_img_stats stats;
	struct nr_resident_frame frame;
	int frame_live;

	/* The layer's interface mask for the next `nr_img_pipe_process` of a host frame, a byte a
	 * pixel at the frame's extent, or NULL; the caller sets it and the call clears it. After
	 * the call, `interface_area` is the active region's pixels (0 without a mask) and
	 * `interface_count` the held ones there: above `nr_interface_limit(area)` the mask was
	 * dropped, as nr_daemon drops it. */
	const uint8_t *ui_mask;
	uint32_t interface_count;
	uint64_t interface_area;
	int mask_buf;
	uint64_t mask_bytes;
	uint8_t *mask_host;
	/* The noise channels' halves at the last NR_NOISE_KEPT network fields, the least recently
	 * used given up first, kept as the Python daemon keeps its (nr_frame._cached_noise, eight):
	 * a crop change makes the preparation again, and the noise took 8 ms of it at 448x320. */
	struct nr_noise_kept {
		uint16_t *halves;
		int h, w, index;
		uint64_t used;
	} noise[NR_NOISE_KEPT];
	uint64_t noise_clock;
	/* The network frames this pipeline has made, one a field, and how many of them uploaded
	 * the weights; the others took them from the frame before (test_image_c reads both). */
	uint32_t frames_made;
	uint32_t weights_made;

	/* Environment / feature toggles */
	int history_swap;
	int change_metric;
	int follow_in_compose;
	int raw_previous;
	int join_submits;
	int frame_in_c;

	/* Configured geometry & state */
	int configured;
	int cfg_width;
	int cfg_height;
	int cfg_fmt;
	struct nr_crop cfg_crop;
	int ih, iw, ah, aw;
	int net_h, net_w;
	int raw_mode;
	int has_follower;

	/* History key */
	int has_hkey;
	int hkey_width, hkey_height, hkey_fmt;
	struct nr_crop hkey_crop;
	char hkey_profile[32];
	int hkey_ih, hkey_iw;
	int hkey_raw_mode;
	int history_frames;
	int parity;

	/* Device scratch & ping-pong buffers */
	int active_buf;
	int inner_buf;
	int previous_inner_buf;
	int previous_active_buf;
	int previous_neural_buf;
	int previous_raw_buf;
	int history_inner_buf;

	struct nr_img_prep prep;
	int prep_live;
	struct nr_img_prep decode;
	int decode_live;
	struct nr_img_prep inner_decode;
	int inner_decode_live;
	struct nr_img_prep history_resize;
	int history_resize_live;
	struct nr_img_compose compose;
	int compose_live;
	struct nr_img_follow follower;
	int follower_live;

	/* Captured graph table (`_FrameGraphs` equivalent) */
	int fg_valid;
	int fg_raw_buf;
	int fg_out_buf;
	uint64_t fg_raw_gen;
	uint64_t fg_out_gen;
	int fg_width;
	int fg_height;
	int fg_fmt;
	struct nr_crop fg_crop;
	int fg_ih, fg_iw, fg_net_h, fg_net_w;
	char fg_profile[32];
	int fg_raw_mode;
	int fg_change_metric;
	int fg_temporal;
	int fg_keep_neural;
	int fg_has_grade;
	int fg_detailed;
	int fg_has_stats_key;
	struct nr_crop fg_stats_bounds;
	int fg_has_follower;
	int fg_stats_out_buf;
	uint64_t fg_stats_out_gen;
	int fg_slot_bufs[NR_STATS_MAX_SLOTS * 2];
	uint64_t fg_slot_gens[NR_STATS_MAX_SLOTS * 2];
	int fg_slot_count;
	struct nr_fg_entry fg_entries[NR_FG_MAX_GRAPHS];

	/* State kept for serve_table / resume_c */
	int c_last_valid;
	struct xmx_frame_args c_last_args;
	int c_last_raw_buf;
	int c_last_out_buf;
	int c_last_width;
	int c_last_height;
	int c_last_fmt;
	struct nr_crop c_last_crop;
	int c_last_ih, c_last_iw, c_last_ah, c_last_aw;
	uint64_t c_last_motion;
	uint32_t c_last_cut_count;
	uint32_t c_last_change_count;
	uint32_t c_last_follow_share_count;
	uint32_t c_last_follow_apart_count;

	struct nr_img_last last;
};

int nr_img_pipe_supported(const struct nr_img_pipe *p, int width, int height, int vk_format,
			  const struct nr_live_settings *live, int has_interface,
			  int diagnostic, char *reason, size_t reason_cap);
int nr_img_pipe_init(struct nr_img_pipe *p, struct nr_rt *rt,
		     const struct nr_safetensors *st, char *err, size_t err_cap);
void nr_img_pipe_reset_history(struct nr_img_pipe *p);
int nr_img_pipe_process(struct nr_img_pipe *p, int raw_buf, int width, int height,
			int vk_format, const struct nr_live_settings *live,
			uint64_t motion_addr, int out_buf, int game_reset,
			int motion_session, struct nr_gpu_ownership *own,
			int *out_result_buf, char *err, size_t err_cap);
int nr_img_pipe_serve_table(struct nr_img_pipe *p, struct xmx_serve_args *s,
			    const struct nr_live_settings *live,
			    char *err, size_t err_cap);
int nr_img_pipe_resume(struct nr_img_pipe *p, int raw_buf, int width, int height,
		       int vk_format, const struct nr_live_settings *live,
		       int out_buf, struct nr_gpu_ownership *own,
		       struct xmx_serve_args *s, int failed,
		       int *out_result_buf, char *err, size_t err_cap);
void nr_img_pipe_serve_state(struct nr_img_pipe *p, const struct xmx_serve_args *s,
			     int answered);
void nr_img_pipe_free(struct nr_img_pipe *p);

#ifdef __cplusplus
}
#endif

#endif /* NR_IMAGE_C_H */
