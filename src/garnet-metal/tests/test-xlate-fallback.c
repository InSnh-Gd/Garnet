// test-xlate-fallback.c: host unit test for two-tier inproc shader cache fallback.
// Verifies:
//   - rdna4x_killed_from_stat_for_app (admitted sandboxed app EPERM does not falsely disable inproc)
//   - Tier-0 primary cache dir selection
//   - Tier-1 <tempDir>/TemporaryItems/org.garnet.xlate/<K> fallback when primary cache is denied
//   - Symlink rejection on TemporaryItems
//   - Tier-2 bounded 64 MiB LRU in-memory cache: hit, miss, negative refusal cache, LRU eviction,
//     MRU promotion on hit, oversized-item refusal without evicting live entries, overwrite accounting
//   - Production source pins across garnet_shaders.m, garnet_pipelines.m, garnet_arguments.m
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "garnet_xlate.h"
#include "garnet_xlate_fallback.h"
#include "garnet_xlate_v4.h"

#ifdef __linux__
#include <poll.h>
#include <sys/wait.h>
#define XL_POOL_PLATFORM_SHIM 1
#define PROC_PIDTASKINFO 4
struct proc_taskinfo {
    uint64_t pti_resident_size;
};
static uint64_t g_fake_rss_bytes = 0;
static int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize) {
    (void)pid; (void)arg;
    if (flavor == PROC_PIDTASKINFO && buffer && buffersize >= (int)sizeof(struct proc_taskinfo)) {
        struct proc_taskinfo *t = (struct proc_taskinfo *)buffer;
        t->pti_resident_size = g_fake_rss_bytes;
        return (int)sizeof(struct proc_taskinfo);
    }
    return 0;
}
#define EVFILT_READ   (-1)
#define EVFILT_PROC   (-5)
#define EV_ADD        0x0001u
#define EV_ENABLE     0x0004u
#define EV_ONESHOT    0x0010u
#define EV_EOF        0x8000u
#define NOTE_EXIT     0x80000000u
struct kevent {
    uintptr_t ident;
    int16_t   filter;
    uint16_t  flags;
    uint32_t  fflags;
    intptr_t  data;
    void     *udata;
};
#define EV_SET(kevp, a, b, c, d, e, f) do { \
    (kevp)->ident = (a); (kevp)->filter = (int16_t)(b); (kevp)->flags = (uint16_t)(c); \
    (kevp)->fflags = (uint32_t)(d); (kevp)->data = (e); (kevp)->udata = (f); \
} while (0)
typedef struct {
    int       active;
    uintptr_t ident;
    int16_t   filter;
    uint16_t  flags;
    void     *udata;
} LinuxKqEntry;
static LinuxKqEntry g_kq_entries[32];
static int g_kq_fd = -1;
static int kqueue(void) {
    memset(g_kq_entries, 0, sizeof g_kq_entries);
    g_kq_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    return g_kq_fd;
}
static int kevent(int kq, const struct kevent *changelist, int nchanges,
                  struct kevent *eventlist, int nevents, const struct timespec *timeout) {
    if (kq < 0) { errno = EBADF; return -1; }
    for (int c = 0; c < nchanges; c++) {
        const struct kevent *ch = &changelist[c];
        if (!(ch->flags & EV_ADD)) continue;
        int slot = -1;
        for (int i = 0; i < 32; i++) {
            if (g_kq_entries[i].active && g_kq_entries[i].filter == ch->filter &&
                g_kq_entries[i].udata == ch->udata) { slot = i; break; }
            if (!g_kq_entries[i].active && slot < 0) slot = i;
        }
        if (slot >= 0) {
            g_kq_entries[slot].active = 1;
            g_kq_entries[slot].ident = ch->ident;
            g_kq_entries[slot].filter = ch->filter;
            g_kq_entries[slot].flags = ch->flags;
            g_kq_entries[slot].udata = ch->udata;
        }
    }
    if (!eventlist || nevents <= 0) return 0;
    struct pollfd pfds[32];
    int pmap[32];
    nfds_t np = 0;
    int hasProc = 0;
    for (int i = 0; i < 32; i++) {
        if (!g_kq_entries[i].active) continue;
        if (g_kq_entries[i].filter == EVFILT_READ) {
            pfds[np].fd = (int)g_kq_entries[i].ident;
            pfds[np].events = POLLIN;
            pfds[np].revents = 0;
            pmap[np] = i;
            np++;
        } else if (g_kq_entries[i].filter == EVFILT_PROC) {
            hasProc = 1;
        }
    }
    int ms = 0;
    if (timeout) {
        ms = (int)(timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999L) / 1000000L);
        if (ms < 0) ms = 0;
    }
    if (hasProc && ms > 20) ms = 20;
    int pr = np > 0 ? poll(pfds, np, ms) : 0;
    int out = 0;
    if (pr > 0) {
        for (nfds_t j = 0; j < np && out < nevents; j++) {
            if (!pfds[j].revents) continue;
            if (pfds[j].revents & POLLNVAL) {
                g_kq_entries[pmap[j]].active = 0;
                continue;
            }
            LinuxKqEntry *e = &g_kq_entries[pmap[j]];
            uint16_t fl = 0;
            if ((pfds[j].revents & (POLLHUP | POLLERR)) && !(pfds[j].revents & POLLIN))
                fl |= EV_EOF;
            EV_SET(&eventlist[out], e->ident, EVFILT_READ, fl, 0, 0, e->udata);
            out++;
        }
    }
    for (int i = 0; i < 32 && out < nevents; i++) {
        if (!g_kq_entries[i].active || g_kq_entries[i].filter != EVFILT_PROC) continue;
        siginfo_t si;
        memset(&si, 0, sizeof si);
        if (waitid(P_PID, (id_t)g_kq_entries[i].ident, &si, WEXITED | WNOHANG | WNOWAIT) == 0 &&
            si.si_pid == (pid_t)g_kq_entries[i].ident) {
            EV_SET(&eventlist[out], g_kq_entries[i].ident, EVFILT_PROC, 0, NOTE_EXIT, 0, g_kq_entries[i].udata);
            out++;
            if (g_kq_entries[i].flags & EV_ONESHOT) g_kq_entries[i].active = 0;
        }
    }
    return out;
}
#endif

