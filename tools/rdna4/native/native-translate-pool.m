// native-translate-pool.m: persistent nobody worker pool for native-translate.
#include "native-translate-pool.h"
#ifndef XL_POOL_PLATFORM_SHIM
#include "garnet_xlate.h"
#include <libproc.h>
#include <sys/event.h>
_Static_assert(XL_RC_OK == RDNA4X_OK, "XL_RC_OK must match RDNA4X_OK");
_Static_assert(XL_RC_REFUSED == RDNA4X_E_REFUSED, "XL_RC_REFUSED must match RDNA4X_E_REFUSED");
_Static_assert(XL_RC_IO == RDNA4X_E_IO, "XL_RC_IO must match RDNA4X_E_IO");
_Static_assert(XL_RC_UNAVAILABLE == RDNA4X_E_UNAVAILABLE, "XL_RC_UNAVAILABLE must match RDNA4X_E_UNAVAILABLE");
_Static_assert(XL_RC_TIMEOUT == RDNA4X_E_TIMEOUT, "XL_RC_TIMEOUT must match RDNA4X_E_TIMEOUT");
#endif
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>

extern char **environ;

static double xl_mono_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int xl_worker_rss_exceeded(pid_t pid) {
    if (pid <= 0) return 0;
    struct proc_taskinfo task;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &task, (int)sizeof(task)) != (int)sizeof(task))
        return 0;
    return task.pti_resident_size > XL_POOL_RSS_LIMIT_BYTES;
}

static void xl_worker_kill(XlWorker *w) {
    if (w->sock >= 0) {
        (void)close(w->sock);
        w->sock = -1;
    }
    if (w->pid > 0) {
        int status = 0;
        pid_t r = waitpid(w->pid, &status, WNOHANG);
        if (r == 0) {
            (void)kill(w->pid, SIGKILL);
            while (waitpid(w->pid, &status, 0) < 0 && errno == EINTR) {}
        }
        w->pid = -1;
    }
    w->served = 0;
}

static int xl_worker_spawn(XlPool *p, uint32_t idx) {
    XlWorker *w = &p->w[idx];
    xl_worker_kill(w);
    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return 0;
    (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    // Keep child socket >= 4 so adddup2(..., 3) always clears FD_CLOEXEC on fd 3.
    if (sv[1] == 3) {
        int moved = fcntl(sv[1], F_DUPFD_CLOEXEC, 4);
        (void)close(sv[1]);
        if (moved < 0) {
            (void)close(sv[0]);
            return 0;
        }
        sv[1] = moved;
    } else {
        (void)fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    }
    int bufBytes = 65536;
    (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &bufBytes, (socklen_t)sizeof(bufBytes));
    (void)setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &bufBytes, (socklen_t)sizeof(bufBytes));
    (void)setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &bufBytes, (socklen_t)sizeof(bufBytes));
    (void)setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &bufBytes, (socklen_t)sizeof(bufBytes));
    int fl = fcntl(sv[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);

    char timeoutText[16];
    snprintf(timeoutText, sizeof(timeoutText), "%d", p->seconds);
    char *args[] = {
        (char *)p->exe, (char *)"--worker", (char *)p->key,
        (char *)p->library, timeoutText, NULL
    };
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc != 0) {
        (void)close(sv[0]);
        (void)close(sv[1]);
        return 0;
    }
    rc = posix_spawn_file_actions_adddup2(&actions, sv[1], 3);
    pid_t pid = -1;
    if (rc == 0) rc = posix_spawn(&pid, p->exe, &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    (void)close(sv[1]);
    if (rc != 0 || pid <= 0) {
        (void)close(sv[0]);
        return 0;
    }

    w->pid = pid;
    w->sock = sv[0];
    w->served = 0;

    if (p->kq >= 0) {
        struct kevent ev[2];
        EV_SET(&ev[0], (uintptr_t)w->sock, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, (void *)(uintptr_t)idx);
        EV_SET(&ev[1], (uintptr_t)w->pid, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_EXIT, 0, (void *)(uintptr_t)idx);
        (void)kevent(p->kq, &ev[0], 1, NULL, 0, NULL);
        (void)kevent(p->kq, &ev[1], 1, NULL, 0, NULL);
    }
    return 1;
}

static void xl_worker_finish(XlWorker *w, int rc, xl_pool_done_fn done, void *ctx) {
    char sha[65];
    memcpy(sha, w->sha, sizeof(sha));
    uid_t uid = w->uid;
    if (w->airFD >= 0) {
        (void)close(w->airFD);
        w->airFD = -1;
    }
    w->busy = 0;
    w->retries = 0;
    w->sha[0] = '\0';
    w->name[0] = '\0';
    if (done) done(sha, uid, rc, ctx);
}

