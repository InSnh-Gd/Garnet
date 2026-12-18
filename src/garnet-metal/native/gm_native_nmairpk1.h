/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_nmairpk1.h - Deterministic install/first-boot read-only "NMAIRPK1"
 * GFX12 shader pack builder, integrity-verified read-only loader (zero mmap,
 * O_NOFOLLOW, ownership/mode validation, inode-replacement SIGBUS immunity),
 * and Seatbelt-safe in-memory fallback cache for WindowServer / WebKit.GPU /
 * sandboxed App processes.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_NMAIRPK1_H
#define GARNET_METAL_NATIVE_GM_NATIVE_NMAIRPK1_H

#include "gm_native_cache.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace gm::native {

inline constexpr char     kNmairpk1Magic[8]           = {'N', 'M', 'A', 'I', 'R', 'P', 'K', '1'};
inline constexpr uint32_t kNmairpk1FormatVersion      = 1u;
inline constexpr uint32_t kNmairpk1HeaderBytes        = 256u;
inline constexpr uint32_t kNmairpk1TocEntryBytes      = 192u;
inline constexpr uint32_t kNmairpk1MacosBuildMaxBytes = 32u;
inline constexpr uint64_t kNmairpk1MaxPackBytes       = 256ull * 1024ull * 1024ull;
inline constexpr uint32_t kNmairpk1MaxEntries         = 65536u;
inline constexpr uint64_t kNmairpk1DefaultMemCapBytes = 32ull * 1024ull * 1024ull;

enum class Nmairpk1Stage : uint32_t {
    Unknown  = 0u,
    Compute  = 1u,
    Vertex   = 2u,
    Fragment = 3u,
    Object   = 4u,
    Mesh     = 5u,
};

enum class Nmairpk1Status : uint8_t {
    Ok                  = 0u,
    InvalidArg          = 1u,
    DuplicateEntry      = 2u,
    NotFound            = 3u,
    SandboxDenied       = 4u, /* EACCES / EPERM / sandbox_check refusal */
    SymlinkRefused      = 5u, /* O_NOFOLLOW / S_ISLNK */
    BadOwnershipOrMode  = 6u, /* Non-root when required or group/world writable */
    CorruptHeader       = 7u,
    UnsupportedVersion  = 8u,
    TruncatedOrOverflow = 9u,
    CorruptHash         = 10u, /* Full-file SHA-256 mismatch */
    IdentityMismatch    = 11u, /* Source metallib / macOS build / compiler ABI mismatch */
    IoError             = 12u,
};

const char *nmairpk1_status_name(Nmairpk1Status status);

struct Nmairpk1Identity {
    Sha256Digest source_metallib_sha256 = {};
    std::string  macos_build; /* Dynamic OS build string (e.g. from kern.osversion), <= 31 ASCII chars */
    Sha256Digest compiler_abi_sha256    = {};
    uint32_t     gfx_level              = 0u; /* e.g. 12 for GFX12 */
    uint32_t     garnet_abi_version     = 1u;
};

/* Compute canonical compiler/Mesa ABI hash from compiler info digest, Mesa commit, and ABI hash. */
Sha256Digest compute_nmairpk1_compiler_abi_hash(const Sha256Digest &compiler_info_digest,
                                                const std::string &mesa_commit,
                                                uint64_t mesa_abi_hash,
                                                uint32_t compiler_version);

/* Compute canonical pack identity SHA-256 over all Nmairpk1Identity fields. */
Sha256Digest compute_nmairpk1_identity_hash(const Nmairpk1Identity &id);

struct Nmairpk1FunctionRecord {
    std::string          function_name;
    Sha256Digest         variant_key_sha256 = {};
    Nmairpk1Stage        stage              = Nmairpk1Stage::Unknown;
    NativeShaderConfig   shader_config      = {};
    std::vector<uint8_t> isa_bytes;  /* Compiled GFX12 ISA or ELF blob (non-empty) */
    std::vector<uint8_t> meta_bytes; /* Optional reflection/binding metadata */
};