#include "../../../tools/rdna4/native/native-translate-pool.m"

static int fake_worker_main(void) {
    uint32_t served = 0;
    for (;;) {
        XlProtoReq req;
        int airFD = -1;
        int rr = xl_proto_recv_req(3, &req, &airFD);
        if (rr == XL_RECV_EOF) _exit(0);
        if (rr == XL_RECV_NO_FD) {
            if (xl_proto_send_rep(3, XL_RC_INVALID, 0u) != 0) _exit(0);
            continue;
        }
        if (rr < 0) _exit(1);
        int vrc = xl_proto_validate_req(&req);
        if (vrc != XL_RC_OK) {
            (void)close(airFD);
            if (xl_proto_send_rep(3, vrc, 0u) != 0) _exit(0);
            continue;
        }
        char cmd[64];
        memset(cmd, 0, sizeof cmd);
        ssize_t n = pread(airFD, cmd, sizeof(cmd) - 1, 0);
        (void)close(airFD);
        if (n < 0) n = 0;
        cmd[n] = '\0';
        if (strncmp(cmd, "CRASH_ALWAYS", 12) == 0) {
            _exit(139);
        }
        if (strncmp(cmd, "CRASH_ONCE:", 11) == 0) {
            const char *flagPath = cmd + 11;
            int fd = open(flagPath, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd >= 0) {
                (void)close(fd);
                _exit(139);
            }
            served++;
            uint32_t fl = served >= XL_POOL_MAX_REQS_PER_WORKER ? XL_REP_FLAG_EXITING : 0u;
            (void)xl_proto_send_rep(3, XL_RC_OK, fl);
            if (fl) _exit(0);
            continue;
        }
        if (strncmp(cmd, "HANG", 4) == 0) {
            for (;;) sleep(10);
        }
        served++;
        uint32_t fl = served >= XL_POOL_MAX_REQS_PER_WORKER ? XL_REP_FLAG_EXITING : 0u;
        if (xl_proto_send_rep(3, XL_RC_OK, fl) != 0) _exit(0);
        if (fl) _exit(0);
    }
}

typedef struct {
    int   count;
    int   lastRc;
    uid_t lastUid;
    char  lastSha[65];
} TestDoneRec;

static void on_test_pool_done(const char *sha, uid_t uid, int rc, void *ctx) {
    TestDoneRec *r = (TestDoneRec *)ctx;
    r->count++;
    r->lastRc = rc;
    r->lastUid = uid;
    memcpy(r->lastSha, sha, 65);
}

static int make_air_file(const char *dir, const char *tag, const char *payload) {
    char p[700];
    snprintf(p, sizeof p, "%s/%s.air", dir, tag);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    size_t len = strlen(payload);
    if (write(fd, payload, len) != (ssize_t)len) {
        (void)close(fd);
        return -1;
    }
    return fd;
}

static int g_runs = 0, g_fails = 0;
#define CHECK(name, cond) do { g_runs++; if (!(cond)) { g_fails++; printf("FAIL: %s\n", name); } } while (0)

static void make_sha(char out[65], int idx) {
    snprintf(out, 65, "%064x", idx);
}

