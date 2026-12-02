// garnet_shaders.m - GarnetMetal modular compilation unit.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#if !defined(GARNET_SHADER_REQUEST_CAPTURE_ONLY)
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#ifndef GARNET_SHADERS_INTERNAL_H
#include "garnet_shaders_internal.h"
#include "garnet_dumpacl.h"
#include "garnet_cienv.h"
#endif
#include "garnet_xlate_inflight.h"
#endif

#if !defined(GARNET_SHADER_REQUEST_CAPTURE_ONLY)
// ---------------------------------------------------------------------------------------------------------------
// AIR dump for the pipeline-creation overrides (cache miss -> /private/tmp/garnet-xlate/<sha256>.air).
// ---------------------------------------------------------------------------------------------------------------
GARNET_INTERNAL NSString *rdna4_sha256hex(NSData *d) {
    unsigned char h[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(d.bytes, (CC_LONG)d.length, h);
    static const char hex[] = "0123456789abcdef";
    char buf[CC_SHA256_DIGEST_LENGTH * 2];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        buf[i * 2] = hex[h[i] >> 4];
        buf[i * 2 + 1] = hex[h[i] & 0x0Fu];
    }
    return [[NSString alloc] initWithBytes:buf length:sizeof buf encoding:NSASCIIStringEncoding];
}

static char rdna4_fn_sha_assoc_key;

GARNET_INTERNAL NSString *rdna4_fn_air_sha(id fn) {
    if (!fn) return nil;
    id cached = objc_getAssociatedObject(fn, &rdna4_fn_sha_assoc_key);
    if (cached) {
        return [cached isKindOfClass:[NSString class]] ? (NSString *)cached : nil;
    }
    NSData *bc = rdna4_fn_bitcode_data(fn);
    if (!bc.length) return nil;
    NSString *sha = rdna4_sha256hex(bc);
    if (sha.length == 64u) {
        objc_setAssociatedObject(fn, &rdna4_fn_sha_assoc_key, sha, OBJC_ASSOCIATION_COPY_NONATOMIC);
    }
    return sha;
}

// ---------------------------------------------------------------------------------------------------------------
// Function AIR extraction with lazy, thread-safe OpenGL GLCoreIR / GLESIR -> LLVM AIR bridge.
// Standard Metal bitcode (LLVM BC / wrapper / MTLB magic, or bitcodeType == 0) returns immediately.
// ---------------------------------------------------------------------------------------------------------------
typedef struct {
    int attempted;
    int ready;
    uint32_t llvm_ver;
    void *llvm_h;
    void *plugin_h;
    garnet_glir_ops_t ops;
} rdna4_glir_slot_t;

static pthread_mutex_t rdna4_glir_mu = PTHREAD_MUTEX_INITIALIZER;
static rdna4_glir_slot_t rdna4_glir_slots[2];   // [0] = GLCoreIR (type 1), [1] = GLESIR (type 2)
static char rdna4_glir_air_assoc_key;
static char rdna4_glir_refl_assoc_key;

static uint32_t rdna4_fn_bitcode_type(id fn) {
    if (!fn) return GARNET_BITCODE_TYPE_AIR;
    SEL sel = sel_registerName("bitcodeType");
    if (![fn respondsToSelector:sel]) return GARNET_BITCODE_TYPE_AIR;
    Method m = class_getInstanceMethod(object_getClass(fn), sel);
    if (!m) return GARNET_BITCODE_TYPE_AIR;
    char enc[16] = "";
    method_getReturnType(m, enc, sizeof enc);
    const char *e = enc;
    while (*e == 'r' || *e == 'n' || *e == 'N' || *e == 'o' || *e == 'O' || *e == 'R' || *e == 'V') e++;
    switch (*e) {
        case 'C': return (uint32_t)((unsigned char (*)(id, SEL))objc_msgSend)(fn, sel);
        case 'c': {
            signed char v = ((signed char (*)(id, SEL))objc_msgSend)(fn, sel);
            return v >= 0 ? (uint32_t)v : UINT32_MAX;
        }
        case 'B': return ((BOOL (*)(id, SEL))objc_msgSend)(fn, sel) ? 1u : 0u;
        case 'S': return (uint32_t)((unsigned short (*)(id, SEL))objc_msgSend)(fn, sel);
        case 's': {
            short v = ((short (*)(id, SEL))objc_msgSend)(fn, sel);
            return v >= 0 ? (uint32_t)v : UINT32_MAX;
        }
        case 'I': return ((unsigned int (*)(id, SEL))objc_msgSend)(fn, sel);
        case 'i': {
            int v = ((int (*)(id, SEL))objc_msgSend)(fn, sel);
            return v >= 0 ? (uint32_t)v : UINT32_MAX;
        }
        case 'Q': case 'L': {
            unsigned long long v = ((unsigned long long (*)(id, SEL))objc_msgSend)(fn, sel);
            return v <= UINT32_MAX ? (uint32_t)v : UINT32_MAX;
        }
        case 'q': case 'l': {
            long long v = ((long long (*)(id, SEL))objc_msgSend)(fn, sel);
            return (v >= 0 && v <= (long long)UINT32_MAX) ? (uint32_t)v : UINT32_MAX;
        }
        default:
            return UINT32_MAX;
    }
}

GARNET_INTERNAL BOOL rdna4_fn_is_glir(id fn) {
    const uint32_t bt = rdna4_fn_bitcode_type(fn);
    return (bt == GARNET_BITCODE_TYPE_GLCOREIR || bt == GARNET_BITCODE_TYPE_GLESIR) ? YES : NO;
}

