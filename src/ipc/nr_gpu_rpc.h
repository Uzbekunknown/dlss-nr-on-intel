#ifndef NR_GPU_RPC_H
#define NR_GPU_RPC_H
/* Small control exchanges for the GPU transport, for a Vulkan client (the bridge) or a D3D12
 * one. This never sends pixels and never uses the CPU frame transport's connection state. Every
 * exchange has one deadline, including the connection. On Windows a named pipe, whose cancelled
 * OVERLAPPED storage remains alive until Windows confirms completion; on Linux the daemon's
 * socket, with HELLO's descriptors beside its packet (SCM_RIGHTS), below. */
#ifdef _WIN32
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "nr_gpu_wire.h"

#define NR_GPU_RPC_TIMEOUT_MS 10000u
#define NR_GPU_RPC_CANCEL_GRACE_MS 100u
#define NR_GPU_RPC_REQUEST_BYTES (sizeof(struct nr_gpu_header) + sizeof(struct nr_gpu_packet))

struct nr_gpu_rpc_io {
    OVERLAPPED overlapped;
    HANDLE pipe;
    unsigned char bytes[NR_GPU_RPC_REQUEST_BYTES];
    struct nr_gpu_rpc_io *next;
    int pending;
};

/* Normally empty: named-pipe cancellation completes immediately. A broken or
 * unusually slow driver must not make the game's present wait forever, nor
 * receive pointers to a returned stack frame. The next exchange or an explicit
 * reap releases these small records only after completion. */
static struct nr_gpu_rpc_io *nr_gpu_rpc_retired;
static SRWLOCK nr_gpu_rpc_retired_lock = SRWLOCK_INIT;

static inline void nr_gpu_rpc_dispose(struct nr_gpu_rpc_io *io)
{
    if (io->overlapped.hEvent) CloseHandle(io->overlapped.hEvent);
    if (io->pipe != INVALID_HANDLE_VALUE) CloseHandle(io->pipe);
    free(io);
}

static inline int nr_gpu_rpc_completed(struct nr_gpu_rpc_io *io, DWORD *transferred)
{
    if (GetOverlappedResult(io->pipe, &io->overlapped, transferred, FALSE)) return 1;
    DWORD error = GetLastError();
    return error != ERROR_IO_INCOMPLETE && error != ERROR_IO_PENDING;
}

static inline void nr_gpu_rpc_reap(void)
{
    DWORD saved = GetLastError();
    AcquireSRWLockExclusive(&nr_gpu_rpc_retired_lock);
    struct nr_gpu_rpc_io **link = &nr_gpu_rpc_retired;
    while (*link) {
        struct nr_gpu_rpc_io *io = *link;
        DWORD transferred = 0;
        if (nr_gpu_rpc_completed(io, &transferred)) {
            *link = io->next;
            nr_gpu_rpc_dispose(io);
        } else link = &io->next;
    }
    ReleaseSRWLockExclusive(&nr_gpu_rpc_retired_lock);
    SetLastError(saved);
}

static inline void nr_gpu_rpc_close(struct nr_gpu_rpc_io *io)
{
    DWORD saved = GetLastError();
    if (io->pending) {
        CancelIoEx(io->pipe, &io->overlapped);
        WaitForSingleObject(io->overlapped.hEvent, NR_GPU_RPC_CANCEL_GRACE_MS);
        DWORD transferred = 0;
        if (!nr_gpu_rpc_completed(io, &transferred)) {
            AcquireSRWLockExclusive(&nr_gpu_rpc_retired_lock);
            io->next = nr_gpu_rpc_retired;
            nr_gpu_rpc_retired = io;
            ReleaseSRWLockExclusive(&nr_gpu_rpc_retired_lock);
            SetLastError(saved);
            return;
        }
    }
    nr_gpu_rpc_dispose(io);
    SetLastError(saved);
}

