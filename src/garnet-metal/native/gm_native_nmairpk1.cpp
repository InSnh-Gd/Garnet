/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_nmairpk1.cpp - Deterministic "NMAIRPK1" install/first-boot
 * read-only shader pack serializer, atomic O_CREAT|O_EXCL|O_NOFOLLOW + rename()
 * writer, hardened zero-mmap loader, and Seatbelt-safe in-memory fallback cache.
 */
#include "gm_native_nmairpk1.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gm::native {

namespace {

/*
 * "NMAIRPK1" fixed wire header layout (256 bytes, little-endian):
 *   0..7    : magic "NMAIRPK1"
 *   8..11   : format_version (1)
 *   12..15  : header_size (256)
 *   16..19  : flags (0)
 *   20..23  : gfx_level
 *   24..27  : garnet_abi_version
 *   28..31  : entry_count
 *   32..39  : toc_offset
 *   40..47  : toc_bytes
 *   48..55  : blob_offset
 *   56..63  : blob_bytes
 *   64..71  : total_file_bytes
 *   72..103 : source_metallib_sha256 (32 B)
 *   104..135: compiler_abi_sha256 (32 B)
 *   136..167: macos_build_str (32 B NUL-padded ASCII)
 *   168..199: pack_identity_sha256 (32 B)
 *   200..223: reserved (24 B zero)
 *   224..255: file_sha256 (32 B) covering header[0..224) + body[256..total_file_bytes)
 *
 * Sorted TOC entry layout (192 bytes, little-endian):
 *   0..31   : name_sha256 (32 B)
 *   32..63  : variant_key_sha256 (32 B)
 *   64..71  : name_offset (relative to blob_offset)
 *   72..75  : name_len
 *   76..79  : stage
 *   80..87  : isa_offset (relative to blob_offset, 8-byte aligned)
 *   88..95  : isa_size
 *   96..103 : meta_offset (relative to blob_offset)
 *   104..111: meta_size
 *   112..127: reserved (16 B zero)
 *   128..191: NativeShaderConfig (64 B, 16 x uint32_t LE)
 */
constexpr size_t kFileSha256Offset = 224u;

inline uint32_t get_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline uint64_t get_le64(const uint8_t *p) {
    return static_cast<uint64_t>(get_le32(p)) |
           (static_cast<uint64_t>(get_le32(p + 4)) << 32u);
}

inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

inline void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    put_le32(p + 4, static_cast<uint32_t>(v >> 32u));
}

inline uint64_t align_up_8(uint64_t v) {
    if (v > UINT64_MAX - 7ull)
        return 0ull;
    return (v + 7ull) & ~7ull;
}

void put_shader_config(uint8_t *out, const NativeShaderConfig &cfg) {
    put_le32(out + 0,  cfg.num_sgprs);
    put_le32(out + 4,  cfg.num_vgprs);
    put_le32(out + 8,  cfg.num_shared_vgprs);
    put_le32(out + 12, cfg.spilled_sgprs);
    put_le32(out + 16, cfg.spilled_vgprs);
    put_le32(out + 20, cfg.lds_size);
    put_le32(out + 24, cfg.spi_ps_input_ena);
    put_le32(out + 28, cfg.spi_ps_input_addr);
    put_le32(out + 32, cfg.float_mode);
    put_le32(out + 36, cfg.scratch_bytes_per_wave);
    put_le32(out + 40, cfg.rsrc1);
    put_le32(out + 44, cfg.rsrc2);
    put_le32(out + 48, cfg.rsrc3);
    put_le32(out + 52, cfg.flags);
    put_le32(out + 56, cfg.wave_size);
    put_le32(out + 60, cfg.exec_size_bytes);
}

NativeShaderConfig get_shader_config(const uint8_t *in) {
    NativeShaderConfig cfg;
    cfg.num_sgprs              = get_le32(in + 0);
    cfg.num_vgprs              = get_le32(in + 4);
    cfg.num_shared_vgprs       = get_le32(in + 8);
    cfg.spilled_sgprs          = get_le32(in + 12);
    cfg.spilled_vgprs          = get_le32(in + 16);
    cfg.lds_size               = get_le32(in + 20);
    cfg.spi_ps_input_ena       = get_le32(in + 24);
    cfg.spi_ps_input_addr      = get_le32(in + 28);
    cfg.float_mode             = get_le32(in + 32);
    cfg.scratch_bytes_per_wave = get_le32(in + 36);
    cfg.rsrc1                  = get_le32(in + 40);
    cfg.rsrc2                  = get_le32(in + 44);
    cfg.rsrc3                  = get_le32(in + 48);
    cfg.flags                  = get_le32(in + 52);
    cfg.wave_size              = get_le32(in + 56);
    cfg.exec_size_bytes        = get_le32(in + 60);
    return cfg;
}

bool valid_macos_build_string(const std::string &s) {
    if (s.empty() || s.size() >= kNmairpk1MacosBuildMaxBytes)
        return false;
    for (char c : s) {
        if (static_cast<unsigned char>(c) < 0x20u || static_cast<unsigned char>(c) > 0x7Eu)
            return false;
    }
    return true;
}

