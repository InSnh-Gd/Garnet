//
//  garnet_fw_loader_pure.h — SHA-256 and fail-closed externalized firmware
//  verification engine for Garnet.kext and host unit tests.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

extern "C" {

// Exact ABI layout emitted by tools/gen-fw-manifest.py into __TEXT,__const
// without pointer fields so the table needs no Mach-O relocations.
typedef struct GarnetFwManifestEntry {
    uint32_t id;
    uint32_t expectedSize;
    uint8_t  sha256[32];
    uint8_t  required;
    char     name[24];
    char     filename[28];
    uint8_t  reserved[3];
} GarnetFwManifestEntry;

} // extern "C"

static_assert(sizeof(GarnetFwManifestEntry) == 96u,
              "GarnetFwManifestEntry ABI layout mismatch");

namespace garnet_fw {

constexpr uint32_t kFwChips                  = 2u;   // 0 = Navi 48, 1 = Navi 44
constexpr uint32_t kFwIdCount                = 15u;  // must match amdgpu::FwId::Count
constexpr size_t   kMaxFwBlobBytes           = 2u * 1024u * 1024u;
constexpr size_t   kFwPathCap                = 160u;
constexpr uint32_t kFwMountWaitBudgetMs      = 25000u; // slow SATA/HDD, FileVault, or APFS crash-replay Data mount
constexpr uint32_t kFwMountMinWaitBudgetMs   = 4000u;  // floor for short explicit garnet-boot-timeout overrides
constexpr uint32_t kFwMountDeadlineReserveMs = 10000u; // post-mount bring-up reserve for explicit timeouts
constexpr uint32_t kFwMountFastPhaseMs       = 1000u;  // 50 ms polling during first 1 s (zero NVMe latency regression)
constexpr uint32_t kFwMountMidPhaseMs        = 5000u;  // 100 ms polling from 1 s to 5 s
constexpr uint32_t kFwMountPollSliceMs       = 50u;
constexpr uint32_t kFwMountMidPollSliceMs    = 100u;
constexpr uint32_t kFwMountSlowPollSliceMs   = 250u;
constexpr char     kFirmwareDirPath[]        = "/Library/Application Support/Garnet/firmware";

// Stepped poll interval for APFS root/Data firmlink mount waits:
// 50 ms for [0, 1 s), 100 ms for [1 s, 5 s), 250 ms for [5 s, budgetMs),
// clamped to the remaining budget so callers never overshoot budgetMs.
constexpr uint32_t next_mount_poll_slice_ms(uint32_t waitedMs, uint32_t budgetMs) {
    if (waitedMs >= budgetMs) return 0u;
    const uint32_t remaining = budgetMs - waitedMs;
    uint32_t slice = kFwMountSlowPollSliceMs;
    if (waitedMs < kFwMountFastPhaseMs) {
        slice = kFwMountPollSliceMs;
    } else if (waitedMs < kFwMountMidPhaseMs) {
        slice = kFwMountMidPollSliceMs;
    }
    return slice < remaining ? slice : remaining;
}

// Watchdog-bounded firmware mount wait budget.
// - When boot deadline is disabled (0) or left at default (!deadlineExplicit),
//   uses the full kFwMountWaitBudgetMs (25 s) paired with a bounded one-shot
//   deadline extension in GarnetDriverCore so slow disks never trigger false
//   watchdog reboots.
// - When the user explicitly overrides garnet-boot-timeout (deadlineExplicit),
//   caps mount wait strictly below activeDeadlineMs, keeping post-mount headroom.
constexpr uint32_t effective_mount_wait_budget_ms(uint32_t activeDeadlineMs, bool deadlineExplicit) {
    if (activeDeadlineMs == 0u || !deadlineExplicit) {
        return kFwMountWaitBudgetMs;
    }
    if (activeDeadlineMs <= kFwMountDeadlineReserveMs) {
        const uint32_t half = activeDeadlineMs / 2u;
        return half < kFwMountWaitBudgetMs ? half : kFwMountWaitBudgetMs;
    }
    const uint32_t avail = activeDeadlineMs - kFwMountDeadlineReserveMs;
    if (avail < kFwMountMinWaitBudgetMs) return kFwMountMinWaitBudgetMs;
    if (avail > kFwMountWaitBudgetMs) return kFwMountWaitBudgetMs;
    return avail;
}

enum class FwLoadStatus : uint32_t {
    NotLoaded = 0u,
    ReadyEmbedded,
    ReadyExternal,
    NoChipSelected,
    ManifestIncomplete,
    DirMissing,
    DirBadAttrs,
    BlobBadPath,
    BlobMissing,
    BlobSymlink,
    BlobBadAttrs,
    BlobSizeMismatch,
    BlobAllocFailed,
    BlobReadFailed,
    BlobHashMismatch,
};

inline const char *status_name(FwLoadStatus s) {
    switch (s) {
    case FwLoadStatus::NotLoaded:          return "not-loaded";
    case FwLoadStatus::ReadyEmbedded:      return "ready-embedded";
    case FwLoadStatus::ReadyExternal:      return "ready-external";
    case FwLoadStatus::NoChipSelected:     return "no-chip";
    case FwLoadStatus::ManifestIncomplete: return "manifest-incomplete";
    case FwLoadStatus::DirMissing:         return "dir-missing";
    case FwLoadStatus::DirBadAttrs:        return "dir-bad-attrs";
    case FwLoadStatus::BlobBadPath:        return "blob-bad-path";
    case FwLoadStatus::BlobMissing:        return "blob-missing";
    case FwLoadStatus::BlobSymlink:        return "blob-symlink";
    case FwLoadStatus::BlobBadAttrs:       return "blob-bad-attrs";
    case FwLoadStatus::BlobSizeMismatch:   return "blob-size-mismatch";
    case FwLoadStatus::BlobAllocFailed:    return "alloc-failed";
    case FwLoadStatus::BlobReadFailed:     return "blob-read-failed";
    case FwLoadStatus::BlobHashMismatch:   return "blob-hash-mismatch";
    }
    return "unknown";
}

inline bool fw_status_blocks_bringup(FwLoadStatus s) {
    return s != FwLoadStatus::ReadyEmbedded && s != FwLoadStatus::ReadyExternal;
}

// ---------------------------------------------------------------------------
// Freestanding FIPS 180-4 SHA-256 (32-bit integer arithmetic)
// ---------------------------------------------------------------------------

struct Sha256 {
    uint32_t h[8];
    uint64_t totalBytes;
    uint8_t  block[64];
    size_t   blockLen;