GARNET_INTERNAL NSData *rdna4_fn_bitcode_data(id fn) {
    if (!fn) return nil;
    SEL bcSel = sel_registerName("bitcodeData");
    if (![fn respondsToSelector:bcSel]) return nil;
    __attribute__((objc_precise_lifetime)) NSData *raw = nil;
    id rawObj = ((id (*)(id, SEL))objc_msgSend)(fn, bcSel);
    if (![rawObj isKindOfClass:[NSData class]]) return nil;
    raw = (NSData *)rawObj;
    const size_t rawLen = raw.length;
    if (!rawLen) return raw;
    const void *rawBytes = raw.bytes;

    // Fast path: standard Metal AIR / LLVM bitcode / MTLB needs zero bridging or locking.
    if (garnet_glir_has_standard_air_magic(rawBytes, rawLen)) return raw;

    id cached = objc_getAssociatedObject(fn, &rdna4_glir_air_assoc_key);
    if (cached) {
        return [cached isKindOfClass:[NSData class]] ? (NSData *)cached : raw;
    }

    const uint32_t bcType = rdna4_fn_bitcode_type(fn);
    if (bcType == GARNET_BITCODE_TYPE_AIR) return raw;

    __attribute__((objc_precise_lifetime)) NSData *plugin = nil;
    SEL plugSel = sel_registerName("pluginData");
    if ([fn respondsToSelector:plugSel]) {
        id pObj = ((id (*)(id, SEL))objc_msgSend)(fn, plugSel);
        if ([pObj isKindOfClass:[NSData class]]) plugin = (NSData *)pObj;
    }
    const void *plugBytes = plugin.length ? plugin.bytes : NULL;
    const size_t plugLen = plugin.length;
    const int disabled = garnet_glir_is_disabled(garnet_getenv("GARNET_NO_GLIR_BRIDGE", NULL));

    const garnet_glir_action_t action =
        garnet_glir_classify(rawBytes, rawLen, bcType, plugBytes, plugLen, disabled);
    switch (action) {
        case GARNET_GLIR_ACTION_PASSTHROUGH:
            return raw;
        case GARNET_GLIR_ACTION_DISABLED:
            RDNA4_ONCE_WARN("glir-bridge: disabled via GARNET_NO_GLIR_BRIDGE; passing raw bitcodeType=%u (%lu B)",
                            bcType, (unsigned long)rawLen);
            objc_setAssociatedObject(fn, &rdna4_glir_air_assoc_key, [NSNull null], OBJC_ASSOCIATION_RETAIN);
            return raw;
        case GARNET_GLIR_ACTION_REJECT_NO_PLUGIN:
            RDNA4_ONCE_WARN("glir-bridge: refusing GLIR bitcodeType=%u without pluginData (%lu B); failing closed",
                            bcType, (unsigned long)rawLen);
            objc_setAssociatedObject(fn, &rdna4_glir_air_assoc_key, [NSNull null], OBJC_ASSOCIATION_RETAIN);
            return raw;
        case GARNET_GLIR_ACTION_REJECT_OVERSIZED:
            RDNA4_ONCE_WARN("glir-bridge: refusing oversized GLIR bitcodeType=%u (%lu B, plugin %lu B); failing closed",
                            bcType, (unsigned long)rawLen, (unsigned long)plugLen);
            objc_setAssociatedObject(fn, &rdna4_glir_air_assoc_key, [NSNull null], OBJC_ASSOCIATION_RETAIN);
            return raw;
        case GARNET_GLIR_ACTION_REJECT_UNKNOWN_TYPE:
            RDNA4_ONCE_WARN("glir-bridge: unrecognized bitcodeType=%u (%lu B); failing closed",
                            bcType, (unsigned long)rawLen);
            objc_setAssociatedObject(fn, &rdna4_glir_air_assoc_key, [NSNull null], OBJC_ASSOCIATION_RETAIN);
            return raw;
        case GARNET_GLIR_ACTION_BRIDGE_GLCORE:
        case GARNET_GLIR_ACTION_BRIDGE_GLES:
            break;
    }

    int devVer = 0;
    SEL devSel = sel_registerName("device");
    id dev = [fn respondsToSelector:devSel] ? ((id (*)(id, SEL))objc_msgSend)(fn, devSel) : nil;
    SEL verSel = sel_registerName("llvmVersion");
    if (dev && [dev respondsToSelector:verSel]) {
        devVer = ((int (*)(id, SEL))objc_msgSend)(dev, verSel);
    }
    __attribute__((objc_precise_lifetime)) NSString *fnNameNS =
        [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    const char *fnName = fnNameNS.UTF8String ?: "?";
    const size_t slotIdx = (action == GARNET_GLIR_ACTION_BRIDGE_GLES) ? 1u : 0u;

    pthread_mutex_lock(&rdna4_glir_mu);
    cached = objc_getAssociatedObject(fn, &rdna4_glir_air_assoc_key);
    if (cached) {
        pthread_mutex_unlock(&rdna4_glir_mu);
        return [cached isKindOfClass:[NSData class]] ? (NSData *)cached : raw;
    }

    rdna4_glir_slot_t *slot = &rdna4_glir_slots[slotIdx];
    if (!slot->attempted) {
        slot->attempted = 1;
        uint32_t vers[2] = { 0u, 0u };
        const size_t nvers = garnet_glir_candidate_versions(devVer, vers);
        char lastErr[256] = "no candidate LLVM version";
        for (size_t i = 0; i < nvers; i++) {
            char llvmPath[GARNET_GLIR_PATH_MAX];
            char plugPath[GARNET_GLIR_PATH_MAX];
            if (garnet_glir_format_paths(vers[i], bcType, llvmPath, sizeof llvmPath,
                                         plugPath, sizeof plugPath) != 0)
                continue;
            void *lh = NULL, *ph = NULL;
            garnet_glir_ops_t ops;
            if (garnet_glir_load_pair(llvmPath, plugPath, &lh, &ph, &ops, lastErr, sizeof lastErr) == 0) {
                ops.ogl_init();
                slot->llvm_ver = vers[i];
                slot->llvm_h = lh;
                slot->plugin_h = ph;
                slot->ops = ops;
                slot->ready = 1;
                RDNA4LOG_KEY("glir-bridge: loaded %s + %s (LLVM %u)", llvmPath, plugPath, vers[i]);
                break;
            }
        }
        if (!slot->ready) {
            RDNA4_ONCE_WARN("glir-bridge: unavailable for bitcodeType=%u (%s); failing closed",
                            bcType, lastErr);
        }
    }

    if (!slot->ready) {
        objc_setAssociatedObject(fn, &rdna4_glir_air_assoc_key, [NSNull null], OBJC_ASSOCIATION_RETAIN);
        pthread_mutex_unlock(&rdna4_glir_mu);
        return raw;
    }

    uint8_t *outBuf = NULL;
    size_t outLen = 0u;
    const garnet_glir_lower_rc_t rc = garnet_glir_lower_with_ops(
        &slot->ops, rawBytes, rawLen, plugBytes, plugLen, &outBuf, &outLen);
    if (rc == GARNET_GLIR_LOWER_OK && outBuf && outLen) {
        NSData *air = [NSData dataWithBytesNoCopy:outBuf length:outLen freeWhenDone:YES];
        if (air) {
            objc_setAssociatedObject(fn, &rdna4_glir_air_assoc_key, air, OBJC_ASSOCIATION_RETAIN);
            pthread_mutex_unlock(&rdna4_glir_mu);
            RDNA4LOG("glir-bridge: lowered '%s' (type=%u, %lu B + %lu B plugin -> %lu B AIR)",
                     fnName, bcType, (unsigned long)rawLen, (unsigned long)plugLen, (unsigned long)outLen);
            return air;
        }
        free(outBuf);
    }

    objc_setAssociatedObject(fn, &rdna4_glir_air_assoc_key, [NSNull null], OBJC_ASSOCIATION_RETAIN);
    pthread_mutex_unlock(&rdna4_glir_mu);
    RDNA4_ONCE_WARN("glir-bridge: lowering failed for '%s' (type=%u, %lu B + %lu B plugin): %s; failing closed",
                    fnName, bcType, (unsigned long)rawLen, (unsigned long)plugLen,
                    garnet_glir_lower_rc_name(rc));
    return raw;
}

// RDNA4_ONCE: one log line per call site per process (no-op stubs are called thousands of times a second by the compositor; moved up in build 6 for the dump helpers)
// Bundle 9 (app crash study item 1): runs when Metal loads this bundle.  Core Image reflects a CIKL string kernel through [device newLibraryWithSource:] and asks the stitchable function
// for its arguments; that goes to -[_MTLDevice compiler] (nil here), the argument list stays empty and CIKernelReflection::consolidate faults (Preview, Adjust Color).  With the variable
// at 0 Core Image uses its own kernel-language parser instead.  An existing value (even "1") is never overwritten.  A process that calls kernelWithString before any Metal device exists
// has already read the flag: the arm script's `launchctl setenv` is the backstop for that.
__attribute__((constructor)) static void rdna4_cienv_ctor(void) {
    int r = rdna4ce_apply((rdna4ce_getenv_fn)getenv, setenv);
    if (r == RDNA4CE_SET) RDNA4_ONCE("cienv: set " RDNA4CE_VAR "=" RDNA4CE_VALUE " (Core Image takes its kernel-language parser, not the nil [device compiler])");
    else if (r == RDNA4CE_ALREADY_SET) RDNA4_ONCE("cienv: " RDNA4CE_VAR " is already set in this process (=%s); left alone", getenv(RDNA4CE_VAR));
    else RDNA4_ONCE_WARN("cienv: setenv " RDNA4CE_VAR " failed (errno %d)", errno);
}
// Dump root is /private/tmp/garnet-xlate (sticky 01777 parent, rdna4g_dumproot_ok) and each uid dumps into /private/tmp/garnet-xlate/<euid> (0700, a
// real directory owned by the caller, rdna4g_dumpdir_ok). No chmod ever follows a symlink; any failed check skips the dump (and says so once per reason in the log). The translate daemon's
// account is granted list+search on the subdirectory by an ACL entry on the open directory descriptor (garnet_dumpacl.h); a failed grant is logged and the dump still happens.
GARNET_INTERNAL int rdna4_dump_dir_ready(char *sub, size_t subn) {
    if (!rdna4_sb_can_stat(RDNA4G_DUMP_DIR) || !rdna4_sb_can_write(RDNA4G_DUMP_DIR)) {
        RDNA4_ONCE("dump: " RDNA4G_DUMP_DIR " is blocked by sandbox: skipped");
        return 0;
    }
    (void)mkdir(RDNA4G_DUMP_DIR, RDNA4G_DUMP_ROOT_MODE);
    struct stat rs; memset(&rs, 0, sizeof rs);
    int rrc = lstat(RDNA4G_DUMP_DIR, &rs);
    if (rrc == 0 && rdna4g_dumproot_needs_fix((uint32_t)rs.st_uid, (uint32_t)geteuid(), (uint32_t)rs.st_mode) && S_ISDIR(rs.st_mode) && !S_ISLNK(rs.st_mode)) {
        (void)fchmodat(AT_FDCWD, RDNA4G_DUMP_DIR, RDNA4G_DUMP_ROOT_MODE, AT_SYMLINK_NOFOLLOW);   // ours but not sticky-1777 (the parent a pre-build-6 WindowServer made 0700): repaired, never through a link
        rrc = lstat(RDNA4G_DUMP_DIR, &rs);
    }
    if (!rdna4g_dumproot_ok(rrc, S_ISDIR(rs.st_mode), S_ISLNK(rs.st_mode), (uint32_t)rs.st_uid, (uint32_t)rs.st_mode, (uint32_t)geteuid())) {
        RDNA4_ONCE("dump: " RDNA4G_DUMP_DIR " is not usable as the dump parent (lstat rc %d, owner %u, mode %o, caller %u): skipped", rrc, (unsigned)rs.st_uid, (unsigned)(rs.st_mode & 07777), (unsigned)geteuid());
        return 0;
    }
    if (!rdna4g_dumpsub_path(sub, subn, (uint32_t)geteuid())) return 0;
    (void)mkdir(sub, 0700);
    struct stat st; memset(&st, 0, sizeof st);
    const int rc = lstat(sub, &st);
    if (!rdna4g_dumpdir_ok(rc, S_ISDIR(st.st_mode), S_ISLNK(st.st_mode), (uint32_t)st.st_uid, (uint32_t)geteuid())) {
        RDNA4_ONCE("dump: %s is not usable (lstat rc %d, owner %u, caller %u): skipped", sub, rc, (unsigned)st.st_uid, (unsigned)geteuid());
        return 0;
    }
    static _Atomic int aclDone;   // once per process: narrow + grant on a descriptor that is the directory lstat just described
    if (!atomic_load(&aclDone)) {
        const int fd = open(sub, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        struct stat fs; memset(&fs, 0, sizeof fs);
        if (fd < 0 || fstat(fd, &fs) != 0 || fs.st_ino != st.st_ino || fs.st_dev != st.st_dev || (uint32_t)fs.st_uid != (uint32_t)geteuid()) {
            RDNA4LOG("dump: %s changed between the check and the open: skipped", sub);
            if (fd >= 0) close(fd);
            return 0;
        }
        if (rdna4g_dumpdir_needs_narrow((uint32_t)fs.st_mode)) (void)fchmod(fd, 0700);
        const int g = rdna4da_grant_list(fd, (uid_t)RDNA4G_DAEMON_UID);
        RDNA4LOG("dump: per-user directory %s ready (daemon list grant: %s)", sub, g == 1 ? "added" : g == 0 ? "already present" : "FAILED, the translate daemon may not see this directory");
        close(fd);
        atomic_store(&aclDone, 1);
    }
    return 1;
}

// A dump file appears under its final name only when complete and world-readable: written to a ".tmp" name (the daemon only looks at *.air), fchmod'ed 0644, renamed. 1 = written (or already there with this size).
GARNET_INTERNAL int rdna4_dump_write(const char *path, NSData *data) {
    struct stat ex;
    if (lstat(path, &ex) == 0 && S_ISREG(ex.st_mode) && (uint64_t)ex.st_size == (uint64_t)data.length) return 1;
    char tmp[1100];
    if (snprintf(tmp, sizeof tmp, "%s.tmpXXXXXX", path) >= (int)sizeof tmp) { errno = ENAMETOOLONG; return 0; }
    const int fd = mkstemp(tmp);   // O_EXCL: concurrent pipeline threads must not share a temporary inode.
    if (fd < 0) return 0;
    const char *p = data.bytes; size_t left = data.length; int failure = 0;
    while (left) {
        const ssize_t w = write(fd, p, left);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { failure = w == 0 ? EIO : errno; break; }
        p += w; left -= (size_t)w;
    }
    if (!failure && fchmod(fd, 0644) != 0) failure = errno;
    if (close(fd) != 0 && !failure) failure = errno;
    if (failure || rename(tmp, path) != 0) {
        const int savedErrno = failure ? failure : errno;
        (void)unlink(tmp);
        errno = savedErrno;
        return 0;
    }
    return 1;
}

// Dumps one function's bitcodeData; appends the .air path to paths, or a problem note to notes.
GARNET_INTERNAL void rdna4_dump_function(id fn, const char *role, NSMutableArray *paths, NSMutableArray *notes) {
    if (!fn) { [notes addObject:[NSString stringWithFormat:@"%s function is nil", role]]; return; }
    NSData *bc = rdna4_fn_bitcode_data(fn);
    NSString *name = [fn respondsToSelector:@selector(name)] ? [fn name] : @"?";
    NSInteger stage = [fn respondsToSelector:@selector(functionType)] ? (NSInteger)[fn functionType] : -1;
    RDNA4LOG("dump %s function '%s' class %s stage %ld bitcodeData %lu bytes", role,
           name.UTF8String, class_getName(object_getClass(fn)), (long)stage, (unsigned long)bc.length);
    if (!bc.length) { [notes addObject:[NSString stringWithFormat:@"%s '%@': no bitcodeData", role, name]]; return; }
    NSString *sha = rdna4_fn_air_sha(fn) ?: rdna4_sha256hex(bc);
    char sub[64];
    if (!rdna4_dump_dir_ready(sub, sizeof sub)) { [notes addObject:[NSString stringWithFormat:@"%s function: " RDNA4G_DUMP_DIR " or its per-user subdirectory is not usable (a symlink, or owned by someone else): not dumped", role]]; return; }
    NSString *air = [NSString stringWithFormat:@"%s/%@.air", sub, sha];
    NSString *side = [NSString stringWithFormat:@"%s/%@.%s.json", sub, sha, role];
    NSDictionary *meta = @{ @"sha256": sha, @"function": name, @"role": @(role), @"stage": @(stage),
                            @"stageName": stage == 1 ? @"vertex" : stage == 2 ? @"fragment" : stage == 3 ? @"kernel" : @"other",
                            @"bytes": @(bc.length), @"air": air };
    NSData *js = [NSJSONSerialization dataWithJSONObject:meta options:NSJSONWritingPrettyPrinted error:NULL];
    // The daemon starts on the .air, so publish the sidecar first.
    if (!rdna4_dump_write(side.UTF8String, js)) {
        const int savedErrno = errno;
        [notes addObject:[NSString stringWithFormat:@"%s '%@': write to sidecar %s failed (errno %d: %s)", role, name, side.UTF8String, savedErrno, strerror(savedErrno)]];
        return;
    }
    if (!rdna4_dump_write(air.UTF8String, bc)) {
        const int savedErrno = errno;
        [notes addObject:[NSString stringWithFormat:@"%s '%@': write to AIR %s failed (errno %d: %s)", role, name, air.UTF8String, savedErrno, strerror(savedErrno)]];
        return;
    }
    [paths addObject:[NSString stringWithFormat:@"%@ (%s '%@' stage %ld, sidecar %@)", air, role, name, (long)stage, side]];
}

GARNET_INTERNAL NSError *rdna4_dump_pipeline(MTLRenderPipelineDescriptor *d, BOOL vertexMissing, BOOL fragmentMissing) {
    NSMutableArray *paths = [NSMutableArray array], *notes = [NSMutableArray array];
    if (vertexMissing) rdna4_dump_function(d.vertexFunction, "vertex", paths, notes);
    if (fragmentMissing && d.fragmentFunction) rdna4_dump_function(d.fragmentFunction, "fragment", paths, notes);
    NSString *status = paths.count ? @"AIR dumped for offline translation" : @"AIR dump did not produce a file";
    NSString *msg = [NSString stringWithFormat:@"GarnetMetal: pipeline not in spvcache; %@: %@%@",
                     status,
                     [paths componentsJoinedByString:@"; "],
                     notes.count ? [@" | problems: " stringByAppendingString:[notes componentsJoinedByString:@"; "]] : @""];
    RDNA4LOG("%s", msg.UTF8String);
    return rdna4_err(100, msg);
}


#endif // !defined(GARNET_SHADER_REQUEST_CAPTURE_ONLY)
#ifndef RDNA4_SHADER_CAPTURE_FLAG
#define RDNA4_SHADER_CAPTURE_FLAG "/private/tmp/garnet-shader-capture"
#endif
#ifdef GARNET_SHADER_REQUEST_CAPTURE_ONLY
#define rdna4_sb_lstat lstat
#define rdna4_sb_open_ro open
#endif
static int rdna4x_capture_request(NSString *directory, NSString *sha, NSString *name,
    const char *role, NSData *air, NSArray *dependencies) {
    struct stat flag;
    if (rdna4_sb_lstat(RDNA4_SHADER_CAPTURE_FLAG, &flag) || !S_ISREG(flag.st_mode) ||
        (flag.st_uid != 0 && flag.st_uid != geteuid()) || !directory || !sha || !air.length) return 0;
    char requested[65];
    int marker = rdna4_sb_open_ro(RDNA4_SHADER_CAPTURE_FLAG, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (marker < 0) return 0;
    ssize_t count = read(marker, requested, sizeof requested);
    close(marker);
    if (count != (ssize_t)sizeof requested || requested[64] != '\n' ||
        memcmp(requested, sha.UTF8String, 64)) return 0;
    NSString *path = [directory stringByAppendingPathComponent:[sha stringByAppendingString:@".capture.plist"]];
    if (lstat(path.fileSystemRepresentation, &flag) == 0) return 1;
    NSDictionary *request = @{@"sha256": sha, @"function": name, @"role": [NSString stringWithUTF8String:role],
        @"air": air, @"dependencies": dependencies ?: @[]};
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:request
        format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
    if (!data) return -1;
    return rdna4_dump_write(path.fileSystemRepresentation, data) ? 1 : -1;
}
#if !defined(GARNET_SHADER_REQUEST_CAPTURE_ONLY)
// ---------------------------------------------------------------------------------------------------------------
// In-process ABI v4 shader translation (pure-Rust metal2vulkan-air + metal2vulkan, zero libLLVM).
// Sole translator across Garnet, including WindowServer.
//   /private/tmp/garnet-noinproc      exists -> in-process translation OFF for the process (read once)
//   METAL2VULKAN_*                    any such variable in the environment -> OFF
//   GARNET_TEST_INPROC=1              (root + GARNET_ALLOW=1) -> root tool translates in process
//   GARNET_TEST_USERCACHE=<dir>       (root + GARNET_ALLOW=1) -> replaces confstr(_CS_DARWIN_USER_CACHE_DIR)
// ---------------------------------------------------------------------------------------------------------------

extern int sandbox_check(pid_t pid, const char *operation, int type, ...);
GARNET_INTERNAL RDNA4XlateState RDNA4XL = { .mu = PTHREAD_MUTEX_INITIALIZER };
static garnet_xlate_inflight_t rdna4x_inflight = GARNET_XLATE_INFLIGHT_INIT;
static NSMutableSet<NSString *> *rdna4x_logged, *rdna4x_touched;   // guarded by RDNA4XL.mu

// Throttle full-directory cache scans and run them off shader translation threads on a serial background queue.
static void rdna4x_maybe_trim_dir(const char *dir) {
    if (!dir || !dir[0]) return;
    static _Atomic uint32_t trimWrites;
    static _Atomic uint64_t lastTrimNs;
    static _Atomic int trimPending;
    static dispatch_queue_t trimQ;
    static dispatch_once_t trimOnce;
    const uint32_t n = atomic_fetch_add_explicit(&trimWrites, 1u, memory_order_relaxed) + 1u;
    const uint64_t now = rdna4_now();
    const uint64_t prev = atomic_load_explicit(&lastTrimNs, memory_order_relaxed);
    if ((n & 15u) != 0u && prev != 0ull && (now - prev) < 5000000000ULL) return;
    if (atomic_exchange_explicit(&trimPending, 1, memory_order_acq_rel) != 0) return;
    atomic_store_explicit(&lastTrimNs, now, memory_order_relaxed);
    dispatch_once(&trimOnce, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_BACKGROUND, 0);
        trimQ = dispatch_queue_create("org.garnet.xlate-trim", attr);
    });
    char *dirCopy = strdup(dir);
    if (!dirCopy) {
        atomic_store_explicit(&trimPending, 0, memory_order_release);
        return;
    }
    dispatch_async(trimQ, ^{
        (void)rdna4x_trim_dir(dirCopy, RDNA4X_CACHE_CAP);
        free(dirCopy);
        atomic_store_explicit(&trimPending, 0, memory_order_release);
    });
}

static BOOL rdna4x_test_inproc(void) { const char *e = garnet_getenv("GARNET_TEST_INPROC", "RDNA4M_TEST_INPROC"); return rdna4_allow() && e && !strcmp(e, "1"); }
static void rdna4x_gate_read(void) {
    if (__builtin_expect(__atomic_load_n(&RDNA4XL.gateDone, __ATOMIC_ACQUIRE) != 0, 1)) return;
    pthread_mutex_lock(&RDNA4XL.mu);
    if (!RDNA4XL.gateDone) {
        struct stat st; const int rc = rdna4_sb_stat(RDNA4X_KILL_FILE, &st), er = errno;
        const int allowSandboxEperm = rdna4_is_ws() || atomic_load(&rdna4_app_admitted);
        RDNA4XL.killed = rdna4x_killed_from_stat_for_app(rc, er, allowSandboxEperm);
        RDNA4XL.envDirty = rdna4x_env_dirty(*_NSGetEnviron());
        if (RDNA4XL.killed) RDNA4LOG_WARN("inproc: kill file " RDNA4X_KILL_FILE " %s: in-process translation is OFF for this process", rc == 0 ? "exists" : "could not be read (fail closed)");
        if (RDNA4XL.envDirty) RDNA4LOG("inproc: a " RDNA4X_ENV_PREFIX "* variable is set: in-process translation is OFF for this process");
        __atomic_store_n(&RDNA4XL.gateDone, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&RDNA4XL.mu);
}
GARNET_INTERNAL BOOL rdna4x_active(void) {
    rdna4x_gate_read();
    return rdna4x_applies(rdna4_is_ws(), atomic_load(&rdna4_app_admitted), rdna4_allow(), rdna4x_test_inproc(), RDNA4XL.killed, RDNA4XL.envDirty) ? YES : NO;
}
static NSString *rdna4x_resources(void) { return [[NSBundle bundleForClass:[GarnetDevice class]] resourcePath]; }
GARNET_INTERNAL NSString *rdna4x_xlib_path(void) { return [rdna4x_resources() stringByAppendingPathComponent:@RDNA4X_V4_LIB_NAME]; }
static NSString *rdna4x_v4_xlib_path(void) {
    if (rdna4_allow()) {
        const char *envPath = garnet_getenv("GARNET_XLATE_LIB", NULL);
        if (envPath && envPath[0]) return [NSString stringWithUTF8String:envPath];
    }
    return rdna4x_xlib_path();
}
GARNET_INTERNAL const rdna4x_v4_xlib *rdna4x_v4_ensure_xlib(NSError **err) {
    if (__builtin_expect(__atomic_load_n(&RDNA4XL.v4XlibTried, __ATOMIC_ACQUIRE) != 0, 1)) {
        const rdna4x_v4_xlib *out = RDNA4XL.v4Xlib.h ? &RDNA4XL.v4Xlib : NULL;
        if (!out && err) {
            *err = rdna4_err(42, [NSString stringWithUTF8String:RDNA4XL.v4XlibErr[0] ? RDNA4XL.v4XlibErr : "ABI v4 translator unavailable"]);
        }
        return out;
    }
    pthread_mutex_lock(&RDNA4XL.mu);
    if (!RDNA4XL.v4Xlib.h && !RDNA4XL.v4XlibTried) {
        char ebuf[256] = "";
        NSString *path = rdna4x_v4_xlib_path();
        if (rdna4x_v4_xlib_load(&RDNA4XL.v4Xlib, path.fileSystemRepresentation, ebuf, sizeof ebuf) != 0) {
            strlcpy(RDNA4XL.v4XlibErr, ebuf[0] ? ebuf : "failed to load ABI v4 libgarnetxlate", sizeof RDNA4XL.v4XlibErr);
            memset(&RDNA4XL.v4Xlib, 0, sizeof RDNA4XL.v4Xlib);
        }
        __atomic_store_n(&RDNA4XL.v4XlibTried, 1, __ATOMIC_RELEASE);
    }
    const rdna4x_v4_xlib *out = RDNA4XL.v4Xlib.h ? &RDNA4XL.v4Xlib : NULL;
    if (!out && err) {
        *err = rdna4_err(42, [NSString stringWithUTF8String:RDNA4XL.v4XlibErr[0] ? RDNA4XL.v4XlibErr : "ABI v4 translator unavailable"]);
    }
    pthread_mutex_unlock(&RDNA4XL.mu);
    return out;
}
GARNET_INTERNAL BOOL rdna4x_v4_profile_fingerprint(uint8_t out[32]) {
    if (!out) return NO;
    memset(out, 0, 32u);
    if (!rdna4_radv_open(NULL) || !rdna4x_v4_ensure_xlib(NULL)) return NO;
    pthread_mutex_lock(&RDNA4XL.mu);
    if (!RDNA4XL.v4ProfileFpReady && RDNA4XL.v4Xlib.h && RDNA4XL.v4Xlib.profile_fingerprint) {
        const rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
        char fpErr[128] = "";
        if (RDNA4XL.v4Xlib.profile_fingerprint(&prof, RDNA4XL.v4ProfileFp, fpErr, sizeof fpErr) == 0)
            RDNA4XL.v4ProfileFpReady = 1;
    }
    const BOOL ok = RDNA4XL.v4ProfileFpReady != 0;
    if (ok) memcpy(out, RDNA4XL.v4ProfileFp, 32u);
    pthread_mutex_unlock(&RDNA4XL.mu);
    return ok;
}
static void rdna4x_v4_setup_locked(void) {
    uint8_t xl[16]; memset(xl, 0, sizeof xl);
    NSString *xlPath = rdna4x_v4_xlib_path();
    (void)rdna4x_file_uuid(xlPath.fileSystemRepresentation, xl);
    if (!RDNA4XL.v4ProfileFpReady && RDNA4XL.v4Xlib.h && RDNA4XL.v4Xlib.profile_fingerprint) {
        const rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
        char fpErr[128] = "";
        if (RDNA4XL.v4Xlib.profile_fingerprint(&prof, RDNA4XL.v4ProfileFp, fpErr, sizeof fpErr) == 0)
            RDNA4XL.v4ProfileFpReady = 1;
    }
    char osv[64] = ""; size_t osn = sizeof osv; if (sysctlbyname("kern.osversion", osv, &osn, NULL, 0) != 0) osv[0] = 0;
    char key[17]; rdna4x_v4_cache_key(key, xl, RDNA4XL.v4ProfileFp, osv);
    char ucd[1024]; ucd[0] = 0;
    const char *tu = rdna4_allow() ? garnet_getenv("GARNET_TEST_USERCACHE", "RDNA4M_TEST_USERCACHE") : NULL;
    if (tu && tu[0]) snprintf(ucd, sizeof ucd, "%s", tu);
    else { const size_t cn = confstr(_CS_DARWIN_USER_CACHE_DIR, ucd, sizeof ucd); if (cn == 0 || cn > sizeof ucd) ucd[0] = 0; }
    char utd[1024]; utd[0] = 0;
    const char *tt = rdna4_allow() ? garnet_getenv("GARNET_TEST_USERTEMP", "RDNA4M_TEST_USERTEMP") : NULL;
    if (tt && tt[0]) snprintf(utd, sizeof utd, "%s", tt);
    else { const size_t tn = confstr(_CS_DARWIN_USER_TEMP_DIR, utd, sizeof utd); if (tn == 0 || tn > sizeof utd) utd[0] = 0; }
    if (!RDNA4XL.v4MemcacheInit) {
        rdna4x_memcache_init(&RDNA4XL.v4Memcache, RDNA4X_MEMCACHE_CAP);
        RDNA4XL.v4MemcacheInit = 1;
    }
    const int noDisk = rdna4pc_disk_cache_disabled(getenv("GARNET_NO_DISK_CACHE"));
    const int tier = noDisk ? 0 : rdna4x_v4_select_disk_cache(ucd, utd, key, RDNA4XL.v4Dir, sizeof RDNA4XL.v4Dir);
    if (tier == 1 || tier == 2) {
        RDNA4XL.v4DirNS = [NSString stringWithUTF8String:RDNA4XL.v4Dir];
        __atomic_store_n(&RDNA4XL.v4DirState, 1, __ATOMIC_RELEASE);
        RDNA4LOG("inproc v4: enabled for %s; cache %s (key %s); pure-Rust AIR ingestion (no libLLVM)",
                 getprogname(), RDNA4XL.v4Dir, key);
        return;
    }
    strlcpy(RDNA4XL.v4Dir, RDNA4X_MEMCACHE_DIR, sizeof RDNA4XL.v4Dir);
    RDNA4XL.v4DirNS = nil;
    __atomic_store_n(&RDNA4XL.v4DirState, 2, __ATOMIC_RELEASE);
    RDNA4LOG("inproc v4: enabled for %s (disk cache denied; bounded %u MiB v4 memory cache, key %s)",
             getprogname(), (unsigned)(RDNA4X_MEMCACHE_CAP >> 20), key);
}
static int rdna4x_v4_ensure_setup(void) {
    const int fastSt = __atomic_load_n(&RDNA4XL.v4DirState, __ATOMIC_ACQUIRE);
    if (__builtin_expect(fastSt > 0, 1)) return fastSt;
    if (!rdna4x_active()) return -1;
    if (!rdna4_radv_open(NULL)) return -1;
    if (!rdna4x_v4_ensure_xlib(NULL)) return -1;
    pthread_mutex_lock(&RDNA4XL.mu);
    if (RDNA4XL.v4DirState == 0 ||
        (RDNA4XL.v4DirState == -1 && RDNA4XL.v4DirTries < 3 && rdna4_now() >= RDNA4XL.v4DirNextNs)) {
        RDNA4XL.v4DirTries++;
        rdna4x_v4_setup_locked();
        if (RDNA4XL.v4DirState <= 0) RDNA4XL.v4DirNextNs = rdna4_now() + 2000000000ull;
    }
    const int st = RDNA4XL.v4DirState;
    pthread_mutex_unlock(&RDNA4XL.mu);
    return st;
}
GARNET_INTERNAL NSString *rdna4x_v4_user_dir(void) {
    if (rdna4x_v4_ensure_setup() != 1) return nil;
    return RDNA4XL.v4DirNS;
}
GARNET_INTERNAL BOOL rdna4x_v4_memcache_active(void) {
    const int st = rdna4x_v4_ensure_setup();
    if (st == 2) return YES;
    if (st == 1 && RDNA4XL.v4MemcacheInit) {
        pthread_mutex_lock(&RDNA4XL.v4Memcache.mu);
        const BOOL hasEntries = RDNA4XL.v4Memcache.count > 0;
        pthread_mutex_unlock(&RDNA4XL.v4Memcache.mu);
        return hasEntries;
    }
    return NO;
}
GARNET_INTERNAL BOOL rdna4x_v4_memcache_lookup(NSString *sha, NSData **outSpv, NSDictionary **outMeta, NSString **outRefusal) {
    if (outSpv) *outSpv = nil;
    if (outMeta) *outMeta = nil;
    if (outRefusal) *outRefusal = nil;
    if (!sha.length || !RDNA4XL.v4MemcacheInit) return NO;
    uint8_t *spvBuf = NULL, *metaBuf = NULL;
    size_t spvLen = 0, metaLen = 0;
    char errBuf[256] = "";
    const int hit = rdna4x_memcache_get(&RDNA4XL.v4Memcache, sha.UTF8String,
                                        outSpv ? &spvBuf : NULL, &spvLen,
                                        outMeta ? &metaBuf : NULL, &metaLen,
                                        errBuf, sizeof errBuf);
    if (hit < 0) {
        if (outRefusal && errBuf[0]) *outRefusal = [NSString stringWithUTF8String:errBuf];
        return NO;
    }
    if (hit <= 0) return NO;
    if (outSpv && spvBuf && spvLen >= 20 && !(spvLen & 3))
        *outSpv = [NSData dataWithBytesNoCopy:spvBuf length:spvLen freeWhenDone:YES];
    else
        free(spvBuf);
    if (outMeta && metaBuf && metaLen) {
        id j = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:metaBuf length:metaLen freeWhenDone:YES] options:0 error:NULL];
        if ([j isKindOfClass:[NSDictionary class]]) *outMeta = (NSDictionary *)j;
    } else {
        free(metaBuf);
    }
    return YES;
}
static int rdna4x_sb_probe_fn(void *ctx) {
    (void)ctx;
    return sandbox_check(getpid(), NULL, 0);
}
GARNET_INTERNAL BOOL rdna4x_sandboxed(void) {
    if (__builtin_expect(__atomic_load_n(&RDNA4XL.sandboxedLatched, __ATOMIC_ACQUIRE) != 0, 1))
        return YES;
    pthread_mutex_lock(&RDNA4XL.mu);
    int next = 0;
    const int sb = rdna4g_sb_check_latch(RDNA4XL.sandboxedLatched, rdna4x_sb_probe_fn, NULL, &next);
    if (next) __atomic_store_n(&RDNA4XL.sandboxedLatched, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&RDNA4XL.mu);
    return sb != 0;
}
// Unsandboxed cache hits refresh modification time once per sha per process.
GARNET_INTERNAL void rdna4x_touch_hit(NSString *path, NSString *sha) {
    NSString *u = RDNA4XL.v4DirNS;
    if (!u || ![path hasPrefix:u] || rdna4x_sandboxed()) return;
    pthread_mutex_lock(&RDNA4XL.mu);
    if (!rdna4x_touched) rdna4x_touched = [NSMutableSet set];
    const BOOL first = ![rdna4x_touched containsObject:sha]; if (first) [rdna4x_touched addObject:sha];
    pthread_mutex_unlock(&RDNA4XL.mu);
    if (first) { rdna4x_touch(path.fileSystemRepresentation); if ([path hasSuffix:@".spv"]) { NSString *m = [[path stringByDeletingPathExtension] stringByAppendingString:@".meta.json"]; rdna4x_touch(m.fileSystemRepresentation); } }
}
// ---- linked functions context (per thread, per pipeline creation) ----
@implementation RDNA4LinkCtx @end
static __thread RDNA4LinkCtx * __unsafe_unretained rdna4_tl_lk[3];   // 0 vertex, 1 fragment, 2 kernel
static __thread void *rdna4_tl_keep[3];
GARNET_INTERNAL void rdna4_lk_install(int slot, RDNA4LinkCtx *c) {
    if (rdna4_tl_keep[slot]) { CFRelease(rdna4_tl_keep[slot]); rdna4_tl_keep[slot] = NULL; }
    rdna4_tl_lk[slot] = nil;
    if (c) { rdna4_tl_keep[slot] = (void *)CFBridgingRetain(c); rdna4_tl_lk[slot] = c; }
}
GARNET_INTERNAL void rdna4_lk_scope_end(rdna4_lkscope *sc) { (void)sc; for (int i = 0; i < 3; i++) rdna4_lk_install(i, nil); }
GARNET_INTERNAL RDNA4LinkCtx *rdna4_lk_for(id fn) { if (!fn) return nil; for (int i = 0; i < 3; i++) if (rdna4_tl_lk[i] && rdna4_tl_lk[i]->fn == fn) return rdna4_tl_lk[i]; return nil; }
__attribute__((unused)) GARNET_INTERNAL NSError *rdna4_lk_error(id fn) { RDNA4LinkCtx *lk = rdna4_lk_for(fn); return lk ? lk->linkageError : nil; }

