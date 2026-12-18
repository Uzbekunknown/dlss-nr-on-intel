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
			nr_copy_cut(out_work, cap, root);
			return;
		}
		snprintf(cand, sizeof(cand), "%s/work", root);
		if (dir_has_weights(cand)) {
			nr_copy_cut(out_work, cap, cand);
			return;
		}
		nr_copy_cut(out_work, cap, cand);
		return;
	}

	if (self_exe && *self_exe) {
		char dir1[1024], dir2[1024], dir3[1024];
		parent_dir_copy(self_exe, dir1, sizeof(dir1));
		if (dir_has_weights(dir1)) { nr_copy_cut(out_work, cap, dir1); return; }
		snprintf(cand, sizeof(cand), "%s/work", dir1);
		if (dir_has_weights(cand)) { nr_copy_cut(out_work, cap, cand); return; }

		parent_dir_copy(dir1, dir2, sizeof(dir2));
		if (dir_has_weights(dir2)) { nr_copy_cut(out_work, cap, dir2); return; }
		snprintf(cand, sizeof(cand), "%s/work", dir2);
		if (dir_has_weights(cand)) { nr_copy_cut(out_work, cap, cand); return; }

		parent_dir_copy(dir2, dir3, sizeof(dir3));
		snprintf(cand, sizeof(cand), "%s/work", dir3);
		if (dir_has_weights(cand)) { nr_copy_cut(out_work, cap, cand); return; }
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
	/* A GPU HELLO's exports, which came with its packet (nr_gpu_rpc.h, SCM_RIGHTS): taken by the
	 * imports (-1 then), and those left are closed after the request (ipc_conn_close_fds). */
	int fds[4];
	unsigned nfds;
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

#ifndef _WIN32
static void ipc_conn_close_fds(struct nr_ipc_conn *c)
{
	for (unsigned i = 0; i < c->nfds && i < 4; ++i)
		if (c->fds[i] >= 0) close(c->fds[i]);
	c->nfds = 0;
}

/* `want` bytes of a GPU control packet, and the descriptors that came with them: its client sent
 * its header on its own, so the header's read left them for this one. More than four are closed. */
static int ipc_conn_recv_fds(struct nr_ipc_conn *c, void *dst, size_t want, size_t *out_got)
{
	if (out_got) *out_got = 0;
	if (!c || !c->valid) return -1;
	uint8_t *out = (uint8_t *)dst;
	size_t got = 0;
	while (got < want) {
		union { struct cmsghdr header; char space[CMSG_SPACE(sizeof(int) * 8)]; } control;
		struct iovec piece = { out + got, want - got };
		struct msghdr message;
		memset(&message, 0, sizeof message);
		message.msg_iov = &piece;
		message.msg_iovlen = 1;
		message.msg_control = control.space;
		message.msg_controllen = sizeof control.space;
		ssize_t nread = recvmsg(c->fd, &message, MSG_CMSG_CLOEXEC);
		if (nread < 0 && errno == EINTR) continue;
		for (struct cmsghdr *m = nread >= 0 ? CMSG_FIRSTHDR(&message) : NULL; m; m = CMSG_NXTHDR(&message, m)) {
			if (m->cmsg_level != SOL_SOCKET || m->cmsg_type != SCM_RIGHTS) continue;
			size_t count = (m->cmsg_len - CMSG_LEN(0)) / sizeof(int);
			for (size_t i = 0; i < count; ++i) {
				int fd;
				memcpy(&fd, CMSG_DATA(m) + i * sizeof(int), sizeof fd);
				if (c->nfds < 4) c->fds[c->nfds++] = fd;
				else close(fd);
			}
		}
		if (nread <= 0) {
			if (out_got) *out_got = got;
			return -1;
		}
		got += (size_t)nread;
	}
	if (out_got) *out_got = got;
	return 0;
}
#endif

static void ipc_conn_close(struct nr_ipc_conn *c)
{
	if (!c || !c->valid) return;
#ifndef _WIN32
	ipc_conn_close_fds(c);
#endif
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
	/* As the transport's `_Context`: a session that failed a frame takes no other until the
	 * client's next HELLO; `value` is the D3D12 fence as the daemon last moved it (V + 1 after
	 * frame V), `answered` the frame answered last, which a frame's motion must lead back to. */
	int usable;
	uint64_t value;
	uint64_t answered;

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
	int no_serve_c;      /* unless NR_SERVE_C=1 (and not NR_DAEMON_NO_SERVE_C=1): see where it is set */
	int serve_trace;     /* NR_SERVE_C_TRACE=1: a line each time the steady frames end */
	int game_resets;     /* the transport's GAME_RESETS: NR_DX12_CUT_TEST is not 1 */
	struct nr_gpu_ctx *active;   /* the session whose frames the history holds */
	char fallback[512];          /* the last reason said for a request turned down */
	char serve_why[128];         /* the last reason said for steady frames not answered in C */
	int trailer_refused;         /* a client closed before the trailer: said once, as Python */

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
		snprintf(err, err_cap, "weights file not found: %.400s", path);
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

/* `print_gpu_frame`'s line for the frame the pipeline answered last (`nr_format_frame_line`). A
 * shrunk frame runs at scale 1, but its line gives the settings' scale, the one it was made at. */
static void print_gpu_frame_line(const struct nr_img_pipe *p, uint32_t w, uint32_t h,
				 uint32_t fmt, float settings_scale, const char *transport,
				 double total_s, int shrunk, int game_reset, double ready_wait_s)
{
	const struct nr_img_last *L = &p->last;
	struct nr_frame_line f;
	memset(&f, 0, sizeof f);
	f.width = w;
	f.height = h;
	f.vk_format = (int)fmt;
	f.total_s = total_s;
	f.has_change = L->has_change;
	f.change = L->change;
	f.cut = L->cut;
	f.network_ms = L->network_ms;
	f.network_w = L->network_w;
	f.network_h = L->network_h;
	f.render_scale = (double)settings_scale;
	f.transport = transport;
	f.prep_ms = L->preprocess_ms;
	f.compose_ms = L->compose_ms;
	f.history = L->history;
	f.motion = L->motion;
	f.game_reset = game_reset == 1;
	f.cut_over = L->cut_over;
	f.shrunk = shrunk;
	f.joined = L->joined;
	f.in_c = L->in_c;
	f.rows_skipped = (int)h - (L->crop.bottom - L->crop.top);
	f.columns_skipped = (int)w - (L->crop.right - L->crop.left);
	if (p->interface_area > 0) {
		double share = (double)p->interface_count / (double)p->interface_area;
		f.has_interface = share <= NR_MASK_COVERAGE_LIMIT;
		f.interface_share = share;
	}
	char line[640];
	if (nr_format_frame_line(&f, line, sizeof line) >= 0) {
		if (ready_wait_s >= 0)
			printf("%s ready_wait=%.3fms work=%.3fms\n", line, ready_wait_s * 1000,
			       (total_s - ready_wait_s) * 1000);
		else
			printf("%s\n", line);
		fflush(stdout);
	}
}

static double now_seconds(void)
{
#ifdef _WIN32
	static LARGE_INTEGER freq;
	LARGE_INTEGER t;
	if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart / (double)freq.QuadPart;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

/* `_reached`: wait for the client's queue to reach V; a session whose client never gets there,
 * or whose value does not rise, ends. 0 reached, -1 not. */
static int d3d12_reached(struct nr_gpu_ctx *ctx, uint64_t v, char *err, size_t err_cap)
{
	if (v <= ctx->value) {
		ctx->usable = 0;
		snprintf(err, err_cap, "a D3D12 frame's fence value must rise");
		return -1;
	}
	int waited = xmx_sem_wait(ctx->ready_sem, v, NR_GPU_WAIT_NS);
	if (waited) {
		ctx->usable = 0;
		if (waited < 0) snprintf(err, err_cap, "D3D12 fence wait: %s", xmx_error());
		else snprintf(err, err_cap, "the game's queue never reached the frame's fence value");
		return -1;
	}
	return 0;
}

/* `_pass_or_fail`: a D3D12 frame not answered; its fence still goes on to V + 1, with no stamp,
 * so the client's queue moves on and its proxy keeps the upscaler's own picture. */
static int d3d12_pass(struct nr_gpu_ctx *ctx, uint64_t v, char *err, size_t err_cap)
{
	if (d3d12_reached(ctx, v, err, err_cap) != 0) return -1;
	if (xmx_sem_pass(ctx->ready_sem, v, v + 1ULL)) {
		ctx->usable = 0;
		snprintf(err, err_cap, "D3D12 fence pass: %s", xmx_error());
		return -1;
	}
	ctx->value = v + 1ULL;
	return 0;
}

static uint32_t ms_to_us_u32(double ms)
{
	if (!isfinite(ms) || ms <= 0.0) return 0u;
	double us = ms * 1000.0;
	if (us >= 4294967295.0) return 0xFFFFFFFFu;
	return (uint32_t)llround(us);
}

/* A failed frame's buffers handed back to the client, as the transport's except blocks do: the
 * client's semaphore or fence signalled, and no stamp, so a D3D12 proxy does not take the
 * output for an answer. 0 when nothing was held or the release went out. */
static int release_failed_ownership(struct nr_gpu_ownership *own)
{
	if (!own || !own->enabled || !own->acquired || own->released || xmx_device_lost())
		return 0;
	int rc;
	if (own->signal_sem >= 0 && own->signal_value > 0ULL)
		rc = xmx_external_release_at(own->external_a, own->external_b, own->signal_sem,
					     own->signal_value, 0ULL, NULL, 0u);
	else
		rc = xmx_external_release(own->external_a, own->external_b, own->signal_sem);
	own->released = 1;
	return rc ? -1 : 0;
}

static void sessions_cleanup(struct daemon_state *ds);

static int release_ctx_for_daemon(struct daemon_state *ds, struct nr_gpu_ctx *ctx,
				  char *err, size_t err_cap)
{
	/* Destroy any captured command buffers referencing this session's imported buffers
	 * before vkDestroyBuffer frees them (otherwise Vulkan validation fails and slot-ID
	 * reuse can execute stale VkBuffer/BDA handles). */
	if (ds->active == ctx ||
	    (ds->model_loaded && ds->img_pipe.fg_valid &&
	     ((ctx->input_buf >= 0 && ds->img_pipe.fg_raw_buf == ctx->input_buf) ||
	      (ctx->output_buf >= 0 && ds->img_pipe.fg_out_buf == ctx->output_buf)))) {
		if (ds->model_loaded)
			nr_img_pipe_reset_history(&ds->img_pipe);
		if (ds->active == ctx)
			ds->active = NULL;
	}
	return close_ctx_resources(ctx, err, err_cap);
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

	struct nr_live_settings hello_live = ds->watcher.live;
	if (pkt->version == NR_GPU_D3D12_VERSION && nr_gpu_shrunk(pkt))
		hello_live.render_scale = 1.0f;   /* `_AtScaleOne`, as for its frames */
	if (!nr_img_pipe_supported(&ds->img_pipe, (int)pkt->width, (int)pkt->height,
				   (int)pkt->format, &hello_live, 0, 0, err, err_cap)) {
		(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 1;
	}

	sessions_cleanup(ds);

	struct nr_gpu_ctx *existing = find_ctx(ds->contexts, pkt->pid, pkt->session);
	if (existing) {
		/* As the transport: a HELLO again for a session it holds is answered as the first was,
		 * unless the session failed a frame (it needs the client's RELEASE first) or the
		 * request names other buffers. */
		if (!existing->usable || existing->version != pkt->version ||
		    existing->width != pkt->width || existing->height != pkt->height ||
		    existing->format != pkt->format || existing->input_memory != pkt->input_memory ||
		    existing->output_memory != pkt->output_memory) {
			snprintf(err, err_cap, existing->usable
				 ? "GPU request metadata does not match imported session"
				 : "GPU imported session requires cleanup before reuse");
			(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
			return 1;
		}
		if (reply_packet(conn, pkt->session, NR_GPU_SUCCESS, current_self_pid()) != 0)
			snprintf(err, err_cap, "failed sending HELLO reply");
		return 0;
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
	ctx.usable = 1;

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
#ifdef _WIN32
		ctx.input_buf = xmx_buf_import_win32(pkt->pid, pkt->input_memory, pkt->bytes,
						     pkt->input_alloc, pkt->input_memory_type);
		ctx.output_buf = xmx_buf_import_win32(pkt->pid, pkt->output_memory, pkt->bytes,
						      pkt->output_alloc, pkt->output_memory_type);
		if (pkt->version == NR_GPU_VERSION) {
			ctx.ready_sem = xmx_sem_import_win32(pkt->pid, pkt->ready_sem);
			ctx.done_sem = xmx_sem_import_win32(pkt->pid, pkt->done_sem);
		}
#else
		/* The descriptors HELLO brought, in the packet's order: the input's memory, the output's,
		 * then the ready and done semaphores (protocol 1). Each import takes its own, kept or
		 * closed; the request's end closes any left. */
		unsigned want = pkt->version == NR_GPU_VERSION ? 4u : 2u;
		if (conn->nfds != want) {
			snprintf(err, err_cap, "GPU HELLO brought %u descriptors where %u were due", conn->nfds, want);
			(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
			return 1;
		}
		int fd = conn->fds[0];
		conn->fds[0] = -1;
		ctx.input_buf = xmx_buf_import_fd(fd, pkt->bytes, pkt->input_alloc, pkt->input_memory_type);
		fd = conn->fds[1];
		conn->fds[1] = -1;
		ctx.output_buf = xmx_buf_import_fd(fd, pkt->bytes, pkt->output_alloc, pkt->output_memory_type);
		if (pkt->version == NR_GPU_VERSION) {
			fd = conn->fds[2];
			conn->fds[2] = -1;
			ctx.ready_sem = xmx_sem_import_fd(fd);
			fd = conn->fds[3];
			conn->fds[3] = -1;
			ctx.done_sem = xmx_sem_import_fd(fd);
		}
#endif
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
	if (ds->active == &ds->contexts[slot_idx]) {
		nr_img_pipe_reset_history(&ds->img_pipe);
		ds->active = NULL;
	}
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
	int rc = release_ctx_for_daemon(ds, ctx, err, err_cap);
	(void)reply_packet(conn, pkt->session, rc == 0 ? NR_GPU_SUCCESS : NR_GPU_FAILURE, 0u);
	if (!ds->cfg.quiet && rc == 0) {
		printf("gpu: released session %llu for pid %u\n",
		       (unsigned long long)pkt->session, pkt->pid);
		fflush(stdout);
	}
	return xmx_device_lost() ? -1 : 0;
}

#ifdef _WIN32
static int run_serve_c_loop(struct daemon_state *ds, struct nr_gpu_ctx *ctx,
			    const uint8_t req_bytes[144], const struct nr_live_settings *frame_live,
			    int shrunk, struct nr_ipc_server *srv, struct nr_ipc_conn *out_handed,
			    char *err, size_t err_cap);
#endif

/* The history goes with the session that held it (the transport's `reset_history`). */
static void drop_history(struct daemon_state *ds)
{
	nr_img_pipe_reset_history(&ds->img_pipe);
	ds->active = NULL;
}

/* A request the transport turns down (`_decline`): the history dropped, and the reason said once
 * each time it changes, as the Python daemon's "GPU shared transport fallback" line. */
static void gpu_decline_said(struct daemon_state *ds, const char *reason)
{
	drop_history(ds);
	if (strcmp(ds->fallback, reason) != 0) {
		snprintf(ds->fallback, sizeof ds->fallback, "%s", reason);
		if (!ds->cfg.quiet) {
			printf("GPU shared transport fallback: %s\n", reason);
			fflush(stdout);
		}
	}
}

/* A FRAME that failed after its checks, as `_frame_d3d12`'s and `_frame_vulkan`'s except blocks
 * take it: the session takes no other frame until the client's next HELLO, the history goes, and
 * the client's queue is let go, a D3D12 client's fence on to V + 1 whatever happened. */
static void gpu_frame_failed(struct daemon_state *ds, struct nr_gpu_ctx *ctx, uint64_t v,
			     int reached, struct nr_gpu_ownership *own)
{
	ctx->usable = 0;
	ctx->answered = 0ULL;
	drop_history(ds);
	if (ctx->version != NR_GPU_D3D12_VERSION) {
		(void)release_failed_ownership(own);
		return;
	}
	if (own && own->released && ctx->value < v + 1ULL)
		ctx->value = v + 1ULL;   /* the frame's last submission signalled it */
	if (!reached || xmx_device_lost() || ctx->value > v)
		return;
	int rc = (own && own->acquired && !own->released)
		? release_failed_ownership(own)
		: (xmx_sem_pass(ctx->ready_sem, v, v + 1ULL) ? -1 : 0);
	if (rc == 0) ctx->value = v + 1ULL;
}

/* After a frame the pipeline answered: the buffers back to the client where the frame's last
 * submission did not take them ("if own is None or not own.released" in the transport), with the
 * stamp that tells a D3D12 proxy its output is NR's answer. */
static int gpu_frame_release(struct nr_gpu_ctx *ctx, struct nr_gpu_ownership *own, uint64_t v,
			     char *err, size_t err_cap)
{
	if (own->released) return 0;
	int rc = 0;
	if (ctx->version == NR_GPU_D3D12_VERSION) {
		if (own->acquired)
			rc = xmx_external_release_at(ctx->input_buf, ctx->output_buf, ctx->ready_sem, v + 1ULL,
						     own->stamp_offset, (const char *)own->stamp,
						     own->stamp_bytes);
		else
			rc = xmx_sem_pass(ctx->ready_sem, v, v + 1ULL);   /* nothing held: no stamp */
	} else {
		if (!own->acquired)
			rc = xmx_external_acquire(ctx->input_buf, ctx->output_buf, own->wait_sem);
		if (!rc)
			rc = xmx_external_release(ctx->input_buf, ctx->output_buf, own->signal_sem);
	}
	if (rc) {
		snprintf(err, err_cap, "GPU output ownership release: %s", xmx_error());
		return -1;
	}
	own->acquired = 1;
	own->released = 1;
	return 0;
}

/* The steady frames' and a frame's game-side word on resets, for the pipeline: -1 where the game
 * says nothing or NR_DX12_CUT_TEST=1 leaves the cut test alone to decide. */
static int game_reset_word(const struct daemon_state *ds, struct nr_gpu_ctx *ctx,
			   const struct nr_gpu_packet *pkt)
{
	if (!ds->game_resets || !nr_gpu_tells_resets(pkt)) return -1;
	ctx->resets = 1;
	return nr_gpu_reset_at(pkt) ? 1 : 0;
}

static int handle_gpu_frame(struct daemon_state *ds, struct nr_ipc_conn *conn,
			    const struct nr_gpu_header *hdr, const struct nr_gpu_packet *pkt,
			    const uint8_t raw144[144], struct nr_ipc_server *srv,
			    struct nr_ipc_conn *out_handed, char *err, size_t err_cap)
{
	int d3d12 = pkt->version == NR_GPU_D3D12_VERSION;
	uint64_t v = d3d12 ? pkt->done_sem : 0ULL;   /* protocol 3: a FRAME's fence value V */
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
	    (!d3d12 && ctx->done_handle != pkt->done_sem)) {
		snprintf(err, err_cap, "GPU request metadata does not match imported session");
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return 1;
	}

	/* A frame the proxy made smaller itself (`shrink`, SHRUNK) runs at render scale 1, every
	 * other knob as the settings have it, the minimum extent too (`_AtScaleOne`). */
	struct nr_live_settings frame_live = ds->watcher.live;
	int shrunk = d3d12 && nr_gpu_shrunk(pkt);
	if (shrunk) frame_live.render_scale = 1.0f;
	if (!nr_img_pipe_supported(&ds->img_pipe, (int)pkt->width, (int)pkt->height,
				   (int)pkt->format, &frame_live, 0, 0, err, err_cap)) {
		/* Turned down, and a D3D12 client's fence still goes on to V + 1 (`_pass_or_fail`),
		 * or its queue would wait for this frame's answer for good. */
		char reason[512];
		snprintf(reason, sizeof reason, "%s", err);
		if (d3d12 && d3d12_pass(ctx, v, err, err_cap) != 0) {
			(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
			return xmx_device_lost() ? -1 : 1;
		}
		gpu_decline_said(ds, reason);
		(void)reply_packet(conn, pkt->session, NR_GPU_UNSUPPORTED, 0u);
		return 0;
	}
	ds->fallback[0] = '\0';
	if (!ctx->usable) {
		if (d3d12) (void)d3d12_pass(ctx, v, err, err_cap);
		snprintf(err, err_cap, "GPU frame has no matching imported session");
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return xmx_device_lost() ? -1 : 1;
	}
	if (ds->active != ctx) {
		nr_img_pipe_reset_history(&ds->img_pipe);
		ds->active = ctx;
	}
	double started = now_seconds();

	struct nr_gpu_ownership own;
	memset(&own, 0, sizeof(own));
	own.enabled = 1;
	own.external_a = ctx->input_buf;
	own.external_b = ctx->output_buf;
	own.wait_sem = -1;
	own.signal_sem = -1;

	uint64_t motion_addr = 0ULL;
	int game_reset = -1, reset_here = 0;
	double ready_wait_s = -1;
	if (d3d12) {
		if (d3d12_reached(ctx, v, err, err_cap) != 0) {
			gpu_frame_failed(ds, ctx, v, 0, NULL);
			(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
			return xmx_device_lost() ? -1 : 1;
		}
		/* The RPC can arrive while the game is still drawing the input. */
		ready_wait_s = now_seconds() - started;
		if (!ctx->motion_session && nr_gpu_carries_motion(pkt) && ctx->input_addr != 0ULL)
			ctx->motion_session = 1;
		/* The offsets are followed only back to the frame the history holds. */
		uint64_t before = nr_gpu_motion_from(pkt);
		if (ctx->motion_session && before != 0ULL && before == ctx->answered &&
		    ctx->input_addr != 0ULL)
			motion_addr = ctx->input_addr + pkt->bytes;
		game_reset = game_reset_word(ds, ctx, pkt);
		reset_here = nr_gpu_reset_at(pkt) ? 1 : 0;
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
	} else if (pkt->version == NR_GPU_VERSION) {
		own.wait_sem = ctx->ready_sem;
		own.signal_sem = ctx->done_sem;
	}

	int res_buf = -1;
	int rc = nr_img_pipe_process(&ds->img_pipe, ctx->input_buf,
				     (int)hdr->width, (int)hdr->height, (int)hdr->format,
				     &frame_live, motion_addr, ctx->output_buf,
				     game_reset, ctx->motion_session, &own,
				     &res_buf, err, err_cap);
	if (rc == 0) rc = gpu_frame_release(ctx, &own, v, err, err_cap);
	if (rc != 0) {
		gpu_frame_failed(ds, ctx, v, d3d12, &own);
		(void)reply_packet(conn, pkt->session, NR_GPU_FAILURE, 0u);
		return xmx_device_lost() ? -1 : 1;
	}
	if (d3d12) {
		ctx->value = v + 1ULL;
		ctx->answered = v;
	}
	double total_s = now_seconds() - started;
	uint32_t net_us = ms_to_us_u32(ds->img_pipe.last.network_ms);
	if (reply_packet(conn, pkt->session, NR_GPU_SUCCESS, net_us) != 0) {
		ctx->usable = 0;   /* as `_lost_reply` */
		drop_history(ds);
		snprintf(err, err_cap, "failed sending FRAME reply");
		return 1;
	}
	if (!ds->cfg.quiet)
		print_gpu_frame_line(&ds->img_pipe, hdr->width, hdr->height, hdr->format,
				     ds->watcher.live.render_scale, nr_transport_name(pkt->version),
				     total_s, shrunk, reset_here, ready_wait_s);
	ipc_conn_close(conn);

#ifdef _WIN32
	/* A frame that ran in C arms the steady frames after it (`serve_c`), unless the change metric,
	 * which only the daemon reads exactly, is on (`gpu_line` gives no line then). */
	if (srv && !ds->no_serve_c && !ds->cfg.once &&
	    strncmp(ds->cfg.socket_path, "\\\\.\\pipe\\", 9) == 0 &&
	    ds->img_pipe.last.in_c && !ds->img_pipe.last.has_change &&
	    ds->img_pipe.c_last_valid && ds->img_pipe.fg_valid && !ds->img_pipe.change_metric) {
		int served = run_serve_c_loop(ds, ctx, raw144, &frame_live, shrunk, srv, out_handed,
					      err, err_cap);
		if (served != 0) return served;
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
#ifdef _WIN32
	if (ipc_conn_peer_pid(conn, &peer) != 0 || peer != pkt.pid) {
		snprintf(err, err_cap, "GPU control peer pid mismatch (wire=%u os=%u)", pkt.pid, peer);
		return 1;
	}
#else
	/* The client is the process the kernel names for the socket: its number here, which a client
	 * in another PID namespace would not know as its own. The session goes by that one. */
	if (ipc_conn_peer_pid(conn, &peer) != 0 || !peer) {
		snprintf(err, err_cap, "GPU control request without its client's credentials");
		return 1;
	}
	pkt.pid = peer;
	if (pkt.action != NR_GPU_HELLO && conn->nfds) {
		snprintf(err, err_cap, "only a GPU HELLO brings descriptors");
		return 1;
	}
#endif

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
/* With NR_SERVE_C_TRACE=1, why the steady frames are not answered in C, once each time it changes
 * (`_not_served`). */
static void serve_not_now(struct daemon_state *ds, const char *why)
{
	if (!ds->serve_trace || !strcmp(ds->serve_why, why)) return;
	snprintf(ds->serve_why, sizeof ds->serve_why, "%s", why);
	printf("steady frames in C: not now, %s\n", why);
	fflush(stdout);
}

/* `gpu_line`: the frame's line in two parts around its numbers, which C writes for each steady frame. */
static void serve_line_parts(const struct daemon_state *ds, const struct nr_gpu_ctx *ctx,
			     struct xmx_serve_args *s)
{
	struct nr_frame_line f;
	memset(&f, 0, sizeof f);
	f.width = ctx->width;
	f.height = ctx->height;
	f.vk_format = (int)ctx->format;
	f.network_w = ds->img_pipe.last.network_w;
	f.network_h = ds->img_pipe.last.network_h;
	f.render_scale = (double)ds->watcher.live.render_scale;
	f.transport = nr_transport_name(ctx->version);
	const struct nr_crop *crop = &ds->img_pipe.last.crop;
	f.rows_skipped = (int)ctx->height - (crop->bottom - crop->top);
	f.columns_skipped = (int)ctx->width - (crop->right - crop->left);
	(void)nr_format_line_parts(&f, s->head, sizeof s->head, s->middle, sizeof s->middle);
	snprintf(s->newline, sizeof s->newline, "\n");
}

/* After `xmx_serve` returned: the history's state back, the fence and the frame answered last back
 * for a D3D12 client, and the request it stopped at, as `serve_c` and `_resume` take them. */
static int handle_serve_c_handoff(struct daemon_state *ds, struct nr_gpu_ctx *ctx,
				  struct xmx_serve_args *s, const struct nr_live_settings *frame_live,
				  int shrunk, struct nr_ipc_conn *out_handed,
				  char *err, size_t err_cap)
{
	int d3d12 = ctx->version == NR_GPU_D3D12_VERSION;
	if (d3d12) {
		ctx->value = s->value;
		ctx->answered = s->answered;
	}
	int answered = s->served > 0 && (s->reason == 0 || s->reason == 2);
	nr_img_pipe_serve_state(&ds->img_pipe, s, answered);

	if (s->reason == 2) {
		/* A frame answered whose reply could not be written: the session ends (`_lost_reply`). */
		if (s->connection) {
			CloseHandle((HANDLE)s->connection);
			s->connection = NULL;
		}
		ctx->usable = 0;
		drop_history(ds);
		snprintf(err, err_cap, "a steady frame's reply could not be written (%u)", s->error);
		return 1;
	}

	if (s->reason == 1 || s->reason == 3) {
		/* A frame xmx_serve began and handed back (the bars moved, the head not finite, the cut's
		 * float64 sum, or its own call failed): finished here as a FRAME is, from its own packet,
		 * whose fence value C already waited for. */
		struct nr_ipc_conn hconn;
		memset(&hconn, 0, sizeof(hconn));
		if (s->connection) {
			hconn.pipe = (HANDLE)s->connection;
			hconn.valid = 1;
			s->connection = NULL;
		}
		uint64_t v = d3d12 ? s->frame.wait_value : 0ULL;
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
		memcpy(own.stamp, s->frame.stamp,
		       sizeof(own.stamp) < sizeof(s->frame.stamp) ? sizeof(own.stamp) : sizeof(s->frame.stamp));
		double started = now_seconds();
		int res_buf = -1;
		int rc = nr_img_pipe_resume(&ds->img_pipe, ctx->input_buf,
					    (int)ctx->width, (int)ctx->height, (int)ctx->format,
					    frame_live, ctx->output_buf, &own, s,
					    s->reason == 3 ? 1 : 0, &res_buf, err, err_cap);
		if (rc == 0) rc = gpu_frame_release(ctx, &own, v, err, err_cap);
		if (rc != 0) {
			gpu_frame_failed(ds, ctx, v, d3d12, &own);
			if (hconn.valid) {
				(void)reply_packet(&hconn, ctx->session, NR_GPU_FAILURE, 0u);
				ipc_conn_close(&hconn);
			}
			return xmx_device_lost() ? -1 : 1;
		}
		if (d3d12) {
			ctx->value = v + 1ULL;
			ctx->answered = v;
		}
		double total_s = now_seconds() - started;
		if (hconn.valid) {
			uint32_t net_us = ms_to_us_u32(ds->img_pipe.last.network_ms);
			int sent = reply_packet(&hconn, ctx->session, NR_GPU_SUCCESS, net_us);
			ipc_conn_close(&hconn);
			if (sent != 0) {
				ctx->usable = 0;
				drop_history(ds);
				snprintf(err, err_cap, "failed sending FRAME reply");
				return 1;
			}
		}
		if (!ds->cfg.quiet)
			print_gpu_frame_line(&ds->img_pipe, ctx->width, ctx->height, ctx->format,
					     ds->watcher.live.render_scale, nr_transport_name(ctx->version),
					     total_s, shrunk, d3d12 ? (s->bytes[136] & 1u) : 0, -1);
		return 0;
	}

	/* A request for the daemon, taken from its start with what C read of it put back in front. */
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

/* `serve_c`: the steady frames answered in C (`xmx_serve`) until a request is the daemon's. Armed by
 * the FRAME just answered in C: every request of the same 144 bytes after it asks for that frame
 * again, a D3D12 client's but for its fence value, motion and word on resets. */
static int run_serve_c_loop(struct daemon_state *ds, struct nr_gpu_ctx *ctx,
			    const uint8_t req_bytes[144], const struct nr_live_settings *frame_live,
			    int shrunk, struct nr_ipc_server *srv, struct nr_ipc_conn *out_handed,
			    char *err, size_t err_cap)
{
	if (xmx_serve_sizes() != (int)sizeof(struct xmx_serve_args)) {   /* `serve_layout_ok` */
		serve_not_now(ds, "the library's steady-frame layout is not this daemon's");
		return 0;
	}
	if (!ctx->usable || ds->active != ctx || !ctx->peer_proc) {
		serve_not_now(ds, "the session or the pipe");
		return 0;
	}
	struct xmx_serve_args s;
	memset(&s, 0, sizeof(s));
	int armed = nr_img_pipe_serve_table(&ds->img_pipe, &s, frame_live, err, err_cap);
	if (armed <= 0) {
		serve_not_now(ds, "no C frame to repeat");
		return armed < 0 && xmx_device_lost() ? -1 : 0;
	}

	const char *spaths[2] = { NULL, NULL };
	int64_t sstamps[2] = { -1, -1 };
	if (!nr_settings_watcher_settled_stamps(&ds->watcher, spaths, sstamps)) {
		serve_not_now(ds, "settings written lately");
		return 0;
	}
	HANDLE stdout_h = GetStdHandle(STD_OUTPUT_HANDLE);
	if (!ds->cfg.quiet && (stdout_h == INVALID_HANDLE_VALUE || stdout_h == NULL)) {
		serve_not_now(ds, "no standard output");
		return 0;
	}
	ds->serve_why[0] = '\0';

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
	s.log = ds->cfg.quiet ? NULL : stdout_h;
	serve_line_parts(ds, ctx, &s);
	int d3d12 = ctx->version == NR_GPU_D3D12_VERSION;
	if (d3d12) {
		/* Protocol 3: C waits for each frame's fence value and moves the fence on as a FRAME here
		 * does; the fence and the frame answered last come back after. */
		s.d3d12 = 1;
		s.motion_session = ctx->motion_session;
		s.resets = ds->game_resets;
		s.value = ctx->value;
		s.answered = ctx->answered;
	}

	unsigned served = 0;
	void *ignored[NR_MAX_GPU_CONTEXTS];
	int n_ignored = 0;
	int rc;
	for (;;) {
		/* The other sessions' processes, which C watches between frames (two at most). */
		int oi = 0;
		s.others[0] = s.others[1] = NULL;
		for (int i = 0; i < NR_MAX_GPU_CONTEXTS && oi < 2; ++i) {
			struct nr_gpu_ctx *o = &ds->contexts[i];
			if (!o->active || o == ctx || !o->peer_proc) continue;
			int skip = 0;
			for (int k = 0; k < n_ignored; ++k) if (ignored[k] == o->peer_proc) skip = 1;
			if (!skip) s.others[oi++] = o->peer_proc;
		}
		fflush(stdout);
		rc = xmx_serve(&s);
		served += s.served;
		if (rc != 0 || s.reason != 4) break;
		/* Between two frames, nothing read: another session's process ended. Its clean-up, then C
		 * again with the same state; a handle that ends nothing is not watched again. */
		int before = 0, after = 0;
		for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) before += ds->contexts[i].active;
		sessions_cleanup(ds);
		for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) after += ds->contexts[i].active;
		if (before == after)
			for (int k = 0; k < 2 && n_ignored < NR_MAX_GPU_CONTEXTS; ++k)
				if (s.others[k]) ignored[n_ignored++] = s.others[k];
		if (ds->serve_trace) {
			printf("steady frames in C: %u answered, another session cleaned up between frames\n",
			       served);
			fflush(stdout);
		}
		if (d3d12) {
			ctx->value = s.value;
			ctx->answered = s.answered;
		}
		if (!ctx->active || !ctx->usable || ds->active != ctx) {
			nr_img_pipe_serve_state(&ds->img_pipe, &s, served > 0);
			srv->listening = s.listening ? (HANDLE)s.listening : INVALID_HANDLE_VALUE;
			serve_not_now(ds, "the session ended");
			return 0;
		}
	}
	srv->listening = s.listening ? (HANDLE)s.listening : INVALID_HANDLE_VALUE;
	s.served = served;
	if (rc != 0) {
		if (s.connection) {
			CloseHandle((HANDLE)s.connection);
			s.connection = NULL;
		}
		nr_img_pipe_serve_state(&ds->img_pipe, &s, 0);
		snprintf(err, err_cap, "xmx_serve: %s", xmx_error());
		return xmx_device_lost() ? -1 : 1;
	}
	if (ds->serve_trace) {
		static const char *why[] = { "a request for the daemon", "a frame handed back",
					     "a reply lost", "a frame failed", "another session ended" };
		printf("steady frames in C: %u answered, then %s (%u bytes read)\n", s.served,
		       why[s.reason >= 0 && s.reason <= 4 ? s.reason : 0], s.got);
		fflush(stdout);
	}
	return handle_serve_c_handoff(ds, ctx, &s, frame_live, shrunk, out_handed, err, err_cap);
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
	/* A byte a pixel of interface mask after the colour, which the GPU image path holds and
	 * restores as the Python daemon's does (image_mask.glsl). */
	uint8_t *ui_mask = NULL;
	if (hdr->magic == NR_LEGACY_MAGIC_MASKED) {
		size_t pixels = (size_t)hdr->width * (size_t)hdr->height;
		ui_mask = (uint8_t *)malloc(pixels);
		if (!ui_mask || ipc_conn_recv_exact(conn, ui_mask, pixels, NULL) != 0) {
			snprintf(err, err_cap, ui_mask ? "truncated interface mask" : "out of memory (mask)");
			free(ui_mask);
			free(raw);
			return 1;
		}
	}
	if (hdr->magic == NR_LEGACY_MAGIC_MOTION) {
		/* Two floats a pixel of motion after the colour. The Python daemon's GPU image path
		 * answers a host frame from its colour alone (`process_host`), and only its CPU path
		 * reads the motion: read past it, as that path does, for the same answer. */
		uint8_t skip[65536];
		uint64_t left = (uint64_t)hdr->width * (uint64_t)hdr->height * 8ULL;
		while (left > 0) {
			size_t take = left < sizeof skip ? (size_t)left : sizeof skip;
			if (ipc_conn_recv_exact(conn, skip, take, NULL) != 0) {
				free(raw);
				free(ui_mask);
				snprintf(err, err_cap, "truncated motion payload");
				return 1;
			}
			left -= take;
		}
	}

	if (!nr_format_supported((int)hdr->format)) {
		int rc = ipc_conn_send_exact(conn, raw, (size_t)body_bytes);
		free(raw);
		free(ui_mask);
		if (rc != 0) {
			snprintf(err, err_cap, "failed sending pass-through reply");
			return 1;
		}
		return 0;
	}

	if (body_bytes > ds->legacy_cap) {
		if (ds->legacy_in_buf >= 0) xmx_buf_destroy(ds->legacy_in_buf);
		if (ds->legacy_out_buf >= 0) xmx_buf_destroy(ds->legacy_out_buf);
		ds->legacy_in_buf = xmx_buf_create_kind(body_bytes, XMX_BUF_HOST_WRITE);
		ds->legacy_out_buf = xmx_buf_create_kind(body_bytes, XMX_BUF_HOST_READ);
		if (ds->legacy_in_buf < 0 || ds->legacy_out_buf < 0) {
			snprintf(err, err_cap, "staging alloc failed: %s", xmx_error());
			free(raw);
			free(ui_mask);
			return xmx_device_lost() ? -1 : 1;
		}
		ds->legacy_cap = body_bytes;
	}
	double started = now_seconds();
	if (xmx_buf_upload(ds->legacy_in_buf, raw, 0, body_bytes) != 0) {
		snprintf(err, err_cap, "xmx_buf_upload: %s", xmx_error());
		free(raw);
		free(ui_mask);
		return xmx_device_lost() ? -1 : 1;
	}

	int res_buf = -1;
	ds->img_pipe.ui_mask = ui_mask;
	if (nr_img_pipe_process(&ds->img_pipe, ds->legacy_in_buf,
				(int)hdr->width, (int)hdr->height, (int)hdr->format,
				&ds->watcher.live, 0ULL, ds->legacy_out_buf,
				-1, 0, NULL, &res_buf, err, err_cap) != 0) {
		free(raw);
		free(ui_mask);
		return xmx_device_lost() ? -1 : 1;
	}
	/* The interface mask held and restored on the GPU, dropped there where it holds most of the
	 * frame, and said in the Python daemon's words (`process`). */
	if (ds->img_pipe.interface_area > 0 &&
	    (double)ds->img_pipe.interface_count / (double)ds->img_pipe.interface_area >
	    NR_MASK_COVERAGE_LIMIT && !ds->cfg.quiet) {
		printf("  interface mask covers %.0f%% of the frame; that is the scene holding still, "
		       "not a HUD \xe2\x80\x94 mask dropped\n",
		       100.0 * ((double)ds->img_pipe.interface_count / (double)ds->img_pipe.interface_area));
		fflush(stdout);
	}
	if (xmx_buf_download(res_buf, raw, 0, body_bytes) != 0) {
		snprintf(err, err_cap, "xmx_buf_download: %s", xmx_error());
		free(raw);
		free(ui_mask);
		return xmx_device_lost() ? -1 : 1;
	}

	uint8_t trailer[8];
	uint32_t magic = NR_TRAILER_MAGIC;
	uint32_t us = ms_to_us_u32(ds->img_pipe.last.network_ms);
	memcpy(trailer, &magic, 4);
	memcpy(trailer + 4, &us, 4);

	int send_rc = ipc_conn_send_exact(conn, raw, (size_t)body_bytes);
	free(raw);
	free(ui_mask);
	if (send_rc != 0) {
		snprintf(err, err_cap, "failed writing legacy GPU reply");
		return 1;
	}
	/* The trailer in a write of its own, as the Python daemon's `send_trailer`. A client that
	 * reads its pixels and closes - Linux's layer, with no panel to graph the network's time -
	 * declined it, and the game has its frame: not a failed one. Once in 40 frames in Dead or
	 * Alive 5 the layer had closed before this write, and the frame was reported failed. */
	if (ipc_conn_send_exact(conn, trailer, sizeof(trailer)) != 0 && !ds->trailer_refused) {
		ds->trailer_refused = 1;
		if (!ds->cfg.quiet) {
			printf("this client reads its pixels and closes: its daemon speaks a "
			       "version before the network time (the graph will show none)\n");
			fflush(stdout);
		}
	}
	if (!ds->cfg.quiet)
		print_gpu_frame_line(&ds->img_pipe, hdr->width, hdr->height, hdr->format,
				     ds->watcher.live.render_scale, "gpu-image-host",
				     now_seconds() - started, 0, 0, -1);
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
			printf("frame rejected/failed; game keeps original: truncated header (%zu bytes)\n",
			       got);
			fflush(stdout);
		}
		return 0;
	}

	char err[512] = "";
	int rc = 0;
	if (hdr.magic == NR_GPU_MAGIC) {
		uint8_t req[144];
		memcpy(req, &hdr, sizeof(hdr));
#ifdef _WIN32
		int read_failed = ipc_conn_recv_exact(conn, req + sizeof(hdr), sizeof(struct nr_gpu_packet), &got);
#else
		int read_failed = ipc_conn_recv_fds(conn, req + sizeof(hdr), sizeof(struct nr_gpu_packet), &got);
#endif
		if (read_failed != 0) {
#ifndef _WIN32
			ipc_conn_close_fds(conn);
#endif
			if (!ds->cfg.quiet) {
				printf("frame rejected/failed; game keeps original: truncated GPU control packet\n");
				fflush(stdout);
			}
			return 0;
		}
		rc = handle_gpu_packet_bytes(ds, conn, req, srv, out_handed, err, sizeof(err));
#ifndef _WIN32
		ipc_conn_close_fds(conn);
#endif
	} else {
		rc = handle_legacy_frame(ds, conn, &hdr, err, sizeof(err));
	}

	if (rc > 0 && !ds->cfg.quiet) {
		printf("frame rejected/failed; game keeps original: %s\n", err);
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
		char def_dir[sizeof cfg->socket_path - sizeof "/dlss-nr.sock" + 1];
		nr_default_dir_utf8(def_dir, sizeof(def_dir));
		snprintf(cfg->socket_path, sizeof(cfg->socket_path), "%s/dlss-nr.sock", def_dir);
#endif
	}

	const char *env_settings = getenv("NR_SETTINGS");
	if (env_settings && *env_settings) {
		snprintf(cfg->settings_path, sizeof(cfg->settings_path), "%s", env_settings);
	} else {
		char def_dir[sizeof cfg->settings_path - sizeof "/nr_settings.json" + 1];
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
	if (ds->model_loaded) {
		nr_img_pipe_free(&ds->img_pipe);
		nr_st_close(&ds->weights);
		ds->model_loaded = 0;
	}
	ds->active = NULL;
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		if (ds->contexts[i].active)
			(void)close_ctx_resources(&ds->contexts[i], NULL, 0);
	}
	if (ds->legacy_in_buf >= 0) xmx_buf_destroy(ds->legacy_in_buf);
	if (ds->legacy_out_buf >= 0) xmx_buf_destroy(ds->legacy_out_buf);
	ds->legacy_in_buf = -1;
	ds->legacy_out_buf = -1;
	nr_settings_watcher_free(&ds->watcher);
	ds->rt_loaded = 0;
}

/* Sessions whose process ended released; captured graphs and history go BEFORE the buffers. */
static void sessions_cleanup(struct daemon_state *ds)
{
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		struct nr_gpu_ctx *ctx = &ds->contexts[i];
		if (!ctx->active) continue;
		if (peer_process_alive(ctx)) continue;
		uint32_t pid = ctx->pid;
		uint64_t sess = ctx->session;
		char err[256] = "";
		(void)release_ctx_for_daemon(ds, ctx, err, sizeof(err));
		if (!ds->cfg.quiet) {
			printf("gpu: released stale session %llu for exited process %u\n",
			       (unsigned long long)sess, pid);
			fflush(stdout);
		}
	}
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
	{
		/* The steady frames through `xmx_serve` only when asked (NR_SERVE_C=1). It was made to take
		 * Python off a steady frame, and this daemon's own frame is C already: 0.02 ms of the CPU
		 * before the frame here, against Python's 0.13. In Mortal Kombat 11 (2026-12-11) this daemon
		 * ran at 57-60 frames a second without it in 4 of 5 runs, and at 51.5-55.6 with it in 8 of 8,
		 * though Python's daemon gains a little from it; why is not found. */
		const char *serve = getenv("NR_SERVE_C");
		ds->no_serve_c = env_truthy("NR_DAEMON_NO_SERVE_C") || !(serve && strcmp(serve, "1") == 0);
		const char *cut_test = getenv("NR_DX12_CUT_TEST");
		ds->game_resets = !(cut_test && strcmp(cut_test, "1") == 0);
		const char *trace = getenv("NR_SERVE_C_TRACE");
		ds->serve_trace = trace && strcmp(trace, "1") == 0;
	}
	for (int i = 0; i < NR_MAX_GPU_CONTEXTS; ++i) {
		ds->contexts[i].input_buf = -1;
		ds->contexts[i].output_buf = -1;
		ds->contexts[i].ready_sem = -1;
		ds->contexts[i].done_sem = -1;
#ifndef _WIN32
		ds->contexts[i].peer_pidfd = -1;
#endif
	}

	double load_started = now_seconds();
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
		/* Setup tracks sessions from "model ready". The pipe benchmark also reads the
		 * device and network here, before the first frame allocates the resident graph. */
		struct nr_topology topo;
		printf("model ready in %.1fs on %s\n", now_seconds() - load_started, xmx_device());
		if (nr_topology_from_safetensors(&ds->weights, &topo, err, sizeof(err)) == 0)
			printf("network preset %c, %d blocks\n", ds->loaded_preset, topo.block_count);
		printf("daemon: preset %c (%s) listening on %s\n",
		       ds->loaded_preset, ds->watcher.live.profile, cfg.socket_path);
		fflush(stdout);
	}

	int exit_code = 0;
	struct nr_ipc_conn pending_conn;
	memset(&pending_conn, 0, sizeof(pending_conn));
	while (!g_stop_requested) {
		sessions_cleanup(ds);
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
		sessions_cleanup(ds);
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
