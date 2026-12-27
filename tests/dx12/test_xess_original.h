/* test_xess_original.h — what test_xess_original.c, a stand-in for OptiScaler's libxess.dll, was
 * handed: test_nr_opti reads it through the stand-in's test_xess_original_seen. */
#ifndef TEST_XESS_ORIGINAL_H
#define TEST_XESS_ORIGINAL_H

#include <stdint.h>

#define TEST_XESS_VERSION_NAME "2.0.2"
#define TEST_XESS_CONTEXTS 8

/* The parts of xess_d3d12_init_params_t and xess_d3d12_execute_params_t (xess_d3d12.h) the plugin fills. */
struct test_xess_init {
	uint32_t width, height, quality, flags;
};
struct test_xess_execute {
	void *colour, *velocity, *depth, *exposure, *mask, *output;
	float jitter[2], exposure_scale;
	uint32_t reset, width, height;
};

struct test_xess_seen {
	int version, create, init, execute, destroy;      /* the calls */
	int live;                                         /* contexts made and not destroyed */
	int stray;                                        /* calls with a context that is not a live one */
	void *device;
	struct test_xess_init last_init;
	/* the newest execute's, with what its context had been told by then */
	struct test_xess_execute last;
	uint32_t context;                                 /* which of the contexts, counted from 1 */
	struct test_xess_init of_context;
	float velocity[2], multiplier;
};

typedef const struct test_xess_seen *(*test_xess_seen_fn)(void);
/* The result every later init, or execute, answers with instead of 0. */
typedef void (*test_xess_fail_fn)(int init, int execute);

#endif
