#if !defined(_WIN32)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE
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
#  include <io.h>
#  include <process.h>
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <pthread.h>
#  include <signal.h>
#  include <sys/socket.h>
#  include <sys/stat.h>
#  include <sys/syscall.h>
#  include <sys/types.h>
#  include <sys/un.h>
#  include <unistd.h>
#  ifdef __has_include
#    if __has_include(<sys/pidfd.h>)
#      include <sys/pidfd.h>
#    endif
#  endif
#endif

#include "nr_daemon_core.h"
#include "nr_image_c.h"
#include "nr_net_c.h"
#include "nr_safetensors.h"
#include "nr_weights_c.h"
#include "xmx.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Legacy raw-frame wire magics (must match nr_layer.c & nr_daemon.py) */
#define NR_LEGACY_MAGIC        0x304E524Eu
#define NR_LEGACY_MAGIC_MASKED 0x314E524Eu
#define NR_LEGACY_MAGIC_MOTION 0x324E524Eu
#define NR_TRAILER_MAGIC       0x54494E52u

#define NR_PIPE_BACKLOG        16u
#define NR_PIPE_BUFFER_SIZE    (1u << 20)
#define NR_MAX_GPU_CONTEXTS    16
#define NR_GPU_WAIT_NS         10000000000ULL

static volatile int g_stop_requested = 0;

#ifdef _WIN32
static HANDLE g_stop_event = NULL;
static HANDLE g_main_thread_handle = NULL;
#else
static int g_wake_pipe[2] = { -1, -1 };
#endif

static uint32_t current_self_pid(void)
{
#ifdef _WIN32
	return (uint32_t)GetCurrentProcessId();
#else
	return (uint32_t)getpid();
#endif
}

static int file_exists_utf8(const char *path)
{
	if (!path || !*path) return 0;
#ifdef _WIN32
	wchar_t w[1024];
	if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1024)) return 0;
	DWORD a = GetFileAttributesW(w);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static void nr_default_dir_utf8(char *out, size_t cap)
{
#ifdef _WIN32
	wchar_t wtmp[1024];
	DWORD n = GetTempPathW(1024, wtmp);
	if (n == 0 || n >= 1024) {
		snprintf(out, cap, ".");
		return;
	}
	if (!WideCharToMultiByte(CP_UTF8, 0, wtmp, -1, out, (int)cap, NULL, NULL)) {
		snprintf(out, cap, ".");
		return;
	}
	size_t len = strlen(out);
	while (len > 0 && (out[len - 1] == '\\' || out[len - 1] == '/')) {
		out[--len] = '\0';
	}
	if (len == 0) snprintf(out, cap, ".");
#else
	snprintf(out, cap, "/tmp");
#endif
}

static void get_self_exe(const char *argv0, char *out, size_t cap)
{
	out[0] = '\0';
#ifdef _WIN32
	wchar_t w[1024];
	DWORD n = GetModuleFileNameW(NULL, w, 1024);
	if (n > 0 && n < 1024) {
		if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL))
			return;
	}
#else
	ssize_t n = readlink("/proc/self/exe", out, cap - 1u);
	if (n > 0 && (size_t)n < cap) {
		out[n] = '\0';
		return;
	}
#endif
	if (argv0 && *argv0) snprintf(out, cap, "%s", argv0);
}

static void parent_dir_copy(const char *path, char *out, size_t cap)
{
	snprintf(out, cap, "%s", path ? path : "");
	size_t len = strlen(out);
	while (len > 1 && (out[len - 1] == '/' || out[len - 1] == '\\')) out[--len] = '\0';
	char *last = NULL;
	for (char *p = out; *p; ++p) {
		if (*p == '/' || *p == '\\') last = p;
	}
	if (!last) {
		snprintf(out, cap, ".");
	} else if (last == out) {
		out[1] = '\0';
	} else {
		*last = '\0';
	}
}

static int dir_has_weights(const char *dir)
{
	char p[1100];
	snprintf(p, sizeof(p), "%s/mlxw/dlssnr-logical.safetensors", dir);
	if (file_exists_utf8(p)) return 1;
	snprintf(p, sizeof(p), "%s/mlxw/dlssnr-b-logical.safetensors", dir);
	return file_exists_utf8(p);
}

static void resolve_work_dir(const char *root_arg, const char *self_exe, char *out_work, size_t cap)
{
	char cand[1200];
	const char *root = (root_arg && *root_arg) ? root_arg : getenv("NR_ROOT");
	if (root && *root) {
		if (dir_has_weights(root)) {
			snprintf(out_work, cap, "%s", root);
			return;
		}
		snprintf(cand, sizeof(cand), "%s/work", root);
		if (dir_has_weights(cand)) {
			snprintf(out_work, cap, "%s", cand);
			return;
		}
		snprintf(out_work, cap, "%s", cand);
		return;
	}

	if (self_exe && *self_exe) {
		char dir1[1024], dir2[1024], dir3[1024];
		parent_dir_copy(self_exe, dir1, sizeof(dir1));
		if (dir_has_weights(dir1)) { snprintf(out_work, cap, "%s", dir1); return; }
		snprintf(cand, sizeof(cand), "%s/work", dir1);
		if (dir_has_weights(cand)) { snprintf(out_work, cap, "%s", cand); return; }

		parent_dir_copy(dir1, dir2, sizeof(dir2));
		if (dir_has_weights(dir2)) { snprintf(out_work, cap, "%s", dir2); return; }
		snprintf(cand, sizeof(cand), "%s/work", dir2);
		if (dir_has_weights(cand)) { snprintf(out_work, cap, "%s", cand); return; }

		parent_dir_copy(dir2, dir3, sizeof(dir3));
		snprintf(cand, sizeof(cand), "%s/work", dir3);
		if (dir_has_weights(cand)) { snprintf(out_work, cap, "%s", cand); return; }
	}
	snprintf(out_work, cap, "work");
}

static int env_truthy(const char *name)
{
	const char *v = getenv(name);
	if (!v || !*v) return 0;
	if (strcmp(v, "1") == 0) return 1;
	char buf[16];
	size_t i = 0;
	while (v[i] && i + 1 < sizeof(buf)) {
		buf[i] = (char)tolower((unsigned char)v[i]);
		i++;
	}
	buf[i] = '\0';
	return strcmp(buf, "true") == 0 || strcmp(buf, "yes") == 0 || strcmp(buf, "on") == 0;
}

/* ============================================================================
 * Game-process lifetime watch (NR_LAYER_SPAWNED) matching test_spawn_exit.py
 * ========================================================================== */

static void trigger_stop_signal(void)
{
	g_stop_requested = 1;
#ifdef _WIN32
	if (g_stop_event) SetEvent(g_stop_event);
	if (g_main_thread_handle) (void)CancelSynchronousIo(g_main_thread_handle);
#else
	if (g_wake_pipe[1] >= 0) {
		char b = 1;
		ssize_t unused = write(g_wake_pipe[1], &b, 1);
		(void)unused;
	}
#endif
}

struct watch_args {
	unsigned long pid;
#ifdef _WIN32
	HANDLE proc;
#else
	int pidfd;
#endif
};

#ifdef _WIN32
static DWORD WINAPI watch_game_thread(LPVOID param)
{
	struct watch_args *wa = (struct watch_args *)param;
	unsigned long pid = wa->pid;
	HANDLE proc = wa->proc;
	free(wa);

	HANDLE objs[2] = { proc, g_stop_event };
	DWORD count = g_stop_event ? 2u : 1u;
	DWORD w = WaitForMultipleObjects(count, objs, FALSE, INFINITE);
	CloseHandle(proc);
	if (w == WAIT_OBJECT_0) {
		printf("the game that started this daemon (process %lu) has exited; stopping\n", pid);
		fflush(stdout);
		trigger_stop_signal();
		Sleep(250);
		ExitProcess(0);
	}
	return 0;
}
#else
static int open_pidfd_compat(pid_t pid)
{
#ifdef SYS_pidfd_open
	long r = syscall(SYS_pidfd_open, pid, 0u);
	return r >= 0 ? (int)r : -1;
#else
	(void)pid;
	errno = ENOSYS;
	return -1;
#endif
}

static void *watch_game_thread(void *param)
{
	struct watch_args *wa = (struct watch_args *)param;
	unsigned long pid = wa->pid;
	int pidfd = wa->pidfd;
	free(wa);

	if (pidfd >= 0) {
		struct pollfd pfds[2];
		nfds_t nfds = 1;
		pfds[0].fd = pidfd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		if (g_wake_pipe[0] >= 0) {
			pfds[1].fd = g_wake_pipe[0];
			pfds[1].events = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}
		while (!g_stop_requested) {
			int pr = poll(pfds, nfds, -1);
			if (pr < 0 && errno == EINTR) continue;
			if (pfds[0].revents != 0) {
				printf("the game that started this daemon (process %lu) has exited; stopping\n", pid);
				fflush(stdout);
				close(pidfd);
				trigger_stop_signal();
				struct timespec ts = { 0, 250000000L };
				nanosleep(&ts, NULL);
				_exit(0);
			}
			break;
		}
		close(pidfd);
	} else {
		while (!g_stop_requested) {
			if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) {
				printf("the game that started this daemon (process %lu) has exited; stopping\n", pid);
				fflush(stdout);
				trigger_stop_signal();
				struct timespec ts = { 0, 250000000L };
				nanosleep(&ts, NULL);
				_exit(0);
			}
			struct timespec ts = { 0, 100000000L };
			nanosleep(&ts, NULL);
		}
	}
	return NULL;
}
#endif

