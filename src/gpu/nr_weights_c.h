/*
 * nr_weights_c.h — network topology, E4M3 encoding, weight transforms, and DeviceWeights in C.
 * Matches src/ref/nr_topology.py, src/ref/nr_model.py, src/gpu/nr_resident.py,
 * src/gpu/nr_frame_resident.py, and src/gpu/xmxres.py.
 */
#ifndef NR_WEIGHTS_C_H
#define NR_WEIGHTS_C_H

#include "nr_safetensors.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NR_MAX_STAGE_DEPTH 32
#define NR_BOTTLENECK_DEPTH 8
#define NR_MAX_BLOCKS 256

struct nr_topology {
	int depths[5];
	char preset; /* 'A', 'B', or 0 */
	int stem;
	int merge;
	int head;
	int block_count;
	struct {
		int blocks[NR_MAX_STAGE_DEPTH];
		int count;
		int transition;
		int heads;
	} encoder[4];
	int split_encoder[NR_MAX_STAGE_DEPTH];
	int split_encoder_count;
	int bottleneck[NR_BOTTLENECK_DEPTH];
	int split_decoder[NR_MAX_STAGE_DEPTH];
	int split_decoder_count;
	struct {
		int upsample;
		int blocks[NR_MAX_STAGE_DEPTH];
		int count;
		int skip_level;
		int heads;
	} decoder[4];
	uint8_t has_phase[NR_MAX_BLOCKS];
	uint8_t phase[NR_MAX_BLOCKS];
};

/* Weight-upload capability flags matching xmxres.Runtime + nr_resident. */
struct nr_weight_caps {
	int e4m3_weights;
	int weights_by_column;
	int fused_by_column;
	int staged_window_packed;
	int fuse_branched_ffn;
	int c32_by_column;    /* NR_C32_BY_COLUMN != "0" (default 1) */
	int wide_e4m3_all;    /* NR_WIDE_E4M3 == "all" */
	int wide_e4m3_min;    /* threshold (512 by default, <=0 disables unless wide_e4m3_all) */
};

struct nr_wbuf {
	int id;
	uint64_t nbytes;
	int e4m3;
	int by_column;
};

enum {
	NR_BLOCK_NONE = 0,
	NR_BLOCK_WINDOW = 1,
	NR_BLOCK_SPLIT = 2,
	NR_BLOCK_GLOBAL = 3
};

struct nr_block_weights {
	int kind;
	int index;
	int heads;
	int channels;
	int groups;       /* split: channels/64; branched window: channels/32 */
	int hidden_width; /* global: expand.shape[1] */
	int branched;
	int origin_y;
	int origin_x;
	/* Window block & split & global buffers (unused fields have id = -1) */
	struct nr_wbuf qkv;
	struct nr_wbuf out;
	struct nr_wbuf bias;
	struct nr_wbuf scale;
	struct nr_wbuf attn_cos;
	struct nr_wbuf ffn_cos;
	struct nr_wbuf expand;
	struct nr_wbuf branch;    /* window only */
	struct nr_wbuf ffn_out;   /* branched window only */
	/* Split-only */
	struct nr_wbuf first;
	struct nr_wbuf project;
	struct nr_wbuf weight3;
	/* Global-only */
	struct nr_wbuf ffn_proj;
};

struct nr_edge_weights {
	int ready;
	int index;
	int is_up;
	int out_channels;
	struct nr_wbuf weight0;
	struct nr_wbuf sine; /* id = -1 on down */
};

struct nr_device_weights {
	struct nr_topology topo;
	float blend_scale;
	struct nr_weight_caps caps;
	struct nr_wbuf adapter;
	struct nr_edge_weights bottleneck;
	struct nr_edge_weights decoder_input;
	struct nr_wbuf merge_sin;
	struct nr_wbuf merge_cos;
	struct nr_wbuf merge_sincos;
	struct nr_wbuf head;
	struct nr_block_weights blocks[NR_MAX_BLOCKS];
	struct nr_edge_weights down_edges[NR_MAX_BLOCKS];
	struct nr_edge_weights up_edges[NR_MAX_BLOCKS];
};

/* Topology & preset helpers */
int nr_topology_init(struct nr_topology *t, const int depths[5], char *err, size_t err_cap);
int nr_topology_from_safetensors(const struct nr_safetensors *st, struct nr_topology *t,
				 char *err, size_t err_cap);
void nr_topology_window_origin(const struct nr_topology *t, int index, int *out_y, int *out_x);
int nr_blend_scale_of(const struct nr_safetensors *st, const struct nr_topology *t, float *out);

/* Preset selection ("A" / "B") matching nr_weight_models.py */
char nr_preset_of(const char *value);
int nr_preset_weights_path(const char *work_dir, char preset, char *out, size_t cap);

/* E4M3 lookup & transform helpers (exact parity with xmxres.py and nr_model.py) */
void nr_e4m3_build_lookup(int16_t out_table[65536]);
/* Convert `nelem` FP16 elements with trailing dimension `cols` (% 4 == 0) into swizzled E4M3
 * bytes ([0,2,1,3] per 4 cols). Returns 0 on success, -1 if non-representable or cols % 4 != 0. */
int nr_e4m3_encode_f16(const uint16_t *src, size_t nelem, size_t cols, uint8_t *dst);

/* Recover attention bias fragment swizzle order for (heads, 64, 64) tensor into F32. */
int nr_recover_attention_bias_f32(const struct nr_st_tensor *t, float *dst, size_t max_elems);

/* Fold branched FFN expansion (G,4,G,32,32) -> (G,G*32,128) and branch (G,4,32,32) -> (G,128,32). */
int nr_fused_branched_f16(const struct nr_st_tensor *exp_t, const struct nr_st_tensor *br_t,
			  uint16_t *exp_out, size_t exp_cap,
			  uint16_t *br_out, size_t br_cap);

/* Upload F16 array with runtime.weight() rules:
 *   by_column_override: -1 = auto, 0 = false, 1 = true */
int nr_upload_f16_buf(const uint16_t *data, size_t nelem, struct nr_wbuf *out);
int nr_upload_f32_buf(const float *data, size_t nelem, struct nr_wbuf *out);
int nr_upload_st_f32(const struct nr_st_tensor *t, struct nr_wbuf *out);
int nr_upload_st_f16(const struct nr_st_tensor *t, struct nr_wbuf *out);
int nr_upload_weight_f16(const uint16_t *data, int ndim, const uint64_t *shape,
			 const struct nr_weight_caps *caps, int want_e4m3,
			 int by_column_override, struct nr_wbuf *out);

/* DeviceWeights lifecycle */
void nr_weight_caps_from_runtime(struct nr_weight_caps *caps, int fuse_branched_ffn);
int nr_device_weights_init(struct nr_device_weights *dw, const struct nr_safetensors *st,
			   const struct nr_weight_caps *caps, char *err, size_t err_cap);
const struct nr_block_weights *nr_device_weights_block(struct nr_device_weights *dw,
						       const struct nr_safetensors *st,
						       int index, int heads, int family,
						       char *err, size_t err_cap);
const struct nr_edge_weights *nr_device_weights_edge(struct nr_device_weights *dw,
						     const struct nr_safetensors *st,
						     int index, int is_up,
						     char *err, size_t err_cap);
void nr_device_weights_free(struct nr_device_weights *dw);

#ifdef __cplusplus
}
#endif

#endif /* NR_WEIGHTS_C_H */