    static inline uint32_t rotr32(uint32_t x, uint32_t n) {
        return (x >> n) | (x << (32u - n));
    }

    static inline uint32_t load_be32(const uint8_t *p) {
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8)  |
               static_cast<uint32_t>(p[3]);
    }

    static inline void store_be32(uint8_t *p, uint32_t v) {
        p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 8)  & 0xFFu);
        p[3] = static_cast<uint8_t>(v & 0xFFu);
    }

    inline void init() {
        h[0] = 0x6a09e667u;
        h[1] = 0xbb67ae85u;
        h[2] = 0x3c6ef372u;
        h[3] = 0xa54ff53au;
        h[4] = 0x510e527fu;
        h[5] = 0x9b05688cu;
        h[6] = 0x1f83d9abu;
        h[7] = 0x5be0cd19u;
        totalBytes = 0ULL;
        blockLen = 0u;
    }

    inline void compress(const uint8_t chunk[64]) {
        static constexpr uint32_t kRound[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
            0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
            0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
            0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
            0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };

        uint32_t w[64];
        for (uint32_t i = 0u; i < 16u; ++i) {
            w[i] = load_be32(chunk + i * 4u);
        }
        for (uint32_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
            const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

        for (uint32_t i = 0u; i < 64u; ++i) {
            const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + S1 + ch + kRound[i] + w[i];
            const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;

            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }

        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }

    inline void update(const uint8_t *data, size_t len) {
        if (!data || len == 0u) return;
        totalBytes += static_cast<uint64_t>(len);

        size_t pos = 0u;
        if (blockLen > 0u) {
            while (pos < len && blockLen < 64u) {
                block[blockLen++] = data[pos++];
            }
            if (blockLen == 64u) {
                compress(block);
                blockLen = 0u;
            }
        }
        while (pos + 64u <= len) {
            compress(data + pos);
            pos += 64u;
        }
        while (pos < len) {
            block[blockLen++] = data[pos++];
        }
    }

    inline void final(uint8_t out[32]) {
        const uint64_t totalBits = totalBytes << 3u;
        block[blockLen++] = 0x80u;
        if (blockLen > 56u) {
            while (blockLen < 64u) block[blockLen++] = 0u;
            compress(block);
            blockLen = 0u;
        }
        while (blockLen < 56u) block[blockLen++] = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            block[56u + i] = static_cast<uint8_t>((totalBits >> (56u - i * 8u)) & 0xFFu);
        }
        compress(block);
        blockLen = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            store_be32(out + i * 4u, h[i]);
        }
    }
};