static void start_end_with_game_watch(void)
{
	const char *env = getenv("NR_LAYER_SPAWNED");
	if (!env || !*env) return;
	for (const char *p = env; *p; ++p) {
		if (!isdigit((unsigned char)*p)) return;
	}
	char *endp = NULL;
	unsigned long pid = strtoul(env, &endp, 10);
	if (!endp || *endp != '\0' || pid < 2ul) return;

#ifdef _WIN32
	g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
			GetCurrentProcess(), &g_main_thread_handle,
			0, FALSE, DUPLICATE_SAME_ACCESS);
	HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
	if (!proc) {
		printf("the game that started this daemon (process %lu) has already exited; stopping\n", pid);
		fflush(stdout);
		exit(0);
	}
	DWORD w = WaitForSingleObject(proc, 0);
	if (w == WAIT_OBJECT_0) {
		CloseHandle(proc);
		printf("the game that started this daemon (process %lu) has already exited; stopping\n", pid);
		fflush(stdout);
		exit(0);
	}
	struct watch_args *wa = (struct watch_args *)calloc(1, sizeof(*wa));
	if (!wa) { CloseHandle(proc); return; }
	wa->pid = pid;
	wa->proc = proc;
	printf("ends with the game that started it (process %lu)\n", pid);
	fflush(stdout);
	HANDLE th = CreateThread(NULL, 0, watch_game_thread, wa, 0, NULL);
	if (th) CloseHandle(th);
	else { CloseHandle(proc); free(wa); }
#else
	if (pipe(g_wake_pipe) == 0) {
		for (int i = 0; i < 2; ++i) {
			int fl = fcntl(g_wake_pipe[i], F_GETFL, 0);
			if (fl >= 0) (void)fcntl(g_wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
			(void)fcntl(g_wake_pipe[i], F_SETFD, FD_CLOEXEC);
		}
	}
	int pidfd = open_pidfd_compat((pid_t)pid);
	if (pidfd < 0) {
		if (errno == ESRCH || (kill((pid_t)pid, 0) != 0 && errno == ESRCH)) {
			printf("the game that started this daemon (process %lu) has already exited; stopping\n", pid);
			fflush(stdout);
			exit(0);
		}
		/* On older kernels without pidfd_open, fall back to kill() polling. */
	} else {
		struct pollfd pfd = { pidfd, POLLIN, 0 };
		if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
			close(pidfd);
			printf("the game that started this daemon (process %lu) has already exited; stopping\n", pid);
			fflush(stdout);
			exit(0);
		}
	}
	struct watch_args *wa = (struct watch_args *)calloc(1, sizeof(*wa));
	if (!wa) { if (pidfd >= 0) close(pidfd); return; }
	wa->pid = pid;
	wa->pidfd = pidfd;
	printf("ends with the game that started it (process %lu)\n", pid);
	fflush(stdout);
	pthread_t th;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&th, &attr, watch_game_thread, wa) != 0) {
		if (pidfd >= 0) close(pidfd);
		free(wa);
	}
	pthread_attr_destroy(&attr);
#endif
}

/* ============================================================================
 * IPC Endpoint Server & Connection (Win32 Named Pipe / POSIX AF_UNIX)
 * ========================================================================== */

struct nr_ipc_conn {
#ifdef _WIN32
	HANDLE pipe;
#else
	int fd;
#endif
	int valid;
	uint8_t pre_read[144];
	size_t pre_len;
	size_t pre_off;
};

struct nr_ipc_server {
	char endpoint[1024];
	unsigned backlog;
#ifdef _WIN32
	wchar_t wendpoint[1024];
	HANDLE listening;
#else
	int listen_fd;
	int unlinked_owner;
#endif
};

static int ipc_conn_recv_exact(struct nr_ipc_conn *c, void *dst, size_t want, size_t *out_got)
{
	if (out_got) *out_got = 0;
	if (!c || !c->valid) return -1;
	uint8_t *out = (uint8_t *)dst;
	size_t got = 0;

	if (c->pre_off < c->pre_len) {
		size_t avail = c->pre_len - c->pre_off;
		size_t take = avail < want ? avail : want;
		memcpy(out, c->pre_read + c->pre_off, take);
		c->pre_off += take;
		got += take;
	}

	while (got < want) {
#ifdef _WIN32
		DWORD chunk = (want - got) > 0x40000000u ? 0x40000000u : (DWORD)(want - got);
		DWORD nread = 0;
		if (!ReadFile(c->pipe, out + got, chunk, &nread, NULL) || nread == 0) {
			if (out_got) *out_got = got;
			return -1;
		}
		got += (size_t)nread;
#else
		ssize_t nread = recv(c->fd, out + got, want - got, 0);
		if (nread < 0) {
			if (errno == EINTR) continue;
			if (out_got) *out_got = got;
			return -1;
		}
		if (nread == 0) {
			if (out_got) *out_got = got;
			return -1;
		}
		got += (size_t)nread;
#endif
	}
	if (out_got) *out_got = got;
	return 0;
}

static int ipc_conn_send_exact(struct nr_ipc_conn *c, const void *src, size_t len)
{
	if (!c || !c->valid) return -1;
	const uint8_t *p = (const uint8_t *)src;
	size_t sent = 0;
	while (sent < len) {
#ifdef _WIN32
		DWORD chunk = (len - sent) > 0x40000000u ? 0x40000000u : (DWORD)(len - sent);
		DWORD nwritten = 0;
		if (!WriteFile(c->pipe, p + sent, chunk, &nwritten, NULL) || nwritten == 0)
			return -1;
		sent += (size_t)nwritten;
#else
		ssize_t nwritten = send(c->fd, p + sent, len - sent, MSG_NOSIGNAL);
		if (nwritten < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (nwritten == 0) return -1;
		sent += (size_t)nwritten;
#endif
	}
	return 0;
}

static int ipc_conn_peer_pid(const struct nr_ipc_conn *c, uint32_t *out_pid)
{
	if (!c || !c->valid || !out_pid) return -1;
#ifdef _WIN32
	ULONG pid = 0;
	if (!GetNamedPipeClientProcessId(c->pipe, &pid) || pid == 0) return -1;
	*out_pid = (uint32_t)pid;
	return 0;
#else
#  ifdef SO_PEERCRED
	struct ucred cred;
	socklen_t len = sizeof(cred);
	if (getsockopt(c->fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.pid > 0) {
		*out_pid = (uint32_t)cred.pid;
		return 0;
	}
#  endif
	return -1;
#endif
}

static void ipc_conn_close(struct nr_ipc_conn *c)
{
	if (!c || !c->valid) return;
#ifdef _WIN32
	if (c->pipe != INVALID_HANDLE_VALUE && c->pipe != NULL) {
		CloseHandle(c->pipe);
	}
	c->pipe = INVALID_HANDLE_VALUE;
#else
	if (c->fd >= 0) close(c->fd);
	c->fd = -1;
#endif
	c->valid = 0;
	c->pre_len = 0;
	c->pre_off = 0;
}

#ifdef _WIN32
static HANDLE make_pipe_instance(const wchar_t *wname, unsigned backlog)
{
	for (int i = 0; i < 50; ++i) {
		HANDLE h = CreateNamedPipeW(wname, PIPE_ACCESS_DUPLEX,
					    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
					    (DWORD)backlog, NR_PIPE_BUFFER_SIZE, NR_PIPE_BUFFER_SIZE,
					    0, NULL);
		if (h != INVALID_HANDLE_VALUE) return h;
		if (GetLastError() != ERROR_PIPE_BUSY) return INVALID_HANDLE_VALUE;
		Sleep((DWORD)(20 * (i + 1)));
	}
	return INVALID_HANDLE_VALUE;
}
#endif

static int ipc_server_listen(struct nr_ipc_server *srv, const char *endpoint,
			     unsigned backlog, char *err, size_t err_cap)
{
	memset(srv, 0, sizeof(*srv));
	snprintf(srv->endpoint, sizeof(srv->endpoint), "%s", endpoint);
	srv->backlog = backlog > 0 ? backlog : NR_PIPE_BACKLOG;
#ifdef _WIN32
	srv->listening = INVALID_HANDLE_VALUE;
	if (!MultiByteToWideChar(CP_UTF8, 0, endpoint, -1, srv->wendpoint, 1024)) {
		snprintf(err, err_cap, "invalid endpoint path encoding");
		return -1;
	}
	srv->listening = make_pipe_instance(srv->wendpoint, srv->backlog);
	if (srv->listening == INVALID_HANDLE_VALUE) {
		snprintf(err, err_cap, "CreateNamedPipeW(%s) failed (%lu)",
			 endpoint, GetLastError());
		return -1;
	}
	return 0;
#else
	srv->listen_fd = -1;
	if (strlen(endpoint) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
		snprintf(err, err_cap, "Unix socket path too long: %s", endpoint);
		return -1;
	}
	unlink(endpoint);
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		snprintf(err, err_cap, "socket(AF_UNIX) failed: %s", strerror(errno));
		return -1;
	}
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", endpoint);
	if (bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0) {
		snprintf(err, err_cap, "bind(%s) failed: %s", endpoint, strerror(errno));
		close(fd);
		return -1;
	}
	srv->unlinked_owner = 1;
	if (listen(fd, (int)srv->backlog) != 0) {
		snprintf(err, err_cap, "listen(%s) failed: %s", endpoint, strerror(errno));
		close(fd);
		unlink(endpoint);
		srv->unlinked_owner = 0;
		return -1;
	}
	srv->listen_fd = fd;
	return 0;
#endif
}

/* Returns 1 if connection accepted, 0 on timeout/stop wakeup, -1 on fatal error. */
static int ipc_server_accept(struct nr_ipc_server *srv, int timeout_ms, struct nr_ipc_conn *out_conn)
{
	memset(out_conn, 0, sizeof(*out_conn));
#ifdef _WIN32
	out_conn->pipe = INVALID_HANDLE_VALUE;
	(void)timeout_ms;
	if (g_stop_requested) return 0;
	HANDLE h = srv->listening;
	srv->listening = INVALID_HANDLE_VALUE;
	if (h == INVALID_HANDLE_VALUE) h = make_pipe_instance(srv->wendpoint, srv->backlog);
	if (h == INVALID_HANDLE_VALUE) return -1;

	BOOL ok = ConnectNamedPipe(h, NULL);
	if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
		DWORD e = GetLastError();
		CloseHandle(h);
		if (e == ERROR_OPERATION_ABORTED || g_stop_requested) return 0;
		return -1;
	}
	srv->listening = make_pipe_instance(srv->wendpoint, srv->backlog);
	out_conn->pipe = h;
	out_conn->valid = 1;
	return 1;
#else
	out_conn->fd = -1;
	if (g_stop_requested) return 0;
	struct pollfd pfds[2];
	nfds_t nfds = 1;
	pfds[0].fd = srv->listen_fd;
	pfds[0].events = POLLIN;
	pfds[0].revents = 0;
	if (g_wake_pipe[0] >= 0) {
		pfds[1].fd = g_wake_pipe[0];
		pfds[1].events = POLLIN;
		pfds[1].revents = 0;
		nfds = 2;
	}
	int pr = poll(pfds, nfds, timeout_ms);
	if (pr < 0) {
		if (errno == EINTR) return 0;
		return -1;
	}
	if (pr == 0 || g_stop_requested) return 0;
	if (nfds == 2 && (pfds[1].revents & POLLIN)) return 0;
	if (!(pfds[0].revents & POLLIN)) return 0;

	int cfd = accept(srv->listen_fd, NULL, NULL);
	if (cfd < 0) {
		if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
		return -1;
	}
	out_conn->fd = cfd;
	out_conn->valid = 1;
	return 1;
#endif
}