bool write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = ::write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool read_all_fd(int fd, uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = ::read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool check_range_in_blob(uint64_t off, uint64_t len, uint64_t blob_bytes) {
    if (off > blob_bytes)
        return false;
    return len <= (blob_bytes - off);
}

int compare_key(const std::string &name_a,
                const Sha256Digest &var_a,
                const std::string &name_b,
                const Sha256Digest &var_b) {
    const int nc = name_a.compare(name_b);
    if (nc != 0)
        return nc;
    const int vc = std::memcmp(var_a.data(), var_b.data(), var_a.size());
    if (vc < 0)
        return -1;
    if (vc > 0)
        return 1;
    return 0;
}

bool is_zero_bytes(const uint8_t *p, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        if (p[i] != 0u)
            return false;
    }
    return true;
}

} // namespace

const char *nmairpk1_status_name(Nmairpk1Status status) {
    switch (status) {
    case Nmairpk1Status::Ok:                  return "ok";
    case Nmairpk1Status::InvalidArg:          return "invalid-arg";
    case Nmairpk1Status::DuplicateEntry:      return "duplicate-entry";
    case Nmairpk1Status::NotFound:            return "not-found";
    case Nmairpk1Status::SandboxDenied:       return "sandbox-denied";
    case Nmairpk1Status::SymlinkRefused:      return "symlink-refused";
    case Nmairpk1Status::BadOwnershipOrMode:  return "bad-ownership-or-mode";
    case Nmairpk1Status::CorruptHeader:       return "corrupt-header";
    case Nmairpk1Status::UnsupportedVersion:  return "unsupported-version";
    case Nmairpk1Status::TruncatedOrOverflow: return "truncated-or-overflow";
    case Nmairpk1Status::CorruptHash:         return "corrupt-hash";
    case Nmairpk1Status::IdentityMismatch:    return "identity-mismatch";
    case Nmairpk1Status::IoError:             return "io-error";
    }
    return "unknown";
}

Sha256Digest compute_nmairpk1_compiler_abi_hash(const Sha256Digest &compiler_info_digest,
                                                const std::string &mesa_commit,
                                                uint64_t mesa_abi_hash,
                                                uint32_t compiler_version) {
    Sha256 h;
    h.update("NMAIRPK1-COMPILER-ABI-V1", 24u);
    h.update(compiler_info_digest.data(), compiler_info_digest.size());
    h.update_len_str(mesa_commit);
    h.update_u64(mesa_abi_hash);
    h.update_u32(compiler_version);
    return h.finish();
}

Sha256Digest compute_nmairpk1_identity_hash(const Nmairpk1Identity &id) {
    Sha256 h;
    h.update("NMAIRPK1-IDENTITY-V1", 20u);
    h.update(id.source_metallib_sha256.data(), id.source_metallib_sha256.size());
    h.update_len_str(id.macos_build);
    h.update(id.compiler_abi_sha256.data(), id.compiler_abi_sha256.size());
    h.update_u32(id.gfx_level);
    h.update_u32(id.garnet_abi_version);
    return h.finish();
}

/* ---- Nmairpk1Builder ---- */

void Nmairpk1Builder::reset() {
    id_ = {};
    records_.clear();
}

void Nmairpk1Builder::set_identity(const Nmairpk1Identity &id) {
    id_ = id;
}

Nmairpk1Status Nmairpk1Builder::add_function(Nmairpk1FunctionRecord record) {
    if (record.function_name.empty() || record.isa_bytes.empty())
        return Nmairpk1Status::InvalidArg;
    if (records_.size() >= kNmairpk1MaxEntries)
        return Nmairpk1Status::TruncatedOrOverflow;
    for (const auto &existing : records_) {
        if (compare_key(existing.function_name, existing.variant_key_sha256,
                        record.function_name, record.variant_key_sha256) == 0) {
            return Nmairpk1Status::DuplicateEntry;
        }
    }
    records_.push_back(std::move(record));
    return Nmairpk1Status::Ok;
}

