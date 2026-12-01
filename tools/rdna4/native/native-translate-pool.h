// native-translate-pool.h: wire protocol and persistent worker-pool interface for native-translate.
// Pure POSIX C11 definitions so Linux host tests exercise the exact protocol and pool state machine.
#ifndef GARNET_NATIVE_TRANSLATE_POOL_H
#define GARNET_NATIVE_TRANSLATE_POOL_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define XL_POOL_MIN_WORKERS          2u
#define XL_POOL_MAX_WORKERS          4u
#define XL_POOL_MAX_REQS_PER_WORKER  64u
#define XL_POOL_RSS_LIMIT_BYTES      (1024ull * 1024ull * 1024ull)
#define XL_POOL_NAME_MAX             1024u
#define XL_ENGINE_ABI_V3             1u

// Status codes matching garnet_xlate.h (verified by static_assert in native-translate-pool.m).
#define XL_RC_OK                     0
#define XL_RC_REFUSED                6
#define XL_RC_IO                     7
#define XL_RC_UNAVAILABLE            8
#define XL_RC_TIMEOUT                9
#define XL_RC_INVALID                65

// Reply flags set by a worker when it will exit right after sending the reply.
#define XL_REP_FLAG_EXITING          1u

// Return codes for xl_proto_recv_req.
#define XL_RECV_OK                   1
#define XL_RECV_EOF                  0
#define XL_RECV_ERR                  (-1)
#define XL_RECV_NO_FD                (-2)

typedef struct {
    uint8_t  engine;                      // 1 = ABI v3; other values reserved (refused unavailable)
    uint8_t  pad[3];
    uint32_t uid;
    int32_t  seconds;
    uint32_t name_len;
    char     sha[65];                     // 64 lowercase hex chars + NUL
    char     name[XL_POOL_NAME_MAX + 1];  // UTF-8 shader entry name + NUL
} XlProtoReq;

typedef struct {
    int32_t  rc;
    uint32_t flags;
} XlProtoRep;

static inline uint32_t xl_pool_default_workers(uint32_t ncpu) {
    uint32_t n = ncpu / 4u;
    if (n < XL_POOL_MIN_WORKERS) n = XL_POOL_MIN_WORKERS;
    if (n > XL_POOL_MAX_WORKERS) n = XL_POOL_MAX_WORKERS;
    return n;
}

static inline int xl_sha_ok(const char *s) {
    if (!s) return 0;
    for (size_t i = 0; i < 64; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return s[64] == '\0';
}

static inline int xl_proto_make_req(XlProtoReq *req, uint8_t engine, const char *sha,
                                    const char *name, uint32_t uid, int32_t seconds) {
    if (!req || !sha || !xl_sha_ok(sha) || seconds < 1 || seconds > 120) return 0;
    const char *n = name ? name : "";
    size_t nlen = strlen(n);
    if (nlen > XL_POOL_NAME_MAX) return 0;
    memset(req, 0, sizeof(*req));
    req->engine = engine;
    req->uid = uid;
    req->seconds = seconds;
    req->name_len = (uint32_t)nlen;
    memcpy(req->sha, sha, 65);
    memcpy(req->name, n, nlen + 1);
    return 1;
}

static inline int xl_proto_validate_req(const XlProtoReq *req) {
    if (!req) return XL_RC_INVALID;
    if (req->engine != XL_ENGINE_ABI_V3) return XL_RC_UNAVAILABLE;
    if (req->sha[64] != '\0' || !xl_sha_ok(req->sha)) return XL_RC_INVALID;
    if (req->seconds < 1 || req->seconds > 120) return XL_RC_INVALID;
    if (req->name_len > XL_POOL_NAME_MAX) return XL_RC_INVALID;
    if (req->name[req->name_len] != '\0') return XL_RC_INVALID;
    if (strlen(req->name) != req->name_len) return XL_RC_INVALID;
    return XL_RC_OK;
}

static inline int xl_proto_send_req(int sock, const XlProtoReq *req, int airFD) {
    if (sock < 0 || !req || airFD < 0) { errno = EINVAL; return -1; }
    struct iovec iov;
    iov.iov_base = (void *)req;
    iov.iov_len = sizeof(*req);
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &airFD, sizeof(int));
    ssize_t n;
    do {
        n = sendmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof(*req) ? 0 : -1;
}

static inline int xl_proto_recv_req(int sock, XlProtoReq *req, int *airFDOut) {
    if (airFDOut) *airFDOut = -1;
    if (sock < 0 || !req || !airFDOut) { errno = EINVAL; return XL_RECV_ERR; }
    memset(req, 0, sizeof(*req));
    struct iovec iov;
    iov.iov_base = req;
    iov.iov_len = sizeof(*req);
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int) * 4)];
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);
    ssize_t n;
    do {
        n = recvmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n == 0) return XL_RECV_EOF;
    int gotFD = -1;
    int fdCount = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len >= CMSG_LEN(sizeof(int))) {
            size_t payload = (size_t)c->cmsg_len - (size_t)CMSG_LEN(0);
            size_t count = payload / sizeof(int);
            const unsigned char *data = CMSG_DATA(c);
            for (size_t i = 0; i < count; i++) {
                int fd = -1;
                memcpy(&fd, data + i * sizeof(int), sizeof(int));
                if (fd >= 0) {
                    if (fdCount == 0) gotFD = fd;
                    else (void)close(fd);
                    fdCount++;
                }
            }
        }
    }
    if (n != (ssize_t)sizeof(*req) || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
        if (gotFD >= 0) (void)close(gotFD);
        return XL_RECV_ERR;
    }
    if (fdCount != 1 || gotFD < 0) {
        if (gotFD >= 0) (void)close(gotFD);
        return XL_RECV_NO_FD;
    }
    (void)fcntl(gotFD, F_SETFD, FD_CLOEXEC);
    *airFDOut = gotFD;
    return XL_RECV_OK;
}

