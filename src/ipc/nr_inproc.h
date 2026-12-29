#ifndef NR_INPROC_H
#define NR_INPROC_H
/* In-process D3D12 protocol-3 inference engine ABI (work\nr_inproc.dll).
 * Loaded dynamically by src/dx12/nr_xess.c on its worker thread so DX12 proxies
 * and OptiScaler's plugin can run libxmx + nr_runtime_c inside the game process
 * without spawning nr_daemon.exe or crossing named-pipe IPC. */
#include "nr_gpu_wire.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NR_INPROC_ABI_VERSION 1u

#ifdef _WIN32
#  ifdef NR_INPROC_EXPORTS
#    define NR_INPROC_API __declspec(dllexport)
#  else
#    define NR_INPROC_API __declspec(dllimport)
#  endif
#else
#  define NR_INPROC_API
#endif

typedef void (*nr_inproc_log_fn)(const char *line, void *user);

struct nr_inproc_config {
	uint32_t abi_version;
	const char *work_dir;       /* UTF-8 path to work/ containing *.spv and mlxw/ */
	const char *settings_path;  /* UTF-8 path to nr_settings.json (may be NULL/empty) */
	const char *log_path;       /* UTF-8 path to append engine/frame logs (may be NULL/empty) */
	char default_preset;        /* 'A' or 'B' */
	int quiet;                  /* 0 = write per-frame lines to log_path, 1 = startup/errors only */
	int game_resets;            /* 1 = honor game reset word, 0 = cut test only */
	nr_inproc_log_fn log_cb;    /* optional callback for startup/warning/error lines */
	void *log_user;
};

typedef struct nr_inproc_engine nr_inproc_engine;

NR_INPROC_API nr_inproc_engine *nr_inproc_create(const struct nr_inproc_config *cfg,
						 char *err, size_t err_cap);
/* Returns 1 if `reply` is populated (including UNSUPPORTED/FAILURE status), 0 on fatal
 * transport/device-lost error (caller unblocks fence and drops session). */
NR_INPROC_API int nr_inproc_exchange(nr_inproc_engine *eng,
				     const struct nr_gpu_packet *pkt,
				     struct nr_gpu_reply *reply);
NR_INPROC_API void nr_inproc_destroy(nr_inproc_engine *eng);
NR_INPROC_API const char *nr_inproc_device(const nr_inproc_engine *eng);

typedef nr_inproc_engine *(*nr_inproc_create_fn)(const struct nr_inproc_config *cfg,
						 char *err, size_t err_cap);
typedef int (*nr_inproc_exchange_fn)(nr_inproc_engine *eng,
				     const struct nr_gpu_packet *pkt,
				     struct nr_gpu_reply *reply);
typedef void (*nr_inproc_destroy_fn)(nr_inproc_engine *eng);
typedef const char *(*nr_inproc_device_fn)(const nr_inproc_engine *eng);

#ifdef __cplusplus
}
#endif

#endif /* NR_INPROC_H */