Nmairpk1Status Nmairpk1Builder::serialize(std::vector<uint8_t> &out_bytes,
                                          Sha256Digest *out_file_sha256,
                                          std::string *out_error) const {
    out_bytes.clear();
    if (out_file_sha256)
        *out_file_sha256 = {};

    if (!valid_macos_build_string(id_.macos_build) || id_.gfx_level == 0u ||
        id_.garnet_abi_version == 0u) {
        if (out_error)
            *out_error = "invalid NMAIRPK1 identity metadata";
        return Nmairpk1Status::InvalidArg;
    }

    /* Sort indices canonically by (function_name, variant_key_sha256) for determinism. */
    std::vector<size_t> order(records_.size());
    for (size_t i = 0u; i < records_.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return compare_key(records_[a].function_name, records_[a].variant_key_sha256,
                           records_[b].function_name, records_[b].variant_key_sha256) < 0;
    });

    for (size_t i = 1u; i < order.size(); ++i) {
        if (compare_key(records_[order[i - 1]].function_name,
                        records_[order[i - 1]].variant_key_sha256,
                        records_[order[i]].function_name,
                        records_[order[i]].variant_key_sha256) == 0) {
            if (out_error)
                *out_error = "duplicate NMAIRPK1 function entry";
            return Nmairpk1Status::DuplicateEntry;
        }
    }

    const uint64_t toc_offset = kNmairpk1HeaderBytes;
    const uint64_t toc_bytes =
        static_cast<uint64_t>(order.size()) * static_cast<uint64_t>(kNmairpk1TocEntryBytes);
    const uint64_t blob_offset = toc_offset + toc_bytes;

    /* Pre-calculate deterministic relative offsets inside the blob section. */
    struct LayoutItem {
        size_t   rec_idx     = 0u;
        uint64_t name_offset = 0u;
        uint64_t isa_offset  = 0u;
        uint64_t meta_offset = 0u;
    };
    std::vector<LayoutItem> layout;
    layout.reserve(order.size());

    uint64_t cursor = 0u;
    for (size_t idx : order) {
        const Nmairpk1FunctionRecord &r = records_[idx];
        LayoutItem item;
        item.rec_idx = idx;

        item.name_offset = cursor;
        cursor += static_cast<uint64_t>(r.function_name.size());

        cursor = align_up_8(cursor);
        if (cursor == 0u && !r.function_name.empty()) {
            if (out_error)
                *out_error = "blob offset overflow";
            return Nmairpk1Status::TruncatedOrOverflow;
        }
        item.isa_offset = cursor;
        if (r.isa_bytes.size() > kNmairpk1MaxPackBytes - cursor) {
            if (out_error)
                *out_error = "pack size exceeds ceiling";
            return Nmairpk1Status::TruncatedOrOverflow;
        }
        cursor += static_cast<uint64_t>(r.isa_bytes.size());

        cursor = align_up_8(cursor);
        item.meta_offset = cursor;
        if (r.meta_bytes.size() > kNmairpk1MaxPackBytes - cursor) {
            if (out_error)
                *out_error = "pack size exceeds ceiling";
            return Nmairpk1Status::TruncatedOrOverflow;
        }
        cursor += static_cast<uint64_t>(r.meta_bytes.size());
        cursor = align_up_8(cursor);

        layout.push_back(item);
    }

    const uint64_t blob_bytes = cursor;
    if (blob_offset > kNmairpk1MaxPackBytes || blob_bytes > (kNmairpk1MaxPackBytes - blob_offset)) {
        if (out_error)
            *out_error = "total NMAIRPK1 size exceeds maximum limit";
        return Nmairpk1Status::TruncatedOrOverflow;
    }
    const uint64_t total_bytes = blob_offset + blob_bytes;

    out_bytes.assign(static_cast<size_t>(total_bytes), 0u);
    uint8_t *hdr = out_bytes.data();

    /* Header [0..224) */
    std::memcpy(hdr + 0, kNmairpk1Magic, sizeof(kNmairpk1Magic));
    put_le32(hdr + 8,  kNmairpk1FormatVersion);
    put_le32(hdr + 12, kNmairpk1HeaderBytes);
    put_le32(hdr + 16, 0u); /* flags */
    put_le32(hdr + 20, id_.gfx_level);
    put_le32(hdr + 24, id_.garnet_abi_version);
    put_le32(hdr + 28, static_cast<uint32_t>(order.size()));
    put_le64(hdr + 32, toc_offset);
    put_le64(hdr + 40, toc_bytes);
    put_le64(hdr + 48, blob_offset);
    put_le64(hdr + 56, blob_bytes);
    put_le64(hdr + 64, total_bytes);
    std::memcpy(hdr + 72,  id_.source_metallib_sha256.data(), 32u);
    std::memcpy(hdr + 104, id_.compiler_abi_sha256.data(), 32u);
    std::memcpy(hdr + 136, id_.macos_build.data(), id_.macos_build.size());
    const Sha256Digest id_hash = compute_nmairpk1_identity_hash(id_);
    std::memcpy(hdr + 168, id_hash.data(), 32u);

    /* Sorted TOC + blob payloads */
    uint8_t *toc_base = out_bytes.data() + toc_offset;
    uint8_t *blob_base = out_bytes.data() + blob_offset;

    for (size_t i = 0u; i < layout.size(); ++i) {
        const LayoutItem &item = layout[i];
        const Nmairpk1FunctionRecord &r = records_[item.rec_idx];
        uint8_t *te = toc_base + (i * kNmairpk1TocEntryBytes);

        const Sha256Digest name_hash =
            Sha256::hash_bytes(r.function_name.data(), r.function_name.size());
        std::memcpy(te + 0,  name_hash.data(), 32u);
        std::memcpy(te + 32, r.variant_key_sha256.data(), 32u);
        put_le64(te + 64, item.name_offset);
        put_le32(te + 72, static_cast<uint32_t>(r.function_name.size()));
        put_le32(te + 76, static_cast<uint32_t>(r.stage));
        put_le64(te + 80, item.isa_offset);
        put_le64(te + 88, static_cast<uint64_t>(r.isa_bytes.size()));
        put_le64(te + 96, item.meta_offset);
        put_le64(te + 104, static_cast<uint64_t>(r.meta_bytes.size()));
        put_shader_config(te + 128, r.shader_config);

        std::memcpy(blob_base + item.name_offset, r.function_name.data(), r.function_name.size());
        std::memcpy(blob_base + item.isa_offset, r.isa_bytes.data(), r.isa_bytes.size());
        if (!r.meta_bytes.empty()) {
            std::memcpy(blob_base + item.meta_offset, r.meta_bytes.data(), r.meta_bytes.size());
        }
    }

    /* Full-file integrity SHA-256 over header[0..224) + body[256..total_bytes). */
    Sha256 fh;
    fh.update(out_bytes.data(), kFileSha256Offset);
    if (total_bytes > kNmairpk1HeaderBytes) {
        fh.update(out_bytes.data() + kNmairpk1HeaderBytes,
                  static_cast<size_t>(total_bytes - kNmairpk1HeaderBytes));
    }
    const Sha256Digest digest = fh.finish();
    std::memcpy(hdr + kFileSha256Offset, digest.data(), 32u);
    if (out_file_sha256)
        *out_file_sha256 = digest;

    return Nmairpk1Status::Ok;
}