inline void sha256_buffer(const uint8_t *data, size_t len, uint8_t out[32]) {
    Sha256 st;
    st.init();
    if (data && len > 0u) {
        st.update(data, len);
    }
    st.final(out);
}

inline bool digest_equal_ct(const uint8_t a[32], const uint8_t b[32]) {
    if (!a || !b) return false;
    uint32_t diff = 0u;
    for (uint32_t i = 0u; i < 32u; ++i) {
        diff |= static_cast<uint32_t>(a[i] ^ b[i]);
    }
    return diff == 0u;
}

// ---------------------------------------------------------------------------
// Path, directory, regular-file attribute, and payload validation (fail-closed)
// ---------------------------------------------------------------------------

inline bool is_safe_filename(const char *filename) {
    if (!filename || filename[0] == '\0' || filename[0] == '.') return false;
    size_t len = 0u;
    bool prevDot = false;
    while (filename[len] != '\0') {
        if (len >= 27u) return false;
        const unsigned char c = static_cast<unsigned char>(filename[len]);
        const bool ok =
            (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') ||
            c == '_' || c == '-' || c == '.';
        if (!ok) return false;
        if (c == '.' && prevDot) return false; // reject ".."
        prevDot = (c == '.');
        ++len;
    }
    if (len < 5u) return false; // at least "a.bin"
    return filename[len - 4u] == '.' &&
           filename[len - 3u] == 'b' &&
           filename[len - 2u] == 'i' &&
           filename[len - 1u] == 'n';
}

inline bool build_blob_path(const char *filename, char *outBuf, size_t outCap) {
    if (!outBuf || outCap == 0u) return false;
    outBuf[0] = '\0';
    if (!is_safe_filename(filename)) return false;

    size_t dirLen = 0u;
    while (kFirmwareDirPath[dirLen] != '\0') ++dirLen;
    size_t fileLen = 0u;
    while (filename[fileLen] != '\0') ++fileLen;

    const size_t total = dirLen + 1u + fileLen;
    if (total + 1u > outCap) return false;

    for (size_t i = 0u; i < dirLen; ++i) outBuf[i] = kFirmwareDirPath[i];
    outBuf[dirLen] = '/';
    for (size_t i = 0u; i < fileLen; ++i) outBuf[dirLen + 1u + i] = filename[i];
    outBuf[total] = '\0';
    return true;
}

struct VnodeAttrs {
    bool     attrsValid { false };
    bool     isDir      { false };
    bool     isReg      { false };
    bool     isSymlink  { false };
    uint32_t uid        { 0xFFFFFFFFu };
    uint32_t mode       { 0777u };
    uint64_t size       { 0ULL };
};

// Bounded stepped-poll wait helper shared between fw_vfs_loader.cpp and host unit tests.
// Attempts `tryStatOnce` immediately (0 ms latency when already mounted); retries only
// transient mount errors (e.g. ENOENT / EAGAIN) using next_mount_poll_slice_ms() up to
// `budgetMs`, failing closed immediately on any non-transient error.
inline bool wait_for_fw_dir(
    const char *path,
    uint32_t budgetMs,
    bool (*tryStatOnce)(void *ctx, const char *path, VnodeAttrs *outAttrs,
                        bool *outTransient, bool *outNotFound),
    void (*sleepMs)(void *ctx, uint32_t ms),
    void *ctx,
    VnodeAttrs *outAttrs,
    bool *outNotFound,
    uint32_t *outWaitedMs = nullptr,
    uint32_t *outPolls = nullptr
) {
    if (outAttrs) *outAttrs = VnodeAttrs {};
    if (outNotFound) *outNotFound = false;
    if (outWaitedMs) *outWaitedMs = 0u;
    if (outPolls) *outPolls = 0u;
    if (!path || !tryStatOnce) {
        if (outNotFound) *outNotFound = true;
        return false;
    }

    uint32_t waitedMs = 0u;
    uint32_t polls = 0u;
    for (;;) {
        VnodeAttrs attrs {};
        bool transient = false;
        bool notFound = false;
        ++polls;
        if (tryStatOnce(ctx, path, &attrs, &transient, &notFound)) {
            if (outAttrs) *outAttrs = attrs;
            if (outNotFound) *outNotFound = false;
            if (outWaitedMs) *outWaitedMs = waitedMs;
            if (outPolls) *outPolls = polls;
            return true;
        }
        const uint32_t slice = transient ? next_mount_poll_slice_ms(waitedMs, budgetMs) : 0u;
        if (slice == 0u) {
            if (outNotFound) *outNotFound = notFound;
            if (outWaitedMs) *outWaitedMs = waitedMs;
            if (outPolls) *outPolls = polls;
            return false;
        }
        if (sleepMs) {
            sleepMs(ctx, slice);
        }
        waitedMs += slice;
    }
}

inline FwLoadStatus validate_dir_attrs(const VnodeAttrs &a) {
    if (!a.attrsValid) return FwLoadStatus::DirBadAttrs;
    if (a.isSymlink) return FwLoadStatus::DirBadAttrs;
    if (!a.isDir) return FwLoadStatus::DirBadAttrs;
    if (a.uid != 0u) return FwLoadStatus::DirBadAttrs;
    if ((a.mode & 0022u) != 0u) return FwLoadStatus::DirBadAttrs;
    return FwLoadStatus::ReadyExternal;
}

inline FwLoadStatus validate_file_attrs(const VnodeAttrs &a, uint32_t expectedSize) {
    if (expectedSize == 0u || expectedSize > kMaxFwBlobBytes) {
        return FwLoadStatus::BlobSizeMismatch;
    }
    if (!a.attrsValid) return FwLoadStatus::BlobBadAttrs;
    if (a.isSymlink) return FwLoadStatus::BlobSymlink;
    if (!a.isReg) return FwLoadStatus::BlobBadAttrs;
    if (a.uid != 0u) return FwLoadStatus::BlobBadAttrs;
    if ((a.mode & 0022u) != 0u) return FwLoadStatus::BlobBadAttrs;
    if (a.size != static_cast<uint64_t>(expectedSize)) {
        return FwLoadStatus::BlobSizeMismatch;
    }
    return FwLoadStatus::ReadyExternal;
}

inline FwLoadStatus verify_blob_bytes(const uint8_t *data, size_t len,
                                      uint32_t expectedSize,
                                      const uint8_t expectedSha256[32]) {
    if (expectedSize == 0u || expectedSize > kMaxFwBlobBytes) {
        return FwLoadStatus::BlobSizeMismatch;
    }
    if (!data || len != static_cast<size_t>(expectedSize)) {
        return FwLoadStatus::BlobSizeMismatch;
    }
    uint8_t digest[32];
    sha256_buffer(data, len, digest);
    if (!digest_equal_ct(digest, expectedSha256)) {
        return FwLoadStatus::BlobHashMismatch;
    }
    return FwLoadStatus::ReadyExternal;
}

inline bool manifest_chip_complete(const GarnetFwManifestEntry entries[kFwIdCount]) {
    if (!entries) return false;
    bool hasAnyRequired = false;
    for (uint32_t i = 0u; i < kFwIdCount; ++i) {
        const GarnetFwManifestEntry &e = entries[i];
        if (e.id != i) return false;
        if (e.required != 0u) {
            hasAnyRequired = true;
            if (e.expectedSize == 0u || e.expectedSize > kMaxFwBlobBytes) return false;
            if (!is_safe_filename(e.filename)) return false;
        }
    }
    return hasAnyRequired;
}

// ---------------------------------------------------------------------------
// Host-testable + Kernel-reusable External Firmware Cache & S3 Wired Retention
// ---------------------------------------------------------------------------

struct VfsOps {
    void *ctx;
    // Open & stat the firmware root directory without following symlinks.
    bool (*stat_dir)(void *ctx, const char *path, VnodeAttrs *outAttrs, bool *outNotFound);
    // Open a blob file with FREAD | O_NOFOLLOW + VNODE_LOOKUP_NOFOLLOW and read its attrs.
    // Returns non-null opaque handle on success; nullptr on error (sets outNotFound / outWasSymlink).
    void *(*open_file)(void *ctx, const char *path, VnodeAttrs *outAttrs,
                       bool *outNotFound, bool *outWasSymlink);
    // Read exact `len` bytes from offset 0 into `dst`.
    bool (*read_file)(void *ctx, void *fileHandle, uint8_t *dst, size_t len);
    // Close previously opened file handle.
    void (*close_file)(void *ctx, void *fileHandle);
    // Allocate a 64-byte-aligned wired buffer of at least `len` bytes.
    uint8_t *(*alloc_aligned64)(void *ctx, size_t len, void **outAllocHandle, size_t *outAllocSize);
    // Free a buffer returned by alloc_aligned64.
    void (*free_aligned64)(void *ctx, void *allocHandle, size_t allocSize);
};

struct LoadedSlot {
    uint8_t *data;
    size_t   size;
    void    *allocHandle;
    size_t   allocSize;
};

struct ExternalCache {
    LoadedSlot   slots[kFwIdCount];
    bool         loaded;
    uint32_t     loadedChip;
    FwLoadStatus status;
    uint32_t     failedId;
    uint32_t     loadedBlobCount;
    uint32_t     vfsDirCalls;
    uint32_t     vfsOpenCalls;

    inline void init_zero() {
        for (uint32_t i = 0u; i < kFwIdCount; ++i) {
            slots[i] = LoadedSlot{ nullptr, 0u, nullptr, 0u };
        }
        loaded = false;
        loadedChip = 0xFFFFFFFFu;
        status = FwLoadStatus::NotLoaded;
        failedId = 0xFFFFFFFFu;
        loadedBlobCount = 0u;
        vfsDirCalls = 0u;
        vfsOpenCalls = 0u;
    }

    inline void release(const VfsOps &ops) {
        for (uint32_t i = 0u; i < kFwIdCount; ++i) {
            if (slots[i].allocHandle && ops.free_aligned64) {
                ops.free_aligned64(ops.ctx, slots[i].allocHandle, slots[i].allocSize);
            }
            slots[i] = LoadedSlot{ nullptr, 0u, nullptr, 0u };
        }
        loaded = false;
        loadedChip = 0xFFFFFFFFu;
        loadedBlobCount = 0u;
    }

    // Loads and verifies all manifest-pinned blobs for `chipIndex`.
    // S3 / Mode-1 wired retention invariant: when `loaded && loadedChip == chipIndex`,
    // returns ReadyExternal immediately with ZERO VFS calls.
    inline FwLoadStatus load_for_chip(uint32_t chipIndex,
                                      const GarnetFwManifestEntry manifest[kFwIdCount],
                                      const VfsOps &ops) {
        if (chipIndex >= kFwChips || !manifest) {
            status = FwLoadStatus::NoChipSelected;
            failedId = 0xFFFFFFFFu;
            return status;
        }
        if (loaded && loadedChip == chipIndex) {
            status = FwLoadStatus::ReadyExternal;
            return status;
        }
        if (loaded) {
            release(ops);
        }
        if (!manifest_chip_complete(manifest)) {
            status = FwLoadStatus::ManifestIncomplete;
            failedId = 0xFFFFFFFFu;
            return status;
        }
        if (!ops.stat_dir || !ops.open_file || !ops.read_file ||
            !ops.close_file || !ops.alloc_aligned64 || !ops.free_aligned64) {
            status = FwLoadStatus::DirMissing;
            failedId = 0xFFFFFFFFu;
            return status;
        }

        // 1. Validate canonical root firmware directory.
        VnodeAttrs dirAttrs {};
        bool dirNotFound = false;
        ++vfsDirCalls;
        if (!ops.stat_dir(ops.ctx, kFirmwareDirPath, &dirAttrs, &dirNotFound)) {
            status = dirNotFound ? FwLoadStatus::DirMissing : FwLoadStatus::DirBadAttrs;
            failedId = 0xFFFFFFFFu;
            return status;
        }
        const FwLoadStatus dirSt = validate_dir_attrs(dirAttrs);
        if (dirSt != FwLoadStatus::ReadyExternal) {
            status = dirSt;
            failedId = 0xFFFFFFFFu;
            return status;
        }

        // 2. Load and SHA-256-verify each manifest-pinned blob for this chip.
        uint32_t count = 0u;
        for (uint32_t i = 0u; i < kFwIdCount; ++i) {
            const GarnetFwManifestEntry &e = manifest[i];
            if (e.expectedSize == 0u) {
                if (e.required != 0u) {
                    release(ops);
                    status = FwLoadStatus::ManifestIncomplete;
                    failedId = i;
                    return status;
                }
                continue;
            }

            char path[kFwPathCap];
            if (!build_blob_path(e.filename, path, sizeof(path))) {
                release(ops);
                status = FwLoadStatus::BlobBadPath;
                failedId = i;
                return status;
            }

            VnodeAttrs fileAttrs {};
            bool notFound = false;
            bool wasSymlink = false;
            ++vfsOpenCalls;
            void *fh = ops.open_file(ops.ctx, path, &fileAttrs, &notFound, &wasSymlink);
            if (!fh) {
                if (wasSymlink) {
                    release(ops);
                    status = FwLoadStatus::BlobSymlink;
                    failedId = i;
                    return status;
                }
                if (notFound && e.required == 0u) {
                    // Optional blob (e.g. VCN) absent on disk: keep nullptr/0.
                    continue;
                }
                release(ops);
                status = notFound ? FwLoadStatus::BlobMissing : FwLoadStatus::BlobBadAttrs;
                failedId = i;
                return status;
            }

            const FwLoadStatus attrSt = validate_file_attrs(fileAttrs, e.expectedSize);
            if (attrSt != FwLoadStatus::ReadyExternal) {
                ops.close_file(ops.ctx, fh);
                release(ops);
                status = attrSt;
                failedId = i;
                return status;
            }

            void *allocHandle = nullptr;
            size_t allocSize = 0u;
            uint8_t *buf = ops.alloc_aligned64(ops.ctx, e.expectedSize, &allocHandle, &allocSize);
            if (!buf || !allocHandle) {
                if (allocHandle) ops.free_aligned64(ops.ctx, allocHandle, allocSize);
                ops.close_file(ops.ctx, fh);
                release(ops);
                status = FwLoadStatus::BlobAllocFailed;
                failedId = i;
                return status;
            }

            const bool readOk = ops.read_file(ops.ctx, fh, buf, e.expectedSize);
            ops.close_file(ops.ctx, fh);
            if (!readOk) {
                ops.free_aligned64(ops.ctx, allocHandle, allocSize);
                release(ops);
                status = FwLoadStatus::BlobReadFailed;
                failedId = i;
                return status;
            }

            const FwLoadStatus hashSt = verify_blob_bytes(buf, e.expectedSize, e.expectedSize, e.sha256);
            if (hashSt != FwLoadStatus::ReadyExternal) {
                ops.free_aligned64(ops.ctx, allocHandle, allocSize);
                release(ops);
                status = hashSt;
                failedId = i;
                return status;
            }

            slots[i] = LoadedSlot{ buf, static_cast<size_t>(e.expectedSize), allocHandle, allocSize };
            ++count;
        }

        loaded = true;
        loadedChip = chipIndex;
        loadedBlobCount = count;
        status = FwLoadStatus::ReadyExternal;
        failedId = 0xFFFFFFFFu;
        return status;
    }
};

} // namespace garnet_fw