static int xl_worker_requeue_once(XlPool *p, uint32_t idx) {
    XlWorker *w = &p->w[idx];
    if (!w->busy || w->retries != 0 || w->airFD < 0) return 0;
    if (!xl_worker_spawn(p, idx)) return 0;
    XlProtoReq req;
    if (!xl_proto_make_req(&req, XL_ENGINE_ABI_V3, w->sha, w->name, (uint32_t)w->uid, p->seconds))
        return 0;
    if (xl_proto_send_req(w->sock, &req, w->airFD) != 0) {
        xl_worker_kill(w);
        return 0;
    }
    w->retries = 1;
    w->deadline = xl_mono_now() + (double)p->seconds;
    return 1;
}

int xl_pool_start_c(XlPool *p, const char *exe, const char *library, const char *key, int seconds, uint32_t n) {
    if (!p || !exe || !library || !key || strlen(key) != 16 || seconds < 1 || seconds > 120)
        return 0;
    memset(p, 0, sizeof(*p));
    p->kq = -1;
    for (uint32_t i = 0; i < XL_POOL_MAX_WORKERS; i++) {
        p->w[i].pid = -1;
        p->w[i].sock = -1;
        p->w[i].airFD = -1;
    }
    if (n < 1u) n = 1u;
    if (n > XL_POOL_MAX_WORKERS) n = XL_POOL_MAX_WORKERS;
    memcpy(p->key, key, 17);
    p->exe = exe;
    p->library = library;
    p->seconds = seconds;
    p->kq = kqueue();
    if (p->kq < 0) return 0;
    (void)fcntl(p->kq, F_SETFD, FD_CLOEXEC);

    uint32_t started = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (xl_worker_spawn(p, i)) started++;
        else break;
    }
    if (started == 0) {
        xl_pool_stop(p);
        return 0;
    }
    p->n = started;
    return 1;
}

int xl_pool_idle_c(const XlPool *p) {
    if (!p) return 1;
    for (uint32_t i = 0; i < p->n; i++) {
        if (p->w[i].busy) return 0;
    }
    return 1;
}

int xl_pool_has_free_c(const XlPool *p) {
    if (!p || p->n == 0) return 0;
    for (uint32_t i = 0; i < p->n; i++) {
        if (!p->w[i].busy) return 1;
    }
    return 0;
}

int xl_pool_has_inflight_c(const XlPool *p, const char *sha) {
    if (!p || !sha) return 0;
    for (uint32_t i = 0; i < p->n; i++) {
        if (p->w[i].busy && strcmp(p->w[i].sha, sha) == 0) return 1;
    }
    return 0;
}

int xl_pool_submit_c(XlPool *p, int airFD, const char *sha, const char *name, uid_t uid) {
    if (!p || p->n == 0 || airFD < 0 || !sha) return 0;
    XlProtoReq req;
    if (!xl_proto_make_req(&req, XL_ENGINE_ABI_V3, sha, name, (uint32_t)uid, p->seconds))
        return 0;
    for (uint32_t i = 0; i < p->n; i++) {
        XlWorker *w = &p->w[i];
        if (w->busy) continue;
        if (w->pid <= 0 || w->sock < 0) {
            if (!xl_worker_spawn(p, i)) continue;
        }
        if (xl_proto_send_req(w->sock, &req, airFD) != 0) {
            // Worker may have exited while idle; respawn once and retry send.
            if (!xl_worker_spawn(p, i) || xl_proto_send_req(w->sock, &req, airFD) != 0) {
                xl_worker_kill(w);
                continue;
            }
        }
        w->busy = 1;
        w->retries = 0;
        w->airFD = airFD;
        w->uid = uid;
        w->deadline = xl_mono_now() + (double)p->seconds;
        memcpy(w->sha, req.sha, sizeof(w->sha));
        memcpy(w->name, req.name, sizeof(w->name));
        return 1;
    }
    return 0;
}

static int xl_pool_drain_reply(XlPool *p, uint32_t idx, xl_pool_done_fn done, void *ctx, int *completed) {
    XlWorker *w = &p->w[idx];
    if (w->sock < 0) return 0;
    XlProtoRep rep;
    int rr = xl_proto_recv_rep(w->sock, &rep);
    if (rr == 1) {
        if (w->busy) {
            w->served++;
            int recycle = ((rep.flags & XL_REP_FLAG_EXITING) != 0u) ||
                rep.rc == XL_RC_TIMEOUT ||
                w->served >= XL_POOL_MAX_REQS_PER_WORKER ||
                xl_worker_rss_exceeded(w->pid);
            xl_worker_finish(w, rep.rc, done, ctx);
            if (recycle) {
                xl_worker_kill(w);
                (void)xl_worker_spawn(p, idx);
            }
            (*completed)++;
        }
        return 1;
    }
    if (rr == -2) return 0;  // EAGAIN
    return -1;               // EOF or socket error
}