Nmairpk1Status Nmairpk1Builder::write_atomic_pack(const std::string &target_path,
                                                  Sha256Digest *out_file_sha256,
                                                  std::string *out_error) const {
    if (target_path.empty()) {
        if (out_error)
            *out_error = "empty NMAIRPK1 target path";
        return Nmairpk1Status::InvalidArg;
    }

    /* Refuse to overwrite a symlink target. */
    struct stat target_st = {};
    if (::lstat(target_path.c_str(), &target_st) == 0 && S_ISLNK(target_st.st_mode)) {
        if (out_error)
            *out_error = "refusing to write NMAIRPK1 over symlink target";
        return Nmairpk1Status::SymlinkRefused;
    }

    std::vector<uint8_t> bytes;
    const Nmairpk1Status ser_rc = serialize(bytes, out_file_sha256, out_error);
    if (ser_rc != Nmairpk1Status::Ok)
        return ser_rc;

    const pid_t pid = ::getpid();
    int fd = -1;
    std::string tmp_path;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const uint64_t nonce = tmp_nonce_.fetch_add(1u, std::memory_order_relaxed);
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%llu",
                      static_cast<long>(pid),
                      static_cast<unsigned long long>(nonce));
        tmp_path = target_path + suffix;
        fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        if (fd >= 0)
            break;
        if (errno == EEXIST)
            continue;
        if (errno == EACCES || errno == EPERM) {
            if (out_error)
                *out_error = "permission denied creating NMAIRPK1 temp file";
            return Nmairpk1Status::SandboxDenied;
        }
        if (errno == ELOOP) {
            if (out_error)
                *out_error = "symlink refused during NMAIRPK1 temp create";
            return Nmairpk1Status::SymlinkRefused;
        }
        if (out_error)
            *out_error = "failed to create NMAIRPK1 temp file";
        return Nmairpk1Status::IoError;
    }
    if (fd < 0) {
        if (out_error)
            *out_error = "exhausted temp file attempts for NMAIRPK1";
        return Nmairpk1Status::IoError;
    }

    /* Enforce exact 0644 mode regardless of process umask. */
    if (::fchmod(fd, 0644) != 0) {
        ::close(fd);
        ::unlink(tmp_path.c_str());
        if (out_error)
            *out_error = "fchmod(0644) failed on NMAIRPK1 temp file";
        return Nmairpk1Status::IoError;
    }
    if (::geteuid() == 0) {
        /* Root installer/first-boot build sets explicit root:wheel/root ownership. */
        if (::fchown(fd, 0, 0) != 0) {
            ::close(fd);
            ::unlink(tmp_path.c_str());
            if (out_error)
                *out_error = "fchown(0,0) failed on NMAIRPK1 temp file";
            return Nmairpk1Status::IoError;
        }
    }

    if (!write_all_fd(fd, bytes.data(), bytes.size())) {
        ::close(fd);
        ::unlink(tmp_path.c_str());
        if (out_error)
            *out_error = "write failed for NMAIRPK1 temp file";
        return Nmairpk1Status::IoError;
    }

    const int sync_rc = fsync_fn_ ? fsync_fn_(fd) : ::fsync(fd);
    if (sync_rc != 0 && !is_seatbelt_nonfatal_fsync_errno(errno)) {
        ::close(fd);
        ::unlink(tmp_path.c_str());
        if (out_error)
            *out_error = "fsync failed for NMAIRPK1 temp file";
        return Nmairpk1Status::IoError;
    }

    if (::close(fd) != 0) {
        ::unlink(tmp_path.c_str());
        if (out_error)
            *out_error = "close failed for NMAIRPK1 temp file";
        return Nmairpk1Status::IoError;
    }

    /* Atomic inode replacement prevents SIGBUS in concurrent readers. */
    if (::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
        const int err = errno;
        ::unlink(tmp_path.c_str());
        if (out_error)
            *out_error = "atomic rename failed for NMAIRPK1 pack";
        return (err == EACCES || err == EPERM) ? Nmairpk1Status::SandboxDenied
                                               : Nmairpk1Status::IoError;
    }

    return Nmairpk1Status::Ok;
}