struct Nmairpk1Header {
    uint32_t     format_version         = kNmairpk1FormatVersion;
    uint32_t     header_size            = kNmairpk1HeaderBytes;
    uint32_t     flags                  = 0u;
    uint32_t     gfx_level              = 0u;
    uint32_t     garnet_abi_version     = 0u;
    uint32_t     entry_count            = 0u;
    uint64_t     toc_offset             = 0u;
    uint64_t     toc_bytes              = 0u;
    uint64_t     blob_offset            = 0u;
    uint64_t     blob_bytes             = 0u;
    uint64_t     total_file_bytes       = 0u;
    Sha256Digest source_metallib_sha256 = {};
    Sha256Digest compiler_abi_sha256    = {};
    std::string  macos_build;
    Sha256Digest pack_identity_sha256   = {};
    Sha256Digest file_sha256            = {};
};

/*
 * Deterministic builder for privileged install / first-boot "NMAIRPK1" shader packs.
 * - Sorts entries canonically by (function_name, variant_key_sha256) so output bytes
 *   and full-file SHA-256 are 100% deterministic regardless of insertion order.
 * - Rejects duplicate (function_name, variant_key_sha256) keys fail-closed.
 * - Writes atomically via O_CREAT|O_EXCL|O_NOFOLLOW + fchmod(0644) + write +
 *   non-fatal fsync + rename() (inode replacement prevents SIGBUS in live readers).
 */
class Nmairpk1Builder {
public:
    Nmairpk1Builder() = default;

    void reset();
    void set_identity(const Nmairpk1Identity &id);
    Nmairpk1Status add_function(Nmairpk1FunctionRecord record);

    size_t entry_count() const { return records_.size(); }

    /* Deterministic in-memory serialization with full-file SHA-256 integrity digest. */
    Nmairpk1Status serialize(std::vector<uint8_t> &out_bytes,
                             Sha256Digest *out_file_sha256 = nullptr,
                             std::string *out_error = nullptr) const;

    /*
     * Atomic privileged write: O_CREAT|O_EXCL|O_NOFOLLOW temp file -> 0644 ->
     * write_all -> fsync -> rename() onto target_path. Never mmaps writable paths.
     */
    Nmairpk1Status write_atomic_pack(const std::string &target_path,
                                     Sha256Digest *out_file_sha256 = nullptr,
                                     std::string *out_error = nullptr) const;

    /* Optional fsync hook for testing Seatbelt non-fatal EPERM/ENOTSUP handling. */
    void set_fsync_hook(int (*fn)(int fd)) { fsync_fn_ = fn; }

private:
    Nmairpk1Identity id_ = {};
    std::vector<Nmairpk1FunctionRecord> records_;
    mutable std::atomic<uint64_t> tmp_nonce_{0};
    int (*fsync_fn_)(int fd) = nullptr;
};

/*
 * Validation policy for read-only "NMAIRPK1" loading.
 * Production loaders set require_root_owned=true and forbid_group_or_world_writable=true.
 */
struct Nmairpk1ReadPolicy {
    bool        require_root_owned             = true;
    bool        forbid_group_or_world_writable = true;
    bool        verify_identity                = false;
    Nmairpk1Identity expected_identity         = {};
    /* Optional sandbox pre-check hook: returns true if path is readable, false if Seatbelt denies. */
    bool      (*sandbox_path_readable_fn)(const char *path, void *ctx) = nullptr;
    void       *sandbox_ctx                    = nullptr;
};

/*
 * Hardened read-only "NMAIRPK1" pack loader (zero mmap; reads via O_RDONLY|O_NOFOLLOW
 * into private memory and verifies ownership, mode, bounds, sorted TOC, and full-file
 * SHA-256 before exposing any entry).
 */
class Nmairpk1Reader {
public:
    Nmairpk1Reader() = default;

    void close();

    Nmairpk1Status load_from_bytes(const uint8_t *data,
                                   size_t size,
                                   const Nmairpk1ReadPolicy &policy,
                                   std::string *out_error = nullptr);