static inline DWORD nr_gpu_rpc_remaining(ULONGLONG deadline)
{
    ULONGLONG now = GetTickCount64();
    return now >= deadline ? 0 : (DWORD)(deadline - now);
}

static inline int nr_gpu_rpc_transfer(struct nr_gpu_rpc_io *io, int writing,
                               size_t offset, DWORD length, ULONGLONG deadline)
{
    while (length) {
        DWORD remaining = nr_gpu_rpc_remaining(deadline);
        if (!remaining) { SetLastError(ERROR_TIMEOUT); return 0; }
        HANDLE event = io->overlapped.hEvent;
        memset(&io->overlapped, 0, sizeof io->overlapped);
        io->overlapped.hEvent = event;
        if (!ResetEvent(event)) return 0;
        DWORD transferred = 0;
        BOOL result = writing
            ? WriteFile(io->pipe, io->bytes + offset, length, &transferred, &io->overlapped)
            : ReadFile(io->pipe, io->bytes + offset, length, &transferred, &io->overlapped);
        if (!result) {
            if (GetLastError() != ERROR_IO_PENDING) return 0;
            io->pending = 1;
            remaining = nr_gpu_rpc_remaining(deadline);
            DWORD wait = remaining ? WaitForSingleObject(event, remaining) : WAIT_TIMEOUT;
            if (wait != WAIT_OBJECT_0) {
                DWORD error = wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
                SetLastError(error); return 0;
            }
            if (!GetOverlappedResult(io->pipe, &io->overlapped, &transferred, FALSE)) {
                DWORD error = GetLastError();
                if (error != ERROR_IO_INCOMPLETE && error != ERROR_IO_PENDING) io->pending = 0;
                SetLastError(error); return 0;
            }
            io->pending = 0;
        }
        if (!transferred || transferred > length) { SetLastError(ERROR_BAD_LENGTH); return 0; }
        offset += transferred;
        length -= transferred;
    }
    return 1;
}

/* Returns 1 for a complete, session-matching reply, including UNSUPPORTED or
 * FAILURE status. The caller checks reply.status. HELLO success's detail is the
 * peer PID. A transport failure returns 0, clears reply and preserves the Win32
 * error. Losing a reply does not prove the peer stopped using exported buffers;
 * the caller owns RELEASE acknowledgement / peer-exit policy. */