/* ---- Nmairpk1Reader ---- */

void Nmairpk1Reader::close() {
    loaded_ = false;
    loaded_inode_ = 0u;
    header_ = {};
    blob_storage_.clear();
    toc_.clear();
}

Nmairpk1Status Nmairpk1Reader::load_from_bytes(const uint8_t *data,
                                               size_t size,
                                               const Nmairpk1ReadPolicy &policy,
                                               std::string *out_error) {
    close();
    if (!data || size < kNmairpk1HeaderBytes || size > kNmairpk1MaxPackBytes) {
        if (out_error)
            *out_error = "NMAIRPK1 buffer too small or exceeds max pack size";
        return Nmairpk1Status::TruncatedOrOverflow;
    }

    if (std::memcmp(data, kNmairpk1Magic, sizeof(kNmairpk1Magic)) != 0) {
        if (out_error)
            *out_error = "invalid NMAIRPK1 magic";
        return Nmairpk1Status::CorruptHeader;
    }

    const uint32_t version = get_le32(data + 8);
    if (version != kNmairpk1FormatVersion) {
        if (out_error)
            *out_error = "unsupported NMAIRPK1 format version";
        return Nmairpk1Status::UnsupportedVersion;
    }

    const uint32_t hdr_size = get_le32(data + 12);
    const uint32_t flags = get_le32(data + 16);
    if (hdr_size != kNmairpk1HeaderBytes || flags != 0u || !is_zero_bytes(data + 200, 24u)) {
        if (out_error)
            *out_error = "corrupt NMAIRPK1 header fields or reserved bytes";
        return Nmairpk1Status::CorruptHeader;
    }

    Nmairpk1Header hdr;
    hdr.format_version     = version;
    hdr.header_size        = hdr_size;
    hdr.flags              = flags;
    hdr.gfx_level          = get_le32(data + 20);
    hdr.garnet_abi_version = get_le32(data + 24);
    hdr.entry_count        = get_le32(data + 28);
    hdr.toc_offset         = get_le64(data + 32);
    hdr.toc_bytes          = get_le64(data + 40);
    hdr.blob_offset        = get_le64(data + 48);
    hdr.blob_bytes         = get_le64(data + 56);
    hdr.total_file_bytes   = get_le64(data + 64);
    std::memcpy(hdr.source_metallib_sha256.data(), data + 72, 32u);
    std::memcpy(hdr.compiler_abi_sha256.data(), data + 104, 32u);
    std::memcpy(hdr.pack_identity_sha256.data(), data + 168, 32u);
    std::memcpy(hdr.file_sha256.data(), data + kFileSha256Offset, 32u);

    /* Extract and validate NUL-padded macOS build string. */
    size_t build_len = 0u;
    while (build_len < kNmairpk1MacosBuildMaxBytes && data[136 + build_len] != 0u)
        ++build_len;
    if (build_len == 0u || build_len >= kNmairpk1MacosBuildMaxBytes ||
        !is_zero_bytes(data + 136 + build_len, kNmairpk1MacosBuildMaxBytes - build_len)) {
        if (out_error)
            *out_error = "corrupt macOS build string in NMAIRPK1 header";
        return Nmairpk1Status::CorruptHeader;
    }
    hdr.macos_build.assign(reinterpret_cast<const char *>(data + 136), build_len);
    if (!valid_macos_build_string(hdr.macos_build)) {
        if (out_error)
            *out_error = "invalid characters in NMAIRPK1 macOS build string";
        return Nmairpk1Status::CorruptHeader;
    }

    if (hdr.entry_count > kNmairpk1MaxEntries ||
        hdr.total_file_bytes != static_cast<uint64_t>(size) ||
        hdr.toc_offset != kNmairpk1HeaderBytes) {
        if (out_error)
            *out_error = "NMAIRPK1 size or TOC offset mismatch";
        return Nmairpk1Status::TruncatedOrOverflow;
    }

    const uint64_t exp_toc_bytes =
        static_cast<uint64_t>(hdr.entry_count) * static_cast<uint64_t>(kNmairpk1TocEntryBytes);
    if (hdr.toc_bytes != exp_toc_bytes ||
        hdr.blob_offset != (hdr.toc_offset + hdr.toc_bytes) ||
        hdr.blob_offset > hdr.total_file_bytes ||
        hdr.blob_bytes != (hdr.total_file_bytes - hdr.blob_offset)) {
        if (out_error)
            *out_error = "NMAIRPK1 section bounds mismatch";
        return Nmairpk1Status::TruncatedOrOverflow;
    }

    /* Full-file SHA-256 verification BEFORE parsing any TOC entry or ISA blob. */
    Sha256 fh;
    fh.update(data, kFileSha256Offset);
    if (size > kNmairpk1HeaderBytes)
        fh.update(data + kNmairpk1HeaderBytes, size - kNmairpk1HeaderBytes);
    const Sha256Digest computed = fh.finish();
    if (computed != hdr.file_sha256) {
        if (out_error)
            *out_error = "NMAIRPK1 full-file SHA-256 integrity verification failed";
        return Nmairpk1Status::CorruptHash;
    }

    /* Verify internal pack identity digest consistency. */
    Nmairpk1Identity parsed_id;
    parsed_id.source_metallib_sha256 = hdr.source_metallib_sha256;
    parsed_id.macos_build            = hdr.macos_build;
    parsed_id.compiler_abi_sha256    = hdr.compiler_abi_sha256;
    parsed_id.gfx_level              = hdr.gfx_level;
    parsed_id.garnet_abi_version     = hdr.garnet_abi_version;
    if (compute_nmairpk1_identity_hash(parsed_id) != hdr.pack_identity_sha256) {
        if (out_error)
            *out_error = "NMAIRPK1 identity hash mismatch";
        return Nmairpk1Status::CorruptHash;
    }

    /* Optional caller identity pinning (metallib, macOS build, compiler ABI, GFX level). */
    if (policy.verify_identity) {
        const Nmairpk1Identity &exp = policy.expected_identity;
        if (exp.gfx_level != 0u && hdr.gfx_level != exp.gfx_level) {
            if (out_error)
                *out_error = "NMAIRPK1 gfx_level mismatch";
            return Nmairpk1Status::IdentityMismatch;
        }
        if (exp.garnet_abi_version != 0u && hdr.garnet_abi_version != exp.garnet_abi_version) {
            if (out_error)
                *out_error = "NMAIRPK1 ABI version mismatch";
            return Nmairpk1Status::IdentityMismatch;
        }
        if (!exp.macos_build.empty() && hdr.macos_build != exp.macos_build) {
            if (out_error)
                *out_error = "NMAIRPK1 macOS build string mismatch";
            return Nmairpk1Status::IdentityMismatch;
        }
        if (!is_zero_bytes(exp.source_metallib_sha256.data(), 32u) &&
            hdr.source_metallib_sha256 != exp.source_metallib_sha256) {
            if (out_error)
                *out_error = "NMAIRPK1 source metallib SHA-256 mismatch";
            return Nmairpk1Status::IdentityMismatch;
        }
        if (!is_zero_bytes(exp.compiler_abi_sha256.data(), 32u) &&
            hdr.compiler_abi_sha256 != exp.compiler_abi_sha256) {
            if (out_error)
                *out_error = "NMAIRPK1 compiler/Mesa ABI hash mismatch";
            return Nmairpk1Status::IdentityMismatch;
        }
    }

    /* Parse and verify strictly sorted TOC entries and blob ranges. */
    const uint8_t *toc_base = data + hdr.toc_offset;
    const uint8_t *blob_base = data + hdr.blob_offset;

    std::vector<ParsedToc> parsed_toc;
    parsed_toc.reserve(hdr.entry_count);

    for (uint32_t i = 0u; i < hdr.entry_count; ++i) {
        const uint8_t *te = toc_base + (static_cast<size_t>(i) * kNmairpk1TocEntryBytes);
        if (!is_zero_bytes(te + 112, 16u)) {
            if (out_error)
                *out_error = "non-zero reserved bytes in NMAIRPK1 TOC entry";
            return Nmairpk1Status::CorruptHeader;
        }

        ParsedToc e;
        std::memcpy(e.name_sha256.data(), te + 0, 32u);
        std::memcpy(e.variant_key_sha256.data(), te + 32, 32u);
        e.name_offset   = get_le64(te + 64);
        e.name_len      = get_le32(te + 72);
        e.stage         = static_cast<Nmairpk1Stage>(get_le32(te + 76));
        e.isa_offset    = get_le64(te + 80);
        e.isa_size      = get_le64(te + 88);
        e.meta_offset   = get_le64(te + 96);
        e.meta_size     = get_le64(te + 104);
        e.shader_config = get_shader_config(te + 128);

        if (e.name_len == 0u || e.isa_size == 0u || (e.isa_offset & 7ull) != 0ull) {
            if (out_error)
                *out_error = "invalid TOC name/ISA size or alignment";
            return Nmairpk1Status::CorruptHeader;
        }
        if (!check_range_in_blob(e.name_offset, e.name_len, hdr.blob_bytes) ||
            !check_range_in_blob(e.isa_offset, e.isa_size, hdr.blob_bytes) ||
            !check_range_in_blob(e.meta_offset, e.meta_size, hdr.blob_bytes)) {
            if (out_error)
                *out_error = "TOC entry points outside NMAIRPK1 blob section";
            return Nmairpk1Status::TruncatedOrOverflow;
        }

        e.name.assign(reinterpret_cast<const char *>(blob_base + e.name_offset), e.name_len);
        const Sha256Digest actual_name_sha = Sha256::hash_bytes(e.name.data(), e.name.size());
        if (actual_name_sha != e.name_sha256) {
            if (out_error)
                *out_error = "TOC name SHA-256 mismatch";
            return Nmairpk1Status::CorruptHash;
        }
        if (i > 0u) {
            const ParsedToc &prev = parsed_toc[i - 1u];
            if (compare_key(prev.name, prev.variant_key_sha256,
                            e.name, e.variant_key_sha256) >= 0) {
                if (out_error)
                    *out_error = "NMAIRPK1 TOC is not strictly sorted";
                return Nmairpk1Status::CorruptHeader;
            }
        }
        parsed_toc.push_back(std::move(e));
    }

    blob_storage_.assign(blob_base, blob_base + hdr.blob_bytes);
    toc_ = std::move(parsed_toc);
    header_ = std::move(hdr);
    loaded_ = true;
    return Nmairpk1Status::Ok;
}