    Nmairpk1Status load_from_file(const std::string &path,
                                  const Nmairpk1ReadPolicy &policy,
                                  std::string *out_error = nullptr);

    bool is_loaded() const { return loaded_; }
    const Nmairpk1Header &header() const { return header_; }
    size_t entry_count() const { return toc_.size(); }
    uint64_t loaded_inode() const { return loaded_inode_; }

    /* O(log N) binary-search lookup in the verified sorted TOC. */
    bool find(const std::string &function_name,
              const Sha256Digest &variant_key_sha256,
              Nmairpk1FunctionRecord &out_record) const;

private:
    struct ParsedToc {
        Sha256Digest       name_sha256        = {};
        Sha256Digest       variant_key_sha256 = {};
        uint64_t           name_offset        = 0u;
        uint32_t           name_len           = 0u;
        Nmairpk1Stage      stage              = Nmairpk1Stage::Unknown;
        uint64_t           isa_offset         = 0u;
        uint64_t           isa_size           = 0u;
        uint64_t           meta_offset        = 0u;
        uint64_t           meta_size          = 0u;
        NativeShaderConfig shader_config      = {};
        std::string        name;
    };

    bool                   loaded_       = false;
    uint64_t               loaded_inode_ = 0u;
    Nmairpk1Header         header_       = {};
    std::vector<uint8_t>   blob_storage_;
    std::vector<ParsedToc> toc_;
};

struct Nmairpk1FallbackStats {
    bool           pack_loaded         = false;
    Nmairpk1Status pack_status         = Nmairpk1Status::NotFound;
    uint64_t       pack_hits           = 0u;
    uint64_t       fallback_mem_hits   = 0u;
    uint64_t       fallback_mem_misses = 0u;
    uint64_t       fallback_mem_inserts = 0u;
    uint64_t       fallback_mem_bytes  = 0u;
    uint64_t       fallback_mem_cap    = kNmairpk1DefaultMemCapBytes;
};

/*
 * Read-only pack facade with graceful Seatbelt degradation:
 * - Tries to load the root-owned 0644 "NMAIRPK1" pack read-only.
 * - If Seatbelt (WindowServer / WebKit.GPU / sandboxed App) denies read access,
 *   or if the pack is missing/corrupt/stale, falls back seamlessly to a bounded
 *   in-memory cache without ever attempting disk writes or crashing.
 */
class Nmairpk1CacheWithFallback {
public:
    explicit Nmairpk1CacheWithFallback(uint64_t max_mem_bytes = kNmairpk1DefaultMemCapBytes)
        : max_mem_bytes_(max_mem_bytes) {}

    Nmairpk1Status init_from_file(const std::string &pack_path,
                                  const Nmairpk1ReadPolicy &policy,
                                  std::string *out_error = nullptr);

    bool lookup(const std::string &function_name,
                const Sha256Digest &variant_key_sha256,
                Nmairpk1FunctionRecord &out_record);

    /* Insert compiled record into the bounded in-memory fallback cache. */
    bool insert_memory_fallback(Nmairpk1FunctionRecord record);

    void clear_memory_fallback();

    bool using_memory_fallback() const;
    Nmairpk1FallbackStats stats() const;

private:
    static std::string make_mem_key(const std::string &function_name,
                                    const Sha256Digest &variant_key_sha256);

    mutable std::mutex mu_;
    Nmairpk1Reader reader_;
    Nmairpk1Status pack_status_ = Nmairpk1Status::NotFound;
    uint64_t max_mem_bytes_     = kNmairpk1DefaultMemCapBytes;
    uint64_t mem_bytes_         = 0u;
    uint64_t pack_hits_         = 0u;
    uint64_t mem_hits_          = 0u;
    uint64_t mem_misses_        = 0u;
    uint64_t mem_inserts_       = 0u;
    std::unordered_map<std::string, Nmairpk1FunctionRecord> mem_cache_;
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_NMAIRPK1_H */