static inline int nr_gpu_rpc_peer(const char *socket_path, const struct nr_gpu_packet *packet,
                           struct nr_gpu_reply *reply, DWORD *peer_pid)
{
    nr_gpu_rpc_reap();
    if (reply) memset(reply, 0, sizeof *reply);
    if (peer_pid) *peer_pid = 0;
    if (!socket_path || strncmp(socket_path, "\\\\.\\pipe\\", 9)
        || !packet || !reply || !packet->session
        || (packet->version != NR_GPU_VERSION && packet->version != NR_GPU_FENCED_VERSION
            && packet->version != NR_GPU_D3D12_VERSION)
        || packet->action > NR_GPU_RELEASE) {
        SetLastError(ERROR_INVALID_PARAMETER); return 0;
    }
    struct nr_gpu_rpc_io *io = (struct nr_gpu_rpc_io *)calloc(1, sizeof *io);
    if (!io) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    io->pipe = INVALID_HANDLE_VALUE;
    ULONGLONG deadline = GetTickCount64() + NR_GPU_RPC_TIMEOUT_MS;
    while (nr_gpu_rpc_remaining(deadline)) {
        io->pipe = CreateFileA(socket_path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                              OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (io->pipe != INVALID_HANDLE_VALUE) break;
        DWORD error = GetLastError();
        if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND) {
            nr_gpu_rpc_close(io); return 0;
        }
        DWORD remaining = nr_gpu_rpc_remaining(deadline);
        if (remaining) Sleep(remaining < 10u ? remaining : 10u);
    }
    if (io->pipe == INVALID_HANDLE_VALUE) {
        SetLastError(ERROR_TIMEOUT); nr_gpu_rpc_close(io); return 0;
    }
    DWORD mode = PIPE_READMODE_BYTE;
    if (!SetNamedPipeHandleState(io->pipe, &mode, NULL, NULL)) {
        nr_gpu_rpc_close(io); return 0;
    }
    ULONG server_pid = 0;
    if ((packet->action == NR_GPU_HELLO || peer_pid)
        && !GetNamedPipeServerProcessId(io->pipe, &server_pid)) {
        nr_gpu_rpc_close(io); return 0;
    }
    /* Preserve the OS-authenticated peer even when a HELLO response is lost;
     * imports may already exist and the caller must retain them until RELEASE
     * acknowledgement or confirmed peer exit. This is never a wire-provided PID. */
    if (peer_pid) *peer_pid = server_pid;
    io->overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!io->overlapped.hEvent) { nr_gpu_rpc_close(io); return 0; }
    struct nr_gpu_header header = {NR_GPU_MAGIC, packet->width, packet->height, packet->format};
    memcpy(io->bytes, &header, sizeof header);
    memcpy(io->bytes + sizeof header, packet, sizeof *packet);
    if (!nr_gpu_rpc_transfer(io, 1, 0, (DWORD)NR_GPU_RPC_REQUEST_BYTES, deadline)
        || !nr_gpu_rpc_transfer(io, 0, 0, sizeof *reply, deadline)) {
        nr_gpu_rpc_close(io); return 0;
    }
    struct nr_gpu_reply received;
    memcpy(&received, io->bytes, sizeof received);
    uint64_t echoed = ((uint64_t)received.session_high << 32) | received.session_low;
    if (echoed != packet->session || received.status > NR_GPU_FAILURE
        || (packet->action == NR_GPU_HELLO && received.status == NR_GPU_SUCCESS
            && (!server_pid || received.detail != server_pid))) {
        SetLastError(ERROR_INVALID_DATA); nr_gpu_rpc_close(io); return 0;
    }
    *reply = received;
    SetLastError(ERROR_SUCCESS);
    nr_gpu_rpc_close(io);
    return 1;
}

static inline int nr_gpu_rpc(const char *socket_path, const struct nr_gpu_packet *packet,
                      struct nr_gpu_reply *reply)
{
    return nr_gpu_rpc_peer(socket_path, packet, reply, NULL);
}
#elif defined(__linux__)
/* poll, clock_gettime, SO_PEERCRED: the includer asks for them before its first system header. */
#if !defined(_GNU_SOURCE) && !defined(_DEFAULT_SOURCE)
#error "nr_gpu_rpc.h on Linux needs _GNU_SOURCE or _DEFAULT_SOURCE defined before any system header"
#endif
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "nr_gpu_wire.h"

#ifndef NR_GPU_RPC_TIMEOUT_MS
#define NR_GPU_RPC_TIMEOUT_MS 10000u
#endif
#define NR_GPU_RPC_MAX_FDS 4u

static inline uint64_t nr_gpu_rpc_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* Until `fd` is ready for `events` or the deadline passes (errno ETIMEDOUT). */
static inline int nr_gpu_rpc_ready(int fd, short events, uint64_t deadline)
{
    for (;;) {
        uint64_t now = nr_gpu_rpc_now_ms();
        if (now >= deadline) { errno = ETIMEDOUT; return 0; }
        struct pollfd p = {fd, events, 0};
        int r = poll(&p, 1, (int)(deadline - now));
        if (r > 0) {
            if (p.revents & (POLLERR | POLLNVAL)) { errno = EPIPE; return 0; }
            return 1;
        }
        if (r == 0) { errno = ETIMEDOUT; return 0; }
        if (errno != EINTR) return 0;
    }
}