Nmairpk1Status Nmairpk1Reader::load_from_file(const std::string &path,
                                              const Nmairpk1ReadPolicy &policy,
                                              std::string *out_error) {
    close();
    if (path.empty()) {
        if (out_error)
            *out_error = "empty NMAIRPK1 file path";
        return Nmairpk1Status::InvalidArg;
    }

    /* Optional silent Seatbelt pre-check before touching the filesystem. */
    if (policy.sandbox_path_readable_fn &&
        !policy.sandbox_path_readable_fn(path.c_str(), policy.sandbox_ctx)) {
        if (out_error)
            *out_error = "Seatbelt sandbox denied read access to NMAIRPK1 pack";
        return Nmairpk1Status::SandboxDenied;
    }

    /* Never mmap: open O_RDONLY|O_NOFOLLOW and read into private memory. */
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        const int err = errno;
        if (err == ENOENT) {
            if (out_error)
                *out_error = "NMAIRPK1 pack not found";
            return Nmairpk1Status::NotFound;
        }
        if (err == ELOOP) {
            if (out_error)
                *out_error = "NMAIRPK1 path is a symlink";
            return Nmairpk1Status::SymlinkRefused;
        }
        if (err == EACCES || err == EPERM) {
            if (out_error)
                *out_error = "permission/Seatbelt denied opening NMAIRPK1 pack";
            return Nmairpk1Status::SandboxDenied;
        }
        if (out_error)
            *out_error = "failed to open NMAIRPK1 pack";
        return Nmairpk1Status::IoError;
    }

    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        if (out_error)
            *out_error = "NMAIRPK1 path is not a regular file";
        return Nmairpk1Status::CorruptHeader;
    }

    if (policy.require_root_owned && st.st_uid != 0u) {
        ::close(fd);
        if (out_error)
            *out_error = "NMAIRPK1 pack is not root-owned";
        return Nmairpk1Status::BadOwnershipOrMode;
    }
    if (policy.forbid_group_or_world_writable && ((st.st_mode & 0022u) != 0u)) {
        ::close(fd);
        if (out_error)
            *out_error = "NMAIRPK1 pack must not be group- or world-writable";
        return Nmairpk1Status::BadOwnershipOrMode;
    }
    if (st.st_size < static_cast<off_t>(kNmairpk1HeaderBytes) ||
        static_cast<uint64_t>(st.st_size) > kNmairpk1MaxPackBytes) {
        ::close(fd);
        if (out_error)
            *out_error = "NMAIRPK1 file size out of valid bounds";
        return Nmairpk1Status::TruncatedOrOverflow;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(st.st_size));
    const bool ok = read_all_fd(fd, raw.data(), raw.size());
    ::close(fd);
    if (!ok) {
        if (out_error)
            *out_error = "short read on NMAIRPK1 pack";
        return Nmairpk1Status::IoError;
    }

    const Nmairpk1Status st_rc = load_from_bytes(raw.data(), raw.size(), policy, out_error);
    if (st_rc == Nmairpk1Status::Ok)
        loaded_inode_ = static_cast<uint64_t>(st.st_ino);
    return st_rc;
}