static struct {
    pthread_mutex_t mu;
    rdna4g_sync state;
    unsigned waiters;
    BOOL exclusive;
} RDNA4SYNC = { .mu = PTHREAD_MUTEX_INITIALIZER };
GARNET_INTERNAL BOOL rdna4_sync_begin(BOOL share) {
    pthread_mutex_lock(&RDNA4SYNC.mu);
    const BOOL slot = !RDNA4SYNC.waiters || (share && !RDNA4SYNC.exclusive && RDNA4SYNC.waiters < 3);
    const BOOL allowed = slot && rdna4g_sync_allowed(&RDNA4SYNC.state);
    if (allowed) {
        RDNA4SYNC.waiters++;
        RDNA4SYNC.exclusive = !share;
    }
    pthread_mutex_unlock(&RDNA4SYNC.mu);
    return allowed;
}
GARNET_INTERNAL void rdna4_sync_end(BOOL found, BOOL timedout) {
    pthread_mutex_lock(&RDNA4SYNC.mu);
    if (found || timedout) rdna4g_sync_result(&RDNA4SYNC.state, found);
    RDNA4SYNC.waiters--;
    pthread_mutex_unlock(&RDNA4SYNC.mu);
}
GARNET_INTERNAL void rdna4_sync_note_async_success(void) {
    if (!rdna4_is_ws()) return;
    pthread_mutex_lock(&RDNA4SYNC.mu);
    rdna4g_sync_result(&RDNA4SYNC.state, 1);
    pthread_mutex_unlock(&RDNA4SYNC.mu);
}

static void rdna4x_translation_error(NSError **error, const char *role, NSString *name,
                                     NSString *sha, int code, NSString *reason) {
    if (!error) return;
    *error = rdna4_err(code, [NSString stringWithFormat:
        @"in-process translation failed for %s '%@' %@: code %d: %@",
        role, name.length ? name : @"?", sha.length ? sha : @"<no sha>", code,
        reason.length ? reason : @"no failure reason was reported"]);
}

__attribute__((unused)) GARNET_INTERNAL NSString *rdna4x_cached_refusal(NSString *dir, NSString *sha) {
    char path[RDNA4X_PATH_MAX];
    if (!rdna4x_file_path(path, sizeof path, dir.fileSystemRepresentation, sha.UTF8String, RDNA4X_EXT_FAIL)) return nil;
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return nil;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) { close(fd); return nil; }
    char bytes[513]; size_t length = 0;
    while (length < sizeof bytes - 1) {
        const ssize_t n = read(fd, bytes + length, sizeof bytes - 1 - length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        length += (size_t)n;
    }
    close(fd);
    if (!length) return nil;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)bytes[i] < 0x20 || (unsigned char)bytes[i] > 0x7e) bytes[i] = ' ';
    while (length && bytes[length - 1] == ' ') --length;
    if (!length) return nil;
    bytes[length] = 0;
    NSString *reason = [NSString stringWithUTF8String:bytes];
    return reason.length ? reason : nil;
}

// Run ABI v4 translation on a lazy persistent 64 MiB-stack worker pool so async GCD callers never overflow
// and repeated compiles avoid per-call 64 MiB mmap/pthread_create/munmap churn.
static garnet_xlate_pool_t rdna4x_worker_pool;
static dispatch_once_t rdna4x_worker_pool_once;

GARNET_INTERNAL int rdna4x_run_on_worker_stack(void *(*fn)(void *), void *arg) {
    dispatch_once(&rdna4x_worker_pool_once, ^{
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        uint32_t workers = garnet_xlate_pool_worker_count(ncpu);
        (void)garnet_xlate_pool_init(&rdna4x_worker_pool, workers, RDNA4X_WORKER_STACK);
    });
    return garnet_xlate_pool_run(&rdna4x_worker_pool, fn, arg);
}

// Ref-counted LRU cache of immutable parsed ABI v4 module handles (keyed by AIR SHA-256).
// Eliminates redundant AIR bitcode / metallib decodes across multi-function libraries and repeated linked helpers.
#define RDNA4X_MOD_CACHE_CAP 128u
typedef struct {
    char sha[65];
    rdna4x_v4_module_t *mod;
    uint32_t refs;
    uint64_t lru;
    int occupied;
} rdna4x_mod_slot_t;

static pthread_mutex_t rdna4x_mod_mu = PTHREAD_MUTEX_INITIALIZER;
static rdna4x_mod_slot_t rdna4x_mod_cache[RDNA4X_MOD_CACHE_CAP];
static uint64_t rdna4x_mod_lru_seq;

typedef struct {
    const rdna4x_v4_xlib *xlib;
    const uint8_t *air;
    size_t airLen;
    rdna4x_v4_module_t *mod;
    int rc;
    char err[256];
} rdna4x_mod_create_work_t;

static void *rdna4x_mod_create_worker(void *opaque) {
    rdna4x_mod_create_work_t *w = (rdna4x_mod_create_work_t *)opaque;
    w->rc = w->xlib->module_create(w->air, w->airLen, &w->mod, w->err, sizeof w->err);
    return NULL;
}

static rdna4x_v4_module_t *rdna4x_v4_mod_acquire(const rdna4x_v4_xlib *xlib, const char *airSha,
                                                 const uint8_t *air, size_t airLen) {
    if (!rdna4x_v4_has_module_handles(xlib) || !airSha || strlen(airSha) != 64u || !air || airLen < 4u)
        return NULL;

    pthread_mutex_lock(&rdna4x_mod_mu);
    for (uint32_t i = 0u; i < RDNA4X_MOD_CACHE_CAP; i++) {
        if (rdna4x_mod_cache[i].occupied && memcmp(rdna4x_mod_cache[i].sha, airSha, 64u) == 0) {
            rdna4x_mod_cache[i].refs++;
            rdna4x_mod_cache[i].lru = ++rdna4x_mod_lru_seq;
            rdna4x_v4_module_t *m = rdna4x_mod_cache[i].mod;
            pthread_mutex_unlock(&rdna4x_mod_mu);
            return m;
        }
    }
    pthread_mutex_unlock(&rdna4x_mod_mu);

    rdna4x_mod_create_work_t w;
    memset(&w, 0, sizeof w);
    w.xlib = xlib;
    w.air = air;
    w.airLen = airLen;
    w.rc = -1;
    if (rdna4x_run_on_worker_stack(rdna4x_mod_create_worker, &w) != 0 || w.rc != 0 || !w.mod)
        return NULL;

    rdna4x_v4_module_t *toDestroy = NULL;
    rdna4x_v4_module_t *retMod = w.mod;

    pthread_mutex_lock(&rdna4x_mod_mu);
    for (uint32_t i = 0u; i < RDNA4X_MOD_CACHE_CAP; i++) {
        if (rdna4x_mod_cache[i].occupied && memcmp(rdna4x_mod_cache[i].sha, airSha, 64u) == 0) {
            rdna4x_mod_cache[i].refs++;
            rdna4x_mod_cache[i].lru = ++rdna4x_mod_lru_seq;
            retMod = rdna4x_mod_cache[i].mod;
            toDestroy = w.mod;
            pthread_mutex_unlock(&rdna4x_mod_mu);
            xlib->module_destroy(toDestroy);
            return retMod;
        }
    }
    uint32_t victim = UINT32_MAX;
    uint64_t bestLru = UINT64_MAX;
    for (uint32_t i = 0u; i < RDNA4X_MOD_CACHE_CAP; i++) {
        if (!rdna4x_mod_cache[i].occupied) { victim = i; break; }
        if (rdna4x_mod_cache[i].refs == 0u && rdna4x_mod_cache[i].lru < bestLru) {
            bestLru = rdna4x_mod_cache[i].lru;
            victim = i;
        }
    }
    if (victim != UINT32_MAX) {
        if (rdna4x_mod_cache[victim].occupied)
            toDestroy = rdna4x_mod_cache[victim].mod;
        memcpy(rdna4x_mod_cache[victim].sha, airSha, 64u);
        rdna4x_mod_cache[victim].sha[64] = '\0';
        rdna4x_mod_cache[victim].mod = w.mod;
        rdna4x_mod_cache[victim].refs = 1u;
        rdna4x_mod_cache[victim].lru = ++rdna4x_mod_lru_seq;
        rdna4x_mod_cache[victim].occupied = 1;
    }
    pthread_mutex_unlock(&rdna4x_mod_mu);
    if (toDestroy) xlib->module_destroy(toDestroy);
    return retMod;
}

static void rdna4x_v4_mod_release(const rdna4x_v4_xlib *xlib, rdna4x_v4_module_t *mod) {
    if (!mod) return;
    int cached = 0;
    pthread_mutex_lock(&rdna4x_mod_mu);
    for (uint32_t i = 0u; i < RDNA4X_MOD_CACHE_CAP; i++) {
        if (rdna4x_mod_cache[i].occupied && rdna4x_mod_cache[i].mod == mod) {
            if (rdna4x_mod_cache[i].refs > 0u) rdna4x_mod_cache[i].refs--;
            cached = 1;
            break;
        }
    }
    pthread_mutex_unlock(&rdna4x_mod_mu);
    if (!cached && xlib && xlib->module_destroy)
        xlib->module_destroy(mod);
}

