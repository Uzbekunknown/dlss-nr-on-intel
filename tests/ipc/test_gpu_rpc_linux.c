/* Linux AF_UNIX control transport contract: real full-backlog EAGAIN retry, timeout, SCM_RIGHTS,
 * and SO_PEERCRED fail-closed / UID / PID-namespace handling. No Vulkan loader, GPU, or daemon. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL line %d: %s (errno=%d: %s)\n", __LINE__, #x, errno, strerror(errno)); \
    exit(1); \
} } while (0)

enum peercred_mode {
    PEERCRED_REAL = 0,
    PEERCRED_FAIL_ENOPROTOOPT,
    PEERCRED_SHORT_SIZE,
    PEERCRED_WRONG_UID,
    PEERCRED_HIDDEN_PID,
};

static enum peercred_mode mock_peercred_mode = PEERCRED_REAL;

static int mock_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen)
{
    if (level == SOL_SOCKET && optname == SO_PEERCRED && mock_peercred_mode != PEERCRED_REAL) {
        if (mock_peercred_mode == PEERCRED_FAIL_ENOPROTOOPT) {
            errno = ENOPROTOOPT;
            return -1;
        }
        if (mock_peercred_mode == PEERCRED_SHORT_SIZE) {
            /* Leave a stale errno behind to verify size mismatch reports EACCES, not stale errno. */
            errno = EAGAIN;
            *optlen = (socklen_t)sizeof(pid_t);
            return 0;
        }
        int r = getsockopt(fd, level, optname, optval, optlen);
        if (r != 0) return r;
        struct ucred *cred = (struct ucred *)optval;
        if (mock_peercred_mode == PEERCRED_WRONG_UID) cred->uid = getuid() + 1u;
        else if (mock_peercred_mode == PEERCRED_HIDDEN_PID) cred->pid = 0;
        return 0;
    }
    return getsockopt(fd, level, optname, optval, optlen);
}

#define NR_GPU_RPC_TIMEOUT_MS 200u
#define getsockopt mock_getsockopt
#include "nr_gpu_rpc.h"
#undef getsockopt

struct server_job {
    int listener;
    unsigned drain_count;
    unsigned delay_ms;
    int expect_abort;
    int expect_fd;
    uint32_t reply_detail;
    struct nr_gpu_packet expected;
    int ok;
    char received_tag;
};

static int recv_exact(int fd, void *buf, size_t len, int *got_fd)
{
    unsigned char *dst = (unsigned char *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n;
        if (got_fd && *got_fd < 0 && got == 0) {
            union {
                struct cmsghdr header;
                char space[CMSG_SPACE(sizeof(int) * NR_GPU_RPC_MAX_FDS)];
            } control;
            memset(&control, 0, sizeof control);
            struct iovec piece = {dst, len};
            struct msghdr message = {0};
            message.msg_iov = &piece;
            message.msg_iovlen = 1;
            message.msg_control = control.space;
            message.msg_controllen = sizeof control.space;
            n = recvmsg(fd, &message, 0);
            if (n > 0) {
                for (struct cmsghdr *c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
                    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS
                        && c->cmsg_len >= CMSG_LEN(sizeof(int))) {
                        memcpy(got_fd, CMSG_DATA(c), sizeof(int));
                    }
                }
            }
        } else {
            n = recv(fd, dst + got, len - got, 0);
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return got == 0 ? 0 : -1;
        got += (size_t)n;
    }
    return 1;
}

