/* test_xess_original.c — a stand-in for OptiScaler's libxess.dll, for test_nr_opti: the exports
 * dlss-nr.asi calls (src/dx12/nr_opti.c, "NR + XeSS"), each noting what it was handed. It draws
 * nothing: the test fills the output itself. test_nr_opti loads it as OptiScaler's own XeSS, which the
 * plugin copies, and reads what the copy saw through test_xess_original_seen. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "test_xess_original.h"

#define INVALID_CONTEXT (-8)

/* xess_d3d12_init_params_t and xess_d3d12_execute_params_t, as far as the plugin fills them */
struct init_params {
	uint32_t width, height;
	int quality;
	uint32_t flags;
};
struct execute_params {
	void *colour, *velocity, *depth, *exposure, *mask, *output;
	float jitter[2], exposure_scale;
	uint32_t reset, width, height;
};
struct version { uint16_t major, minor, patch, reserved; };

static struct context {
	int live, ready;
	struct test_xess_init init;
	float velocity[2], multiplier;
} contexts[TEST_XESS_CONTEXTS];
static struct test_xess_seen seen;
static int fail_init, fail_execute;

static struct context *find(void *handle)
{
	uintptr_t n = (uintptr_t)handle;
	if (n < 1 || n > TEST_XESS_CONTEXTS || !contexts[n - 1].live) {
		seen.stray++;
		return NULL;
	}
	return &contexts[n - 1];
}

__declspec(dllexport) int xessGetVersion(struct version *version)
{
	const struct version v = { 2, 0, 2, 0 };
	seen.version++;
	*version = v;
	return 0;
}

__declspec(dllexport) int xessD3D12CreateContext(void *device, void **handle)
{
	seen.create++;
	seen.device = device;
	for (uintptr_t i = 0; i < TEST_XESS_CONTEXTS; i++)
		if (!contexts[i].live) {
			const struct context fresh = { 1, 0, { 0, 0, 0, 0 }, { 1, 1 }, 1 };
			contexts[i] = fresh;
			seen.live++;
			*handle = (void *)(i + 1);
			return 0;
		}
	return -1000;
}

__declspec(dllexport) int xessD3D12Init(void *handle, const struct init_params *p)
{
	struct context *c = find(handle);
	const struct test_xess_init init = { p->width, p->height, (uint32_t)p->quality, p->flags };
	seen.init++;
	seen.last_init = init;
	if (!c) return INVALID_CONTEXT;
	if (fail_init) return fail_init;
	c->init = init;
	c->ready = 1;
	return 0;
}

__declspec(dllexport) int xessSetVelocityScale(void *handle, float x, float y)
{
	struct context *c = find(handle);
	if (!c) return INVALID_CONTEXT;
	c->velocity[0] = x;
	c->velocity[1] = y;
	return 0;
}

__declspec(dllexport) int xessSetExposureMultiplier(void *handle, float multiplier)
{
	struct context *c = find(handle);
	if (!c) return INVALID_CONTEXT;
	c->multiplier = multiplier;
	return 0;
}

__declspec(dllexport) int xessD3D12Execute(void *handle, void *list, const struct execute_params *p)
{
	struct context *c = find(handle);
	(void)list;
	seen.execute++;
	memcpy(&seen.last, p, sizeof seen.last);
	if (!c || !c->ready) return INVALID_CONTEXT;
	seen.context = (uint32_t)(uintptr_t)handle;
	seen.of_context = c->init;
	memcpy(seen.velocity, c->velocity, sizeof seen.velocity);
	seen.multiplier = c->multiplier;
	return fail_execute;
}

__declspec(dllexport) int xessDestroyContext(void *handle)
{
	struct context *c = find(handle);
	seen.destroy++;
	if (!c) return INVALID_CONTEXT;
	c->live = 0;
	seen.live--;
	return 0;
}

__declspec(dllexport) const struct test_xess_seen *test_xess_original_seen(void)
{
	return &seen;
}

__declspec(dllexport) void test_xess_original_fail(int init, int execute)
{
	fail_init = init;
	fail_execute = execute;
}