typedef struct {
    const rdna4x_v4_xlib *xlib;
    const uint8_t *bytes;
    size_t len;
    uint8_t *jsonOut;
    size_t jsonLen;
    int rc;
    char err[512];
} rdna4x_v4_inspect_work_t;

static void *rdna4x_v4_inspect_worker(void *opaque) {
    rdna4x_v4_inspect_work_t *w = (rdna4x_v4_inspect_work_t *)opaque;
    w->rc = w->xlib->inspect_air(w->bytes, w->len, &w->jsonOut, &w->jsonLen, w->err, sizeof w->err);
    return NULL;
}

GARNET_INTERNAL BOOL rdna4x_list_exported_symbols_for_module(const uint8_t *bytes, size_t len, uint32_t payloadKind,
                                                    NSArray<NSString *> **outSymbols, NSError **err) {
    if (outSymbols) *outSymbols = nil;
    if (err) *err = nil;
    if (!bytes || !rdna4x_air_size_ok(len) || !rdna4dl_v4_payload_supported(payloadKind)) {
        if (err) *err = rdna4_err(42, @"ABI v4 symbol inspection requires AIR bitcode or metallib payload");
        return NO;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl || !xl->inspect_air) return NO;

    rdna4x_v4_inspect_work_t work;
    memset(&work, 0, sizeof work);
    work.xlib = xl;
    work.bytes = bytes;
    work.len = len;
    work.rc = -1;
    if (rdna4x_run_on_worker_stack(rdna4x_v4_inspect_worker, &work) != 0) {
        if (err) *err = rdna4_err(42, @"failed to spawn worker thread for AIR symbol inspection");
        return NO;
    }
    if (work.rc != 0 || !work.jsonOut || !work.jsonLen) {
        if (work.jsonOut) xl->freep(work.jsonOut, work.jsonLen);
        if (err) *err = rdna4_err(42, [NSString stringWithUTF8String:work.err[0] ? work.err : "garnetx_v4_inspect_air failed"]);
        return NO;
    }
    id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:work.jsonOut length:work.jsonLen freeWhenDone:NO]
                                             options:0 error:NULL];
    xl->freep(work.jsonOut, work.jsonLen);
    if (![obj isKindOfClass:[NSDictionary class]] || ![obj[@"entries"] isKindOfClass:[NSArray class]]) {
        if (err) *err = rdna4_err(42, @"invalid AIR inspection JSON from ABI v4 translator");
        return NO;
    }
    NSMutableArray<NSString *> *syms = [NSMutableArray array];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    for (id entry in (NSArray *)obj[@"entries"]) {
        if (![entry isKindOfClass:[NSDictionary class]]) continue;
        NSString *nm = entry[@"name"];
        if ([nm isKindOfClass:[NSString class]] && nm.length && ![seen containsObject:nm]) {
            [seen addObject:nm];
            [syms addObject:nm];
        }
    }
    if (outSymbols) *outSymbols = syms;
    return YES;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface RDNA4AirArgument : MTLArgument {
    NSString *_name;
    MTLArgumentType _type;
    MTLArgumentAccess _access;
    NSUInteger _index;
    BOOL _active;
    NSUInteger _arrayLength;
    MTLDataType _bufDataType;
    NSUInteger _bufAlign;
    NSUInteger _bufSize;
    MTLTextureType _texType;
    MTLDataType _texDataType;
    BOOL _isDepth;
}
- (instancetype)initWithName:(NSString *)name type:(MTLArgumentType)type access:(MTLArgumentAccess)access
                       index:(NSUInteger)index active:(BOOL)active arrayLength:(NSUInteger)arrayLength
                 bufDataType:(MTLDataType)bufDataType bufAlign:(NSUInteger)bufAlign bufSize:(NSUInteger)bufSize
                     texType:(MTLTextureType)texType texDataType:(MTLDataType)texDataType isDepth:(BOOL)isDepth;
@end

@implementation RDNA4AirArgument
- (instancetype)initWithName:(NSString *)name type:(MTLArgumentType)type access:(MTLArgumentAccess)access
                       index:(NSUInteger)index active:(BOOL)active arrayLength:(NSUInteger)arrayLength
                 bufDataType:(MTLDataType)bufDataType bufAlign:(NSUInteger)bufAlign bufSize:(NSUInteger)bufSize
                     texType:(MTLTextureType)texType texDataType:(MTLDataType)texDataType isDepth:(BOOL)isDepth {
    self = [super init];
    if (self) {
        _name = [name copy] ?: @"";
        _type = type;
        _access = access;
        _index = index;
        _active = active;
        _arrayLength = arrayLength ? arrayLength : 1u;
        _bufDataType = bufDataType;
        _bufAlign = bufAlign;
        _bufSize = bufSize;
        _texType = texType;
        _texDataType = texDataType;
        _isDepth = isDepth;
    }
    return self;
}
- (NSString *)name { return _name; }
- (MTLArgumentType)type { return _type; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)index { return _index; }
- (BOOL)isActive { return _active; }
- (BOOL)isUsed { return _active; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLDataType)bufferDataType { return _bufDataType; }
- (NSUInteger)bufferAlignment { return _bufAlign; }
- (NSUInteger)bufferDataSize { return _bufSize; }
- (MTLStructType *)bufferStructType { return nil; }
- (MTLPointerType *)bufferPointerType { return nil; }
- (MTLTextureType)textureType { return _texType; }
- (MTLDataType)textureDataType { return _texDataType; }
- (BOOL)isDepthTexture { return _isDepth; }
- (NSUInteger)threadgroupMemoryAlignment { return _bufAlign; }
- (NSUInteger)threadgroupMemoryDataSize { return _bufSize; }
@end

@interface RDNA4AirRenderPipelineReflection : MTLRenderPipelineReflection {
    NSArray<MTLArgument *> *_vertexArgs;
    NSArray<MTLArgument *> *_fragmentArgs;
}
- (instancetype)initWithVertexArguments:(NSArray<MTLArgument *> *)va fragmentArguments:(NSArray<MTLArgument *> *)fa;
@end

@implementation RDNA4AirRenderPipelineReflection
- (instancetype)initWithVertexArguments:(NSArray<MTLArgument *> *)va fragmentArguments:(NSArray<MTLArgument *> *)fa {
    self = [super init];
    if (self) {
        _vertexArgs = [va copy] ?: @[];
        _fragmentArgs = [fa copy] ?: @[];
    }
    return self;
}
- (NSArray<MTLArgument *> *)vertexArguments { return _vertexArgs; }
- (NSArray<MTLArgument *> *)fragmentArguments { return _fragmentArgs; }
- (NSArray<id<MTLBinding>> *)vertexBindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_vertexArgs; }
- (NSArray<id<MTLBinding>> *)fragmentBindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_fragmentArgs; }
- (NSDictionary *)performanceStatistics { return nil; }
- (NSData *)vertexPluginReturnData { return nil; }
- (NSData *)fragmentPluginReturnData { return nil; }
- (RDNA4ReflectionFlags)usageFlags { return (RDNA4ReflectionFlags){0}; }
@end

@interface RDNA4AirComputePipelineReflection : MTLComputePipelineReflection {
    NSArray<MTLArgument *> *_args;
}
- (instancetype)initWithArguments:(NSArray<MTLArgument *> *)args;
@end

@implementation RDNA4AirComputePipelineReflection
- (instancetype)initWithArguments:(NSArray<MTLArgument *> *)args {
    self = [super init];
    if (self) {
        _args = [args copy] ?: @[];
    }
    return self;
}
- (NSArray<MTLArgument *> *)arguments { return _args; }
- (NSArray<id<MTLBinding>> *)bindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_args; }
- (NSData *)pluginReturnData { return nil; }
@end

static MTLDataType rdna4_glir_mtl_data_type(garnet_glir_data_type_t dt) {
    switch (dt) {
        case GARNET_GLIR_DTYPE_STRUCT: return MTLDataTypeStruct;
        case GARNET_GLIR_DTYPE_FLOAT:  return MTLDataTypeFloat;
        case GARNET_GLIR_DTYPE_FLOAT2: return MTLDataTypeFloat2;
        case GARNET_GLIR_DTYPE_FLOAT3: return MTLDataTypeFloat3;
        case GARNET_GLIR_DTYPE_FLOAT4: return MTLDataTypeFloat4;
        case GARNET_GLIR_DTYPE_HALF:   return MTLDataTypeHalf;
        case GARNET_GLIR_DTYPE_HALF2:  return MTLDataTypeHalf2;
        case GARNET_GLIR_DTYPE_HALF3:  return MTLDataTypeHalf3;
        case GARNET_GLIR_DTYPE_HALF4:  return MTLDataTypeHalf4;
        case GARNET_GLIR_DTYPE_INT:    return MTLDataTypeInt;
        case GARNET_GLIR_DTYPE_INT2:   return MTLDataTypeInt2;
        case GARNET_GLIR_DTYPE_INT3:   return MTLDataTypeInt3;
        case GARNET_GLIR_DTYPE_INT4:   return MTLDataTypeInt4;
        case GARNET_GLIR_DTYPE_UINT:   return MTLDataTypeUInt;
        case GARNET_GLIR_DTYPE_UINT2:  return MTLDataTypeUInt2;
        case GARNET_GLIR_DTYPE_UINT3:  return MTLDataTypeUInt3;
        case GARNET_GLIR_DTYPE_UINT4:  return MTLDataTypeUInt4;
        case GARNET_GLIR_DTYPE_SHORT:  return MTLDataTypeShort;
        case GARNET_GLIR_DTYPE_USHORT: return MTLDataTypeUShort;
        case GARNET_GLIR_DTYPE_CHAR:   return MTLDataTypeChar;
        case GARNET_GLIR_DTYPE_UCHAR:  return MTLDataTypeUChar;
        case GARNET_GLIR_DTYPE_NONE:
        default:                       return MTLDataTypeNone;
    }
}

static MTLTextureType rdna4_glir_mtl_tex_type(garnet_glir_tex_type_t tt) {
    switch (tt) {
        case GARNET_GLIR_TEX_1D:          return MTLTextureType1D;
        case GARNET_GLIR_TEX_1D_ARRAY:    return MTLTextureType1DArray;
        case GARNET_GLIR_TEX_2D:          return MTLTextureType2D;
        case GARNET_GLIR_TEX_2D_ARRAY:    return MTLTextureType2DArray;
        case GARNET_GLIR_TEX_2D_MS:       return MTLTextureType2DMultisample;
        case GARNET_GLIR_TEX_CUBE:        return MTLTextureTypeCube;
        case GARNET_GLIR_TEX_CUBE_ARRAY:  return MTLTextureTypeCubeArray;
        case GARNET_GLIR_TEX_3D:          return MTLTextureType3D;
        case GARNET_GLIR_TEX_2D_MS_ARRAY: return MTLTextureType2DMultisampleArray;
        case GARNET_GLIR_TEX_BUFFER:      return MTLTextureTypeTextureBuffer;
        default:                          return MTLTextureType2D;
    }
}

static MTLArgumentAccess rdna4_glir_mtl_access(garnet_glir_access_t a) {
    switch (a) {
        case GARNET_GLIR_ACCESS_READ_WRITE: return MTLArgumentAccessReadWrite;
        case GARNET_GLIR_ACCESS_WRITE:      return MTLArgumentAccessWriteOnly;
        case GARNET_GLIR_ACCESS_READ:
        default:                            return MTLArgumentAccessReadOnly;
    }
}

