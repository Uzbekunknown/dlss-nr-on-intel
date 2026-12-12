/*
 * nr_net_c.h — resident GPU runtime init, device probes, geometry, scratch arena,
 * and ResidentFrame network graph capture in C.
 * Matches src/ref/nr_frame.py, src/gpu/xmxres.py, src/gpu/nr_resident.py,
 * src/gpu/nr_frame_resident.py, and src/layer/nr_daemon.py.
 */
#ifndef NR_NET_C_H
#define NR_NET_C_H

#include "nr_safetensors.h"
#include "nr_weights_c.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	NR_FRAME_REPLAY = 0,
	NR_FRAME_SINGLE = 1,
	NR_FRAME_BLOCK = 2
};

struct nr_rt {
	char work_dir[512];
	/* Verified device capabilities */
	int e4m3_weights;
	int weights_by_column;
	int fused_by_column;
	int staged_window_packed;
	int window_merged;
	/* Feature & fusion toggles (matches xmxres.Runtime defaults & env overrides) */
	int fuse_qk;
	int batch_ffn;
	int input_fp16;
	int compact_head;
	int fuse_residual;
	int fuse_window_residual;
	int fuse_window_attention;
	int fuse_attention_merge;
	int qkv_epilogue;
	int fuse_glue;
	int fuse_ffn;
	int fuse_branched_ffn;
	int fuse_partition;
	int fuse_transition;
	int fuse_merge_ffn;
	int fuse_stem_ffn;
	int fuse_pool;
	int fuse_window_block;
	int wide_window_mask; /* bit 0 = C64 (heads=2), bit 1 = C128 (heads=4) */
	int fuse_head;
	int fuse_global_attention;
	int use_scratch_arena;
	int frame_mode;
	/* Lazy pipeline init state */
	int window_ready;
	int window_block_ready;
	int window_block_wide_ready;
	int global_attn_ready;
	int ffn_ready;
};

#define NR_SCRATCH_MAX_SLOTS 128

struct nr_scratch_slot {
	int key_is_role;
	int role;
	char name[48];
	size_t elem_size;
	uint64_t nbytes;
	int touched;
	int buf_id;
};

struct nr_scratch_arena {
	int enabled;
	int discovering;
	int sealed;
	struct nr_scratch_slot slots[NR_SCRATCH_MAX_SLOTS];
	int slot_count;
	/* When arena disabled, allocate unaliased buffers directly (tracked up to MAX) */
	int direct_bufs[NR_MAX_BLOCKS * 4];
	int direct_count;
};

struct nr_resident_frame {
	struct nr_rt *rt;
	struct nr_device_weights weights;
	int height;
	int width;
	int device_image_io;
	int level_h[7];
	int level_w[7];
	int level_c[7];
	/* Persistent frame IO & skip buffers (buf IDs or -1) */
	int features;
	int features16;
	int head;
	int head4;
	int skip0;
	int enc_skips[4];
	int split_skip;
	int cur_a;
	int cur_b;
	int raw_a;
	int pub_a;
	struct nr_scratch_arena arena;
	int captured_graph;
	uint64_t captured_key;
	uint64_t arena_key;
	int last_passes;
	/* Whether making this frame uploaded its weights: 0 where it took them from the frame
	 * before (nr_resident_frame_resize). */
	int weights_uploaded;
};

/* Geometry & windowing helpers */
void nr_network_geometry(int width, int height, int minimum, int *out_w, int *out_h);
void nr_window_extent(int height, int width, int origin_y, int origin_x,
		      int *out_ph, int *out_pw, int *out_across, uint32_t *out_pad);

/* Runtime initialization, shader lookup, lazy pipeline init, capability keys */
int nr_rt_spv_path(const struct nr_rt *rt, const char *env_name, const char *filename,
		   char *out, size_t cap);
int nr_rt_init(struct nr_rt *rt, const char *work_dir, char *err, size_t err_cap);
uint64_t nr_rt_graph_key(const struct nr_rt *rt);
uint64_t nr_rt_scratch_key(const struct nr_rt *rt);
/* The same keys with the device's part (`xmx_specialization`) given, so that a check of the host's
 * part needs no libxmx, and so no Vulkan loader. */
uint64_t nr_rt_graph_key_with(const struct nr_rt *rt, uint64_t specialization);
uint64_t nr_rt_scratch_key_with(const struct nr_rt *rt, uint64_t specialization);
int nr_rt_ensure_ffn(struct nr_rt *rt, char *err, size_t err_cap);
int nr_rt_ensure_window(struct nr_rt *rt, char *err, size_t err_cap);
int nr_rt_ensure_window_block(struct nr_rt *rt, char *err, size_t err_cap);
int nr_rt_ensure_window_block_wide(struct nr_rt *rt, char *err, size_t err_cap);
int nr_rt_ensure_global_attention(struct nr_rt *rt, char *err, size_t err_cap);

/* Child-process device validation probes (half_probe.spv + matrix shape check) */
int nr_device_probe_child(const char *work_dir);
int nr_check_device(const char *self_exe, const char *work_dir, char *err, size_t err_cap);

/* ResidentFrame lifecycle, graph capture, and synchronous host test runner */
int nr_resident_frame_init(struct nr_resident_frame *f, struct nr_rt *rt,
			   const struct nr_safetensors *st, int height, int width,
			   int device_image_io, char *err, size_t err_cap);
/* A frame already made, made again at another extent: its device weights, which do not depend on
 * the extent, are kept rather than uploaded again where the runtime's capabilities are still those
 * they were made under, as the Python daemon's backend shares one upload between its frames
 * (ResidentBackend.device_weights). Everything else is freed first. On failure the frame is freed,
 * its weights with it. */
int nr_resident_frame_resize(struct nr_resident_frame *f, struct nr_rt *rt,
			     const struct nr_safetensors *st, int height, int width,
			     int device_image_io, char *err, size_t err_cap);
int nr_resident_frame_input_buf(const struct nr_resident_frame *f);
int nr_resident_frame_head_buf(const struct nr_resident_frame *f);
int nr_resident_frame_capture(struct nr_resident_frame *f, char *err, size_t err_cap);
int nr_resident_frame_run(struct nr_resident_frame *f, const void *features_host,
			  void *head_host, int *out_passes, char *err, size_t err_cap);
void nr_resident_frame_free(struct nr_resident_frame *f);

#ifdef __cplusplus
}
#endif

#endif /* NR_NET_C_H */
