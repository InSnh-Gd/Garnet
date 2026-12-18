/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_nir_bundle.h - Build-time-baked, zero-SPIR-V "GMNIRB1" serialized-NIR
 * container for Class A (Metal 4 indirect / arg-summary) and Class B (MLX/MPS WMMA,
 * MLFG, Spatial/Temporal Denoise, FSR 3.1.6) native GFX12 compute shaders.
 *
 * Security & integrity invariants:
 *  - Zero mmap, O_NOFOLLOW file loading (SIGBUS-immune across atomic replacements).
 *  - Full-file SHA-256 and per-entry payload SHA-256 verification.
 *  - Explicit Mesa NIR ABI fingerprint match (fails closed on Mesa ABI drift).
 *  - Strict zero-SPIR-V enforcement: rejects any payload containing 0x07230203 / 0x03022307.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_NIR_BUNDLE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_NIR_BUNDLE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace gm::native {

using Gmnirb1Sha256 = std::array<uint8_t, 32>;

inline constexpr char     kGmnirb1Magic[8]           = {'G', 'M', 'N', 'I', 'R', 'B', '1', '\0'};
inline constexpr uint32_t kGmnirb1FormatVersion      = 1u;
inline constexpr uint32_t kGmnirb1HeaderBytes        = 128u;
inline constexpr uint32_t kGmnirb1TocEntryBytes      = 128u;
inline constexpr uint32_t kGmnirb1NameMaxBytes       = 64u;
inline constexpr uint32_t kGmnirb1MesaCommitMaxBytes = 44u;
inline constexpr uint64_t kGmnirb1MaxBundleBytes     = 128ull * 1024ull * 1024ull;
inline constexpr uint32_t kGmnirb1MaxEntries         = 8192u;

enum class Gmnirb1ShaderKind : uint32_t {
    Unknown       = 0u,
    ClassA_Mtl4   = 1u,
    ClassB_AiWmma = 2u,
    ClassB_Fx     = 3u,
    ClassB_Mps    = 4u,
    ClassB_FxMeta = 5u,
};

enum Gmnirb1EntryFlags : uint32_t {
    GMNIRB1_FLAG_NONE           = 0u,
    GMNIRB1_FLAG_REQUIRE_WAVE32 = 1u << 0,
    GMNIRB1_FLAG_USES_WMMA      = 1u << 1,
    GMNIRB1_FLAG_HAS_BIAS       = 1u << 2,
    GMNIRB1_FLAG_APPLY_RELU     = 1u << 3,
    GMNIRB1_FLAG_FP8_INPUT      = 1u << 4,
    GMNIRB1_FLAG_REQUIRE_WAVE64 = 1u << 5,
};

enum class Gmnirb1Status : uint8_t {
    Ok                  = 0u,
    InvalidArg          = 1u,
    DuplicateEntry      = 2u,
    NotFound            = 3u,
    SymlinkRefused      = 4u,
    IoError             = 5u,
    CorruptHeader       = 6u,
    UnsupportedVersion  = 7u,
    TruncatedOrOverflow = 8u,
    CorruptHash         = 9u,
    AbiMismatch         = 10u,
    ForbiddenSpirvMagic = 11u,
};

const char *gmnirb1_status_name(Gmnirb1Status status);

/* Returns true if `bytes[0..len)` contains little-endian or big-endian SPIR-V magic. */
bool gmnirb1_contains_spirv_magic(const uint8_t *bytes, size_t len);

struct Gmnirb1EntryInput {
    std::string          name;
    Gmnirb1ShaderKind    kind = Gmnirb1ShaderKind::Unknown;
    uint64_t             variant_key = 0u;
    uint32_t             workgroup_size[3] = {64u, 1u, 1u};
    uint32_t             flags = GMNIRB1_FLAG_NONE;
    uint32_t             num_ssbos = 0u;
    std::vector<uint8_t> nir_bytes;
};

struct Gmnirb1EntryView {
    std::string       name;
    Gmnirb1ShaderKind kind = Gmnirb1ShaderKind::Unknown;
    uint64_t          variant_key = 0u;
    uint32_t          workgroup_size[3] = {0u, 0u, 0u};
    uint32_t          flags = 0u;
    uint32_t          num_ssbos = 0u;
    const uint8_t    *nir_data = nullptr;
    size_t            nir_size = 0u;
    Gmnirb1Sha256     nir_sha256 = {};
};

class Gmnirb1Builder {
public:
    Gmnirb1Builder(uint64_t mesa_abi_hash, const std::string &mesa_commit);

    Gmnirb1Status add_entry(const Gmnirb1EntryInput &entry);
    Gmnirb1Status finalize(std::vector<uint8_t> &out_bytes) const;

    size_t entry_count() const { return entries_.size(); }

private:
    uint64_t                      mesa_abi_hash_ = 0u;
    std::string                   mesa_commit_;
    std::vector<Gmnirb1EntryInput> entries_;
    std::unordered_map<std::string, size_t> index_by_name_;
};

class Gmnirb1Bundle {
public:
    /* Load and verify a GMNIRB1 bundle from memory.
     * If expected_mesa_abi_hash != 0, fails closed with AbiMismatch on drift. */
    Gmnirb1Status load_from_bytes(std::vector<uint8_t> bytes,
                                  uint64_t expected_mesa_abi_hash = 0u);

    /* Load via O_RDONLY|O_NOFOLLOW read() loop (zero mmap, SIGBUS-immune). */
    Gmnirb1Status load_from_file(const std::string &path,
                                 uint64_t expected_mesa_abi_hash = 0u);

    const Gmnirb1EntryView *find(const std::string &name) const;
    const std::vector<Gmnirb1EntryView> &entries() const { return entries_; }
    uint64_t mesa_abi_hash() const { return mesa_abi_hash_; }
    const std::string &mesa_commit() const { return mesa_commit_; }
    bool is_loaded() const { return loaded_; }

private:
    bool                                    loaded_ = false;
    uint64_t                                mesa_abi_hash_ = 0u;
    std::string                             mesa_commit_;
    std::vector<uint8_t>                    backing_;
    std::vector<Gmnirb1EntryView>           entries_;
    std::unordered_map<std::string, size_t> index_by_name_;
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_NIR_BUNDLE_H */