static NSArray<MTLArgument *> *rdna4x_air_reflection_arguments(id fn, NSError **err) {
    if (!fn) return @[];
    pthread_mutex_lock(&rdna4_glir_mu);
    id cached = objc_getAssociatedObject(fn, &rdna4_glir_refl_assoc_key);
    pthread_mutex_unlock(&rdna4_glir_mu);
    if ([cached isKindOfClass:[NSArray class]]) return (NSArray<MTLArgument *> *)cached;

    __attribute__((objc_precise_lifetime)) NSData *air = rdna4_fn_bitcode_data(fn);
    if (!air.length || !garnet_glir_has_standard_air_magic(air.bytes, air.length)) {
        if (err) *err = rdna4_err(102, @"AIR bitcode unavailable for reflection");
        return nil;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl || !xl->inspect_air) return nil;

    rdna4x_v4_inspect_work_t work;
    memset(&work, 0, sizeof work);
    work.xlib = xl;
    work.bytes = (const uint8_t *)air.bytes;
    work.len = air.length;
    work.rc = -1;
    if (rdna4x_run_on_worker_stack(rdna4x_v4_inspect_worker, &work) != 0 ||
        work.rc != 0 || !work.jsonOut || !work.jsonLen) {
        if (work.jsonOut) xl->freep(work.jsonOut, work.jsonLen);
        if (err) *err = rdna4_err(102, [NSString stringWithUTF8String:work.err[0] ? work.err : "garnetx_v4_inspect_air failed"]);
        return nil;
    }
    id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:work.jsonOut length:work.jsonLen freeWhenDone:NO]
                                             options:0 error:NULL];
    xl->freep(work.jsonOut, work.jsonLen);
    if (![obj isKindOfClass:[NSDictionary class]] || ![obj[@"entries"] isKindOfClass:[NSArray class]]) {
        if (err) *err = rdna4_err(102, @"invalid AIR reflection JSON from ABI v4 translator");
        return nil;
    }

    NSString *wantName = [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    NSArray *entries = (NSArray *)obj[@"entries"];
    NSDictionary *matched = nil;
    for (id item in entries) {
        if (![item isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary *ed = (NSDictionary *)item;
        if (wantName.length && [ed[@"name"] isKindOfClass:[NSString class]] && [ed[@"name"] isEqualToString:wantName]) {
            matched = ed;
            break;
        }
        if (!matched && entries.count == 1u) matched = ed;
    }
    if (!matched || ![matched[@"arguments"] isKindOfClass:[NSArray class]]) {
        if (err) *err = rdna4_err(102, @"AIR reflection entry arguments unavailable");
        return nil;
    }

    NSMutableArray<MTLArgument *> *out = [NSMutableArray array];
    for (id item in (NSArray *)matched[@"arguments"]) {
        if (![item isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary *ad = (NSDictionary *)item;
        NSString *kindStr = [ad[@"kind"] isKindOfClass:[NSString class]] ? ad[@"kind"] : nil;
        const garnet_glir_arg_kind_t kind = garnet_glir_parse_arg_kind(kindStr.UTF8String);
        MTLArgumentType mtlType;
        switch (kind) {
            case GARNET_GLIR_ARG_BUFFER:      mtlType = MTLArgumentTypeBuffer; break;
            case GARNET_GLIR_ARG_TEXTURE:     mtlType = MTLArgumentTypeTexture; break;
            case GARNET_GLIR_ARG_SAMPLER:     mtlType = MTLArgumentTypeSampler; break;
            case GARNET_GLIR_ARG_THREADGROUP: mtlType = MTLArgumentTypeThreadgroupMemory; break;
            default: continue;
        }
        NSString *argName = [ad[@"name"] isKindOfClass:[NSString class]] ? ad[@"name"] : @"";
        NSString *accStr = [ad[@"access"] isKindOfClass:[NSString class]] ? ad[@"access"] : nil;
        const MTLArgumentAccess mtlAccess = rdna4_glir_mtl_access(garnet_glir_parse_access(accStr.UTF8String));
        const NSUInteger idx = [ad[@"index"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"index"] unsignedIntegerValue] : 0u;
        const NSUInteger arrLen = [ad[@"array_length"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"array_length"] unsignedIntegerValue] : 1u;
        const BOOL active = [ad[@"active"] respondsToSelector:@selector(boolValue)] ? [ad[@"active"] boolValue] : YES;

        NSString *bufDtStr = [ad[@"buffer_data_type"] isKindOfClass:[NSString class]] ? ad[@"buffer_data_type"] : nil;
        const MTLDataType bufDt = rdna4_glir_mtl_data_type(garnet_glir_parse_data_type(bufDtStr.UTF8String));
        const NSUInteger bufAlign = [ad[@"buffer_alignment"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"buffer_alignment"] unsignedIntegerValue] : 0u;
        const NSUInteger bufSize = [ad[@"buffer_data_size"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"buffer_data_size"] unsignedIntegerValue] : 0u;

        NSString *texTypeStr = [ad[@"texture_type"] isKindOfClass:[NSString class]] ? ad[@"texture_type"] : nil;
        const MTLTextureType texType = rdna4_glir_mtl_tex_type(garnet_glir_parse_tex_type(texTypeStr.UTF8String));
        NSString *texDtStr = [ad[@"texture_data_type"] isKindOfClass:[NSString class]] ? ad[@"texture_data_type"] : nil;
        const MTLDataType texDt = rdna4_glir_mtl_data_type(garnet_glir_parse_data_type(texDtStr.UTF8String));
        const BOOL isDepth = [ad[@"is_depth_texture"] respondsToSelector:@selector(boolValue)] ? [ad[@"is_depth_texture"] boolValue] : NO;

        RDNA4AirArgument *arg = [[RDNA4AirArgument alloc] initWithName:argName type:mtlType access:mtlAccess
                                                                 index:idx active:active arrayLength:arrLen
                                                           bufDataType:bufDt bufAlign:bufAlign bufSize:bufSize
                                                               texType:texType texDataType:texDt isDepth:isDepth];
        if (arg) [out addObject:arg];
    }

    NSArray<MTLArgument *> *immutable = [out copy];
    pthread_mutex_lock(&rdna4_glir_mu);
    objc_setAssociatedObject(fn, &rdna4_glir_refl_assoc_key, immutable, OBJC_ASSOCIATION_RETAIN);
    pthread_mutex_unlock(&rdna4_glir_mu);
    return immutable;
}

GARNET_INTERNAL MTLRenderPipelineReflection *rdna4_glir_render_reflection(id vfn, id ffn, NSError **err) {
    NSArray<MTLArgument *> *vargs = rdna4x_air_reflection_arguments(vfn, err);
    if (!vargs) return nil;
    NSArray<MTLArgument *> *fargs = ffn ? rdna4x_air_reflection_arguments(ffn, err) : @[];
    if (ffn && !fargs) return nil;
    return [[RDNA4AirRenderPipelineReflection alloc] initWithVertexArguments:vargs fragmentArguments:fargs];
}

GARNET_INTERNAL MTLComputePipelineReflection *rdna4_glir_compute_reflection(id cfn, NSError **err) {
    NSArray<MTLArgument *> *args = rdna4x_air_reflection_arguments(cfn, err);
    if (!args) return nil;
    return [[RDNA4AirComputePipelineReflection alloc] initWithArguments:args];
}

#pragma clang diagnostic pop

__attribute__((unused)) GARNET_INTERNAL BOOL rdna4x_parse_vft_from_meta(NSDictionary *meta, rdna4vft_reflection_t *outVft, NSError **err) {
    if (!outVft) return YES;
    rdna4vft_refl_init(outVft);
    if (!meta || !meta[@"visible_function_tables"] || meta[@"visible_function_tables"] == [NSNull null])
        return YES;
    NSDictionary *wrapper = @{ @"visible_function_tables": meta[@"visible_function_tables"] };
    if (![NSJSONSerialization isValidJSONObject:wrapper]) {
        if (err) *err = rdna4_err(49, @"visible_function_tables reflection metadata is not JSON-serializable");
        return NO;
    }
    NSError *je = nil;
    NSData *raw = [NSJSONSerialization dataWithJSONObject:wrapper options:0 error:&je];
    if (!raw.length) {
        if (err) *err = rdna4_err(49, je.localizedDescription ?: @"failed to serialize visible_function_tables metadata");
        return NO;
    }
    rdna4vft_status_t st = rdna4vft_parse_reflection_json((const char *)raw.bytes, raw.length, outVft);
    if (st != RDNA4VFT_OK) {
        rdna4vft_refl_destroy(outVft);
        if (err) *err = rdna4_err(49, [NSString stringWithFormat:@"visible_function_tables metadata invalid: %s", rdna4vft_status_str(st)]);
        return NO;
    }
    return YES;
}

typedef struct {
    const rdna4x_v4_xlib *xlib;
    const char *dir;
    rdna4x_memcache_t *mc;
    const char *sha;
    const uint8_t *air;
    size_t airLen;
    const rdna4x_v4_module_t *mod;
    const char *entryName;
    const rdna4x_v4_linked_t *linked;
    const rdna4x_v4_linked_handle_t *linkedHandles;
    size_t nlinked;
    rdna4x_v4_device_profile_t profile;
    rdna4x_v4_compile_options_t opts;
    int wantOut;
    uint8_t *outSpv;
    size_t outSpvLen;
    uint8_t *outMeta;
    size_t outMetaLen;
    int rc;
    char err[512];
} rdna4x_v4_work_t;

static void *rdna4x_v4_translate_worker(void *opaque) {
    rdna4x_v4_work_t *w = (rdna4x_v4_work_t *)opaque;
    if (w->mod && w->xlib->translate_stage_modules) {
        w->rc = rdna4x_v4_translate_stage_modules_to_cache_out(
            w->xlib, w->dir, w->mc, w->sha, w->mod, w->entryName,
            w->linkedHandles, w->nlinked, &w->profile, &w->opts,
            w->wantOut ? &w->outSpv : NULL, w->wantOut ? &w->outSpvLen : NULL,
            w->wantOut ? &w->outMeta : NULL, w->wantOut ? &w->outMetaLen : NULL,
            w->err, sizeof w->err);
        return NULL;
    }
    w->rc = rdna4x_v4_translate_stage_to_cache_out(
        w->xlib, w->dir, w->mc, w->sha, w->air, w->airLen, w->entryName,
        w->linked, w->nlinked, &w->profile, &w->opts,
        w->wantOut ? &w->outSpv : NULL, w->wantOut ? &w->outSpvLen : NULL,
        w->wantOut ? &w->outMeta : NULL, w->wantOut ? &w->outMetaLen : NULL,
        w->err, sizeof w->err);
    return NULL;
}

static void *rdna4x_v4_matmul2d_worker(void *opaque) {
    rdna4x_v4_work_t *w = (rdna4x_v4_work_t *)opaque;
    w->rc = rdna4x_v4_translate_matmul2d_to_cache(
        w->xlib, w->dir, w->mc, w->sha, w->air, w->airLen, w->entryName,
        &w->profile, w->err, sizeof w->err);
    return NULL;
}

static BOOL rdna4x_try_matmul2d_prepass(
    const char *role, NSString *name, NSString *sha, NSData *bc,
    RDNA4LinkCtx *lk, uint32_t rasterSamples, NSString *dir, rdna4x_memcache_t *mc)
{
    if (rdna4_is_ws() || !role || strcmp(role, "kernel") != 0 ||
        lk || rasterSamples != 0u || !bc.length || !dir.length)
        return NO;
    const rdna4x_v4_xlib *xlib = rdna4x_v4_ensure_xlib(NULL);
    if (!xlib) return NO;
    if (!xlib->translate_matmul2d) {
        static dispatch_once_t missingOnce;
        dispatch_once(&missingOnce, ^{
            RDNA4LOG("inproc wmma: %s lacks garnetx_v4_translate_matmul2d; fast path disabled", RDNA4X_V4_LIB_NAME);
        });
        return NO;
    }
    const rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
    const uint64_t req = RDNA4X_V4_FEAT_COOPERATIVE_MATRIX |
                         RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL |
                         RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS;
    if ((prof.feature_flags & req) != req) return NO;

    rdna4x_v4_work_t work;
    memset(&work, 0, sizeof work);
    work.xlib = xlib;
    work.dir = dir.fileSystemRepresentation;
    work.mc = mc;
    work.sha = sha.UTF8String;
    work.air = (const uint8_t *)bc.bytes;
    work.airLen = bc.length;
    work.entryName = (name.length && ![name isEqualToString:@"?"]) ? name.UTF8String : NULL;
    work.profile = prof;
    work.rc = 1;

    const uint64_t t0 = rdna4_now();
    if (rdna4x_run_on_worker_stack(rdna4x_v4_matmul2d_worker, &work) != 0) return NO;
    if (work.rc == 0) {
        RDNA4LOG("inproc wmma OK kernel '%s' %s: translated in %.0f ms",
                 name.UTF8String, sha.UTF8String, (double)(rdna4_now() - t0) / 1e6);
        return YES;
    }
    if (work.err[0]) RDNA4LOG("inproc wmma skip kernel '%s' %s: %s", name.UTF8String, sha.UTF8String, work.err);
    return NO;
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_samples_out(
    id fn, const char *role, uint64_t deadlineNs, uint32_t rasterSamples,
    NSData **outSpv, NSData **outMetaData, NSError **error)
{
    (void)deadlineNs;
    if (outSpv) *outSpv = nil;
    if (outMetaData) *outMetaData = nil;
    if (error) *error = nil;
    NSString *name = fn && [fn respondsToSelector:@selector(name)] ? [fn name] : @"?";
    if (!rdna4x_active()) {
        rdna4x_translation_error(error, role, name, nil, RDNA4X_E_UNAVAILABLE,
                                 @"in-process ABI v4 translation is disabled");
        return NO;
    }
    RDNA4LinkCtx *lk = rdna4_lk_for(fn);
    if (lk && lk->linkageError) {
        if (error) *error = lk->linkageError;
        return NO;
    }
    NSError *backendError = nil;
    if (!rdna4_radv_open(&backendError)) {
        rdna4x_translation_error(error, role, name, nil, RDNA4X_E_UNAVAILABLE, backendError.localizedDescription);
        return NO;
    }
    const rdna4x_v4_xlib *xlib = rdna4x_v4_ensure_xlib(&backendError);
    if (!xlib) {
        rdna4x_translation_error(error, role, name, nil, RDNA4X_E_UNAVAILABLE, backendError.localizedDescription);
        return NO;
    }
    NSString *dir = rdna4x_v4_user_dir();
    const BOOL useMem = (!dir && rdna4x_v4_memcache_active());
    if (useMem) dir = @RDNA4X_MEMCACHE_DIR;
    if (!dir) {
        rdna4x_translation_error(error, role, name, nil, RDNA4X_E_UNAVAILABLE,
                                 @"ABI v4 translation cache is unavailable");
        return NO;
    }
    NSData *bc = rdna4_fn_bitcode_data(fn);
    if (!bc.length) {
        rdna4x_translation_error(error, role, name, nil, RDNA4X_E_CAP, @"function has no bitcodeData");
        return NO;
    }
    NSString *airSha = rdna4_fn_air_sha(fn) ?: rdna4_sha256hex(bc);
    NSString *sha = lk ? lk->lsha : airSha;
    if (rasterSamples != 0u) {
        char msSha[65];
        if (rdna4x_msaa_sha(msSha, sha.UTF8String, rasterSamples) != 0) {
            rdna4x_translation_error(error, role, name, sha, RDNA4X_E_CAP,
                                     @"invalid raster sample count for ABI v4 MSAA specialization");
            return NO;
        }
        sha = [NSString stringWithUTF8String:msSha];
    }
    if (!useMem) {
        rdna4x_capture_request(dir, sha, name, role, bc, lk ? lk->deps : nil);
        char spvp[RDNA4X_PATH_MAX], metap[RDNA4X_PATH_MAX]; struct stat sb;
        if (rdna4x_file_path(spvp, sizeof spvp, dir.fileSystemRepresentation, sha.UTF8String, RDNA4X_EXT_SPV) &&
            stat(spvp, &sb) == 0 && S_ISREG(sb.st_mode) &&
            rdna4x_file_path(metap, sizeof metap, dir.fileSystemRepresentation, sha.UTF8String, RDNA4X_EXT_META)) {
            NSData *mdata = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:metap]];
            if (mdata.length && rdna4x_v4_meta_is_compatible((const char *)mdata.bytes, mdata.length, 0)) {
                if (outSpv) *outSpv = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:spvp]];
                if (outMetaData) *outMetaData = mdata;
                return YES;
            }
        }
    }
    if (rdna4x_v4_memcache_lookup(sha, NULL, NULL, NULL)) {
        return YES;
    }

    uint32_t inflightSlot = UINT32_MAX;
    char peerErr[GARNET_XLATE_ERR_MAX] = "";
    const int inflightRole = garnet_xlate_inflight_begin(&rdna4x_inflight, 'S', sha.UTF8String,
                                                         peerErr, sizeof peerErr, &inflightSlot);
    if (inflightRole == GARNET_XLATE_FOLLOWER_OK) return YES;
    if (inflightRole == GARNET_XLATE_FOLLOWER_FAIL) {
        NSString *reason = peerErr[0] ? [NSString stringWithUTF8String:peerErr] : @"ABI v4 translation failed";
        rdna4x_translation_error(error, role, name, sha, RDNA4X_E_REFUSED, reason);
        return NO;
    }
    const BOOL isLeader = (inflightRole == GARNET_XLATE_LEADER);
    if (!useMem) {
        char spvp[RDNA4X_PATH_MAX], metap[RDNA4X_PATH_MAX]; struct stat sb;
        if (rdna4x_file_path(spvp, sizeof spvp, dir.fileSystemRepresentation, sha.UTF8String, RDNA4X_EXT_SPV) &&
            stat(spvp, &sb) == 0 && S_ISREG(sb.st_mode) &&
            rdna4x_file_path(metap, sizeof metap, dir.fileSystemRepresentation, sha.UTF8String, RDNA4X_EXT_META)) {
            NSData *mdata = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:metap]];
            if (mdata.length && rdna4x_v4_meta_is_compatible((const char *)mdata.bytes, mdata.length, 0)) {
                if (outSpv) *outSpv = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:spvp]];
                if (outMetaData) *outMetaData = mdata;
                if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 1, NULL);
                return YES;
            }
        }
    }
    if (rdna4x_v4_memcache_lookup(sha, NULL, NULL, NULL)) {
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 1, NULL);
        return YES;
    }

    rdna4x_memcache_t *mc = RDNA4XL.v4MemcacheInit ? &RDNA4XL.v4Memcache : NULL;
    // Older ABI v4 libraries without folded matmul2d matching still take the separate pre-pass.
    if (!rdna4x_v4_has_module_handles(xlib) &&
        rdna4x_try_matmul2d_prepass(role, name, sha, bc, lk, rasterSamples, dir, mc)) {
        if (!useMem) rdna4x_maybe_trim_dir(dir.fileSystemRepresentation);
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 1, NULL);
        return YES;
    }

    NSUInteger nd = lk ? lk->deps.count : 0;
    NSUInteger nl = lk ? lk->dynlibs.count : 0;
    NSUInteger ni = lk ? lk->intersectionFns.count : 0;
    NSUInteger ntot = nd + nl + ni;
    rdna4x_v4_linked_t *linked = ntot ? (rdna4x_v4_linked_t *)calloc(ntot, sizeof *linked) : NULL;
    if (ntot && !linked) {
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 0, "out of memory preparing ABI v4 linked modules");
        rdna4x_translation_error(error, role, name, sha, RDNA4X_E_IO, @"out of memory preparing ABI v4 linked modules");
        return NO;
    }
    const BOOL tryHandles = rdna4x_v4_has_module_handles(xlib) ? YES : NO;
    rdna4x_v4_linked_handle_t *linkedHandles = (tryHandles && ntot) ? (rdna4x_v4_linked_handle_t *)calloc(ntot, sizeof *linkedHandles) : NULL;
    rdna4x_v4_module_t **ownedLinkedMods = (tryHandles && ntot) ? (rdna4x_v4_module_t **)calloc(ntot, sizeof *ownedLinkedMods) : NULL;
    BOOL handlesOk = tryHandles && (!ntot || (linkedHandles != NULL && ownedLinkedMods != NULL));
    rdna4x_v4_module_t *primaryMod = handlesOk ? rdna4x_v4_mod_acquire(xlib, airSha.UTF8String, (const uint8_t *)bc.bytes, bc.length) : NULL;
    if (!primaryMod) handlesOk = NO;

    NSUInteger li = 0;
    for (NSUInteger i = 0; i < nd; i++) {
        NSDictionary *d = lk->deps[i];
        NSString *dn = d[@"name"];
        NSData *dbc = d[@"bc"];
        NSString *dsha = d[@"sha"];
        linked[li].symbol = dn.length ? (const uint8_t *)dn.UTF8String : NULL;
        linked[li].symbol_len = dn.length ? strlen(dn.UTF8String) : 0u;
        linked[li].air = (const uint8_t *)dbc.bytes;
        linked[li].air_len = dbc.length;
        if (handlesOk) {
            rdna4x_v4_module_t *dm = rdna4x_v4_mod_acquire(xlib, dsha.UTF8String, (const uint8_t *)dbc.bytes, dbc.length);
            if (dm) {
                ownedLinkedMods[li] = dm;
                linkedHandles[li].symbol = linked[li].symbol;
                linkedHandles[li].symbol_len = linked[li].symbol_len;
                linkedHandles[li].module = dm;
            } else {
                handlesOk = NO;
            }
        }
        li++;
    }
    for (NSUInteger i = 0; i < nl; i++) {
        NSDictionary *d = lk->dynlibs[i];
        if (!rdna4dl_v4_payload_supported([d[@"kind"] unsignedIntValue])) continue;
        NSString *dn = d[@"name"];
        NSData *dbc = d[@"data"];
        if (!dbc.length) continue;
        NSString *dsha = d[@"sha"] ?: rdna4_sha256hex(dbc);
        linked[li].symbol = dn.length ? (const uint8_t *)dn.UTF8String : NULL;
        linked[li].symbol_len = dn.length ? strlen(dn.UTF8String) : 0u;
        linked[li].air = (const uint8_t *)dbc.bytes;
        linked[li].air_len = dbc.length;
        if (handlesOk) {
            rdna4x_v4_module_t *dm = rdna4x_v4_mod_acquire(xlib, dsha.UTF8String, (const uint8_t *)dbc.bytes, dbc.length);
            if (dm) {
                ownedLinkedMods[li] = dm;
                linkedHandles[li].symbol = linked[li].symbol;
                linkedHandles[li].symbol_len = linked[li].symbol_len;
                linkedHandles[li].module = dm;
            } else {
                handlesOk = NO;
            }
        }
        li++;
    }
    for (NSUInteger i = 0; i < ni; i++) {
        NSDictionary *d = lk->intersectionFns[i];
        NSString *dn = d[@"name"];
        NSData *dbc = d[@"bc"];
        NSString *dsha = d[@"sha"] ?: rdna4_sha256hex(dbc);
        linked[li].symbol = dn.length ? (const uint8_t *)dn.UTF8String : NULL;
        linked[li].symbol_len = dn.length ? strlen(dn.UTF8String) : 0u;
        linked[li].air = (const uint8_t *)dbc.bytes;
        linked[li].air_len = dbc.length;
        if (handlesOk) {
            rdna4x_v4_module_t *dm = rdna4x_v4_mod_acquire(xlib, dsha.UTF8String, (const uint8_t *)dbc.bytes, dbc.length);
            if (dm) {
                ownedLinkedMods[li] = dm;
                linkedHandles[li].symbol = linked[li].symbol;
                linkedHandles[li].symbol_len = linked[li].symbol_len;
                linkedHandles[li].module = dm;
            } else {
                handlesOk = NO;
            }
        }
        li++;
    }

    rdna4x_v4_work_t work;
    memset(&work, 0, sizeof work);
    work.xlib = xlib;
    work.dir = dir.fileSystemRepresentation;
    work.mc = mc;
    work.sha = sha.UTF8String;
    work.air = (const uint8_t *)bc.bytes;
    work.airLen = bc.length;
    work.mod = handlesOk ? primaryMod : NULL;
    work.entryName = (name.length && ![name isEqualToString:@"?"]) ? name.UTF8String : NULL;
    work.linked = linked;
    work.linkedHandles = handlesOk ? linkedHandles : NULL;
    work.nlinked = li;
    work.profile = rdna4_v4_device_profile();
    work.opts.struct_size = (uint32_t)sizeof work.opts;
    work.opts.version = RDNA4X_V4_ABI_VERSION;
    work.opts.flags = (!role || strcmp(role, "kernel") != 0) ? RDNA4X_V4_OPT_STANDALONE_STAGE : 0u;
    if (rdna4_is_ws()) work.opts.flags |= RDNA4X_V4_OPT_NO_FOLD_MATMUL2D;
    const char *wideEnv = garnet_getenv("GARNET_XLATE_V4_WIDE_BUFFERS", NULL);
    if (wideEnv && strcmp(wideEnv, "1") == 0) work.opts.flags |= RDNA4X_V4_OPT_WIDE_BUFFERS;
    if (RDNA4R.rayQuery && RDNA4R.bufferAddress) {
        if (rdna4_rt_curves_enabled()) work.opts.flags |= RDNA4X_V4_OPT_RT_CURVES;
        if (rdna4_rt_motion_enabled()) work.opts.flags |= RDNA4X_V4_OPT_RT_MOTION;
        work.opts.flags |= RDNA4X_V4_OPT_RT_IFT;
    }
    work.opts.raster_samples = rasterSamples;
    work.wantOut = (outSpv || outMetaData) ? 1 : 0;
    work.rc = -1;

    const uint64_t t0 = rdna4_now();
    const int spawnRc = rdna4x_run_on_worker_stack(rdna4x_v4_translate_worker, &work);
    if (ownedLinkedMods) {
        for (NSUInteger i = 0; i < li; i++) rdna4x_v4_mod_release(xlib, ownedLinkedMods[i]);
        free(ownedLinkedMods);
    }
    free(linkedHandles);
    rdna4x_v4_mod_release(xlib, primaryMod);
    free(linked);
    const double ms = (double)(rdna4_now() - t0) / 1e6;
    if (spawnRc != 0) {
        free(work.outSpv); free(work.outMeta);
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 0, "failed to run ABI v4 translation worker");
        rdna4x_translation_error(error, role, name, sha, RDNA4X_E_IO, @"failed to run ABI v4 translation worker");
        return NO;
    }
    if (work.rc == 0) {
        if (!useMem) rdna4x_maybe_trim_dir(dir.fileSystemRepresentation);
        if (outSpv && work.outSpv && work.outSpvLen >= 20u && !(work.outSpvLen & 3u))
            *outSpv = [NSData dataWithBytesNoCopy:work.outSpv length:work.outSpvLen freeWhenDone:YES];
        else
            free(work.outSpv);
        if (outMetaData && work.outMeta && work.outMetaLen)
            *outMetaData = [NSData dataWithBytesNoCopy:work.outMeta length:work.outMetaLen freeWhenDone:YES];
        else
            free(work.outMeta);
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 1, NULL);
        RDNA4LOG("inproc v4 OK %s '%s' %s: translated in %.0f ms (linked=%lu)",
                 role, name.UTF8String, sha.UTF8String, ms, (unsigned long)li);
        return YES;
    }
    free(work.outSpv); free(work.outMeta);
    NSString *reason = [NSString stringWithUTF8String:work.err[0] ? work.err : "ABI v4 translation failed"];
    if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 0, reason.UTF8String);
    pthread_mutex_lock(&RDNA4XL.mu);
    if (!rdna4x_logged) rdna4x_logged = [NSMutableSet set];
    const BOOL firstLog = ![rdna4x_logged containsObject:sha]; if (firstLog) [rdna4x_logged addObject:sha];
    pthread_mutex_unlock(&RDNA4XL.mu);
    if (firstLog) RDNA4LOG_ERR("inproc v4 FAIL %s '%s' %s: code %d: %s", role, name.UTF8String, sha.UTF8String, work.rc, reason.UTF8String);
    rdna4x_translation_error(error, role, name, sha, RDNA4X_E_REFUSED, reason);
    return NO;
}
GARNET_INTERNAL BOOL rdna4x_translate_fn_with_samples(id fn, const char *role, uint64_t deadlineNs, uint32_t rasterSamples, NSError **error) {
    return rdna4x_translate_fn_with_samples_out(fn, role, deadlineNs, rasterSamples, NULL, NULL, error);
}
GARNET_INTERNAL BOOL rdna4x_translate_fn_with_error(id fn, const char *role, uint64_t deadlineNs, NSError **error) {
    return rdna4x_translate_fn_with_samples(fn, role, deadlineNs, 0u, error);
}