static void ipc_server_close(struct nr_ipc_server *srv)
{
#ifdef _WIN32
	if (srv->listening != INVALID_HANDLE_VALUE && srv->listening != NULL) {
		CloseHandle(srv->listening);
	}
	srv->listening = INVALID_HANDLE_VALUE;
#else
	if (srv->listen_fd >= 0) close(srv->listen_fd);
	srv->listen_fd = -1;
	if (srv->unlinked_owner && srv->endpoint[0]) {
		unlink(srv->endpoint);
		srv->unlinked_owner = 0;
	}
#endif
}

/* ============================================================================
 * GPU Shared Transport Contexts (Protocols 1, 2, 3)
 * ========================================================================== */

struct nr_gpu_ctx {
	int active;
	uint32_t pid;
	uint64_t session;
	uint32_t version;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t input_memory_type;
	uint32_t output_memory_type;
	uint64_t input_alloc;
	uint64_t output_alloc;
	uint64_t bytes;
	uint64_t input_memory;
	uint64_t output_memory;
	uint64_t ready_handle;
	uint64_t done_handle;

	int input_buf;
	int output_buf;
	int ready_sem;
	int done_sem;
	uint64_t input_addr;
	int motion_session;
	int resets;
	uint64_t last_d3d12_value;
	uint64_t last_answered_value;

#ifdef _WIN32
	HANDLE peer_proc;
#else
	int peer_pidfd;
#endif
};

static int peer_process_alive(struct nr_gpu_ctx *ctx)
{
	if (!ctx || !ctx->active) return 0;
#ifdef _WIN32
	if (!ctx->peer_proc) return 1;
	return WaitForSingleObject(ctx->peer_proc, 0) == WAIT_TIMEOUT;
#else
	if (ctx->peer_pidfd >= 0) {
		struct pollfd p = { ctx->peer_pidfd, POLLIN, 0 };
		if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) return 0;
		return 1;
	}
	if (kill((pid_t)ctx->pid, 0) != 0 && errno == ESRCH) return 0;
	return 1;
#endif
}

static int close_ctx_resources(struct nr_gpu_ctx *ctx, char *err, size_t err_cap)
{
	int ok = 1;
	if (ctx->input_buf >= 0) {
		if (xmx_buf_destroy(ctx->input_buf) != 0) ok = 0;
		ctx->input_buf = -1;
	}
	if (ctx->output_buf >= 0) {
		if (xmx_buf_destroy(ctx->output_buf) != 0) ok = 0;
		ctx->output_buf = -1;
	}
	if (ctx->ready_sem >= 0) {
		if (xmx_sem_destroy(ctx->ready_sem) != 0) ok = 0;
		ctx->ready_sem = -1;
	}
	if (ctx->done_sem >= 0) {
		if (xmx_sem_destroy(ctx->done_sem) != 0) ok = 0;
		ctx->done_sem = -1;
	}
#ifdef _WIN32
	if (ctx->peer_proc) {
		CloseHandle(ctx->peer_proc);
		ctx->peer_proc = NULL;
	}
#else
	if (ctx->peer_pidfd >= 0) {
		close(ctx->peer_pidfd);
		ctx->peer_pidfd = -1;
	}
#endif
	if (!ok && err && err_cap) {
		snprintf(err, err_cap, "destroy external handle failed: %s", xmx_error());
	}
	ctx->active = 0;
	return ok ? 0 : -1;
}

static void cleanup_stale_contexts(struct nr_gpu_ctx contexts[NR_MAX_GPU_CONTEXTS], int quiet)
{
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		struct nr_gpu_ctx *ctx = &contexts[i];
		if (!ctx->active) continue;
		if (peer_process_alive(ctx)) continue;
		uint32_t pid = ctx->pid;
		uint64_t sess = ctx->session;
		char err[256] = "";
		(void)close_ctx_resources(ctx, err, sizeof(err));
		if (!quiet) {
			printf("gpu: released stale session %llu for exited process %u\n",
			       (unsigned long long)sess, pid);
			fflush(stdout);
		}
	}
}

static struct nr_gpu_ctx *find_ctx(struct nr_gpu_ctx contexts[NR_MAX_GPU_CONTEXTS],
				   uint32_t pid, uint64_t session)
{
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		if (contexts[i].active && contexts[i].pid == pid && contexts[i].session == session)
			return &contexts[i];
	}
	return NULL;
}

static int reply_packet(struct nr_ipc_conn *conn, uint64_t session, uint32_t status, uint32_t detail)
{
	struct nr_gpu_reply r;
	r.status = status;
	r.detail = detail;
	r.session_low = (uint32_t)(session & 0xFFFFFFFFu);
	r.session_high = (uint32_t)(session >> 32);
	return ipc_conn_send_exact(conn, &r, sizeof(r));
}

/* ============================================================================
 * Daemon State & Frame Handling
 * ========================================================================== */

struct daemon_cfg {
	char socket_path[1024];
	char settings_path[1024];
	char root_arg[1024];
	char work_dir[1024];
	char self_exe[1024];
	char preset;
	struct nr_live_settings defaults;
	int device_probe;
	int once;
	int quiet;
	int timeout_ms;
	unsigned backlog;
};

struct daemon_state {
	struct daemon_cfg cfg;
	struct nr_rt rt;
	struct nr_safetensors weights;
	struct nr_img_pipe img_pipe;
	char loaded_preset;
	int model_loaded;
	int rt_loaded;

	struct nr_settings_watcher watcher;
	struct nr_gpu_ctx contexts[NR_MAX_GPU_CONTEXTS];
	int gpu_only;
	int no_serve_c;

	/* Staging buffers for legacy unmasked SDR fallback */
	int legacy_in_buf;
	int legacy_out_buf;
	uint64_t legacy_cap;
};