bool Nmairpk1Reader::find(const std::string &function_name,
                          const Sha256Digest &variant_key_sha256,
                          Nmairpk1FunctionRecord &out_record) const {
    if (!loaded_ || function_name.empty())
        return false;

    size_t lo = 0u;
    size_t hi = toc_.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const int cmp = compare_key(toc_[mid].name, toc_[mid].variant_key_sha256,
                                    function_name, variant_key_sha256);
        if (cmp == 0) {
            const ParsedToc &e = toc_[mid];
            out_record.function_name      = e.name;
            out_record.variant_key_sha256 = e.variant_key_sha256;
            out_record.stage              = e.stage;
            out_record.shader_config      = e.shader_config;
            out_record.isa_bytes.assign(
                blob_storage_.begin() + static_cast<ptrdiff_t>(e.isa_offset),
                blob_storage_.begin() + static_cast<ptrdiff_t>(e.isa_offset + e.isa_size));
            if (e.meta_size > 0u) {
                out_record.meta_bytes.assign(
                    blob_storage_.begin() + static_cast<ptrdiff_t>(e.meta_offset),
                    blob_storage_.begin() + static_cast<ptrdiff_t>(e.meta_offset + e.meta_size));
            } else {
                out_record.meta_bytes.clear();
            }
            return true;
        }
        if (cmp < 0)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return false;
}

