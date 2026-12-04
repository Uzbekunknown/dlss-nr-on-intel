/*
 * nr_safetensors.h — read-only memory-mapped logical .safetensors reader in C.
 */
#ifndef NR_SAFETENSORS_H
#define NR_SAFETENSORS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	NR_ST_F16 = 0,
	NR_ST_F32 = 1
};

#define NR_ST_MAX_DIMS 8

struct nr_st_tensor {
	char *name;
	int dtype;
	int ndim;
	uint64_t shape[NR_ST_MAX_DIMS];
	uint64_t nelem;
	uint64_t offset;
	uint64_t nbytes;
	const void *data;
};

struct nr_safetensors {
	void *mapping;
	size_t file_size;
	uint64_t data_base;
	int fully_logical;
	size_t count;
	struct nr_st_tensor *tensors;
	/* Open-addressing hash table over `tensors` indices (count == 0 -> NULL). */
	size_t bucket_count;
	size_t *buckets;
	/* OS handles kept private across Windows / POSIX */
	void *os_file;
	void *os_map;
	int posix_fd;
};

/* Open and validate a logical .safetensors file (path is UTF-8).
 * Returns 0 on success, -1 on error (with message in err if non-NULL). */
int nr_st_open(const char *path, struct nr_safetensors *out, char *err, size_t err_cap);
void nr_st_close(struct nr_safetensors *st);

const struct nr_st_tensor *nr_st_find(const struct nr_safetensors *st, const char *name);

/* Exact IEEE-754 float16 <-> float32 conversions (round-to-nearest-even, quiet NaN). */
uint16_t nr_float_to_half(float x);
float nr_half_to_float(uint16_t h);

/* Read a tensor's elements as float32 (valid for F16 and F32). */
int nr_st_read_f32(const struct nr_st_tensor *t, float *dst, size_t max_elems);
/* Read a tensor's elements as float16 bits (exact copy for F16, rounds F32). */
int nr_st_read_f16(const struct nr_st_tensor *t, uint16_t *dst, size_t max_elems);

#ifdef __cplusplus
}
#endif

#endif /* NR_SAFETENSORS_H */