static int load_model_for_preset(struct daemon_state *ds, char preset, char *err, size_t err_cap)
{
	char path[1200];
	if (nr_preset_weights_path(ds->cfg.work_dir, preset, path, sizeof(path)) != 0) {
		snprintf(err, err_cap, "unknown preset '%c'", preset);
		return -1;
	}
	if (!file_exists_utf8(path)) {
		snprintf(err, err_cap, "weights file not found: %s", path);
		return -1;
	}
	if (ds->model_loaded) {
		nr_img_pipe_free(&ds->img_pipe);
		nr_st_close(&ds->weights);
		ds->model_loaded = 0;
	}
	if (nr_st_open(path, &ds->weights, err, err_cap) != 0) return -1;
	if (nr_img_pipe_init(&ds->img_pipe, &ds->rt, &ds->weights, err, err_cap) != 0) {
		nr_st_close(&ds->weights);
		return -1;
	}
	ds->loaded_preset = preset;
	ds->model_loaded = 1;
	return 0;
}

static void refresh_model_if_needed(struct daemon_state *ds)
{
	if (!ds->rt_loaded) return;
	if (ds->model_loaded && ds->watcher.preset == ds->loaded_preset) return;
	char err[512] = "";
	if (load_model_for_preset(ds, ds->watcher.preset, err, sizeof(err)) != 0) {
		printf("model: failed to load preset %c (%s); keeping %c\n",
		       ds->watcher.preset, err, ds->loaded_preset ? ds->loaded_preset : '?');
		fflush(stdout);
		ds->watcher.preset = ds->loaded_preset;
	} else if (!ds->cfg.quiet) {
		printf("model: preset %c loaded\n", ds->loaded_preset);
		fflush(stdout);
	}
}

static const char *short_fmt_name(uint32_t fmt)
{
	switch (fmt) {
	case NR_VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
	case NR_VK_FORMAT_R8G8B8A8_SRGB:  return "RGBA8_sRGB";
	case NR_VK_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
	case NR_VK_FORMAT_B8G8R8A8_SRGB:  return "BGRA8_sRGB";
	default: return "FMT";
	}
}

static void print_gpu_frame_line(const struct nr_img_pipe *p, uint32_t w, uint32_t h,
				 uint32_t fmt, const struct nr_live_settings *live,
				 double total_s, int shrunk)
{
	const struct nr_img_last *L = &p->last;
	double net_ms = L->network_ms;
	printf("gpu     %ux%u %-10s [%s]  %.3fs  change %s  cut %.4f  gpu 0+%.0f+0ms  "
	       "%dx%d  prep=%.3fms compose=%.3fms history=%s%s%s%s\n",
	       w, h, short_fmt_name(fmt), live->profile, total_s,
	       L->has_change ? "on" : "off", L->cut, net_ms,
	       L->network_w, L->network_h, L->preprocess_ms, L->compose_ms,
	       L->history ? (L->motion ? "moved" : "still") : "none",
	       L->cut_over ? " cut-over" : "",
	       shrunk ? " shrunk" : "",
	       L->in_c ? " joined c" : " joined");
	fflush(stdout);
}

static uint32_t ms_to_us_u32(double ms)
{
	if (!isfinite(ms) || ms <= 0.0) return 0u;
	double us = ms * 1000.0;
	if (us >= 4294967295.0) return 0xFFFFFFFFu;
	return (uint32_t)llround(us);
}

static void release_dangling_ownership(struct nr_gpu_ownership *own)
{
	if (!own || !own->enabled || !own->acquired || own->released || xmx_device_lost())
		return;
	if (own->signal_sem >= 0 && own->signal_value > 0ULL) {
		(void)xmx_external_release_at(own->external_a, own->external_b,
					      own->signal_sem, own->signal_value,
					      own->stamp_offset, (const char *)own->stamp,
					      own->stamp_bytes);
	} else {
		(void)xmx_external_release(own->external_a, own->external_b, own->signal_sem);
	}
	own->released = 1;
}