static BOOL rdna4x_v4_collect_linked(RDNA4LinkCtx *lk, rdna4x_v4_linked_t **outArr, size_t *outCount) {
    *outArr = NULL;
    *outCount = 0u;
    if (!lk) return YES;
    NSUInteger nd = lk->deps.count, nl = lk->dynlibs.count, ni = lk->intersectionFns.count;
    NSUInteger ntot = nd + nl + ni;
    if (!ntot) return YES;
    rdna4x_v4_linked_t *arr = (rdna4x_v4_linked_t *)calloc(ntot, sizeof *arr);
    if (!arr) return NO;
    size_t li = 0;
    for (NSUInteger i = 0; i < nd; i++) {
        NSDictionary *d = lk->deps[i];
        NSString *dn = d[@"name"]; NSData *dbc = d[@"bc"];
        arr[li].symbol = dn.length ? (const uint8_t *)dn.UTF8String : NULL;
        arr[li].symbol_len = dn.length ? strlen(dn.UTF8String) : 0u;
        arr[li].air = (const uint8_t *)dbc.bytes; arr[li].air_len = dbc.length;
        li++;
    }
    for (NSUInteger i = 0; i < nl; i++) {
        NSDictionary *d = lk->dynlibs[i];
        if (!rdna4dl_v4_payload_supported([d[@"kind"] unsignedIntValue])) continue;
        NSString *dn = d[@"name"]; NSData *dbc = d[@"data"];
        if (!dbc.length) continue;
        arr[li].symbol = dn.length ? (const uint8_t *)dn.UTF8String : NULL;
        arr[li].symbol_len = dn.length ? strlen(dn.UTF8String) : 0u;
        arr[li].air = (const uint8_t *)dbc.bytes; arr[li].air_len = dbc.length;
        li++;
    }
    for (NSUInteger i = 0; i < ni; i++) {
        NSDictionary *d = lk->intersectionFns[i];
        NSString *dn = d[@"name"]; NSData *dbc = d[@"bc"];
        arr[li].symbol = dn.length ? (const uint8_t *)dn.UTF8String : NULL;
        arr[li].symbol_len = dn.length ? strlen(dn.UTF8String) : 0u;
        arr[li].air = (const uint8_t *)dbc.bytes; arr[li].air_len = dbc.length;
        li++;
    }
    *outArr = arr;
    *outCount = li;
    return YES;
}

typedef struct {
    const rdna4x_v4_xlib *xlib;
    const uint8_t *vAir; size_t vAirLen;
    const rdna4x_v4_module_t *vMod;
    const char *vName;
    const rdna4x_v4_linked_t *vLinked; const rdna4x_v4_linked_handle_t *vLinkedHandles; size_t nVLinked;
    const uint8_t *fAir; size_t fAirLen;
    const rdna4x_v4_module_t *fMod;
    const char *fName;
    const rdna4x_v4_linked_t *fLinked; const rdna4x_v4_linked_handle_t *fLinkedHandles; size_t nFLinked;
    rdna4x_v4_device_profile_t profile;
    rdna4x_v4_compile_options_t opts;
    uint8_t *vSpv; size_t vSpvLen;
    uint8_t *fSpv; size_t fSpvLen;
    uint8_t *meta; size_t metaLen;
    int rc;
    char err[512];
} rdna4x_v4_render_work_t;