/* All of `bytes`, the first piece carrying `fds` (count of them) where there are any. MSG_NOSIGNAL:
 * a daemon gone mid-exchange must not take the game with SIGPIPE. */
static inline int nr_gpu_rpc_send(int s, const unsigned char *bytes, size_t length, const int *fds,
                           unsigned count, uint64_t deadline)
{
    size_t sent = 0;
    while (sent < length) {
        if (!nr_gpu_rpc_ready(s, POLLOUT, deadline)) return 0;
        ssize_t n;
        if (count && !sent) {
            union { struct cmsghdr header; char space[CMSG_SPACE(sizeof(int) * NR_GPU_RPC_MAX_FDS)]; } control;
            memset(&control, 0, sizeof control);
            struct iovec piece = {(void *)bytes, length};
            struct msghdr message = {0};
            message.msg_iov = &piece;
            message.msg_iovlen = 1;
            message.msg_control = control.space;
            message.msg_controllen = CMSG_SPACE(sizeof(int) * count);
            struct cmsghdr *rights = CMSG_FIRSTHDR(&message);
            rights->cmsg_level = SOL_SOCKET;
            rights->cmsg_type = SCM_RIGHTS;
            rights->cmsg_len = CMSG_LEN(sizeof(int) * count);
            memcpy(CMSG_DATA(rights), fds, sizeof(int) * count);
            n = sendmsg(s, &message, MSG_NOSIGNAL);
        } else {
            n = send(s, bytes + sent, length - sent, MSG_NOSIGNAL);
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return 0;
        }
        if (n == 0) { errno = EPIPE; return 0; }
        sent += (size_t)n;
    }
    return 1;
}

static inline int nr_gpu_rpc_receive(int s, unsigned char *bytes, size_t length, uint64_t deadline)
{
    size_t got = 0;
    while (got < length) {
        if (!nr_gpu_rpc_ready(s, POLLIN, deadline)) return 0;
        ssize_t n = recv(s, bytes + got, length - got, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return 0;
        }
        if (n == 0) { errno = EPIPE; return 0; }
        got += (size_t)n;
    }
    return 1;
}

/* As Windows' exchange: 1 for a complete, session-matching reply (UNSUPPORTED and FAILURE too; the
 * caller checks reply.status), 0 for a transport failure, with errno. `fds` (count of them) go with
 * the packet: HELLO's exports (nr_gpu_bridge_fds), which the daemon receives as its own copies; the
 * client keeps its. The header goes first on its own, so that the daemon reads it before it knows
 * a packet with descriptors follows. `peer_pid` is the daemon's process as the kernel names it here
 * (SO_PEERCRED), 0 where its PID namespace hides it: a HELLO's SUCCESS must then name that process,
 * as on Windows, unless it is hidden, when the socket's owner is all there is to go on. */