static int handle_gpu_hello(struct daemon_state *ds, struct nr_ipc_conn *conn,
			    const struct nr_gpu_packet *pkt, char *err, size_t err_cap)
{
	if (!xmx_external_available()) {
		snprintf(err, err_cap, "external Vulkan/D3D12 memory unavailable on this device");
		(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}

	if (pkt->version == NR_GPU_D3D12_VERSION) {
		uint8_t luid[8];
		if (xmx_device_luid(luid) != 0 || memcmp(luid, pkt->device_uuid, 8) != 0) {
			snprintf(err, err_cap, "D3D12 adapter LUID mismatch");
			(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
			return 1;
		}
	} else {
		uint8_t ids[32];
		if (xmx_device_ids(ids) != 0 ||
		    memcmp(ids, pkt->device_uuid, 16) != 0 ||
		    memcmp(ids + 16, pkt->driver_uuid, 16) != 0) {
			snprintf(err, err_cap, "Vulkan device/driver UUID mismatch");
			(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
			return 1;
		}
	}

	if (!nr_img_pipe_supported(&ds->img_pipe, (int)pkt->width, (int)pkt->height,
				   (int)pkt->format, &ds->watcher.live, 0, 0, err, err_cap)) {
		(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}

	cleanup_stale_contexts(ds->contexts, ds->cfg.quiet);

	if (find_ctx(ds->contexts, pkt->pid, pkt->session)) {
		snprintf(err, err_cap, "duplicate GPU session %llu for pid %u",
			 (unsigned long long)pkt->session, pkt->pid);
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}

	int slot_idx = -1;
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		if (!ds->contexts[i].active) { slot_idx = i; break; }
	}
	if (slot_idx < 0) {
		snprintf(err, err_cap, "too many active GPU sessions");
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}

	struct nr_gpu_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.input_buf = -1;
	ctx.output_buf = -1;
	ctx.ready_sem = -1;
	ctx.done_sem = -1;
#ifndef _WIN32
	ctx.peer_pidfd = -1;
#endif
	ctx.pid = pkt->pid;
	ctx.session = pkt->session;
	ctx.version = pkt->version;
	ctx.width = pkt->width;
	ctx.height = pkt->height;
	ctx.format = pkt->format;
	ctx.input_memory_type = pkt->input_memory_type;
	ctx.output_memory_type = pkt->output_memory_type;
	ctx.input_alloc = pkt->input_alloc;
	ctx.output_alloc = pkt->output_alloc;
	ctx.bytes = pkt->bytes;
	ctx.input_memory = pkt->input_memory;
	ctx.output_memory = pkt->output_memory;
	ctx.ready_handle = pkt->ready_sem;
	ctx.done_handle = pkt->done_sem;

	if (pkt->version == NR_GPU_D3D12_VERSION) {
		ctx.input_buf = xmx_buf_import_d3d12(pkt->pid, pkt->input_memory, pkt->input_alloc);
		ctx.output_buf = xmx_buf_import_d3d12(pkt->pid, pkt->output_memory, pkt->output_alloc);
		ctx.ready_sem = xmx_sem_import_d3d12(pkt->pid, pkt->ready_sem);
		if (ctx.input_buf < 0 || ctx.output_buf < 0 || ctx.ready_sem < 0) {
			snprintf(err, err_cap, "D3D12 import failed: %s", xmx_error());
			(void)close_ctx_resources(&ctx, NULL, 0);
			(void)reply_packet(conn, pkt->session,
					   xmx_device_lost() ? NR_GPU_FAILURE : NR_GPU_UNSUPPORTED, 0u);
			return xmx_device_lost() ? -1 : 1;
		}
	} else {
		ctx.input_buf = xmx_buf_import_win32(pkt->pid, pkt->input_memory, pkt->bytes,
						     pkt->input_alloc, pkt->input_memory_type);
		ctx.output_buf = xmx_buf_import_win32(pkt->pid, pkt->output_memory, pkt->bytes,
						      pkt->output_alloc, pkt->output_memory_type);
		if (pkt->version == NR_GPU_VERSION) {
			ctx.ready_sem = xmx_sem_import_win32(pkt->pid, pkt->ready_sem);
			ctx.done_sem = xmx_sem_import_win32(pkt->pid, pkt->done_sem);
		}
		if (ctx.input_buf < 0 || ctx.output_buf < 0 ||
		    (pkt->version == NR_GPU_VERSION && (ctx.ready_sem < 0 || ctx.done_sem < 0))) {
			snprintf(err, err_cap, "Vulkan external import failed: %s", xmx_error());
			(void)close_ctx_resources(&ctx, NULL, 0);
			(void)reply_packet(conn, pkt->session,
					   xmx_device_lost() ? NR_GPU_FAILURE : NR_GPU_UNSUPPORTED, 0u);
			return xmx_device_lost() ? -1 : 1;
		}
	}

	ctx.input_addr = xmx_buf_address(ctx.input_buf);
	if (pkt->version == NR_GPU_D3D12_VERSION && nr_gpu_carries_motion(pkt) && ctx.input_addr != 0ULL)
		ctx.motion_session = 1;

#ifdef _WIN32
	ctx.peer_proc = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pkt->pid);
#else
	ctx.peer_pidfd = open_pidfd_compat((pid_t)pkt->pid);
#endif
	ctx.active = 1;
	ds->contexts[slot_idx] = ctx;

	uint32_t self_pid = current_self_pid();
	if (reply_packet(conn, pkt->session, NR_GPU_SUCCESS, self_pid) != 0) {
		snprintf(err, err_cap, "failed sending HELLO reply");
		return 0;
	}
	if (!ds->cfg.quiet) {
		printf("gpu: imported %s session %llu (%ux%u %s) for pid %u\n",
		       pkt->version == NR_GPU_D3D12_VERSION ? "D3D12" : "Vulkan",
		       (unsigned long long)pkt->session, pkt->width, pkt->height,
		       short_fmt_name(pkt->format), pkt->pid);
		fflush(stdout);
	}
	return 0;
}

static int handle_gpu_release(struct daemon_state *ds, struct nr_ipc_conn *conn,
			      const struct nr_gpu_packet *pkt, char *err, size_t err_cap)
{
	struct nr_gpu_ctx *ctx = find_ctx(ds->contexts, pkt->pid, pkt->session);
	if (!ctx) {
		snprintf(err, err_cap, "RELEASE for unknown GPU session %llu",
			 (unsigned long long)pkt->session);
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return 0;
	}
	int rc = close_ctx_resources(ctx, err, err_cap);
	(void)reply_packet(conn, pkt->session, rc == 0 ? NR_GPU_SUCCESS : NR_GPU_FAILURE, 0u);
	if (!ds->cfg.quiet && rc == 0) {
		printf("gpu: released session %llu for pid %u\n",
		       (unsigned long long)pkt->session, pkt->pid);
		fflush(stdout);
	}
	return xmx_device_lost() ? -1 : 0;
}

static int run_serve_c_loop(struct daemon_state *ds, struct nr_gpu_ctx *ctx,
			    const uint8_t req_bytes[144], const struct nr_live_settings *frame_live,
			    struct nr_ipc_server *srv, struct nr_ipc_conn *out_handed,
			    char *err, size_t err_cap);

static int handle_gpu_frame(struct daemon_state *ds, struct nr_ipc_conn *conn,
			    const struct nr_gpu_header *hdr, const struct nr_gpu_packet *pkt,
			    const uint8_t raw144[144], struct nr_ipc_server *srv,
			    struct nr_ipc_conn *out_handed, char *err, size_t err_cap)
{
	struct nr_gpu_ctx *ctx = find_ctx(ds->contexts, pkt->pid, pkt->session);
	if (!ctx) {
		snprintf(err, err_cap, "GPU frame has no matching imported session");
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}

	if (ctx->version != pkt->version || ctx->width != pkt->width ||
	    ctx->height != pkt->height || ctx->format != pkt->format ||
	    ctx->input_alloc != pkt->input_alloc || ctx->output_alloc != pkt->output_alloc ||
	    ctx->input_memory != pkt->input_memory || ctx->output_memory != pkt->output_memory ||
	    ctx->ready_handle != pkt->ready_sem ||
	    (ctx->version != NR_GPU_D3D12_VERSION && ctx->done_handle != pkt->done_sem)) {
		snprintf(err, err_cap, "GPU frame descriptor mismatches HELLO");
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}

	struct nr_live_settings frame_live = ds->watcher.live;
	int shrunk = (pkt->version == NR_GPU_D3D12_VERSION) && nr_gpu_shrunk(pkt);
	if (shrunk) {
		frame_live.render_scale = 1.0f;
		frame_live.min_extent = 1;
	}
	if (!nr_img_pipe_supported(&ds->img_pipe, (int)pkt->width, (int)pkt->height,
				   (int)pkt->format, &frame_live, 0, 0, err, err_cap)) {
		(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}

	struct nr_gpu_ownership own;
	memset(&own, 0, sizeof(own));
	own.enabled = 1;
	own.external_a = ctx->input_buf;
	own.external_b = ctx->output_buf;
	own.wait_sem = -1;
	own.signal_sem = -1;

	uint64_t motion_addr = 0ULL;
	int game_reset = -1;

	if (pkt->version == NR_GPU_D3D12_VERSION) {
		uint64_t v = pkt->done_sem;
		if (ctx->last_d3d12_value != 0ULL && v <= ctx->last_d3d12_value) {
			snprintf(err, err_cap, "D3D12 fence value %llu did not advance past %llu",
				 (unsigned long long)v, (unsigned long long)ctx->last_d3d12_value);
			(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
			return 0;
		}
		if (!ctx->motion_session && nr_gpu_carries_motion(pkt) && ctx->input_addr != 0ULL)
			ctx->motion_session = 1;
		uint64_t before = nr_gpu_motion_from(pkt);
		if (ctx->motion_session && before != 0ULL &&
		    before == ctx->last_answered_value && ctx->input_addr != 0ULL) {
			motion_addr = ctx->input_addr + pkt->bytes;
		}
		if (!env_truthy("NR_DX12_CUT_TEST") && nr_gpu_tells_resets(pkt)) {
			ctx->resets = 1;
			game_reset = nr_gpu_reset_at(pkt) ? 1 : 0;
		} else {
			game_reset = -1;
		}
		if (xmx_sem_wait(ctx->ready_sem, v, NR_GPU_WAIT_NS) != 0) {
			snprintf(err, err_cap, "xmx_sem_wait(%llu): %s",
				 (unsigned long long)v, xmx_error());
			(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
			return xmx_device_lost() ? -1 : 0;
		}
		own.wait_sem = ctx->ready_sem;
		own.wait_value = v;
		own.signal_sem = ctx->ready_sem;
		own.signal_value = v + 1ULL;
		struct nr_gpu_stamp stamp;
		stamp.magic = NR_GPU_STAMP_MAGIC;
		stamp.frame_low = (uint32_t)(v & 0xFFFFFFFFu);
		stamp.frame_high = (uint32_t)(v >> 32);
		stamp.reserved = 0u;
		own.stamp_offset = pkt->bytes;
		own.stamp_bytes = (uint32_t)sizeof(stamp);
		memcpy(own.stamp, &stamp, sizeof(stamp));
	} else {
		if (pkt->version == NR_GPU_VERSION) {
			own.wait_sem = ctx->ready_sem;
			own.signal_sem = ctx->done_sem;
		}
	}

	int res_buf = -1;
	int rc = nr_img_pipe_process(&ds->img_pipe, ctx->input_buf,
				     (int)hdr->width, (int)hdr->height, (int)hdr->format,
				     &frame_live, motion_addr, ctx->output_buf,
				     game_reset, ctx->motion_session, &own,
				     &res_buf, err, err_cap);
	if (rc != 0) {
		release_dangling_ownership(&own);
		if (pkt->version == NR_GPU_D3D12_VERSION)
			ctx->last_d3d12_value = pkt->done_sem;
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return xmx_device_lost() ? -1 : 0;
	}

	if (pkt->version == NR_GPU_D3D12_VERSION) {
		ctx->last_d3d12_value = pkt->done_sem;
		ctx->last_answered_value = pkt->done_sem;
	}
	uint32_t net_us = ms_to_us_u32(ds->img_pipe.last.network_ms);
	if (!ds->cfg.quiet) {
		double total_s = (ds->img_pipe.last.preprocess_ms +
				  ds->img_pipe.last.network_ms +
				  ds->img_pipe.last.compose_ms) / 1000.0;
		print_gpu_frame_line(&ds->img_pipe, hdr->width, hdr->height, hdr->format,
				     &frame_live, total_s, shrunk);
	}
	if (reply_packet(conn, pkt->session, NR_GPU_SUCCESS, net_us) != 0) {
		snprintf(err, err_cap, "failed sending FRAME reply");
		return 0;
	}

	ipc_conn_close(conn);

#ifdef _WIN32
	if (srv && !ds->no_serve_c && !ds->cfg.once &&
	    strncmp(ds->cfg.socket_path, "\\\\.\\pipe\\", 9) == 0 &&
	    ds->img_pipe.c_last_valid && ds->img_pipe.fg_valid && !ds->img_pipe.change_metric) {
		if (run_serve_c_loop(ds, ctx, raw144, &frame_live, srv, out_handed, err, err_cap) < 0)
			return -1;
	}
#else
	(void)raw144;
	(void)srv;
	(void)out_handed;
#endif
	return 0;
}

static int handle_gpu_packet_bytes(struct daemon_state *ds, struct nr_ipc_conn *conn,
				   const uint8_t req[144], struct nr_ipc_server *srv,
				   struct nr_ipc_conn *out_handed, char *err, size_t err_cap)
{
	struct nr_gpu_header hdr;
	struct nr_gpu_packet pkt;
	memcpy(&hdr, req, sizeof(hdr));
	memcpy(&pkt, req + sizeof(hdr), sizeof(pkt));

	if (nr_gpu_packet_validate(&hdr, &pkt, err, err_cap) != 0)
		return 1; /* malformed control packet */

	uint32_t peer = 0;
	if (ipc_conn_peer_pid(conn, &peer) != 0 || peer != pkt.pid) {
		snprintf(err, err_cap, "GPU control peer pid mismatch (wire=%u os=%u)", pkt.pid, peer);
		return 1;
	}

	if (pkt.action == NR_GPU_HELLO) {
		return handle_gpu_hello(ds, conn, &pkt, err, err_cap);
	}
	if (pkt.action == NR_GPU_RELEASE) {
		return handle_gpu_release(ds, conn, &pkt, err, err_cap);
	}
	if (pkt.action == NR_GPU_FRAME) {
		return handle_gpu_frame(ds, conn, &hdr, &pkt, req, srv, out_handed, err, err_cap);
	}
	return 1;
}

#ifdef _WIN32
static int handle_serve_c_handoff(struct daemon_state *ds, struct nr_gpu_ctx *ctx,
				    struct xmx_serve_args *s,
				    const struct nr_live_settings *frame_live,
				    struct nr_ipc_conn *out_handed,
				    char *err, size_t err_cap)
{
	int any_answered = (s->served > 0 || s->reason == 2);
	if (any_answered) {
		nr_img_pipe_serve_state(&ds->img_pipe, s, 1);
		if (ctx->version == NR_GPU_D3D12_VERSION) {
			ctx->last_d3d12_value = s->value;
			ctx->last_answered_value = s->answered;
		}
	}

	/* Reply lost on already-answered frame (reason == 2) */
	if (s->reason == 2) {
		if (s->connection) {
			CloseHandle((HANDLE)s->connection);
			s->connection = NULL;
		}
		snprintf(err, err_cap, "lost reply writing to pipe in xmx_serve (%u)", s->error);
		return 0;
	}

	/* Frame started inside xmx_serve and yielded/failed (reason 1 or 3) */
	if (s->reason == 1 || s->reason == 3) {
		struct nr_ipc_conn hconn;
		memset(&hconn, 0, sizeof(hconn));
		if (s->connection) {
			hconn.pipe = (HANDLE)s->connection;
			hconn.valid = 1;
			s->connection = NULL;
		}
		struct nr_gpu_ownership own;
		memset(&own, 0, sizeof(own));
		own.enabled = 1;
		own.external_a = ctx->input_buf;
		own.external_b = ctx->output_buf;
		own.wait_sem = s->frame.wait;
		own.signal_sem = s->frame.signal;
		own.wait_value = s->frame.wait_value;
		own.signal_value = s->frame.signal_value;
		own.stamp_offset = s->frame.stamp_offset;
		own.stamp_bytes = s->frame.stamp_bytes;
		memcpy(own.stamp, s->frame.stamp, sizeof(own.stamp));

		int res_buf = -1;
		int rc = nr_img_pipe_resume(&ds->img_pipe, ctx->input_buf,
					    (int)ctx->width, (int)ctx->height, (int)ctx->format,
					    frame_live, ctx->output_buf, &own, s,
					    s->reason == 3 ? 1 : 0, &res_buf, err, err_cap);
		if (ctx->version == NR_GPU_D3D12_VERSION && s->frame.wait_value > 0ULL) {
			ctx->last_d3d12_value = s->frame.wait_value;
			if (rc == 0) ctx->last_answered_value = s->frame.wait_value;
		}
		if (rc != 0) release_dangling_ownership(&own);
		if (hconn.valid) {
			uint32_t net_us = rc == 0 ? ms_to_us_u32(ds->img_pipe.last.network_ms) : 0u;
			(void)reply_packet(&hconn, ctx->session,
					   rc == 0 ? NR_GPU_SUCCESS : NR_GPU_FAILURE, net_us);
			ipc_conn_close(&hconn);
		}
		if (rc != 0 && !ds->cfg.quiet) {
			printf("frame rejected/failed: %s\n", err);
			fflush(stdout);
		}
		return xmx_device_lost() ? -1 : 0;
	}

	/* reason == 4 (other session died) or reason == 0 with handed bytes / connection */
	if (s->connection) {
		if (out_handed) {
			memset(out_handed, 0, sizeof(*out_handed));
			out_handed->pipe = (HANDLE)s->connection;
			out_handed->valid = 1;
			size_t copy_n = s->got <= sizeof(out_handed->pre_read)
				? (size_t)s->got : sizeof(out_handed->pre_read);
			memcpy(out_handed->pre_read, s->bytes, copy_n);
			out_handed->pre_len = copy_n;
		} else {
			CloseHandle((HANDLE)s->connection);
		}
		s->connection = NULL;
	}
	return 0;
}

static int run_serve_c_loop(struct daemon_state *ds, struct nr_gpu_ctx *ctx,
			    const uint8_t req_bytes[144], const struct nr_live_settings *frame_live,
			    struct nr_ipc_server *srv, struct nr_ipc_conn *out_handed,
			    char *err, size_t err_cap)
{
	struct xmx_serve_args s;
	memset(&s, 0, sizeof(s));
	int armed = nr_img_pipe_serve_table(&ds->img_pipe, &s, frame_live, err, err_cap);
	if (armed <= 0) return armed < 0 && xmx_device_lost() ? -1 : 0;

	const char *spaths[2] = { NULL, NULL };
	int64_t sstamps[2] = { -1, -1 };
	if (!nr_settings_watcher_settled_stamps(&ds->watcher, spaths, sstamps))
		return 0;

	wchar_t ws0[1024], ws1[1024];
	if (spaths[0]) {
		MultiByteToWideChar(CP_UTF8, 0, spaths[0], -1, ws0, 1024);
		s.settings[0] = ws0;
		s.stamps[0] = sstamps[0];
	}
	if (spaths[1]) {
		MultiByteToWideChar(CP_UTF8, 0, spaths[1], -1, ws1, 1024);
		s.settings[1] = ws1;
		s.stamps[1] = sstamps[1];
	}

	memcpy(s.request, req_bytes, 144);
	s.pid = ctx->pid;
	s.process = ctx->peer_proc;
	s.name = srv->wendpoint;
	s.backlog = srv->backlog;
	s.buffer_size = NR_PIPE_BUFFER_SIZE;
	s.listening = (srv->listening != INVALID_HANDLE_VALUE) ? srv->listening : NULL;
	srv->listening = INVALID_HANDLE_VALUE;

	HANDLE stdout_h = GetStdHandle(STD_OUTPUT_HANDLE);
	s.log = (!ds->cfg.quiet && stdout_h != INVALID_HANDLE_VALUE) ? stdout_h : NULL;
	snprintf(s.head, sizeof(s.head), "gpu     %ux%u %-10s [%s]  ",
		 ctx->width, ctx->height, short_fmt_name(ctx->format), frame_live->profile);
	snprintf(s.middle, sizeof(s.middle), "%dx%d  prep=",
		 ds->img_pipe.net_w, ds->img_pipe.net_h);
	snprintf(s.newline, sizeof(s.newline), "\n");

	int oi = 0;
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS && oi < 2; ++i) {
		if (ds->contexts[i].active && &ds->contexts[i] != ctx && ds->contexts[i].peer_proc)
			s.others[oi++] = ds->contexts[i].peer_proc;
	}
	s.d3d12 = (ctx->version == NR_GPU_D3D12_VERSION);
	s.motion_session = ctx->motion_session;
	s.resets = ctx->resets;
	s.value = ctx->last_d3d12_value;
	s.answered = ctx->last_answered_value;

	fflush(stdout);
	int rc = xmx_serve(&s);
	srv->listening = s.listening ? (HANDLE)s.listening : INVALID_HANDLE_VALUE;
	if (rc != 0) {
		if (s.connection) {
			CloseHandle((HANDLE)s.connection);
			s.connection = NULL;
		}
		snprintf(err, err_cap, "xmx_serve: %s", xmx_error());
		return xmx_device_lost() ? -1 : 0;
	}
	return handle_serve_c_handoff(ds, ctx, &s, frame_live, out_handed, err, err_cap);
}
#endif

static int handle_legacy_frame(struct daemon_state *ds, struct nr_ipc_conn *conn,
			       const struct nr_gpu_header *hdr, char *err, size_t err_cap)
{
	if (ds->gpu_only) {
		snprintf(err, err_cap, "host frame blocked by NR_GPU_ONLY=1");
		return 1;
	}
	if ((hdr->magic != NR_LEGACY_MAGIC &&
	     hdr->magic != NR_LEGACY_MAGIC_MASKED &&
	     hdr->magic != NR_LEGACY_MAGIC_MOTION) ||
	    hdr->width < 1u || hdr->height < 1u ||
	    hdr->width > 16384u || hdr->height > 16384u) {
		snprintf(err, err_cap, "invalid header (magic=0x%08X %ux%u)",
			 hdr->magic, hdr->width, hdr->height);
		return 1;
	}
	if (hdr->magic != NR_LEGACY_MAGIC) {
		snprintf(err, err_cap, "masked/motion legacy CPU frame unsupported in native C daemon");
		return 1;
	}

	uint64_t body_bytes = (uint64_t)hdr->width * (uint64_t)hdr->height * 4ULL;
	if (body_bytes > (1ULL << 30)) {
		snprintf(err, err_cap, "frame payload too large (%llu)", (unsigned long long)body_bytes);
		return 1;
	}
	uint8_t *raw = (uint8_t *)malloc((size_t)body_bytes);
	if (!raw) {
		snprintf(err, err_cap, "out of memory (%llu bytes)", (unsigned long long)body_bytes);
		return 1;
	}
	if (ipc_conn_recv_exact(conn, raw, (size_t)body_bytes, NULL) != 0) {
		free(raw);
		snprintf(err, err_cap, "truncated frame payload");
		return 1;
	}

	if (!nr_format_supported((int)hdr->format)) {
		int rc = ipc_conn_send_exact(conn, raw, (size_t)body_bytes);
		free(raw);
		if (rc != 0) {
			snprintf(err, err_cap, "failed sending pass-through reply");
			return 1;
		}
		return 0;
	}

	if (body_bytes > ds->legacy_cap) {
		if (ds->legacy_in_buf >= 0) xmx_buf_destroy(ds->legacy_in_buf);
		if (ds->legacy_out_buf >= 0) xmx_buf_destroy(ds->legacy_out_buf);
		ds->legacy_in_buf = xmx_buf_create(body_bytes);
		ds->legacy_out_buf = xmx_buf_create(body_bytes);
		if (ds->legacy_in_buf < 0 || ds->legacy_out_buf < 0) {
			snprintf(err, err_cap, "staging alloc failed: %s", xmx_error());
			free(raw);
			return xmx_device_lost() ? -1 : 1;
		}
		ds->legacy_cap = body_bytes;
	}
	if (xmx_buf_upload(ds->legacy_in_buf, raw, 0, body_bytes) != 0) {
		snprintf(err, err_cap, "xmx_buf_upload: %s", xmx_error());
		free(raw);
		return xmx_device_lost() ? -1 : 1;
	}

	int res_buf = -1;
	if (nr_img_pipe_process(&ds->img_pipe, ds->legacy_in_buf,
				(int)hdr->width, (int)hdr->height, (int)hdr->format,
				&ds->watcher.live, 0ULL, ds->legacy_out_buf,
				-1, 0, NULL, &res_buf, err, err_cap) != 0) {
		free(raw);
		return xmx_device_lost() ? -1 : 1;
	}
	if (xmx_buf_download(res_buf, raw, 0, body_bytes) != 0) {
		snprintf(err, err_cap, "xmx_buf_download: %s", xmx_error());
		free(raw);
		return xmx_device_lost() ? -1 : 1;
	}

	uint8_t trailer[8];
	uint32_t magic = NR_TRAILER_MAGIC;
	uint32_t us = ms_to_us_u32(ds->img_pipe.last.network_ms);
	memcpy(trailer, &magic, 4);
	memcpy(trailer + 4, &us, 4);

	int send_rc = ipc_conn_send_exact(conn, raw, (size_t)body_bytes);
	if (send_rc == 0) send_rc = ipc_conn_send_exact(conn, trailer, sizeof(trailer));
	free(raw);
	if (send_rc != 0) {
		snprintf(err, err_cap, "failed writing legacy GPU reply");
		return 1;
	}
	if (!ds->cfg.quiet) {
		double total_s = (ds->img_pipe.last.preprocess_ms +
				  ds->img_pipe.last.network_ms +
				  ds->img_pipe.last.compose_ms) / 1000.0;
		print_gpu_frame_line(&ds->img_pipe, hdr->width, hdr->height, hdr->format,
				     &ds->watcher.live, total_s, 0);
	}
	return 0;
}

static int process_connection(struct daemon_state *ds, struct nr_ipc_conn *conn,
			      struct nr_ipc_server *srv, struct nr_ipc_conn *out_handed)
{
	struct nr_gpu_header hdr;
	size_t got = 0;
	if (ipc_conn_recv_exact(conn, &hdr, sizeof(hdr), &got) != 0) {
		if (got == 0) return 0; /* status probe */
		if (!ds->cfg.quiet) {
			printf("frame rejected/failed: truncated header (%zu bytes)\n", got);
			fflush(stdout);
		}
		return 0;
	}

	char err[512] = "";
	int rc = 0;
	if (hdr.magic == NR_GPU_MAGIC) {
		uint8_t req[144];
		memcpy(req, &hdr, sizeof(hdr));
		if (ipc_conn_recv_exact(conn, req + sizeof(hdr), sizeof(struct nr_gpu_packet), &got) != 0) {
			if (!ds->cfg.quiet) {
				printf("frame rejected/failed: truncated GPU control packet\n");
				fflush(stdout);
			}
			return 0;
		}
		rc = handle_gpu_packet_bytes(ds, conn, req, srv, out_handed, err, sizeof(err));
	} else {
		rc = handle_legacy_frame(ds, conn, &hdr, err, sizeof(err));
	}

	if (rc > 0 && !ds->cfg.quiet) {
		printf("frame rejected/failed: %s\n", err);
		fflush(stdout);
	}
	if (rc < 0) {
		printf("GPU lost, stopping: %s\n", xmx_error());
		fflush(stdout);
		return -1;
	}
	return 0;
}

/* ============================================================================
 * CLI Parsing & Entry Point
 * ========================================================================== */

static void print_usage(const char *prog)
{
	printf("Usage: %s [options]\n"
	       "  --socket PATH        IPC pipe/socket path\n"
	       "  --settings PATH      nr_settings.json path\n"
	       "  --root PATH          NR root or work directory\n"
	       "  --preset A|B         Initial weights preset\n"
	       "  --profile NAME       Initial look profile\n"
	       "  --intensity F        Intensity (0..2)\n"
	       "  --detail-strength F  Detail strength (0..2)\n"
	       "  --colour-strength F  Colour strength (0..2)\n"
	       "  --render-scale F     Render scale (0.05..1)\n"
	       "  --temporal F         Temporal weight (0..1)\n"
	       "  --cut-limit F        Cut threshold (0..1)\n"
	       "  --hold F             Temporal hold (0..1)\n"
	       "  --release F          Temporal release (0..255)\n"
	       "  --min-extent N       Minimum active width (128..4096)\n"
	       "  --timeout SEC        Accept poll interval in seconds\n"
	       "  --backlog N          Pipe/socket backlog\n"
	       "  --once               Serve one connection and exit\n"
	       "  --quiet              Suppress per-frame logs\n"
	       "  --device-probe       Run child device precision probe and exit\n"
	       "  --help               Show this help\n", prog);
}

static int parse_cli(int argc, char **argv, struct daemon_cfg *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	nr_live_settings_default(&cfg->defaults);
	cfg->preset = 'A';
	cfg->timeout_ms = 500;
	cfg->backlog = NR_PIPE_BACKLOG;

	const char *env_preset = getenv("NR_PRESET");
	if (env_preset && (env_preset[0] == 'B' || env_preset[0] == 'b') && env_preset[1] == '\0')
		cfg->preset = 'B';

	const char *env_sock = getenv("NR_LAYER_SOCKET");
	if (env_sock && *env_sock) {
		snprintf(cfg->socket_path, sizeof(cfg->socket_path), "%s", env_sock);
	} else {
#ifdef _WIN32
		snprintf(cfg->socket_path, sizeof(cfg->socket_path), "\\\\.\\pipe\\dlss-nr");
#else
		char def_dir[1024];
		nr_default_dir_utf8(def_dir, sizeof(def_dir));
		snprintf(cfg->socket_path, sizeof(cfg->socket_path), "%s/dlss-nr.sock", def_dir);
#endif
	}

	const char *env_settings = getenv("NR_SETTINGS");
	if (env_settings && *env_settings) {
		snprintf(cfg->settings_path, sizeof(cfg->settings_path), "%s", env_settings);
	} else {
		char def_dir[1024];
		nr_default_dir_utf8(def_dir, sizeof(def_dir));
		snprintf(cfg->settings_path, sizeof(cfg->settings_path), "%s/nr_settings.json", def_dir);
	}

	get_self_exe(argc > 0 ? argv[0] : "", cfg->self_exe, sizeof(cfg->self_exe));

	for (int i = 1; i < argc; ++i) {
		const char *a = argv[i];
		if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
			print_usage(argv[0]);
			return 1;
		} else if (strcmp(a, "--device-probe") == 0) {
			cfg->device_probe = 1;
			if (i + 1 < argc && argv[i + 1][0] != '-') {
				snprintf(cfg->root_arg, sizeof(cfg->root_arg), "%s", argv[++i]);
			}
		} else if (strcmp(a, "--once") == 0) {
			cfg->once = 1;
		} else if (strcmp(a, "--quiet") == 0) {
			cfg->quiet = 1;
		} else if (strcmp(a, "--meter") == 0) {
			/* accepted for CLI parity; ignored in native daemon */
		} else if (strcmp(a, "--dump") == 0 && i + 1 < argc) {
			++i;
		} else if (strcmp(a, "--socket") == 0 && i + 1 < argc) {
			snprintf(cfg->socket_path, sizeof(cfg->socket_path), "%s", argv[++i]);
		} else if (strcmp(a, "--settings") == 0 && i + 1 < argc) {
			snprintf(cfg->settings_path, sizeof(cfg->settings_path), "%s", argv[++i]);
		} else if (strcmp(a, "--root") == 0 && i + 1 < argc) {
			snprintf(cfg->root_arg, sizeof(cfg->root_arg), "%s", argv[++i]);
		} else if (strcmp(a, "--preset") == 0 && i + 1 < argc) {
			const char *p = argv[++i];
			if (p[0] == 'B' || p[0] == 'b') cfg->preset = 'B';
			else if (p[0] == 'A' || p[0] == 'a') cfg->preset = 'A';
		} else if (strcmp(a, "--profile") == 0 && i + 1 < argc) {
			const char *p = argv[++i];
			if (nr_profile_find(p))
				snprintf(cfg->defaults.profile, sizeof(cfg->defaults.profile), "%s", p);
		} else if (strcmp(a, "--intensity") == 0 && i + 1 < argc) {
			cfg->defaults.intensity = (float)atof(argv[++i]);
		} else if (strcmp(a, "--detail-strength") == 0 && i + 1 < argc) {
			cfg->defaults.detail_strength = (float)atof(argv[++i]);
		} else if (strcmp(a, "--colour-strength") == 0 && i + 1 < argc) {
			cfg->defaults.colour_strength = (float)atof(argv[++i]);
		} else if (strcmp(a, "--render-scale") == 0 && i + 1 < argc) {
			cfg->defaults.render_scale = (float)atof(argv[++i]);
		} else if (strcmp(a, "--temporal") == 0 && i + 1 < argc) {
			cfg->defaults.temporal = (float)atof(argv[++i]);
		} else if (strcmp(a, "--cut-limit") == 0 && i + 1 < argc) {
			cfg->defaults.cut_limit = (float)atof(argv[++i]);
		} else if (strcmp(a, "--hold") == 0 && i + 1 < argc) {
			cfg->defaults.hold = (float)atof(argv[++i]);
		} else if (strcmp(a, "--release") == 0 && i + 1 < argc) {
			cfg->defaults.release = (float)atof(argv[++i]);
		} else if (strcmp(a, "--min-extent") == 0 && i + 1 < argc) {
			cfg->defaults.min_extent = atoi(argv[++i]);
		} else if (strcmp(a, "--timeout") == 0 && i + 1 < argc) {
			double t = atof(argv[++i]);
			if (t > 0.0) cfg->timeout_ms = (int)fmax(10.0, fmin(60000.0, t * 1000.0));
		} else if (strcmp(a, "--backlog") == 0 && i + 1 < argc) {
			int b = atoi(argv[++i]);
			if (b > 0 && b <= 255) cfg->backlog = (unsigned)b;
		} else {
			fprintf(stderr, "nr_daemon: unknown or incomplete option '%s'\n", a);
			return -1;
		}
	}
	resolve_work_dir(cfg->root_arg, cfg->self_exe, cfg->work_dir, sizeof(cfg->work_dir));
	return 0;
}

static void cleanup_daemon(struct daemon_state *ds)
{
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		if (ds->contexts[i].active)
			(void)close_ctx_resources(&ds->contexts[i], NULL, 0);
	}
	if (ds->legacy_in_buf >= 0) xmx_buf_destroy(ds->legacy_in_buf);
	if (ds->legacy_out_buf >= 0) xmx_buf_destroy(ds->legacy_out_buf);
	ds->legacy_in_buf = -1;
	ds->legacy_out_buf = -1;
	if (ds->model_loaded) {
		nr_img_pipe_free(&ds->img_pipe);
		nr_st_close(&ds->weights);
		ds->model_loaded = 0;
	}
	nr_settings_watcher_free(&ds->watcher);
	ds->rt_loaded = 0;
}

int main(int argc, char **argv)
{
	struct daemon_cfg cfg;
	int cli_rc = parse_cli(argc, argv, &cfg);
	if (cli_rc > 0) return 0;
	if (cli_rc < 0) return 2;

	if (cfg.device_probe) {
		return nr_device_probe_child(cfg.work_dir);
	}

#ifdef _WIN32
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#else
	signal(SIGPIPE, SIG_IGN);
#endif

	start_end_with_game_watch();

	char err[512] = "";
	struct nr_endpoint_owner owner;
	if (nr_endpoint_owner_init(&owner, cfg.socket_path, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_daemon: endpoint owner init failed: %s\n", err);
		return 1;
	}
	int own_rc = nr_endpoint_owner_acquire(&owner, err, sizeof(err));
	if (own_rc == 0) {
		if (!cfg.quiet) {
			printf("daemon: endpoint '%s' already owned by another daemon; exiting\n",
			       owner.canonical);
			fflush(stdout);
		}
		return 0;
	}
	if (own_rc < 0) {
		fprintf(stderr, "nr_daemon: endpoint lock failed: %s\n", err);
		return 1;
	}
	if (owner.abandoned && !cfg.quiet) {
		printf("daemon: took over abandoned endpoint '%s'\n", owner.canonical);
		fflush(stdout);
	}

	if (nr_check_device(cfg.self_exe, cfg.work_dir, err, sizeof(err)) != 0) {
		printf("%s\n", err[0] ? err : "FAIL: GPU device check failed");
		fflush(stdout);
		nr_endpoint_owner_release(&owner);
		return 1;
	}

	struct daemon_state *ds = (struct daemon_state *)calloc(1, sizeof(*ds));
	if (!ds) {
		fprintf(stderr, "nr_daemon: out of memory\n");
		nr_endpoint_owner_release(&owner);
		return 1;
	}
	ds->cfg = cfg;
	ds->legacy_in_buf = -1;
	ds->legacy_out_buf = -1;
	ds->gpu_only = env_truthy("NR_GPU_ONLY");
	ds->no_serve_c = env_truthy("NR_DAEMON_NO_SERVE_C");
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		ds->contexts[i].input_buf = -1;
		ds->contexts[i].output_buf = -1;
		ds->contexts[i].ready_sem = -1;
		ds->contexts[i].done_sem = -1;
#ifndef _WIN32
		ds->contexts[i].peer_pidfd = -1;
#endif
	}

	if (nr_rt_init(&ds->rt, cfg.work_dir, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_daemon: runtime init failed: %s\n", err);
		cleanup_daemon(ds);
		free(ds);
		nr_endpoint_owner_release(&owner);
		return 1;
	}
	ds->rt_loaded = 1;

	nr_settings_watcher_init(&ds->watcher, &cfg.defaults, cfg.preset, cfg.settings_path);
	(void)nr_settings_watcher_refresh(&ds->watcher, cfg.quiet);

	if (load_model_for_preset(ds, ds->watcher.preset, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_daemon: weights/model load failed: %s\n", err);
		cleanup_daemon(ds);
		free(ds);
		nr_endpoint_owner_release(&owner);
		return 1;
	}

	struct nr_ipc_server srv;
	if (ipc_server_listen(&srv, cfg.socket_path, cfg.backlog, err, sizeof(err)) != 0) {
		fprintf(stderr, "nr_daemon: listen failed: %s\n", err);
		cleanup_daemon(ds);
		free(ds);
		nr_endpoint_owner_release(&owner);
		return 1;
	}

	if (!cfg.quiet) {
		printf("daemon: preset %c (%s) listening on %s\n",
		       ds->loaded_preset, ds->watcher.live.profile, cfg.socket_path);
		fflush(stdout);
	}

	int exit_code = 0;
	struct nr_ipc_conn pending_conn;
	memset(&pending_conn, 0, sizeof(pending_conn));
	while (!g_stop_requested) {
		cleanup_stale_contexts(ds->contexts, cfg.quiet);
		if (nr_settings_watcher_refresh(&ds->watcher, cfg.quiet))
			refresh_model_if_needed(ds);

		struct nr_ipc_conn conn;
		if (pending_conn.valid) {
			conn = pending_conn;
			memset(&pending_conn, 0, sizeof(pending_conn));
		} else {
			int acc = ipc_server_accept(&srv, cfg.timeout_ms, &conn);
			if (acc < 0) {
				if (!g_stop_requested) {
					fprintf(stderr, "nr_daemon: accept failed\n");
					exit_code = 1;
				}
				break;
			}
			if (acc == 0) continue;

			if (nr_settings_watcher_refresh(&ds->watcher, cfg.quiet))
				refresh_model_if_needed(ds);
		}

		int rc = process_connection(ds, &conn, &srv, &pending_conn);
		ipc_conn_close(&conn);
		cleanup_stale_contexts(ds->contexts, cfg.quiet);
		if (rc < 0) {
			ipc_conn_close(&pending_conn);
			exit_code = 1;
			break;
		}
		if (cfg.once) {
			ipc_conn_close(&pending_conn);
			break;
		}
	}

	ipc_server_close(&srv);
	cleanup_daemon(ds);
	free(ds);
	nr_endpoint_owner_release(&owner);
#ifdef _WIN32
	if (g_stop_event) { CloseHandle(g_stop_event); g_stop_event = NULL; }
	if (g_main_thread_handle) { CloseHandle(g_main_thread_handle); g_main_thread_handle = NULL; }
#endif
	return exit_code;
}