static void *rdna4x_v4_render_worker(void *opaque) {
    rdna4x_v4_render_work_t *w = (rdna4x_v4_render_work_t *)opaque;
    if (w->vMod && (!w->fAir || w->fMod) && w->xlib->translate_render_modules) {
        w->rc = w->xlib->translate_render_modules(
            w->vMod,
            w->vName ? (const uint8_t *)w->vName : NULL, w->vName ? strlen(w->vName) : 0u,
            w->vLinkedHandles, w->nVLinked,
            w->fMod,
            w->fName ? (const uint8_t *)w->fName : NULL, w->fName ? strlen(w->fName) : 0u,
            w->fLinkedHandles, w->nFLinked,
            &w->profile, &w->opts,
            &w->vSpv, &w->vSpvLen,
            w->fAir ? &w->fSpv : NULL, w->fAir ? &w->fSpvLen : NULL,
            &w->meta, &w->metaLen,
            w->err, sizeof w->err);
        return NULL;
    }
    if ((w->nVLinked || w->nFLinked) && w->xlib->translate_render_linked) {
        w->rc = w->xlib->translate_render_linked(
            w->vAir, w->vAirLen,
            w->vName ? (const uint8_t *)w->vName : NULL, w->vName ? strlen(w->vName) : 0u,
            w->vLinked, w->nVLinked,
            w->fAir, w->fAirLen,
            w->fName ? (const uint8_t *)w->fName : NULL, w->fName ? strlen(w->fName) : 0u,
            w->fLinked, w->nFLinked,
            &w->profile, &w->opts,
            &w->vSpv, &w->vSpvLen,
            w->fAir ? &w->fSpv : NULL, w->fAir ? &w->fSpvLen : NULL,
            &w->meta, &w->metaLen,
            w->err, sizeof w->err);
        return NULL;
    }
    w->rc = w->xlib->translate_render(
        w->vAir, w->vAirLen,
        w->vName ? (const uint8_t *)w->vName : NULL, w->vName ? strlen(w->vName) : 0u,
        w->fAir, w->fAirLen,
        w->fName ? (const uint8_t *)w->fName : NULL, w->fName ? strlen(w->fName) : 0u,
        &w->profile, &w->opts,
        &w->vSpv, &w->vSpvLen,
        w->fAir ? &w->fSpv : NULL, w->fAir ? &w->fSpvLen : NULL,
        &w->meta, &w->metaLen,
        w->err, sizeof w->err);
    return NULL;
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_render_pair(
    MTLRenderPipelineDescriptor *d, NSData **outVSpv, NSData **outFSpv, NSData **outMetaData, NSString **outRenderSha, NSError **err)
{
    if (outVSpv) *outVSpv = nil;
    if (outFSpv) *outFSpv = nil;
    if (outMetaData) *outMetaData = nil;
    if (outRenderSha) *outRenderSha = nil;
    if (!d || !d.vertexFunction) {
        if (err) *err = rdna4_err(40, @"ABI v4 render pipeline has no vertexFunction");
        return NO;
    }
    if (!rdna4_radv_open(err)) return NO;
    id vfn = d.vertexFunction, ffn = d.fragmentFunction;
    NSError *vLkErr = rdna4_lk_error(vfn);
    NSError *fLkErr = ffn ? rdna4_lk_error(ffn) : nil;
    if (vLkErr || fLkErr) {
        if (err) *err = vLkErr ?: fLkErr;
        return NO;
    }
    RDNA4LinkCtx *vlk = rdna4_lk_for(vfn);
    RDNA4LinkCtx *flk = ffn ? rdna4_lk_for(ffn) : nil;
    const BOOL hasRenderLinks = (vlk && (vlk->deps.count || vlk->dynlibs.count || vlk->intersectionFns.count)) ||
                                (flk && (flk->deps.count || flk->dynlibs.count || flk->intersectionFns.count));
    NSData *vbc = rdna4_fn_bitcode_data(vfn);
    NSData *fbc = ffn ? rdna4_fn_bitcode_data(ffn) : nil;
    if (!vbc.length) {
        if (err) *err = rdna4_err(40, @"ABI v4 vertex function has no bitcodeData");
        return NO;
    }
    if (ffn && !fbc.length) {
        if (err) *err = rdna4_err(40, @"ABI v4 fragment function has no bitcodeData");
        return NO;
    }
    NSString *vname = [vfn respondsToSelector:@selector(name)] ? [vfn name] : nil;
    NSString *fname = (ffn && [ffn respondsToSelector:@selector(name)]) ? [ffn name] : nil;

    rdna4x_v4_compile_options_t opts;
    memset(&opts, 0, sizeof opts);
    opts.struct_size = (uint32_t)sizeof opts;
    opts.version = RDNA4X_V4_ABI_VERSION;
    const char *wideEnv = garnet_getenv("GARNET_XLATE_V4_WIDE_BUFFERS", NULL);
    if (wideEnv && strcmp(wideEnv, "1") == 0) opts.flags |= RDNA4X_V4_OPT_WIDE_BUFFERS;
    if (RDNA4R.rayQuery && RDNA4R.bufferAddress) {
        if (rdna4_rt_curves_enabled()) opts.flags |= RDNA4X_V4_OPT_RT_CURVES;
        if (rdna4_rt_motion_enabled()) opts.flags |= RDNA4X_V4_OPT_RT_MOTION;
        opts.flags |= RDNA4X_V4_OPT_RT_IFT;
    }
    opts.raster_samples = d.rasterSampleCount ? (uint32_t)d.rasterSampleCount : 1u;
    uint32_t maxColor = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        MTLPixelFormat pf = d.colorAttachments[i].pixelFormat;
        opts.color_formats[i] = (uint32_t)pf;
        if (pf != MTLPixelFormatInvalid) maxColor = i + 1u;
    }
    opts.color_format_count = maxColor;
    opts.depth_format = (uint32_t)d.depthAttachmentPixelFormat;
    opts.stencil_format = (uint32_t)d.stencilAttachmentPixelFormat;

    rdna4x_v4_vertex_buffer_layout_t vlayouts[31];
    rdna4x_v4_vertex_attribute_t vattrs[31];
    rdna4x_v4_vertex_descriptor_t vdesc;
    memset(&vdesc, 0, sizeof vdesc);
    const rdna4x_v4_vertex_descriptor_t *vdescPtr = NULL;
    if (d.vertexDescriptor) {
        MTLVertexDescriptor *mvd = d.vertexDescriptor;
        uint32_t usedBufMask = 0u;
        uint32_t nAttrs = 0u;
        for (uint32_t loc = 0u; loc < 31u; loc++) {
            MTLVertexAttributeDescriptor *a = mvd.attributes[loc];
            if (!a || a.format == MTLVertexFormatInvalid) continue;
            if (a.bufferIndex >= 31u) continue;
            vattrs[nAttrs++] = (rdna4x_v4_vertex_attribute_t){
                .attribute_index = loc,
                .format = (uint32_t)a.format,
                .offset = (uint32_t)(a.offset > UINT32_MAX ? UINT32_MAX : a.offset),
                .buffer_index = (uint32_t)a.bufferIndex,
            };
            usedBufMask |= (1u << (uint32_t)a.bufferIndex);
        }
        uint32_t nLayouts = 0u;
        for (uint32_t bi = 0u; bi < 31u; bi++) {
            MTLVertexBufferLayoutDescriptor *l = mvd.layouts[bi];
            if (!l) continue;
            const BOOL needed = ((usedBufMask >> bi) & 1u) != 0u;
            if (!needed && l.stride == 0u && l.stepFunction == MTLVertexStepFunctionPerVertex && l.stepRate == 1u)
                continue;
            vlayouts[nLayouts++] = (rdna4x_v4_vertex_buffer_layout_t){
                .buffer_index = bi,
                .stride = (l.stride >= (NSUInteger)UINT32_MAX) ? UINT32_MAX : (uint32_t)l.stride,
                .step_function = (uint32_t)l.stepFunction,
                .step_rate = (l.stepRate > (NSUInteger)UINT32_MAX) ? UINT32_MAX : (uint32_t)l.stepRate,
            };
        }
        if (nAttrs > 0u || nLayouts > 0u) {
            vdesc.struct_size = (uint32_t)sizeof vdesc;
            vdesc.layouts = nLayouts ? vlayouts : NULL;
            vdesc.layout_count = nLayouts;
            vdesc.attributes = nAttrs ? vattrs : NULL;
            vdesc.attribute_count = nAttrs;
            vdescPtr = &vdesc;
            opts.vertex_descriptor = vdescPtr;
        }
    }

    NSString *vAirSha = rdna4_fn_air_sha(vfn) ?: rdna4_sha256hex(vbc);
    NSString *fAirSha = fbc ? (rdna4_fn_air_sha(ffn) ?: rdna4_sha256hex(fbc)) : nil;
    NSString *vsha = (vlk && vlk->lsha.length) ? vlk->lsha : vAirSha;
    NSString *fsha = fbc ? ((flk && flk->lsha.length) ? flk->lsha : fAirSha) : @"";
    char rsha[65];
    if (rdna4x_v4_render_cache_sha_v2(rsha, vsha.UTF8String, fsha.UTF8String,
                                      opts.color_formats, opts.color_format_count,
                                      opts.depth_format, opts.stencil_format,
                                      opts.raster_samples, vdescPtr) != 0) {
        if (err) *err = rdna4_err(42, @"failed to compute ABI v4 render cache key");
        return NO;
    }
    NSString *rshaNS = [NSString stringWithUTF8String:rsha];
    if (outRenderSha) *outRenderSha = rshaNS;
    if (rdna4_force_fallback()) {
        if (err) *err = rdna4_err(41, @"RDNA4M_FORCE_FALLBACK: render pair treated as a spvcache miss");
        return NO;
    }

    static NSMutableDictionary<NSString *, NSArray<NSData *> *> *v4RenderMem = nil;
    static os_unfair_lock v4RenderMemLock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&v4RenderMemLock);
    NSArray<NSData *> *memHit = v4RenderMem[rshaNS];
    os_unfair_lock_unlock(&v4RenderMemLock);
    if (memHit && memHit.count >= 2) {
        if (outVSpv) *outVSpv = memHit[0];
        if (outMetaData) *outMetaData = memHit[1];
        if (outFSpv) *outFSpv = memHit.count > 2 ? memHit[2] : nil;
        return YES;
    }

    // Check bundled spvcache, user v4 cache, and side dir; cleanly ignore legacy v3 or corrupt entries.
    for (NSString *candDir in rdna4_spv_dirs()) {
        NSString *vp = [candDir stringByAppendingPathComponent:[rshaNS stringByAppendingString:@".v.spv"]];
        NSString *fp = [candDir stringByAppendingPathComponent:[rshaNS stringByAppendingString:@".f.spv"]];
        NSString *mp = [candDir stringByAppendingPathComponent:[rshaNS stringByAppendingString:@".meta.json"]];
        NSData *cv = [NSData dataWithContentsOfFile:vp];
        NSData *cm = [NSData dataWithContentsOfFile:mp];
        NSData *cf = ffn ? [NSData dataWithContentsOfFile:fp] : nil;
        if (cv.length >= 20 && !(cv.length & 3) && cm.length > 0 &&
            (!ffn || (cf.length >= 20 && !(cf.length & 3))) &&
            rdna4x_v4_meta_is_compatible((const char *)cm.bytes, cm.length, 0)) {
            rdna4x_touch_hit(vp, rshaNS);
            NSArray<NSData *> *entry = cf ? @[ cv, cm, cf ] : @[ cv, cm ];
            os_unfair_lock_lock(&v4RenderMemLock);
            if (!v4RenderMem) v4RenderMem = [NSMutableDictionary dictionary];
            if (v4RenderMem.count < 256u && !v4RenderMem[rshaNS]) v4RenderMem[rshaNS] = entry;
            os_unfair_lock_unlock(&v4RenderMemLock);
            if (outVSpv) *outVSpv = cv;
            if (outFSpv) *outFSpv = cf;
            if (outMetaData) *outMetaData = cm;
            RDNA4LOG("v4 render cache hit %s (%lu/%lu B)", rsha, (unsigned long)cv.length, (unsigned long)cf.length);
            return YES;
        }
    }

    if (!rdna4x_active()) {
        if (err) *err = rdna4_err(41, [NSString stringWithFormat:@"render pipeline: not in the bundle's spvcache (%s) and in-process translation is disabled", rsha]);
        return NO;
    }
    const rdna4x_v4_xlib *xlib = rdna4x_v4_ensure_xlib(err);
    if (!xlib) return NO;
    if (hasRenderLinks && !xlib->translate_render_linked) {
        if (err) *err = rdna4_err(42, @"render pipeline linked/binary functions require garnetx_v4_translate_render_linked");
        return NO;
    }

    uint32_t inflightSlot = UINT32_MAX;
    char peerErr[GARNET_XLATE_ERR_MAX] = "";
    const int inflightRole = garnet_xlate_inflight_begin(&rdna4x_inflight, 'R', rsha,
                                                         peerErr, sizeof peerErr, &inflightSlot);
    if (inflightRole == GARNET_XLATE_FOLLOWER_OK) {
        os_unfair_lock_lock(&v4RenderMemLock);
        NSArray<NSData *> *hit = v4RenderMem[rshaNS];
        os_unfair_lock_unlock(&v4RenderMemLock);
        if (hit && hit.count >= 2) {
            if (outVSpv) *outVSpv = hit[0];
            if (outMetaData) *outMetaData = hit[1];
            if (outFSpv) *outFSpv = hit.count > 2 ? hit[2] : nil;
            return YES;
        }
        for (NSString *candDir in rdna4_spv_dirs()) {
            NSString *vp = [candDir stringByAppendingPathComponent:[rshaNS stringByAppendingString:@".v.spv"]];
            NSString *fp = [candDir stringByAppendingPathComponent:[rshaNS stringByAppendingString:@".f.spv"]];
            NSString *mp = [candDir stringByAppendingPathComponent:[rshaNS stringByAppendingString:@".meta.json"]];
            NSData *cv = [NSData dataWithContentsOfFile:vp];
            NSData *cm = [NSData dataWithContentsOfFile:mp];
            NSData *cf = ffn ? [NSData dataWithContentsOfFile:fp] : nil;
            if (cv.length >= 20 && !(cv.length & 3) && cm.length > 0 &&
                (!ffn || (cf.length >= 20 && !(cf.length & 3))) &&
                rdna4x_v4_meta_is_compatible((const char *)cm.bytes, cm.length, 0)) {
                if (outVSpv) *outVSpv = cv;
                if (outFSpv) *outFSpv = cf;
                if (outMetaData) *outMetaData = cm;
                return YES;
            }
        }
    } else if (inflightRole == GARNET_XLATE_FOLLOWER_FAIL) {
        if (err) *err = rdna4_err(42, [NSString stringWithUTF8String:peerErr[0] ? peerErr : "ABI v4 render translation failed"]);
        return NO;
    }
    const BOOL isLeader = (inflightRole == GARNET_XLATE_LEADER);
    os_unfair_lock_lock(&v4RenderMemLock);
    memHit = v4RenderMem[rshaNS];
    os_unfair_lock_unlock(&v4RenderMemLock);
    if (memHit && memHit.count >= 2) {
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 1, NULL);
        if (outVSpv) *outVSpv = memHit[0];
        if (outMetaData) *outMetaData = memHit[1];
        if (outFSpv) *outFSpv = memHit.count > 2 ? memHit[2] : nil;
        return YES;
    }

    RDNA4LOG("render pipeline: not in the bundle's spvcache (%s); trying the in-process translation", rsha);

    rdna4x_v4_linked_t *vLinked = NULL, *fLinked = NULL;
    size_t nVLinked = 0u, nFLinked = 0u;
    if (!rdna4x_v4_collect_linked(vlk, &vLinked, &nVLinked) ||
        !rdna4x_v4_collect_linked(flk, &fLinked, &nFLinked)) {
        free(vLinked); free(fLinked);
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 0, "out of memory preparing ABI v4 render linked modules");
        if (err) *err = rdna4_err(42, @"out of memory preparing ABI v4 render linked modules");
        return NO;
    }

    rdna4x_v4_module_t *vMod = NULL, *fMod = NULL;
    if (rdna4x_v4_has_module_handles(xlib) && !nVLinked && !nFLinked) {
        vMod = rdna4x_v4_mod_acquire(xlib, vAirSha.UTF8String, (const uint8_t *)vbc.bytes, vbc.length);
        if (vMod && fbc) {
            fMod = rdna4x_v4_mod_acquire(xlib, fAirSha.UTF8String, (const uint8_t *)fbc.bytes, fbc.length);
            if (!fMod) { rdna4x_v4_mod_release(xlib, vMod); vMod = NULL; }
        }
    }

    rdna4x_v4_render_work_t work;
    memset(&work, 0, sizeof work);
    work.xlib = xlib;
    work.vAir = (const uint8_t *)vbc.bytes; work.vAirLen = vbc.length;
    work.vMod = vMod;
    work.vName = vname.length ? vname.UTF8String : NULL;
    work.vLinked = vLinked; work.nVLinked = nVLinked;
    work.fAir = fbc ? (const uint8_t *)fbc.bytes : NULL; work.fAirLen = fbc ? fbc.length : 0u;
    work.fMod = fMod;
    work.fName = fname.length ? fname.UTF8String : NULL;
    work.fLinked = fLinked; work.nFLinked = nFLinked;
    work.profile = rdna4_v4_device_profile();
    work.opts = opts;
    work.rc = -1;

    const uint64_t t0 = rdna4_now();
    const int spawnRc = rdna4x_run_on_worker_stack(rdna4x_v4_render_worker, &work);
    rdna4x_v4_mod_release(xlib, fMod);
    rdna4x_v4_mod_release(xlib, vMod);
    free(vLinked); free(fLinked);
    const double ms = (double)(rdna4_now() - t0) / 1e6;
    if (spawnRc != 0) {
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 0, "failed to spawn ABI v4 render worker thread");
        if (err) *err = rdna4_err(42, @"failed to spawn ABI v4 render worker thread");
        return NO;
    }
    if (work.rc != 0 || !work.vSpv || work.vSpvLen < 20 || (work.vSpvLen & 3) || !work.meta || !work.metaLen ||
        (ffn && (!work.fSpv || work.fSpvLen < 20 || (work.fSpvLen & 3)))) {
        NSString *why = [NSString stringWithUTF8String:work.err[0] ? work.err : "ABI v4 render translation failed"];
        if (work.vSpv) xlib->freep(work.vSpv, work.vSpvLen);
        if (work.fSpv) xlib->freep(work.fSpv, work.fSpvLen);
        if (work.meta) xlib->freep(work.meta, work.metaLen);
        if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 0, why.UTF8String);
        RDNA4LOG_ERR("inproc v4 render FAIL '%s'/'%s' %s: code %d: %s",
                     vname.UTF8String ?: "?", fname.UTF8String ?: "(none)", rsha, work.rc, why.UTF8String);
        if (err) *err = rdna4_err(42, why);
        return NO;
    }
    NSData *vData = [NSData dataWithBytes:work.vSpv length:work.vSpvLen];
    NSData *fData = (work.fSpv && work.fSpvLen) ? [NSData dataWithBytes:work.fSpv length:work.fSpvLen] : nil;
    NSData *mData = [NSData dataWithBytes:work.meta length:work.metaLen];
    xlib->freep(work.vSpv, work.vSpvLen);
    if (work.fSpv) xlib->freep(work.fSpv, work.fSpvLen);
    xlib->freep(work.meta, work.metaLen);

    NSArray<NSData *> *memEntry = fData ? @[ vData, mData, fData ] : @[ vData, mData ];
    os_unfair_lock_lock(&v4RenderMemLock);
    if (!v4RenderMem) v4RenderMem = [NSMutableDictionary dictionary];
    if (v4RenderMem.count < 256u && !v4RenderMem[rshaNS]) v4RenderMem[rshaNS] = memEntry;
    os_unfair_lock_unlock(&v4RenderMemLock);

    NSString *dir = rdna4x_v4_user_dir();
    if (dir) {
        char pbuf[RDNA4X_PATH_MAX];
        const char *ds = dir.fileSystemRepresentation;
        if (snprintf(pbuf, sizeof pbuf, "%s/%s.meta.json", ds, rsha) < (int)sizeof pbuf)
            (void)rdna4x_write_atomic(pbuf, mData.bytes, mData.length);
        if (fData && snprintf(pbuf, sizeof pbuf, "%s/%s.f.spv", ds, rsha) < (int)sizeof pbuf)
            (void)rdna4x_write_atomic(pbuf, fData.bytes, fData.length);
        if (snprintf(pbuf, sizeof pbuf, "%s/%s.v.spv", ds, rsha) < (int)sizeof pbuf)
            (void)rdna4x_write_atomic(pbuf, vData.bytes, vData.length);
        rdna4x_maybe_trim_dir(ds);
    }
    if (isLeader) garnet_xlate_inflight_finish(&rdna4x_inflight, inflightSlot, 1, NULL);
    RDNA4LOG("inproc v4 render OK '%s'/'%s' %s: translated in %.0f ms (%lu/%lu B)",
             vname.UTF8String ?: "?", fname.UTF8String ?: "(none)", rsha, ms,
             (unsigned long)vData.length, (unsigned long)fData.length);
    if (outVSpv) *outVSpv = vData;
    if (outFSpv) *outFSpv = fData;
    if (outMetaData) *outMetaData = mData;
    return YES;
}
// Stage 2 linkage helpers for compute/vertex/fragment pipelines (MTLLinkedFunctions + preloadedLibraries + binaryFunctions).
GARNET_INTERNAL BOOL rdna4x_array_nonempty(id obj, const char *prop) {
    SEL s = sel_registerName(prop);
    if (!obj || ![obj respondsToSelector:s]) return NO;
    id v = ((id (*)(id, SEL))objc_msgSend)(obj, s);
    return [v isKindOfClass:[NSArray class]] && [(NSArray *)v count] > 0;
}
GARNET_INTERNAL id rdna4x_prop(id obj, const char *prop) {
    SEL sl = sel_registerName(prop);
    return (obj && [obj respondsToSelector:sl]) ? ((id (*)(id, SEL))objc_msgSend)(obj, sl) : nil;
}
GARNET_INTERNAL BOOL rdna4x_bool_prop(id obj, const char *prop) {
    SEL sl = sel_registerName(prop);
    return (obj && [obj respondsToSelector:sl]) ? ((BOOL (*)(id, SEL))objc_msgSend)(obj, sl) : NO;
}
static BOOL rdna4x_collect_fn_list(NSArray *fns, NSMutableArray<NSDictionary *> *out,
                                   NSMutableDictionary<NSString *, NSString *> *byName,
                                   NSUInteger *totalBytes, NSString **why) {
    for (id f in fns) {
        NSString *nm = [rdna4x_prop(f, "name") isKindOfClass:[NSString class]] ? rdna4x_prop(f, "name") : nil;
        NSData *bc = rdna4_fn_bitcode_data(f);
        if (!nm.length || !bc.length) {
            if (why) *why = [NSString stringWithFormat:@"a linked function ('%@') has no name or no bitcodeData", nm ? nm : @"?"];
            return NO;
        }
        NSString *sha = rdna4_fn_air_sha(f) ?: rdna4_sha256hex(bc);
        NSString *prev = byName[nm];
        if (prev) {
            if ([prev isEqualToString:sha]) continue;
            if (why) *why = [NSString stringWithFormat:@"the name '%@' is linked to two different functions", nm];
            return NO;
        }
        byName[nm] = sha;
        *totalBytes += bc.length;
        if (out.count >= RDNA4X_MAX_DEPS || *totalBytes > RDNA4X_MAX_DEP_AIR || !rdna4x_air_size_ok(bc.length)) {
            if (why) *why = @"too many linked functions or too much bitcode";
            return NO;
        }
        [out addObject:@{ @"name": nm, @"bc": bc, @"sha": sha }];
    }
    return YES;
}
static BOOL rdna4x_is_intersection_fn(id f) {
    if (!f || ![f respondsToSelector:@selector(functionType)]) return NO;
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(f, @selector(functionType)) ==
           (NSUInteger)MTLFunctionTypeIntersection;
}
static int rdna4x_stage3_link_sha(
    char out[65],
    const char *entry_sha,
    size_t ndeps, const char *const *dep_names, const char *const *dep_shas,
    size_t ndynlibs, const char *const *dynlib_names, const char *const *dynlib_shas,
    size_t nvis, const char *const *vis_names, const char *const *vis_shas,
    size_t nift, const char *const *ift_names, const char *const *ift_shas)
{
    if (!out) return -1;
    out[0] = '\0';
    if (!rdna4dl_hex_sha_ok(entry_sha)) return -1;
    if (ndeps > 4096u || ndynlibs > 4096u || nvis > 4096u || nift > 4096u) return -1;
    if ((ndeps && (!dep_names || !dep_shas)) ||
        (ndynlibs && (!dynlib_names || !dynlib_shas)) ||
        (nvis && (!vis_names || !vis_shas)) ||
        (nift && (!ift_names || !ift_shas)))
        return -1;

    size_t total = ndeps + ndynlibs + nvis + nift;
    rdna4dl_key_item_t *items = (rdna4dl_key_item_t *)calloc(total ? total : 1u, sizeof *items);
    if (!items) return -1;

    size_t pos = 0;
    for (size_t i = 0; i < ndeps; i++) {
        if (!dep_names[i] || !dep_names[i][0] || !rdna4dl_hex_sha_ok(dep_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 1u, dep_names[i], dep_shas[i] };
    }
    for (size_t i = 0; i < ndynlibs; i++) {
        if (!dynlib_names[i] || !dynlib_names[i][0] || !rdna4dl_hex_sha_ok(dynlib_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 2u, dynlib_names[i], dynlib_shas[i] };
    }
    for (size_t i = 0; i < nvis; i++) {
        if (!vis_names[i] || !vis_names[i][0] || !rdna4dl_hex_sha_ok(vis_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 3u, vis_names[i], vis_shas[i] };
    }
    for (size_t i = 0; i < nift; i++) {
        if (!ift_names[i] || !ift_names[i][0] || !rdna4dl_hex_sha_ok(ift_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 4u, ift_names[i], ift_shas[i] };
    }
    if (total > 1u) qsort(items, total, sizeof *items, rdna4dl_key_item_cmp);

    rdna4dl_sha256_ctx ctx;
    rdna4dl_sha256_init(&ctx);
    static const char tag[] = "rdna4x-stage3-v1\n";
    rdna4dl_sha256_update(&ctx, tag, sizeof tag - 1u);
    rdna4dl_sha256_update(&ctx, entry_sha, 64u);
    rdna4dl_sha256_update(&ctx, "\n", 1u);
    for (size_t i = 0; i < total; i++) {
        if (i > 0 && rdna4dl_key_item_cmp(&items[i], &items[i - 1u]) == 0) continue;
        uint8_t sec = items[i].section;
        rdna4dl_sha256_update(&ctx, &sec, 1u);
        rdna4dl_sha256_update(&ctx, items[i].name, strlen(items[i].name));
        rdna4dl_sha256_update(&ctx, "\0", 1u);
        rdna4dl_sha256_update(&ctx, items[i].sha, 64u);
        rdna4dl_sha256_update(&ctx, "\n", 1u);
    }
    free(items);

    uint8_t digest[32];
    rdna4dl_sha256_final(&ctx, digest);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; i++) {
        out[i * 2u] = hex[digest[i] >> 4];
        out[i * 2u + 1u] = hex[digest[i] & 0x0Fu];
    }
    out[64] = '\0';
    return 0;
}
// Collects stage linkage: deps (non-intersection linked/binary/private), visibleFns (non-intersection public/groups/binary),
// intersectionFns (MTLFunctionTypeIntersection functions for Stage 3 IFT), and dynlibs (preloadedLibraries + non-intersection binaryFunctions).
static BOOL rdna4x_stage3_link_collect(id linked, id preloaded,
                                       NSArray<NSDictionary *> **depsOut,
                                       NSArray<NSDictionary *> **visibleOut,
                                       NSArray<NSDictionary *> **intersectionOut,
                                       NSArray<NSDictionary *> **dynlibsOut,
                                       NSString **why) {
    NSMutableArray<id> *pubFns = [NSMutableArray array];
    NSMutableArray<id> *privFns = [NSMutableArray array];
    NSMutableArray<id> *binFns = [NSMutableArray array];
    NSMutableArray<id> *iftRaw = [NSMutableArray array];
    {
        id v = rdna4x_prop(linked, "functions");
        if ([v isKindOfClass:[NSArray class]]) {
            for (id fnObj in (NSArray *)v) {
                if (rdna4x_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                else [pubFns addObject:fnObj];
            }
        }
        v = rdna4x_prop(linked, "binaryFunctions");
        if ([v isKindOfClass:[NSArray class]]) {
            for (id fnObj in (NSArray *)v) {
                if (rdna4x_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                else { [pubFns addObject:fnObj]; [binFns addObject:fnObj]; }
            }
        }
        v = rdna4x_prop(linked, "privateFunctions");
        if ([v isKindOfClass:[NSArray class]]) {
            for (id fnObj in (NSArray *)v) {
                if (rdna4x_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                else [privFns addObject:fnObj];
            }
        }
    }
    id gr = rdna4x_prop(linked, "groups");
    if ([gr isKindOfClass:[NSDictionary class]]) {
        for (id k in [(NSDictionary *)gr allKeys]) {
            id v = ((NSDictionary *)gr)[k];
            if ([v isKindOfClass:[NSArray class]]) {
                for (id fnObj in (NSArray *)v) {
                    if (rdna4x_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                    else [pubFns addObject:fnObj];
                }
            }
        }
    }
    if (!intersectionOut && iftRaw.count > 0) {
        if (why) *why = @"intersection functions are not permitted on this pipeline stage";
        return NO;
    }

    NSMutableArray<NSDictionary *> *visArr = [NSMutableArray array];
    NSMutableDictionary<NSString *, NSString *> *visByName = [NSMutableDictionary dictionary];
    NSUInteger visBytes = 0;
    if (!rdna4x_collect_fn_list(pubFns, visArr, visByName, &visBytes, why)) return NO;

    NSMutableArray<NSDictionary *> *depArr = [visArr mutableCopy];
    NSMutableDictionary<NSString *, NSString *> *depByName = [visByName mutableCopy];
    NSUInteger depBytes = visBytes;
    if (!rdna4x_collect_fn_list(privFns, depArr, depByName, &depBytes, why)) return NO;

    NSMutableArray<NSDictionary *> *iftArr = [NSMutableArray array];
    NSMutableDictionary<NSString *, NSString *> *iftByName = [NSMutableDictionary dictionary];
    NSUInteger iftBytes = 0;
    if (!rdna4x_collect_fn_list(iftRaw, iftArr, iftByName, &iftBytes, why)) return NO;

    NSMutableArray<NSDictionary *> *libArr = [NSMutableArray array];
    NSMutableSet<NSString *> *seenMods = [NSMutableSet set];
    NSUInteger libBytes = 0;
    if ([preloaded isKindOfClass:[NSArray class]]) {
        for (id lib in (NSArray *)preloaded) {
            if (![lib respondsToSelector:@selector(rdna4PayloadModules)] ||
                ![lib respondsToSelector:@selector(installName)]) {
                if (why) *why = @"preloadedLibraries contains an unsupported dynamic library object";
                return NO;
            }
            NSArray<NSDictionary *> *mods = [(id<RDNA4DynamicLibraryInternal>)lib rdna4PayloadModules];
            if (!mods.count) {
                if (why) *why = @"preloaded dynamic library has no AIR/LLVM payload modules";
                return NO;
            }
            for (NSDictionary *m in mods) {
                NSString *mname = m[@"name"];
                NSData *mdata = m[@"data"];
                NSString *msha = m[@"sha"];
                NSNumber *mkind = m[@"kind"];
                if (!mname.length || !mdata.length || !msha.length || !mkind) {
                    if (why) *why = @"preloaded dynamic library module entry is malformed";
                    return NO;
                }
                NSString *dedup = [NSString stringWithFormat:@"%@|%@", mname, msha];
                if ([seenMods containsObject:dedup]) continue;
                [seenMods addObject:dedup];
                if (libArr.count >= RDNA4X_MAX_DEPS || mdata.length > RDNA4DL_MAX_FILE_BYTES - libBytes) {
                    if (why) *why = @"too many preloaded dynamic library modules or total size exceeds limit";
                    return NO;
                }
                libBytes += mdata.length;
                [libArr addObject:m];
            }
        }
    }
    // Expose binaryFunctions to direct external symbol linking alongside preloadedLibraries.
    if (binFns.count) {
        for (id bf in binFns) {
            NSString *nm = [rdna4x_prop(bf, "name") isKindOfClass:[NSString class]] ? rdna4x_prop(bf, "name") : nil;
            NSData *bc = rdna4_fn_bitcode_data(bf);
            if (!nm.length || !bc.length) continue;
            NSString *sha = rdna4_fn_air_sha(bf) ?: rdna4_sha256hex(bc);
            NSString *dedup = [NSString stringWithFormat:@"binfn:%@|%@", nm, sha];
            if ([seenMods containsObject:dedup]) continue;
            [seenMods addObject:dedup];
            if (libArr.count >= RDNA4X_MAX_DEPS || bc.length > RDNA4DL_MAX_FILE_BYTES - libBytes) {
                if (why) *why = @"too many preloaded dynamic library / binaryFunction modules or total size exceeds limit";
                return NO;
            }
            libBytes += bc.length;
            [libArr addObject:@{ @"name": [NSString stringWithFormat:@"binfn:%@", nm],
                                 @"kind": @(RDNA4DL_PAYLOAD_AIR_BITCODE),
                                 @"data": bc, @"sha": sha }];
        }
    }

    if (depsOut) *depsOut = depArr;
    if (visibleOut) *visibleOut = visArr;
    if (intersectionOut) *intersectionOut = iftArr;
    if (dynlibsOut) *dynlibsOut = libArr;
    return YES;
}
GARNET_INTERNAL BOOL rdna4x_stage2_link_collect(id linked, id preloaded,
                                       NSArray<NSDictionary *> **depsOut,
                                       NSArray<NSDictionary *> **visibleOut,
                                       NSArray<NSDictionary *> **dynlibsOut,
                                       NSString **why) {
    return rdna4x_stage3_link_collect(linked, preloaded, depsOut, visibleOut, NULL, dynlibsOut, why);
}
static NSString *rdna4x_names(id arr, BOOL groups) {   // a short, bounded list of function names for the log
    NSMutableArray<NSString *> *n = [NSMutableArray array];
    if (groups && [arr isKindOfClass:[NSDictionary class]]) { for (id k in [(NSDictionary *)arr allKeys]) { NSMutableArray *m = [NSMutableArray array]; id v = ((NSDictionary *)arr)[k]; if ([v isKindOfClass:[NSArray class]]) for (id f in v) [m addObject:[rdna4x_prop(f, "name") description] ?: @"?"];
        [n addObject:[NSString stringWithFormat:@"%@=[%@]", k, [m componentsJoinedByString:@","]]]; } }
    else if ([arr isKindOfClass:[NSArray class]]) for (id f in arr) [n addObject:[rdna4x_prop(f, "name") description] ?: @"?"];
    if (n.count > 12) { NSUInteger tot = n.count; [n removeObjectsInRange:NSMakeRange(12, n.count - 12)]; [n addObject:[NSString stringWithFormat:@"... (%lu in all)", (unsigned long)tot]]; }
    return [n componentsJoinedByString:@" "];
}
// desc: an MTLRenderPipelineDescriptor or MTLComputePipelineDescriptor; properties are read by selector.
// Installs the thread-local RDNA4LinkCtx for the stage (slot 0 vertex, 1 fragment, 2 kernel), supporting
// both legacy MTLLinkedFunctions and Metal 3 Stage 2 preloadedLibraries / binaryFunctions / VFTs.
static void rdna4x_linkage_check(id desc, const char *role, const char *linkedProp, const char *preloadProp, const char *name, id fn, int slot) {
    rdna4_lk_install(slot, nil);
    id linked = rdna4x_prop(desc, linkedProp);
    id preloaded = rdna4x_prop(desc, preloadProp);
    const BOOL f = rdna4x_array_nonempty(linked, "functions"), bf = rdna4x_array_nonempty(linked, "binaryFunctions"), pf = rdna4x_array_nonempty(linked, "privateFunctions"), pl = rdna4x_array_nonempty(desc, preloadProp);
    id gr = rdna4x_prop(linked, "groups"); const BOOL gg = [gr isKindOfClass:[NSDictionary class]] && [(NSDictionary *)gr count] > 0;
    const BOOL addBin = (slot == 0 && rdna4x_bool_prop(desc, "supportAddingVertexBinaryFunctions")) ||
                        (slot == 1 && rdna4x_bool_prop(desc, "supportAddingFragmentBinaryFunctions")) ||
                        (slot == 2 && rdna4x_bool_prop(desc, "supportAddingBinaryFunctions"));
    if (!(f || bf || pf || gg || pl || addBin)) return;
    NSString *why = nil; RDNA4LinkCtx *ctx = nil;
    NSArray<NSDictionary *> *deps = nil, *visFns = nil, *iftFns = nil, *dynlibs = nil;
    if (!rdna4x_active()) {
        why = @"this process does not translate in process";
    } else if (!rdna4x_stage3_link_collect(linked, preloaded, &deps, &visFns, &iftFns, &dynlibs, &why)) {
        if (!why) why = @"invalid stage linkage";
    } else if (!deps.count && !dynlibs.count && !visFns.count && !iftFns.count && !addBin) {
        why = @"nothing to link";
    }
    if (!why && fn) {
        NSString *esha = rdna4_fn_air_sha(fn);
        if (!esha) why = @"the entry function has no bitcodeData";
        else {
            const BOOL useStage3 = (iftFns.count > 0);
            const BOOL useStage2 = (useStage3 || dynlibs.count > 0 || visFns.count > 0 || bf || pl || addBin);
            const BOOL requireStage2 = (dynlibs.count > 0 || visFns.count > 0 || deps.count > 0 || f || bf || pf || gg || pl || addBin);
            char key[65];
            int krc = -1;
            if (useStage3) {
                const char *depN[RDNA4X_MAX_DEPS], *depS[RDNA4X_MAX_DEPS];
                const char *libN[RDNA4X_MAX_DEPS], *libS[RDNA4X_MAX_DEPS];
                const char *visN[RDNA4X_MAX_DEPS], *visS[RDNA4X_MAX_DEPS];
                const char *iftN[RDNA4X_MAX_DEPS], *iftS[RDNA4X_MAX_DEPS];
                for (NSUInteger i = 0; i < deps.count; i++) { depN[i] = [deps[i][@"name"] UTF8String]; depS[i] = [deps[i][@"sha"] UTF8String]; }
                for (NSUInteger i = 0; i < dynlibs.count; i++) { libN[i] = [dynlibs[i][@"name"] UTF8String]; libS[i] = [dynlibs[i][@"sha"] UTF8String]; }
                for (NSUInteger i = 0; i < visFns.count; i++) { visN[i] = [visFns[i][@"name"] UTF8String]; visS[i] = [visFns[i][@"sha"] UTF8String]; }
                for (NSUInteger i = 0; i < iftFns.count; i++) { iftN[i] = [iftFns[i][@"name"] UTF8String]; iftS[i] = [iftFns[i][@"sha"] UTF8String]; }
                krc = rdna4x_stage3_link_sha(key, esha.UTF8String,
                                             deps.count, depN, depS,
                                             dynlibs.count, libN, libS,
                                             visFns.count, visN, visS,
                                             iftFns.count, iftN, iftS);
            } else if (useStage2) {
                const char *depN[RDNA4X_MAX_DEPS], *depS[RDNA4X_MAX_DEPS];
                const char *libN[RDNA4X_MAX_DEPS], *libS[RDNA4X_MAX_DEPS];
                const char *visN[RDNA4X_MAX_DEPS], *visS[RDNA4X_MAX_DEPS];
                for (NSUInteger i = 0; i < deps.count; i++) { depN[i] = [deps[i][@"name"] UTF8String]; depS[i] = [deps[i][@"sha"] UTF8String]; }
                for (NSUInteger i = 0; i < dynlibs.count; i++) { libN[i] = [dynlibs[i][@"name"] UTF8String]; libS[i] = [dynlibs[i][@"sha"] UTF8String]; }
                for (NSUInteger i = 0; i < visFns.count; i++) { visN[i] = [visFns[i][@"name"] UTF8String]; visS[i] = [visFns[i][@"sha"] UTF8String]; }
                krc = rdna4dl_stage2_link_sha(key, esha.UTF8String,
                                              deps.count, depN, depS,
                                              dynlibs.count, libN, libS,
                                              visFns.count, visN, visS);
            } else {
                const char *syms[RDNA4X_MAX_DEPS], *shas[RDNA4X_MAX_DEPS];
                for (NSUInteger i = 0; i < deps.count; i++) { syms[i] = [deps[i][@"name"] UTF8String]; shas[i] = [deps[i][@"sha"] UTF8String]; }
                krc = rdna4x_link_sha(key, esha.UTF8String, deps.count, syms, shas);
            }
            if (krc != 0) why = @"cannot form the linked cache key";
            else {
                ctx = [RDNA4LinkCtx new];
                ctx->fn = fn;
                ctx->lsha = [NSString stringWithUTF8String:key];
                ctx->deps = deps;
                ctx->dynlibs = dynlibs;
                ctx->visibleFns = visFns;
                ctx->intersectionFns = iftFns;
                ctx->useStage2 = useStage2;
                ctx->useStage3 = useStage3;
                ctx->requireStage2 = requireStage2 || useStage3;
            }
        }
    }
    if (!ctx && why && fn && (f || bf || pf || gg || pl || addBin) && rdna4x_active()) {
        // Preserve deterministic linkage errors for linkedFunctions/preloadedLibraries instead of silently falling back.
        ctx = [RDNA4LinkCtx new];
        ctx->fn = fn;
        ctx->lsha = @"0000000000000000000000000000000000000000000000000000000000000000";
        ctx->useStage2 = YES;
        ctx->requireStage2 = YES;
        ctx->linkageError = rdna4_err(42, [NSString stringWithFormat:@"%s '%s' linkage rejected: %@",
                                           role, name ? name : "?", why]);
    }
    static NSMutableSet<NSString *> *seen; static NSLock *lk; static dispatch_once_t once; dispatch_once(&once, ^{ seen = [NSMutableSet set]; lk = [NSLock new]; });
    NSString *tag = [NSString stringWithFormat:@"%s|%s|%@|%@", role, name ? name : "?", (ctx && ctx->lsha) ? ctx->lsha : @"-", why ? why : @""]; BOOL first;
    [lk lock]; first = ![seen containsObject:tag]; if (first && seen.count < 1024) [seen addObject:tag]; [lk unlock];
    if (first) RDNA4LOG("LINKAGE %s '%s': functions[%lu] %s | privateFunctions[%lu] %s | groups %s | binaryFunctions %d | preloadedLibraries %d%s%s",
                      role, name ? name : "?", (unsigned long)[(NSArray *)rdna4x_prop(linked, "functions") count], rdna4x_names(rdna4x_prop(linked, "functions"), NO).UTF8String, (unsigned long)[(NSArray *)rdna4x_prop(linked, "privateFunctions") count], rdna4x_names(rdna4x_prop(linked, "privateFunctions"), NO).UTF8String,
                      rdna4x_names(gr, YES).length ? rdna4x_names(gr, YES).UTF8String : "-", bf, pl, (ctx && ctx->lsha) ? " -> resolved in process, key " : "", (ctx && ctx->lsha) ? ctx->lsha.UTF8String : "");
    if (ctx) rdna4_lk_install(slot, ctx);
    if ((!ctx || ctx->linkageError) && first) RDNA4LOG_WARN("LINKAGE IGNORED %s '%s': %s%s%s%s is set - linked functions / preloaded libraries are not resolved for this pipeline (%s)", role, name ? name : "?", f ? "linkedFunctions.functions " : "", bf ? "linkedFunctions.binaryFunctions " : "", pf ? "linkedFunctions.privateFunctions " : "", pl ? "preloadedLibraries" : "", why ? why.UTF8String : "unknown");
}
GARNET_INTERNAL void rdna4x_linkage_render(id d) {
    id vf = rdna4x_prop(d, "vertexFunction"), ff = rdna4x_prop(d, "fragmentFunction");
    rdna4x_linkage_check(d, "vertex", "vertexLinkedFunctions", "vertexPreloadedLibraries", [[rdna4x_prop(vf, "name") description] UTF8String], vf, 0);
    rdna4x_linkage_check(d, "fragment", "fragmentLinkedFunctions", "fragmentPreloadedLibraries", [[rdna4x_prop(ff, "name") description] UTF8String], ff, 1);
}
GARNET_INTERNAL void rdna4x_linkage_compute(id d) {
    id cf = rdna4x_prop(d, "computeFunction");
    rdna4x_linkage_check(d, "compute", "linkedFunctions", "preloadedLibraries", [[rdna4x_prop(cf, "name") description] UTF8String], cf, 2);
}

#endif // !defined(GARNET_SHADER_REQUEST_CAPTURE_ONLY)