static inline int xl_proto_send_rep(int sock, int32_t rc, uint32_t flags) {
    if (sock < 0) { errno = EINVAL; return -1; }
    XlProtoRep rep = { .rc = rc, .flags = flags };
    ssize_t n;
    do {
        n = send(sock, &rep, sizeof(rep), 0);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof(rep) ? 0 : -1;
}

static inline int xl_proto_recv_rep(int sock, XlProtoRep *rep) {
    if (sock < 0 || !rep) { errno = EINVAL; return -1; }
    ssize_t n;
    do {
        n = recv(sock, rep, sizeof(*rep), 0);
    } while (n < 0 && errno == EINTR);
    if (n == (ssize_t)sizeof(*rep)) return 1;
    if (n == 0) return 0;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -2;
    return -1;
}

// Per-pass directory priority state so uid=88 (WindowServer) is always scanned first.
typedef struct {
    uint8_t priority_tried;
    uint8_t priority_visited;
} XlUidPriority;

static inline void xl_uid_priority_reset(XlUidPriority *p) {
    p->priority_tried = 0;
    p->priority_visited = 0;
}

static inline int xl_uid_try_priority(XlUidPriority *p) {
    if (p->priority_tried) return 0;
    p->priority_tried = 1;
    return 1;
}

static inline void xl_uid_mark_priority_visited(XlUidPriority *p) {
    p->priority_visited = 1;
}

static inline int xl_uid_skip_in_readdir(const XlUidPriority *p, uint32_t uid) {
    return uid == 88u && p->priority_visited != 0;
}

typedef void (*xl_pool_done_fn)(const char *sha, uid_t uid, int rc, void *ctx);

typedef struct {
    pid_t    pid;
    int      sock;
    uint32_t served;
    double   deadline;
    char     sha[65];
    int      airFD;
    uid_t    uid;
    char     name[XL_POOL_NAME_MAX + 1];
    uint8_t  retries;
    uint8_t  busy;
} XlWorker;

typedef struct {
    XlWorker    w[XL_POOL_MAX_WORKERS];
    uint32_t    n;
    int         kq;
    char        key[17];
    const char *exe;
    const char *library;
    int         seconds;
} XlPool;

int  xl_pool_start_c(XlPool *p, const char *exe, const char *library, const char *key, int seconds, uint32_t n);
int  xl_pool_idle_c(const XlPool *p);
int  xl_pool_has_free_c(const XlPool *p);
int  xl_pool_has_inflight_c(const XlPool *p, const char *sha);
int  xl_pool_submit_c(XlPool *p, int airFD, const char *sha, const char *name, uid_t uid);
int  xl_pool_reap(XlPool *p, xl_pool_done_fn done, void *ctx, double waitSec);
void xl_pool_stop(XlPool *p);

#ifdef __OBJC__
#import <Foundation/Foundation.h>
static inline BOOL xl_pool_start(XlPool *p, const char *exe, const char *library, const char *key, int seconds, uint32_t n) {
    return xl_pool_start_c(p, exe, library, key, seconds, n) ? YES : NO;
}
static inline BOOL xl_pool_idle(const XlPool *p) {
    return xl_pool_idle_c(p) ? YES : NO;
}
static inline BOOL xl_pool_has_free(const XlPool *p) {
    return xl_pool_has_free_c(p) ? YES : NO;
}
static inline BOOL xl_pool_has_inflight(const XlPool *p, const char *sha) {
    return xl_pool_has_inflight_c(p, sha) ? YES : NO;
}
static inline BOOL xl_pool_submit(XlPool *p, int airFD, const char *sha, NSString *name, uid_t uid) {
    return xl_pool_submit_c(p, airFD, sha, name ? name.UTF8String : "", uid) ? YES : NO;
}
#endif

#endif // GARNET_NATIVE_TRANSLATE_POOL_H