static void xl_pool_handle_death(XlPool *p, uint32_t idx, xl_pool_done_fn done, void *ctx, int *completed) {
    XlWorker *w = &p->w[idx];
    // Drain any queued reply sent immediately before worker _exit().
    if (xl_pool_drain_reply(p, idx, done, ctx, completed) == 1) {
        if (w->pid > 0) {
            int st = 0;
            if (waitpid(w->pid, &st, WNOHANG) == w->pid) {
                w->pid = -1;
                xl_worker_kill(w);
                (void)xl_worker_spawn(p, idx);
            }
        }
        return;
    }
    xl_worker_kill(w);
    if (w->busy) {
        if (!xl_worker_requeue_once(p, idx)) {
            xl_worker_finish(w, XL_RC_TIMEOUT, done, ctx);
            (void)xl_worker_spawn(p, idx);
            (*completed)++;
        }
    } else {
        (void)xl_worker_spawn(p, idx);
    }
}

int xl_pool_reap(XlPool *p, xl_pool_done_fn done, void *ctx, double waitSec) {
    if (!p || p->n == 0 || p->kq < 0) return 0;
    int completed = 0;
    double nowT = xl_mono_now();
    double slice = waitSec > 0.0 ? waitSec : 0.0;
    int anyBusy = 0;
    for (uint32_t i = 0; i < p->n; i++) {
        if (!p->w[i].busy) continue;
        anyBusy = 1;
        double left = p->w[i].deadline - nowT;
        if (left < 0.0) left = 0.0;
        if (left < slice) slice = left;
    }
    if (anyBusy && slice > 0.05) slice = 0.05;

    struct timespec ts;
    ts.tv_sec = (time_t)slice;
    ts.tv_nsec = (long)((slice - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }

    struct kevent evs[16];
    int nev;
    do {
        nev = kevent(p->kq, NULL, 0, evs, 16, &ts);
    } while (nev < 0 && errno == EINTR);

    uint8_t exited[XL_POOL_MAX_WORKERS] = { 0 };
    // Process EVFILT_READ before EVFILT_PROC so clean replies beat immediate worker exits.
    for (int k = 0; k < nev; k++) {
        uintptr_t idx = (uintptr_t)evs[k].udata;
        if (idx >= p->n) continue;
        if (evs[k].filter == EVFILT_READ) {
            if ((int)evs[k].ident != p->w[idx].sock) continue;
            int dr = xl_pool_drain_reply(p, (uint32_t)idx, done, ctx, &completed);
            if (p->w[idx].sock == (int)evs[k].ident && (dr < 0 || (evs[k].flags & EV_EOF)))
                exited[idx] = 1;
        }
    }
    for (int k = 0; k < nev; k++) {
        uintptr_t idx = (uintptr_t)evs[k].udata;
        if (idx >= p->n) continue;
        if (evs[k].filter == EVFILT_PROC && (pid_t)evs[k].ident == p->w[idx].pid) {
            exited[idx] = 1;
        }
    }
    for (uint32_t i = 0; i < p->n; i++) {
        if (!exited[i] && p->w[i].pid > 0) {
            int st = 0;
            if (waitpid(p->w[i].pid, &st, WNOHANG) == p->w[i].pid) {
                p->w[i].pid = -1;
                exited[i] = 1;
            }
        }
        if (exited[i]) xl_pool_handle_death(p, i, done, ctx, &completed);
    }

    nowT = xl_mono_now();
    for (uint32_t i = 0; i < p->n; i++) {
        XlWorker *w = &p->w[i];
        if (!w->busy) continue;
        if (nowT >= w->deadline || xl_worker_rss_exceeded(w->pid)) {
            xl_worker_kill(w);
            xl_worker_finish(w, XL_RC_TIMEOUT, done, ctx);
            (void)xl_worker_spawn(p, i);
            completed++;
        }
    }
    return completed;
}

void xl_pool_stop(XlPool *p) {
    if (!p) return;
    for (uint32_t i = 0; i < XL_POOL_MAX_WORKERS; i++) {
        xl_worker_kill(&p->w[i]);
        if (p->w[i].airFD >= 0) {
            (void)close(p->w[i].airFD);
            p->w[i].airFD = -1;
        }
        p->w[i].busy = 0;
        p->w[i].retries = 0;
        p->w[i].sha[0] = '\0';
        p->w[i].name[0] = '\0';
    }
    if (p->kq >= 0) {
        (void)close(p->kq);
        p->kq = -1;
    }
    p->n = 0;
}