/* ---- Nmairpk1CacheWithFallback ---- */

std::string Nmairpk1CacheWithFallback::make_mem_key(const std::string &function_name,
                                                    const Sha256Digest &variant_key_sha256) {
    return function_name + ":" + Sha256::to_hex(variant_key_sha256);
}

Nmairpk1Status Nmairpk1CacheWithFallback::init_from_file(const std::string &pack_path,
                                                         const Nmairpk1ReadPolicy &policy,
                                                         std::string *out_error) {
    std::lock_guard<std::mutex> lock(mu_);
    reader_.close();
    pack_status_ = reader_.load_from_file(pack_path, policy, out_error);
    /* Any load failure gracefully leaves the cache in bounded in-memory fallback mode. */
    return pack_status_;
}

bool Nmairpk1CacheWithFallback::lookup(const std::string &function_name,
                                       const Sha256Digest &variant_key_sha256,
                                       Nmairpk1FunctionRecord &out_record) {
    std::lock_guard<std::mutex> lock(mu_);
    if (reader_.is_loaded() && reader_.find(function_name, variant_key_sha256, out_record)) {
        ++pack_hits_;
        return true;
    }
    const std::string key = make_mem_key(function_name, variant_key_sha256);
    auto it = mem_cache_.find(key);
    if (it != mem_cache_.end()) {
        out_record = it->second;
        ++mem_hits_;
        return true;
    }
    ++mem_misses_;
    return false;
}

bool Nmairpk1CacheWithFallback::insert_memory_fallback(Nmairpk1FunctionRecord record) {
    if (record.function_name.empty() || record.isa_bytes.empty())
        return false;
    const uint64_t entry_bytes =
        static_cast<uint64_t>(record.function_name.size() + record.isa_bytes.size() +
                              record.meta_bytes.size());
    if (entry_bytes > max_mem_bytes_)
        return false;

    std::lock_guard<std::mutex> lock(mu_);
    const std::string key = make_mem_key(record.function_name, record.variant_key_sha256);
    auto it = mem_cache_.find(key);
    if (it != mem_cache_.end()) {
        const uint64_t old_bytes = static_cast<uint64_t>(
            it->second.function_name.size() + it->second.isa_bytes.size() +
            it->second.meta_bytes.size());
        if (mem_bytes_ >= old_bytes)
            mem_bytes_ -= old_bytes;
        mem_cache_.erase(it);
    }

    if (mem_bytes_ + entry_bytes > max_mem_bytes_) {
        /* Evict existing entries until the new record fits under the memory cap. */
        while (!mem_cache_.empty() && (mem_bytes_ + entry_bytes > max_mem_bytes_)) {
            auto victim = mem_cache_.begin();
            const uint64_t vb = static_cast<uint64_t>(
                victim->second.function_name.size() + victim->second.isa_bytes.size() +
                victim->second.meta_bytes.size());
            if (mem_bytes_ >= vb)
                mem_bytes_ -= vb;
            else
                mem_bytes_ = 0u;
            mem_cache_.erase(victim);
        }
    }

    mem_bytes_ += entry_bytes;
    mem_cache_.emplace(key, std::move(record));
    ++mem_inserts_;
    return true;
}

void Nmairpk1CacheWithFallback::clear_memory_fallback() {
    std::lock_guard<std::mutex> lock(mu_);
    mem_cache_.clear();
    mem_bytes_ = 0u;
}

bool Nmairpk1CacheWithFallback::using_memory_fallback() const {
    std::lock_guard<std::mutex> lock(mu_);
    return !reader_.is_loaded();
}

Nmairpk1FallbackStats Nmairpk1CacheWithFallback::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    Nmairpk1FallbackStats s;
    s.pack_loaded          = reader_.is_loaded();
    s.pack_status          = pack_status_;
    s.pack_hits            = pack_hits_;
    s.fallback_mem_hits    = mem_hits_;
    s.fallback_mem_misses  = mem_misses_;
    s.fallback_mem_inserts = mem_inserts_;
    s.fallback_mem_bytes   = mem_bytes_;
    s.fallback_mem_cap     = max_mem_bytes_;
    return s;
}

} // namespace gm::native