static void *serve_once(void *arg)
{
    struct server_job *job = (struct server_job *)arg;
    if (job->delay_ms) {
        struct timespec ts = {0, (long)job->delay_ms * 1000000L};
        nanosleep(&ts, NULL);
    }
    for (unsigned i = 0; i < job->drain_count; ++i) {
        int filler = accept(job->listener, NULL, NULL);
        if (filler < 0) return NULL;
        close(filler);
    }
    int client = accept(job->listener, NULL, NULL);
    if (client < 0) return NULL;
    struct timeval tv = {2, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    if (job->expect_abort) {
        unsigned char byte = 0;
        ssize_t n = recv(client, &byte, 1, 0);
        close(client);
        job->ok = (n == 0);
        return NULL;
    }

    struct nr_gpu_header header;
    struct nr_gpu_packet packet;
    int got_fd = -1;
    if (recv_exact(client, &header, sizeof header, NULL) != 1) { close(client); return NULL; }
    if (recv_exact(client, &packet, sizeof packet, job->expect_fd ? &got_fd : NULL) != 1) {
        if (got_fd >= 0) close(got_fd);
        close(client);
        return NULL;
    }
    if (header.magic != NR_GPU_MAGIC || header.width != packet.width
        || header.height != packet.height || header.format != packet.format
        || memcmp(&packet, &job->expected, sizeof packet) != 0) {
        if (got_fd >= 0) close(got_fd);
        close(client);
        return NULL;
    }
    if (job->expect_fd) {
        if (got_fd < 0) { close(client); return NULL; }
        char tag = 0;
        ssize_t n = read(got_fd, &tag, 1);
        close(got_fd);
        if (n != 1) { close(client); return NULL; }
        job->received_tag = tag;
    }

    struct nr_gpu_reply reply = {
        NR_GPU_SUCCESS,
        job->reply_detail,
        (uint32_t)packet.session,
        (uint32_t)(packet.session >> 32),
    };
    ssize_t sent = send(client, &reply, sizeof reply, MSG_NOSIGNAL);
    close(client);
    job->ok = (sent == (ssize_t)sizeof reply);
    return NULL;
}

static unsigned saturate_backlog(const struct sockaddr_un *addr, int *fillers, unsigned max_fillers)
{
    unsigned count = 0;
    int saw_eagain = 0;
    for (unsigned i = 0; i < max_fillers; ++i) {
        int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        CHECK(c >= 0);
        if (connect(c, (const struct sockaddr *)addr, sizeof *addr) == 0) {
            fillers[count++] = c;
            continue;
        }
        int err = errno;
        close(c);
        if (err == EAGAIN) {
            saw_eagain = 1;
            break;
        }
        CHECK(0 && "unexpected connect error while saturating backlog");
    }
    CHECK(saw_eagain && count > 0);
    return count;
}

static struct nr_gpu_packet make_packet(uint64_t session, uint32_t action)
{
    struct nr_gpu_packet p;
    memset(&p, 0, sizeof p);
    p.version = NR_GPU_VERSION;
    p.action = action;
    p.pid = (uint32_t)getpid();
    p.width = 1280;
    p.height = 720;
    p.format = 44; /* VK_FORMAT_B8G8R8A8_UNORM */
    p.session = session;
    return p;
}

int main(void)
{
    char dir_tmpl[] = "/tmp/nr-gpu-rpc-linux-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    CHECK(dir != NULL);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    int written = snprintf(addr.sun_path, sizeof addr.sun_path, "%s/sock", dir);
    CHECK(written > 0 && (size_t)written < sizeof addr.sun_path);

    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(srv >= 0);
    CHECK(bind(srv, (const struct sockaddr *)&addr, sizeof addr) == 0);
    CHECK(listen(srv, 1) == 0);

    /* 1. Full AF_UNIX listen backlog (EAGAIN): retry until the server drains and accepts,
     *    including SCM_RIGHTS fd passing on the retried connection. */
    {
        int fillers[64];
        unsigned filled = saturate_backlog(&addr, fillers, 64);

        int pipefds[2];
        CHECK(pipe(pipefds) == 0);
        CHECK(write(pipefds[1], "K", 1) == 1);

        struct server_job job;
        memset(&job, 0, sizeof job);
        job.listener = srv;
        job.drain_count = filled;
        job.delay_ms = 45;
        job.expect_fd = 1;
        job.reply_detail = (uint32_t)getpid();
        job.expected = make_packet(UINT64_C(0x1122334455667788), NR_GPU_HELLO);

        pthread_t th;
        CHECK(pthread_create(&th, NULL, serve_once, &job) == 0);

        struct nr_gpu_reply reply;
        uint32_t peer = 0;
        CHECK(nr_gpu_rpc_peer_fds(addr.sun_path, &job.expected, &pipefds[0], 1, &reply, &peer) == 1);
        CHECK(peer == (uint32_t)getpid());
        CHECK(reply.status == NR_GPU_SUCCESS && reply.detail == (uint32_t)getpid());

        CHECK(pthread_join(th, NULL) == 0);
        CHECK(job.ok && job.received_tag == 'K');
        close(pipefds[0]);
        close(pipefds[1]);
        for (unsigned i = 0; i < filled; ++i) close(fillers[i]);
    }

    /* 2. Permanently saturated backlog times out cleanly with ETIMEDOUT (not ENOTCONN/EPIPE). */
    {
        int fillers[64];
        unsigned filled = saturate_backlog(&addr, fillers, 64);
        struct nr_gpu_packet pkt = make_packet(UINT64_C(0x2233445566778899), NR_GPU_FRAME);
        struct nr_gpu_reply reply;
        errno = 0;
        CHECK(nr_gpu_rpc(addr.sun_path, &pkt, &reply) == 0);
        CHECK(errno == ETIMEDOUT);

        for (unsigned i = 0; i < filled; ++i) {
            int accepted = accept(srv, NULL, NULL);
            CHECK(accepted >= 0);
            close(accepted);
            close(fillers[i]);
        }
    }

    /* 3. SO_PEERCRED failure fails closed and sends no bytes to the peer. */
    {
        mock_peercred_mode = PEERCRED_FAIL_ENOPROTOOPT;
        struct server_job job;
        memset(&job, 0, sizeof job);
        job.listener = srv;
        job.expect_abort = 1;

        pthread_t th;
        CHECK(pthread_create(&th, NULL, serve_once, &job) == 0);

        struct nr_gpu_packet pkt = make_packet(UINT64_C(0x33445566778899aa), NR_GPU_HELLO);
        struct nr_gpu_reply reply;
        uint32_t peer = 12345;
        errno = 0;
        CHECK(nr_gpu_rpc_peer(addr.sun_path, &pkt, &reply, &peer) == 0);
        CHECK(errno == ENOPROTOOPT && peer == 0);

        CHECK(pthread_join(th, NULL) == 0);
        CHECK(job.ok);
        mock_peercred_mode = PEERCRED_REAL;
    }

    /* 4. SO_PEERCRED truncated size fails closed with EACCES (never leaking stale errno). */
    {
        mock_peercred_mode = PEERCRED_SHORT_SIZE;
        struct server_job job;
        memset(&job, 0, sizeof job);
        job.listener = srv;
        job.expect_abort = 1;

        pthread_t th;
        CHECK(pthread_create(&th, NULL, serve_once, &job) == 0);

        struct nr_gpu_packet pkt = make_packet(UINT64_C(0x445566778899aabb), NR_GPU_HELLO);
        struct nr_gpu_reply reply;
        uint32_t peer = 12345;
        errno = 0;
        CHECK(nr_gpu_rpc_peer(addr.sun_path, &pkt, &reply, &peer) == 0);
        CHECK(errno == EACCES && peer == 0);

        CHECK(pthread_join(th, NULL) == 0);
        CHECK(job.ok);
        mock_peercred_mode = PEERCRED_REAL;
    }

    /* 5. SO_PEERCRED mismatched UID fails closed with EACCES and sends no bytes. */
    {
        mock_peercred_mode = PEERCRED_WRONG_UID;
        struct server_job job;
        memset(&job, 0, sizeof job);
        job.listener = srv;
        job.expect_abort = 1;

        pthread_t th;
        CHECK(pthread_create(&th, NULL, serve_once, &job) == 0);

        struct nr_gpu_packet pkt = make_packet(UINT64_C(0x5566778899aabbcc), NR_GPU_HELLO);
        struct nr_gpu_reply reply;
        uint32_t peer = 12345;
        errno = 0;
        CHECK(nr_gpu_rpc_peer(addr.sun_path, &pkt, &reply, &peer) == 0);
        CHECK(errno == EACCES && peer == 0);

        CHECK(pthread_join(th, NULL) == 0);
        CHECK(job.ok);
        mock_peercred_mode = PEERCRED_REAL;
    }

    /* 6. PID-namespace peer (pid == 0, matching UID): allowed, peer_pid stays 0. */
    {
        mock_peercred_mode = PEERCRED_HIDDEN_PID;
        struct server_job job;
        memset(&job, 0, sizeof job);
        job.listener = srv;
        job.reply_detail = 99999u;
        job.expected = make_packet(UINT64_C(0x66778899aabbccdd), NR_GPU_HELLO);

        pthread_t th;
        CHECK(pthread_create(&th, NULL, serve_once, &job) == 0);

        struct nr_gpu_reply reply;
        uint32_t peer = 12345;
        CHECK(nr_gpu_rpc_peer(addr.sun_path, &job.expected, &reply, &peer) == 1);
        CHECK(peer == 0 && reply.status == NR_GPU_SUCCESS && reply.detail == 99999u);

        CHECK(pthread_join(th, NULL) == 0);
        CHECK(job.ok);
        mock_peercred_mode = PEERCRED_REAL;
    }

    close(srv);
    unlink(addr.sun_path);
    rmdir(dir);
    puts("GPU control RPC Linux: full-backlog EAGAIN retry, ETIMEDOUT, SCM_RIGHTS, and SO_PEERCRED fail-closed OK");
    return 0;
}