static inline int nr_gpu_rpc_peer_fds(const char *socket_path, const struct nr_gpu_packet *packet,
                               const int *fds, unsigned count, struct nr_gpu_reply *reply,
                               uint32_t *peer_pid)
{
    if (reply) memset(reply, 0, sizeof *reply);
    if (peer_pid) *peer_pid = 0;
    struct sockaddr_un address;
    memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    if (!socket_path || socket_path[0] != '/' || strlen(socket_path) >= sizeof address.sun_path
        || !packet || !reply || !packet->session || count > NR_GPU_RPC_MAX_FDS || (count && !fds)
        || (packet->version != NR_GPU_VERSION && packet->version != NR_GPU_FENCED_VERSION)
        || packet->action > NR_GPU_RELEASE) {
        errno = EINVAL; return 0;
    }
    memcpy(address.sun_path, socket_path, strlen(socket_path) + 1);
    uint64_t deadline = nr_gpu_rpc_now_ms() + NR_GPU_RPC_TIMEOUT_MS;
    int s = -1;
    for (;;) {
        s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (s < 0) return 0;
        if (connect(s, (const struct sockaddr *)&address, sizeof address) == 0) break;
        int error = errno;
        if (error == EINPROGRESS) {
            /* Wait for an asynchronous connect to finish, then read its result. */
            int pending = 0;
            socklen_t size = sizeof pending;
            if (nr_gpu_rpc_ready(s, POLLOUT, deadline)) {
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, &pending, &size) != 0) error = errno;
                else if (pending == 0) break;
                else error = pending;
            } else if (errno == EPIPE
                       && getsockopt(s, SOL_SOCKET, SO_ERROR, &pending, &size) == 0 && pending != 0) {
                error = pending;
            } else {
                error = errno;
            }
        }
        close(s);
        s = -1;
        /* On Linux AF_UNIX SOCK_NONBLOCK, a full listen backlog returns EAGAIN immediately
         * without starting an async connect: close, pause, and retry until the deadline. */
        if (error != ENOENT && error != ECONNREFUSED && error != EAGAIN && error != EINPROGRESS
            && error != EINTR) {
            errno = error; return 0;
        }
        uint64_t now = nr_gpu_rpc_now_ms();
        if (now >= deadline) { errno = ETIMEDOUT; return 0; }
        uint64_t wait_ms = deadline - now;
        if (wait_ms > 10u) wait_ms = 10u;
        struct timespec pause = {0, (long)(wait_ms * 1000000u)};
        nanosleep(&pause, NULL);
    }
    /* struct ucred's layout, which glibc declares only under _GNU_SOURCE. */
    struct { pid_t pid; uid_t uid; gid_t gid; } credentials;
    socklen_t size = sizeof credentials;
    if (getsockopt(s, SOL_SOCKET, SO_PEERCRED, &credentials, &size) != 0) {
        int error = errno ? errno : EACCES;
        close(s);
        errno = error;
        return 0;
    }
    if (size != sizeof credentials || credentials.uid != getuid()) {
        close(s);
        errno = EACCES;
        return 0;
    }
    uint32_t server_pid = credentials.pid > 0 ? (uint32_t)credentials.pid : 0u;
    if (peer_pid) *peer_pid = server_pid;
    struct nr_gpu_header header = {NR_GPU_MAGIC, packet->width, packet->height, packet->format};
    struct nr_gpu_reply received;
    if (!nr_gpu_rpc_send(s, (const unsigned char *)&header, sizeof header, NULL, 0, deadline)
        || !nr_gpu_rpc_send(s, (const unsigned char *)packet, sizeof *packet, fds, count, deadline)
        || !nr_gpu_rpc_receive(s, (unsigned char *)&received, sizeof received, deadline)) {
        int error = errno;
        close(s);
        errno = error;
        return 0;
    }
    close(s);
    uint64_t echoed = ((uint64_t)received.session_high << 32) | received.session_low;
    if (echoed != packet->session || received.status > NR_GPU_FAILURE
        || (packet->action == NR_GPU_HELLO && received.status == NR_GPU_SUCCESS
            && server_pid && received.detail != server_pid)) {
        errno = EPROTO; return 0;
    }
    *reply = received;
    return 1;
}

static inline int nr_gpu_rpc_peer(const char *socket_path, const struct nr_gpu_packet *packet,
                           struct nr_gpu_reply *reply, uint32_t *peer_pid)
{
    return nr_gpu_rpc_peer_fds(socket_path, packet, NULL, 0, reply, peer_pid);
}

static inline int nr_gpu_rpc(const char *socket_path, const struct nr_gpu_packet *packet,
                      struct nr_gpu_reply *reply)
{
    return nr_gpu_rpc_peer_fds(socket_path, packet, NULL, 0, reply, NULL);
}

/* Windows' retired pipe records; a socket leaves nothing behind. */
static inline void nr_gpu_rpc_reap(void) {}
#endif /* _WIN32 / __linux__ */
#endif /* NR_GPU_RPC_H */