static char *slurp(const char *dir, const char *name) {
    char p[1024]; snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = (char *)malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    b[n] = 0; fclose(f); return b;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--worker") == 0) {
        return fake_worker_main();
    }
    const char *srcDir = argc > 1 ? argv[1] : ".";
    const char *tmpRoot = argc > 2 ? argv[2] : "/tmp";

    // 1. Sandbox-aware kill-file check
    CHECK("K1: PRESENT kill file always kills", rdna4x_killed_from_stat_for_app(0, 0, 1) == 1 && rdna4x_killed_from_stat_for_app(0, 0, 0) == 1);
    CHECK("K2: ABSENT kill file never kills", rdna4x_killed_from_stat_for_app(-1, ENOENT, 1) == 0 && rdna4x_killed_from_stat_for_app(-1, ENOENT, 0) == 0);
    CHECK("K3: admitted sandboxed app EPERM/EACCES does NOT disable inproc",
          rdna4x_killed_from_stat_for_app(-1, EPERM, 1) == 0 && rdna4x_killed_from_stat_for_app(-1, EACCES, 1) == 0);
    CHECK("K4: non-app (root tool) EPERM still fails closed",
          rdna4x_killed_from_stat_for_app(-1, EPERM, 0) == 1 && rdna4x_killed_from_stat_for_app(-1, EIO, 1) == 1);

    // 2. Two-tier disk selection (Tier-0 -> Tier-1 TemporaryItems -> Tier-2 memory)
    const char *key = "0123456789abcdef";
    char base[512];
    snprintf(base, sizeof base, "%s/xlate-fb-%d", tmpRoot, (int)getpid());
    mkdir(base, 0700);
    char cdir[600], tdir[600], rodir[600], symdir[600], symtmp[640], realdir[600], outDir[RDNA4X_PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/cache", base);
    snprintf(tdir, sizeof tdir, "%s/temp", base);
    snprintf(rodir, sizeof rodir, "%s/ro", base);
    snprintf(symdir, sizeof symdir, "%s/symtemp", base);
    snprintf(symtmp, sizeof symtmp, "%s/TemporaryItems", symdir);
    snprintf(realdir, sizeof realdir, "%s/realdir", base);
    mkdir(cdir, 0700); mkdir(tdir, 0700); mkdir(rodir, 0500); mkdir(symdir, 0700); mkdir(realdir, 0700);

    // Tier-0 hit
    int tier = rdna4x_select_disk_cache(cdir, tdir, key, outDir, sizeof outDir);
    CHECK("D1: primary cache dir returns tier 1", tier == 1 && strstr(outDir, "/cache/org.garnet.xlate/0123456789abcdef") != NULL);

    // Concurrent sibling key preservation + age-gated stale key pruning
    {
        char sibFile[768], out2[RDNA4X_PATH_MAX], parentDir[640];
        snprintf(parentDir, sizeof parentDir, "%s/%s", cdir, RDNA4X_CACHE_SUB);
        snprintf(sibFile, sizeof sibFile, "%s/live.spv", outDir);
        FILE *sf = fopen(sibFile, "wb");
        if (sf) { fwrite("SPV1", 1, 4, sf); fclose(sf); }
        const char *key2 = "fedcba9876543210";
        int tier2 = rdna4x_select_disk_cache(cdir, tdir, key2, out2, sizeof out2);
        struct stat sibSt;
        CHECK("D1b: selecting a second active key preserves recent sibling key dir",
              tier2 == 1 && lstat(sibFile, &sibSt) == 0 && sibSt.st_size == 4);
        // Simulate time advancing past RDNA4X_STALE_KEY_AGE_SEC -> stale sibling pruned.
        int pruned = rdna4x_remove_old_keys_older_than(parentDir, key2, time(NULL) + RDNA4X_STALE_KEY_AGE_SEC + 60, RDNA4X_STALE_KEY_AGE_SEC);
        CHECK("D1c: age-gated pruning removes sibling key older than retention window",
              pruned == 1 && lstat(sibFile, &sibSt) != 0 && lstat(out2, &sibSt) == 0);
    }

    // Tier-1 fallback when primary is unwritable (skip chmod-ro check if running as root, use non-dir file blocker instead)
    char blocker[640];
    snprintf(blocker, sizeof blocker, "%s/blocker", base);
    FILE *bf = fopen(blocker, "w"); if (bf) fclose(bf);
    tier = rdna4x_select_disk_cache(blocker, tdir, key, outDir, sizeof outDir);
    CHECK("D2: blocked primary falls back to Tier-1 TemporaryItems",
          tier == 2 && strstr(outDir, "/temp/TemporaryItems/org.garnet.xlate/0123456789abcdef") != NULL);

    // Symlink at TemporaryItems MUST be rejected
    CHECK("D3: create symlink TemporaryItems", symlink(realdir, symtmp) == 0);
    tier = rdna4x_select_disk_cache(blocker, symdir, key, outDir, sizeof outDir);
    CHECK("D3: symlinked TemporaryItems is rejected (returns 0 -> Tier-2 memory)", tier == 0 && outDir[0] == 0);

    // Both blocked -> Tier-2 memory fallback (returns 0)
    tier = rdna4x_select_disk_cache(blocker, blocker, key, outDir, sizeof outDir);
    CHECK("D4: both primary and TemporaryItems denied returns 0 (Tier-2 memory)", tier == 0);

    // Pre-existing read-only primary dir (simulates Chromium GPU sandbox: stat/EEXIST ok, O_CREAT -> EACCES/EPERM)
    if (geteuid() != 0) {
        char roExistBase[600], roExistParent[640], roExistLeaf[680];
        snprintf(roExistBase, sizeof roExistBase, "%s/ro-exist", base);
        snprintf(roExistParent, sizeof roExistParent, "%s/%s", roExistBase, RDNA4X_CACHE_SUB);
        snprintf(roExistLeaf, sizeof roExistLeaf, "%s/%s", roExistParent, key);
        mkdir(roExistBase, 0700); mkdir(roExistParent, 0700); mkdir(roExistLeaf, 0700);
        chmod(roExistLeaf, 0500);
        tier = rdna4x_select_disk_cache(roExistBase, tdir, key, outDir, sizeof outDir);
        CHECK("D5: pre-existing read-only primary falls back to Tier-1 TemporaryItems",
              tier == 2 && strstr(outDir, "/temp/TemporaryItems/org.garnet.xlate/0123456789abcdef") != NULL);
        tier = rdna4x_select_disk_cache(roExistBase, blocker, key, outDir, sizeof outDir);
        CHECK("D6: pre-existing read-only primary + blocked temp falls back to Tier-2 memory",
              tier == 0 && outDir[0] == 0);
        chmod(roExistLeaf, 0700);
    }

    // 3. Tier-2 bounded memory cache (LRU eviction + negative cache + oversize rejection)
    CHECK("M0: default cap is 64 MiB", RDNA4X_MEMCACHE_CAP == 64u * 1024u * 1024u);
    rdna4x_memcache_t mc;
    rdna4x_memcache_init(&mc, 1024u); // small deterministic cap for eviction testing

    char s1[65], s2[65], s3[65], s4[65], sbig[65];
    make_sha(s1, 1); make_sha(s2, 2); make_sha(s3, 3); make_sha(s4, 4); make_sha(sbig, 99);
    uint8_t spv1[400], spv2[400], spv3[400], bigSpv[1100];
    memset(spv1, 0x11, sizeof spv1);
    memset(spv2, 0x22, sizeof spv2);
    memset(spv3, 0x33, sizeof spv3);
    memset(bigSpv, 0x99, sizeof bigSpv);
    const uint8_t meta1[] = "{\"entry\":\"s1\"}";
    const uint8_t meta2[] = "{\"entry\":\"s2\"}";
    const uint8_t meta3[] = "{\"entry\":\"s3\"}";

    CHECK("M1: put s1 and s2 fit within 1024 B cap",
          rdna4x_memcache_put(&mc, s1, spv1, sizeof spv1, meta1, sizeof meta1 - 1) == 0 &&
          rdna4x_memcache_put(&mc, s2, spv2, sizeof spv2, meta2, sizeof meta2 - 1) == 0 &&
          mc.count == 2 && mc.evictions == 0);

    // Touch s1 so s1 becomes MRU and s2 becomes LRU
    uint8_t *gotSpv = NULL, *gotMeta = NULL; size_t gotSpvLen = 0, gotMetaLen = 0;
    CHECK("M2: get s1 hits and returns exact bytes",
          rdna4x_memcache_get(&mc, s1, &gotSpv, &gotSpvLen, &gotMeta, &gotMetaLen, NULL, 0) == 1 &&
          gotSpvLen == sizeof spv1 && memcmp(gotSpv, spv1, sizeof spv1) == 0 &&
          gotMetaLen == sizeof meta1 - 1 && memcmp(gotMeta, meta1, sizeof meta1 - 1) == 0);
    free(gotSpv); free(gotMeta);

    // Oversized item MUST fail without evicting s1/s2
    CHECK("M3: oversized item (> cap) rejected without evicting live entries",
          rdna4x_memcache_put(&mc, sbig, bigSpv, sizeof bigSpv, meta1, sizeof meta1 - 1) == -1 &&
          mc.count == 2 && mc.evictions == 0);

    // Put s3 -> exceeds 1024 B -> must evict LRU (s2), keeping MRU (s1)
    CHECK("M4: put s3 triggers LRU eviction of s2 while retaining MRU s1",
          rdna4x_memcache_put(&mc, s3, spv3, sizeof spv3, meta3, sizeof meta3 - 1) == 0 &&
          mc.evictions == 1 && mc.totalBytes <= mc.capBytes &&
          rdna4x_memcache_get(&mc, s2, NULL, NULL, NULL, NULL, NULL, 0) == 0 &&
          rdna4x_memcache_get(&mc, s1, NULL, NULL, NULL, NULL, NULL, 0) == 1 &&
          rdna4x_memcache_get(&mc, s3, NULL, NULL, NULL, NULL, NULL, 0) == 1);

    // Negative refusal cache
    char whyBuf[256] = "";
    CHECK("M5: negative refusal cache stores and replays failure reason",
          rdna4x_memcache_put_refusal(&mc, s4, "unsupported opcode") == 0 &&
          rdna4x_memcache_get(&mc, s4, NULL, NULL, NULL, NULL, whyBuf, sizeof whyBuf) == -1 &&
          strcmp(whyBuf, "unsupported opcode") == 0);

    // Overwrite s3 with smaller entry updates totalBytes cleanly
    const size_t beforeBytes = mc.totalBytes;
    CHECK("M6: overwrite updates byte accounting cleanly",
          rdna4x_memcache_put(&mc, s3, spv3, 40, meta3, sizeof meta3 - 1) == 0 &&
          mc.totalBytes == beforeBytes - (sizeof spv3 - 40));

    rdna4x_memcache_destroy(&mc);

    // 4. Production source pins (ABI v4 sole translator, including WindowServer)
    char *sh = slurp(srcDir, "garnet_shaders.m");
    char *pl = slurp(srcDir, "garnet_pipelines.m");
    char *sc = slurp(srcDir, "garnet_spvcache.m");
    CHECK("P1: garnet_shaders.m wires sandbox kill check, two-tier v4 cache select, one-way sandbox latch, and memory cache",
          sh && strstr(sh, "rdna4x_killed_from_stat_for_app(") != NULL &&
          strstr(sh, "rdna4x_v4_select_disk_cache(") != NULL &&
          strstr(sh, "rdna4x_memcache_init(") != NULL &&
          strstr(sh, "rdna4g_sb_check_latch(RDNA4XL.sandboxedLatched") != NULL);
    CHECK("P2: garnet_pipelines.m checks Tier-2 v4 memory cache in rdna4_spv_lookup_impl",
          pl && strstr(pl, "rdna4x_v4_memcache_active()") != NULL &&
          strstr(pl, "rdna4x_v4_memcache_lookup(") != NULL);
    CHECK("P3: garnet_pipelines.m and garnet_spvcache.m filter legacy v3 metadata via rdna4x_v4_meta_is_compatible",
          pl && sc && strstr(pl, "rdna4x_v4_meta_is_compatible(") != NULL &&
          strstr(sc, "rdna4x_v4_meta_is_compatible(") != NULL);
    {
        const char *v4Dir = sc ? strstr(sc, "rdna4x_v4_user_dir()") : NULL;
        const char *bundleSpv = sc ? strstr(sc, "@\"spvcache\"") : NULL;
        CHECK("P4: ABI v4 is unconditional (including WindowServer) and spv_dirs combines bundle spvcache + v4 user dir",
              rdna4x_applies(1, 0, 0, 0, 0, 0) == 1 &&
              rdna4x_applies(1, 0, 0, 0, 1, 0) == 0 &&
              v4Dir != NULL && bundleSpv != NULL && bundleSpv < v4Dir);
    }
    free(sh); free(pl); free(sc);

    // 5. Persistent translator worker protocol and pool tests
    {
        CHECK("W0: worker count clamps ncpu/4 to [2, 4]",
              xl_pool_default_workers(1) == 2u &&
              xl_pool_default_workers(4) == 2u &&
              xl_pool_default_workers(8) == 2u &&
              xl_pool_default_workers(12) == 3u &&
              xl_pool_default_workers(16) == 4u &&
              xl_pool_default_workers(64) == 4u);

        char shaValid[65];
        make_sha(shaValid, 0x101);
        XlProtoReq req;
        CHECK("W1: valid ABI v3 request validates cleanly",
              xl_proto_make_req(&req, XL_ENGINE_ABI_V3, shaValid, "main0", 88u, 20) == 1 &&
              xl_proto_validate_req(&req) == XL_RC_OK);

        // Engine byte 2 (reserved for ABI v4) and 0 refused with XL_RC_UNAVAILABLE.
        XlProtoReq reqV4 = req;
        reqV4.engine = 2u;
        XlProtoReq reqZero = req;
        reqZero.engine = 0u;
        CHECK("W2: engine byte 2 and 0 refused with XL_RC_UNAVAILABLE",
              xl_proto_validate_req(&reqV4) == XL_RC_UNAVAILABLE &&
              xl_proto_validate_req(&reqZero) == XL_RC_UNAVAILABLE);

        // Oversize name, embedded NUL, invalid SHA, bad timeout refused.
        char overName[XL_POOL_NAME_MAX + 8];
        memset(overName, 'a', sizeof(overName) - 1);
        overName[sizeof(overName) - 1] = '\0';
        CHECK("W3a: oversize name refused by make_req",
              xl_proto_make_req(&req, XL_ENGINE_ABI_V3, shaValid, overName, 88u, 20) == 0);
        XlProtoReq badLen = req;
        badLen.name_len = XL_POOL_NAME_MAX + 1u;
        XlProtoReq badNul = req;
        badNul.name_len = 5u;
        memcpy(badNul.name, "ab\0de", 6);
        XlProtoReq badSha = req;
        badSha.sha[0] = 'Z';
        XlProtoReq badSec = req;
        badSec.seconds = 0;
        CHECK("W3b: oversize name_len, embedded NUL, invalid SHA, bad seconds refused",
              xl_proto_validate_req(&badLen) == XL_RC_INVALID &&
              xl_proto_validate_req(&badNul) == XL_RC_INVALID &&
              xl_proto_validate_req(&badSha) == XL_RC_INVALID &&
              xl_proto_validate_req(&badSec) == XL_RC_INVALID);

        // Direct socketpair test: absent SCM_RIGHTS fd refused with XL_RECV_NO_FD.
        int sp[2] = { -1, -1 };
        CHECK("W4a: socketpair(AF_UNIX, SOCK_DGRAM) succeeds",
              socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) == 0);
        if (sp[0] >= 0 && sp[1] >= 0) {
            ssize_t sent = send(sp[0], &req, sizeof req, 0);
            XlProtoReq got;
            int gotFD = -1;
            int rr = xl_proto_recv_req(sp[1], &got, &gotFD);
            CHECK("W4b: datagram without SCM_RIGHTS refused with XL_RECV_NO_FD",
                  sent == (ssize_t)sizeof(req) && rr == XL_RECV_NO_FD && gotFD == -1);
            // Send with SCM_RIGHTS and verify exact round-trip + CLOEXEC.
            int airFD = make_air_file(base, "proto-ok", "OK");
            CHECK("W4c: SCM_RIGHTS request round-trips with FD_CLOEXEC",
                  airFD >= 0 && xl_proto_send_req(sp[0], &req, airFD) == 0 &&
                  xl_proto_recv_req(sp[1], &got, &gotFD) == XL_RECV_OK &&
                  gotFD >= 0 && (fcntl(gotFD, F_GETFD, 0) & FD_CLOEXEC) != 0 &&
                  strcmp(got.sha, req.sha) == 0 && strcmp(got.name, "main0") == 0);
            if (airFD >= 0) close(airFD);
            if (gotFD >= 0) close(gotFD);
            close(sp[0]); close(sp[1]);
        }

        // uid=88-first ordering on a real directory containing 0/, 501/, 88/.
        char uidRoot[600], d0[620], d88[620], d501[620];
        snprintf(uidRoot, sizeof uidRoot, "%s/uids", base);
        snprintf(d0, sizeof d0, "%s/0", uidRoot);
        snprintf(d88, sizeof d88, "%s/88", uidRoot);
        snprintf(d501, sizeof d501, "%s/501", uidRoot);
        mkdir(uidRoot, 0700); mkdir(d0, 0700); mkdir(d501, 0700); mkdir(d88, 0700);
        DIR *ud = opendir(uidRoot);
        XlUidPriority prio;
        xl_uid_priority_reset(&prio);
        uint32_t order[8] = { 0 };
        size_t nOrder = 0;
        if (ud) {
            if (xl_uid_try_priority(&prio)) {
                int pfd = openat(dirfd(ud), "88", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (pfd >= 0) {
                    close(pfd);
                    xl_uid_mark_priority_visited(&prio);
                    order[nOrder++] = 88u;
                }
            }
            struct dirent *de;
            while ((de = readdir(ud)) != NULL && nOrder < 8) {
                if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
                uint32_t u = (uint32_t)strtoul(de->d_name, NULL, 10);
                if (xl_uid_skip_in_readdir(&prio, u)) continue;
                order[nOrder++] = u;
            }
            closedir(ud);
        }
        CHECK("W5: uid=88 is scanned first and never duplicated during readdir",
              nOrder == 3 && order[0] == 88u && order[1] != 88u && order[2] != 88u &&
              order[1] != order[2]);

        // Real worker-pool lifecycle over socketpair + posix_spawn against fake_worker_main.
        XlPool pool;
        const char *poolKey = "0123456789abcdef";
        CHECK("W6: xl_pool_start spawns persistent worker",
              xl_pool_start_c(&pool, argv[0], "/dev/null", poolKey, 1, 1) == 1 &&
              pool.n == 1 && pool.w[0].pid > 0 && xl_pool_idle_c(&pool) == 1);

        if (pool.n == 1) {
            pid_t firstPid = pool.w[0].pid;
            TestDoneRec rec;
            memset(&rec, 0, sizeof rec);

            // (a) Normal request reuses same worker PID.
            char shaA[65]; make_sha(shaA, 0x201);
            int fdA = make_air_file(base, "req-ok", "OK");
            CHECK("W7a: submit normal request succeeds",
                  fdA >= 0 && xl_pool_submit_c(&pool, fdA, shaA, "fragA", 88u) == 1 &&
                  xl_pool_has_inflight_c(&pool, shaA) == 1);
            for (int i = 0; i < 40 && !xl_pool_idle_c(&pool); i++)
                (void)xl_pool_reap(&pool, on_test_pool_done, &rec, 0.05);
            CHECK("W7b: normal request completes OK and keeps persistent worker alive",
                  rec.count == 1 && rec.lastRc == XL_RC_OK && rec.lastUid == 88u &&
                  strcmp(rec.lastSha, shaA) == 0 && pool.w[0].pid == firstPid &&
                  pool.w[0].served == 1u);

            // (b) Live worker rejects engine=2 and missing SCM_RIGHTS without dying.
            {
                XlProtoReq v4r;
                xl_proto_make_req(&v4r, 2u, shaA, "fragA", 88u, 1);
                int fdV4 = make_air_file(base, "req-v4", "OK");
                int sent = (fdV4 >= 0) ? xl_proto_send_req(pool.w[0].sock, &v4r, fdV4) : -1;
                if (fdV4 >= 0) close(fdV4);
                XlProtoRep rep = { -1, 0 };
                int rr = -2;
                for (int i = 0; i < 40 && rr == -2; i++) {
                    rr = xl_proto_recv_rep(pool.w[0].sock, &rep);
                    if (rr == -2) usleep(5000);
                }
                CHECK("W7c: live worker refuses engine=2 with XL_RC_UNAVAILABLE and stays alive",
                      sent == 0 && rr == 1 && rep.rc == XL_RC_UNAVAILABLE);

                ssize_t rawSent = send(pool.w[0].sock, &req, sizeof req, 0);
                rr = -2;
                for (int i = 0; i < 40 && rr == -2; i++) {
                    rr = xl_proto_recv_rep(pool.w[0].sock, &rep);
                    if (rr == -2) usleep(5000);
                }
                CHECK("W7d: live worker refuses absent SCM_RIGHTS with XL_RC_INVALID",
                      rawSent == (ssize_t)sizeof(req) && rr == 1 && rep.rc == XL_RC_INVALID &&
                      pool.w[0].pid == firstPid);
            }

            // (c) Worker death mid-request -> respawn -> requeued ONCE -> succeeds on retry.
            char flagPath[640], payloadOnce[700];
            snprintf(flagPath, sizeof flagPath, "%s/crash-once.flag", base);
            snprintf(payloadOnce, sizeof payloadOnce, "CRASH_ONCE:%s", flagPath);
            char shaB[65]; make_sha(shaB, 0x202);
            int fdB = make_air_file(base, "req-crash-once", payloadOnce);
            memset(&rec, 0, sizeof rec);
            CHECK("W8a: submit crash-once request",
                  fdB >= 0 && xl_pool_submit_c(&pool, fdB, shaB, "fragB", 88u) == 1);
            for (int i = 0; i < 80 && !xl_pool_idle_c(&pool); i++)
                (void)xl_pool_reap(&pool, on_test_pool_done, &rec, 0.05);
            CHECK("W8b: single worker crash respawns and succeeds on one requeue",
                  rec.count == 1 && rec.lastRc == XL_RC_OK && strcmp(rec.lastSha, shaB) == 0 &&
                  pool.w[0].pid > 0 && pool.w[0].pid != firstPid);
            (void)unlink(flagPath);

            // (d) Persistent crash -> requeued once -> second death reports XL_RC_TIMEOUT (.crash).
            pid_t beforePoison = pool.w[0].pid;
            char shaC[65]; make_sha(shaC, 0x203);
            int fdC = make_air_file(base, "req-crash-always", "CRASH_ALWAYS");
            memset(&rec, 0, sizeof rec);
            CHECK("W9a: submit poison crash-always request",
                  fdC >= 0 && xl_pool_submit_c(&pool, fdC, shaC, "fragC", 501u) == 1);
            for (int i = 0; i < 80 && !xl_pool_idle_c(&pool); i++)
                (void)xl_pool_reap(&pool, on_test_pool_done, &rec, 0.05);
            CHECK("W9b: second crash terminates retry loop with XL_RC_TIMEOUT (.crash) and respawns",
                  rec.count == 1 && rec.lastRc == XL_RC_TIMEOUT && rec.lastUid == 501u &&
                  strcmp(rec.lastSha, shaC) == 0 &&
                  pool.w[0].pid > 0 && pool.w[0].pid != beforePoison);

            // (e) Timeout -> SIGKILL + respawn + XL_RC_TIMEOUT.
            pid_t beforeHang = pool.w[0].pid;
            char shaD[65]; make_sha(shaD, 0x204);
            int fdD = make_air_file(base, "req-hang", "HANG");
            memset(&rec, 0, sizeof rec);
            CHECK("W10a: submit hanging request (1s timeout)",
                  fdD >= 0 && xl_pool_submit_c(&pool, fdD, shaD, "fragD", 88u) == 1);
            for (int i = 0; i < 60 && !xl_pool_idle_c(&pool); i++)
                (void)xl_pool_reap(&pool, on_test_pool_done, &rec, 0.05);
            CHECK("W10b: hanging worker is SIGKILLed on deadline, respawned, and reported XL_RC_TIMEOUT",
                  rec.count == 1 && rec.lastRc == XL_RC_TIMEOUT &&
                  pool.w[0].pid > 0 && pool.w[0].pid != beforeHang);

            // (f) 64-request recycle replaces worker PID cleanly.
            pid_t before64 = pool.w[0].pid;
            int ok64 = 1;
            for (int r = 0; r < (int)XL_POOL_MAX_REQS_PER_WORKER; r++) {
                char shaR[65]; make_sha(shaR, 0x300 + r);
                int fdR = make_air_file(base, "req-64", "OK");
                memset(&rec, 0, sizeof rec);
                if (fdR < 0 || !xl_pool_submit_c(&pool, fdR, shaR, "fragR", 88u)) {
                    if (fdR >= 0) close(fdR);
                    ok64 = 0; break;
                }
                for (int i = 0; i < 40 && !xl_pool_idle_c(&pool); i++)
                    (void)xl_pool_reap(&pool, on_test_pool_done, &rec, 0.05);
                if (rec.count != 1 || rec.lastRc != XL_RC_OK) { ok64 = 0; break; }
            }
            CHECK("W11: 64 requests complete OK and recycle worker to a fresh PID",
                  ok64 && pool.w[0].pid > 0 && pool.w[0].pid != before64 && pool.w[0].served == 0u);

#ifdef __linux__
            // (g) RSS > 1 GiB triggers worker recycle after reply.
            pid_t beforeRss = pool.w[0].pid;
            g_fake_rss_bytes = XL_POOL_RSS_LIMIT_BYTES + 4096ull;
            char shaE[65]; make_sha(shaE, 0x400);
            int fdE = make_air_file(base, "req-rss", "OK");
            memset(&rec, 0, sizeof rec);
            CHECK("W12a: submit request with simulated RSS > 1 GiB",
                  fdE >= 0 && xl_pool_submit_c(&pool, fdE, shaE, "fragE", 88u) == 1);
            for (int i = 0; i < 40 && !xl_pool_idle_c(&pool); i++)
                (void)xl_pool_reap(&pool, on_test_pool_done, &rec, 0.05);
            g_fake_rss_bytes = 0;
            CHECK("W12b: RSS > 1 GiB recycles worker PID cleanly",
                  rec.count == 1 && rec.lastRc == XL_RC_OK &&
                  pool.w[0].pid > 0 && pool.w[0].pid != beforeRss);
#endif
            xl_pool_stop(&pool);
            CHECK("W13: xl_pool_stop cleans up all workers", pool.n == 0 && pool.kq == -1);
        }
        (void)rmdir(d0); (void)rmdir(d88); (void)rmdir(d501); (void)rmdir(uidRoot);
    }

    // 7. Single-retry grace state machine (.inflight -> .retry -> .crash)
    {
        int bad = 0;
        for (int m = 0; m < 32; m++) {
            const int crash = m & 1, fail = (m >> 1) & 1, infl = (m >> 2) & 1, alive = (m >> 3) & 1, retry = (m >> 4) & 1;
            int want;
            if (crash) want = RDNA4X_PL_SKIP_CRASH;
            else if (infl && alive) want = RDNA4X_PL_SKIP_LIVE;
            else if (infl && !alive && !retry) want = RDNA4X_PL_RETRY_ONCE;
            else if (infl && !alive && retry) want = RDNA4X_PL_PROMOTE_THEN_SKIP;
            else if (fail) want = RDNA4X_PL_SKIP_FAIL;
            else want = RDNA4X_PL_TRANSLATE;
            if (rdna4x_plan(crash, fail, infl, alive, retry) != want) bad++;
        }
        CHECK("R1: rdna4x_plan matches all 32 state combinations", bad == 0);

        char rdir[640];
        snprintf(rdir, sizeof rdir, "%s/retry-sm", base);
        mkdir(rdir, 0700);
        char sha1[65], sha2[65], sha3[65];
        make_sha(sha1, 0x501); make_sha(sha2, 0x502); make_sha(sha3, 0x503);

        // Obtain a guaranteed-dead PID by forking and reaping a child.
        pid_t dead = fork();
        if (dead == 0) _exit(0);
        int stt = 0;
        waitpid(dead, &stt, 0);
        char pInfl[RDNA4X_PATH_MAX], pRetry[RDNA4X_PATH_MAX], pCrash[RDNA4X_PATH_MAX];
        char pidTxt[32];
        snprintf(pidTxt, sizeof pidTxt, "%d\n", (int)dead);

        // 1st dead .inflight without .retry -> RDNA4X_PL_RETRY_ONCE (moves to .retry, no .crash).
        rdna4x_file_path(pInfl, sizeof pInfl, rdir, sha1, RDNA4X_EXT_INFLIGHT);
        rdna4x_file_path(pRetry, sizeof pRetry, rdir, sha1, RDNA4X_EXT_RETRY);
        rdna4x_file_path(pCrash, sizeof pCrash, rdir, sha1, RDNA4X_EXT_CRASH);
        FILE *mf = fopen(pInfl, "wb"); if (mf) { fputs(pidTxt, mf); fclose(mf); }
        CHECK("R2: 1st dead .inflight without .retry returns RETRY_ONCE and moves to .retry",
              rdna4x_probe(rdir, sha1) == RDNA4X_PL_RETRY_ONCE &&
              !rdna4x_exists(pInfl) && rdna4x_exists(pRetry) && !rdna4x_exists(pCrash));
        // Clean retry removes .retry and returns to TRANSLATE.
        CHECK("R3: clean retry creates/removes .inflight and clears .retry",
              rdna4x_marker_create(rdir, sha1) == 0 &&
              (rdna4x_marker_remove(rdir, sha1), rdna4x_retry_remove(rdir, sha1), 1) &&
              !rdna4x_exists(pInfl) && !rdna4x_exists(pRetry) && rdna4x_probe(rdir, sha1) == RDNA4X_PL_TRANSLATE);

        // 2nd dead .inflight WITH .retry -> RDNA4X_PL_PROMOTE_THEN_SKIP (.crash created, .retry + .inflight removed).
        mf = fopen(pRetry, "wb"); if (mf) { fputs(pidTxt, mf); fclose(mf); }
        mf = fopen(pInfl, "wb"); if (mf) { fputs(pidTxt, mf); fclose(mf); }
        CHECK("R4: dead .inflight with .retry promotes to .crash and removes .retry",
              rdna4x_probe(rdir, sha1) == RDNA4X_PL_PROMOTE_THEN_SKIP &&
              rdna4x_exists(pCrash) && !rdna4x_exists(pInfl) && !rdna4x_exists(pRetry));
        CHECK("R5: subsequent probe with .crash stays SKIP_CRASH",
              rdna4x_probe(rdir, sha1) == RDNA4X_PL_SKIP_CRASH);

        // Sweep: sha2 (1st death -> .retry, not counted), sha3 (live -> kept), plus sha1_b (2nd death -> .crash, counted).
        char sha4[65]; make_sha(sha4, 0x504);
        char p2i[RDNA4X_PATH_MAX], p2r[RDNA4X_PATH_MAX], p2c[RDNA4X_PATH_MAX];
        char p4i[RDNA4X_PATH_MAX], p4r[RDNA4X_PATH_MAX], p4c[RDNA4X_PATH_MAX];
        char p3i[RDNA4X_PATH_MAX];
        rdna4x_file_path(p2i, sizeof p2i, rdir, sha2, RDNA4X_EXT_INFLIGHT);
        rdna4x_file_path(p2r, sizeof p2r, rdir, sha2, RDNA4X_EXT_RETRY);
        rdna4x_file_path(p2c, sizeof p2c, rdir, sha2, RDNA4X_EXT_CRASH);
        rdna4x_file_path(p4i, sizeof p4i, rdir, sha4, RDNA4X_EXT_INFLIGHT);
        rdna4x_file_path(p4r, sizeof p4r, rdir, sha4, RDNA4X_EXT_RETRY);
        rdna4x_file_path(p4c, sizeof p4c, rdir, sha4, RDNA4X_EXT_CRASH);
        rdna4x_file_path(p3i, sizeof p3i, rdir, sha3, RDNA4X_EXT_INFLIGHT);
        mf = fopen(p2i, "wb"); if (mf) { fputs(pidTxt, mf); fclose(mf); }
        mf = fopen(p4r, "wb"); if (mf) { fputs(pidTxt, mf); fclose(mf); }
        mf = fopen(p4i, "wb"); if (mf) { fputs(pidTxt, mf); fclose(mf); }
        CHECK("R6a: create live marker for sweep", rdna4x_marker_create(rdir, sha3) == 0);
        CHECK("R6b: sweep moves 1st-death to .retry, promotes 2nd-death to .crash, preserves live marker",
              rdna4x_sweep(rdir) == 1 &&
              rdna4x_exists(p2r) && !rdna4x_exists(p2i) && !rdna4x_exists(p2c) &&
              rdna4x_exists(p4c) && !rdna4x_exists(p4i) && !rdna4x_exists(p4r) &&
              rdna4x_exists(p3i));
        rdna4x_marker_remove(rdir, sha3);
        (void)unlink(pCrash); (void)unlink(p2r); (void)unlink(p4c); (void)rmdir(rdir);
    }

    // 8. Atomic link() marker exclusivity, unique-temp atomic write, and O(n log n) trim coalescing.
    {
        char adir[640];
        snprintf(adir, sizeof adir, "%s/atomic-trim", base);
        mkdir(adir, 0700);
        char shA[65], shB[65], shC[65];
        make_sha(shA, 0x601); make_sha(shB, 0x602); make_sha(shC, 0x603);

        /* Atomic marker creation: 1st succeeds with PID content; 2nd returns 1 (EEXIST). */
        CHECK("A1: marker_create succeeds once and refuses duplicate with 1",
              rdna4x_marker_create(adir, shA) == 0 && rdna4x_marker_create(adir, shA) == 1);
        char pA[RDNA4X_PATH_MAX];
        rdna4x_file_path(pA, sizeof pA, adir, shA, RDNA4X_EXT_INFLIGHT);
        CHECK("A2: marker contains live current PID",
              rdna4x_marker_pid(pA) == (long)getpid());
        rdna4x_marker_remove(adir, shA);

        /* Atomic write + O(n log n) trim coalescing (.spv + .meta.json counted together, oldest evicted first). */
        char pBs[RDNA4X_PATH_MAX], pBm[RDNA4X_PATH_MAX], pCs[RDNA4X_PATH_MAX], pCm[RDNA4X_PATH_MAX];
        rdna4x_file_path(pBs, sizeof pBs, adir, shB, RDNA4X_EXT_SPV);
        rdna4x_file_path(pBm, sizeof pBm, adir, shB, RDNA4X_EXT_META);
        rdna4x_file_path(pCs, sizeof pCs, adir, shC, RDNA4X_EXT_SPV);
        rdna4x_file_path(pCm, sizeof pCm, adir, shC, RDNA4X_EXT_META);
        uint8_t blob[512];
        memset(blob, 0xAB, sizeof blob);
        CHECK("A3: write_atomic creates spv+meta pairs",
              rdna4x_write_atomic(pBs, blob, sizeof blob) == 0 &&
              rdna4x_write_atomic(pBm, "{\"v\":1}", 7) == 0 &&
              rdna4x_write_atomic(pCs, blob, sizeof blob) == 0 &&
              rdna4x_write_atomic(pCm, "{\"v\":2}", 7) == 0);
        struct timeval oldTv[2] = { { 1000000, 0 }, { 1000000, 0 } };
        struct timeval newTv[2] = { { 2000000, 0 }, { 2000000, 0 } };
        (void)utimes(pBs, oldTv); (void)utimes(pBm, oldTv);
        (void)utimes(pCs, newTv); (void)utimes(pCm, newTv);
        size_t trimmed = rdna4x_trim_dir(adir, 700u); /* 80% target = 560 B: 1038 B evicts oldest 519 B, leaves 519 B */
        CHECK("A4: trim_dir coalesces per-SHA bytes and evicts oldest entry completely",
              trimmed == 1u && !rdna4x_exists(pBs) && !rdna4x_exists(pBm) &&
              rdna4x_exists(pCs) && rdna4x_exists(pCm));
        (void)unlink(pCs); (void)unlink(pCm); (void)rmdir(adir);
    }

    // Cleanup temp fixture
    unlink(symtmp); unlink(blocker);
    printf("test-xlate-fallback: %d checks, %d failed\n", g_runs, g_fails);
    return g_fails ? 1 : 0;
}
