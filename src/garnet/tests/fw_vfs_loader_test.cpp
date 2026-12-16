//
//  fw_vfs_loader_test.cpp — Host ASan+UBSan unit tests for Garnet's
//  externalized SHA-256 firmware manifest & VFS loader (garnet_fw_loader_pure.h).
//
//  Tests:
//    1. FIPS 180-4 SHA-256 vectors (empty, abc, 55/56/64/112B boundaries, 1M 'a',
//       streaming chunk equivalence, constant-time compare).
//    2. Path / filename sanitization & directory / file attribute fail-closed checks.
//    3. Full ExternalCache lifecycle: 12-blob Navi 44 & Navi 48 loads, 64B alignment,
//       S3 / Mode-1 wired retention (0 VFS calls on resume), partial-load rollback
//       with zero allocation leaks, truncated/oversized/corrupted/symlink/
//       group-writable/world-writable/non-root/read-fail/alloc-fail rejection,
//       optional blob absent vs tampered fail-closed.
//    4. Real Navi 44 + Navi 48 + DCN + VCN firmware blobs end-to-end when a firmware
//       directory argument is provided (optional argv[1]).
//
#include "amd/garnet_fw_loader_pure.h"
#include "amd/amdgpu_asic.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace garnet_fw;

static int gPassed = 0;
static int gFailed = 0;

static void check(const char *name, bool cond) {
    if (cond) {
        ++gPassed;
    } else {
        ++gFailed;
        std::printf("FAIL: %s\n", name);
    }
}

static std::string hex_of(const uint8_t d[32]) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        out[i * 2]     = kHex[(d[i] >> 4) & 0xFu];
        out[i * 2 + 1] = kHex[d[i] & 0xFu];
    }
    return out;
}

static void test_sha256_fips_vectors() {
    uint8_t d[32];

    // 1. Empty input
    sha256_buffer(nullptr, 0u, d);
    check("SHA-256 empty vector",
          hex_of(d) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    // 2. "abc"
    const char *abc = "abc";
    sha256_buffer(reinterpret_cast<const uint8_t *>(abc), 3u, d);
    check("SHA-256 'abc' vector",
          hex_of(d) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // 3. 56-byte NIST vector (exact padding boundary forcing extra compression block)
    const char *v56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256_buffer(reinterpret_cast<const uint8_t *>(v56), std::strlen(v56), d);
    check("SHA-256 56-byte boundary vector",
          hex_of(d) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // 4. 112-byte NIST multi-block vector
    const char *v112 =
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
        "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    sha256_buffer(reinterpret_cast<const uint8_t *>(v112), std::strlen(v112), d);
    check("SHA-256 112-byte multi-block vector",
          hex_of(d) == "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");

    // 5. 55-byte and 64-byte streaming chunk equivalence
    std::vector<uint8_t> buf55(55u), buf64(64u), bufBig(4096u + 37u);
    for (size_t i = 0; i < buf55.size(); ++i) buf55[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
    for (size_t i = 0; i < buf64.size(); ++i) buf64[i] = static_cast<uint8_t>((i * 17u + 3u) & 0xFFu);
    for (size_t i = 0; i < bufBig.size(); ++i) bufBig[i] = static_cast<uint8_t>((i * 131u + 19u) & 0xFFu);

    auto check_streaming = [&](const char *label, const std::vector<uint8_t> &buf, size_t step) {
        uint8_t oneshot[32], streamed[32];
        sha256_buffer(buf.data(), buf.size(), oneshot);
        Sha256 st;
        st.init();
        for (size_t off = 0; off < buf.size(); off += step) {
            const size_t n = (buf.size() - off < step) ? (buf.size() - off) : step;
            st.update(buf.data() + off, n);
        }
        st.final(streamed);
        check(label, digest_equal_ct(oneshot, streamed));
    };
    check_streaming("SHA-256 55-byte 1B streaming == one-shot", buf55, 1u);
    check_streaming("SHA-256 64-byte 7B streaming == one-shot", buf64, 7u);
    check_streaming("SHA-256 4133-byte 13B streaming == one-shot", bufBig, 13u);
    check_streaming("SHA-256 4133-byte 64B streaming == one-shot", bufBig, 64u);

    // 6. FIPS 180-4 1,000,000 x 'a' vector (streaming)
    std::vector<uint8_t> chunkA(1000u, static_cast<uint8_t>('a'));
    Sha256 stMillion;
    stMillion.init();
    for (int i = 0; i < 1000; ++i) stMillion.update(chunkA.data(), chunkA.size());
    stMillion.final(d);
    check("SHA-256 1,000,000 'a' vector",
          hex_of(d) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    // 7. Constant-time digest comparison
    uint8_t d2[32];
    std::memcpy(d2, d, 32);
    check("digest_equal_ct equal -> true", digest_equal_ct(d, d2));
    d2[0] ^= 0x01u;
    check("digest_equal_ct first-bit diff -> false", !digest_equal_ct(d, d2));
    d2[0] ^= 0x01u;
    d2[31] ^= 0x80u;
    check("digest_equal_ct last-bit diff -> false", !digest_equal_ct(d, d2));
}

static void test_path_and_attrs_policy() {
    char path[kFwPathCap];
    check("valid filename builds canonical path",
          build_blob_path("psp_14_0_2_sos.bin", path, sizeof(path)) &&
          std::strcmp(path, "/Library/Application Support/Garnet/firmware/psp_14_0_2_sos.bin") == 0);
    check("reject null filename", !build_blob_path(nullptr, path, sizeof(path)));
    check("reject empty filename", !build_blob_path("", path, sizeof(path)));
    check("reject path traversal '..'", !build_blob_path("../evil.bin", path, sizeof(path)));
    check("reject embedded '..'", !build_blob_path("a..b.bin", path, sizeof(path)));
    check("reject slash in filename", !build_blob_path("sub/psp.bin", path, sizeof(path)));
    check("reject backslash in filename", !build_blob_path("sub\\psp.bin", path, sizeof(path)));
    check("reject leading dot", !build_blob_path(".psp.bin", path, sizeof(path)));
    check("reject non-.bin suffix", !build_blob_path("psp_14_0_2_sos.txt", path, sizeof(path)));
    check("reject control char", !build_blob_path("psp\n.bin", path, sizeof(path)));
    check("reject tiny output buffer", !build_blob_path("psp_14_0_2_sos.bin", path, 16u));

    // Directory attributes
    VnodeAttrs goodDir { true, true, false, false, 0u, 0755u, 0ULL };
    check("valid dir root/0755 passes", validate_dir_attrs(goodDir) == FwLoadStatus::ReadyExternal);
    VnodeAttrs dir555 = goodDir; dir555.mode = 0555u;
    check("valid dir root/0555 passes", validate_dir_attrs(dir555) == FwLoadStatus::ReadyExternal);
    VnodeAttrs badDir = goodDir; badDir.uid = 501u;
    check("non-root dir fails closed", validate_dir_attrs(badDir) == FwLoadStatus::DirBadAttrs);
    badDir = goodDir; badDir.mode = 0775u;
    check("group-writable dir fails closed", validate_dir_attrs(badDir) == FwLoadStatus::DirBadAttrs);
    badDir = goodDir; badDir.mode = 0757u;
    check("world-writable dir fails closed", validate_dir_attrs(badDir) == FwLoadStatus::DirBadAttrs);
    badDir = goodDir; badDir.isSymlink = true;
    check("symlink dir fails closed", validate_dir_attrs(badDir) == FwLoadStatus::DirBadAttrs);
    badDir = goodDir; badDir.isDir = false; badDir.isReg = true;
    check("regular file as dir fails closed", validate_dir_attrs(badDir) == FwLoadStatus::DirBadAttrs);
    badDir = goodDir; badDir.attrsValid = false;
    check("missing dir attrs fails closed", validate_dir_attrs(badDir) == FwLoadStatus::DirBadAttrs);

    // File attributes
    VnodeAttrs goodFile { true, false, true, false, 0u, 0644u, 4096ULL };
    check("valid file root/0644 exact size passes",
          validate_file_attrs(goodFile, 4096u) == FwLoadStatus::ReadyExternal);
    VnodeAttrs f = goodFile; f.isSymlink = true;
    check("symlink file fails with BlobSymlink",
          validate_file_attrs(f, 4096u) == FwLoadStatus::BlobSymlink);
    f = goodFile; f.isReg = false;
    check("non-regular file fails closed",
          validate_file_attrs(f, 4096u) == FwLoadStatus::BlobBadAttrs);
    f = goodFile; f.uid = 501u;
    check("non-root file fails closed",
          validate_file_attrs(f, 4096u) == FwLoadStatus::BlobBadAttrs);
    f = goodFile; f.mode = 0664u;
    check("group-writable file (0664) fails closed",
          validate_file_attrs(f, 4096u) == FwLoadStatus::BlobBadAttrs);
    f = goodFile; f.mode = 0646u;
    check("world-writable file (0646) fails closed",
          validate_file_attrs(f, 4096u) == FwLoadStatus::BlobBadAttrs);
    f = goodFile; f.size = 4095ULL;
    check("truncated file fails with BlobSizeMismatch",
          validate_file_attrs(f, 4096u) == FwLoadStatus::BlobSizeMismatch);
    f = goodFile; f.size = 4097ULL;
    check("oversized file fails with BlobSizeMismatch",
          validate_file_attrs(f, 4096u) == FwLoadStatus::BlobSizeMismatch);
    check("manifest size > kMaxFwBlobBytes fails closed",
          validate_file_attrs(goodFile, static_cast<uint32_t>(kMaxFwBlobBytes + 1u)) == FwLoadStatus::BlobSizeMismatch);
}

// ---------------------------------------------------------------------------
// Mock VFS + Allocator for exhaustive ExternalCache testing under ASan+UBSan
// ---------------------------------------------------------------------------

struct MockFile {
    std::vector<uint8_t> bytes;
    VnodeAttrs           attrs { true, false, true, false, 0u, 0644u, 0ULL };
    bool                 failOpenSymlink { false };
    bool                 failRead        { false };
};

struct MockVfs {
    VnodeAttrs                  dirAttrs { true, true, false, false, 0u, 0755u, 0ULL };
    bool                        dirMissing { false };
    std::map<std::string, MockFile> files;
    int                         liveAllocs { 0 };
    int                         liveHandles { 0 };
    int                         failAllocAtCall { -1 }; // 0-based; -1 = disabled
    int                         allocCalls { 0 };
};

struct MockHandle {
    const MockFile *file;
};

static bool mock_stat_dir(void *ctx, const char *path, VnodeAttrs *outAttrs, bool *outNotFound) {
    auto *vfs = static_cast<MockVfs *>(ctx);
    if (std::strcmp(path, kFirmwareDirPath) != 0 || vfs->dirMissing) {
        if (outNotFound) *outNotFound = true;
        return false;
    }
    if (outAttrs) *outAttrs = vfs->dirAttrs;
    if (outNotFound) *outNotFound = false;
    return true;
}

static void *mock_open_file(void *ctx, const char *path, VnodeAttrs *outAttrs,
                            bool *outNotFound, bool *outWasSymlink) {
    auto *vfs = static_cast<MockVfs *>(ctx);
    auto it = vfs->files.find(path);
    if (it == vfs->files.end()) {
        if (outNotFound) *outNotFound = true;
        return nullptr;
    }
    if (it->second.failOpenSymlink) {
        if (outWasSymlink) *outWasSymlink = true;
        return nullptr;
    }
    if (outAttrs) *outAttrs = it->second.attrs;
    ++vfs->liveHandles;
    return new MockHandle{ &it->second };
}

static bool mock_read_file(void *, void *fileHandle, uint8_t *dst, size_t len) {
    auto *h = static_cast<MockHandle *>(fileHandle);
    if (!h || !h->file || h->file->failRead || h->file->bytes.size() != len) return false;
    std::memcpy(dst, h->file->bytes.data(), len);
    return true;
}

static void mock_close_file(void *ctx, void *fileHandle) {
    auto *vfs = static_cast<MockVfs *>(ctx);
    auto *h = static_cast<MockHandle *>(fileHandle);
    if (h) {
        delete h;
        --vfs->liveHandles;
    }
}

static uint8_t *mock_alloc64(void *ctx, size_t len, void **outHandle, size_t *outAllocSize) {
    auto *vfs = static_cast<MockVfs *>(ctx);
    const int callIdx = vfs->allocCalls++;
    if (vfs->failAllocAtCall >= 0 && callIdx == vfs->failAllocAtCall) {
        return nullptr;
    }
    const size_t total = len + 64u;
    uint8_t *raw = static_cast<uint8_t *>(std::malloc(total));
    if (!raw) return nullptr;
    const uintptr_t aligned = (reinterpret_cast<uintptr_t>(raw) + 63u) & ~static_cast<uintptr_t>(63u);
    *outHandle = raw;
    *outAllocSize = total;
    ++vfs->liveAllocs;
    return reinterpret_cast<uint8_t *>(aligned);
}

static void mock_free64(void *ctx, void *handle, size_t) {
    auto *vfs = static_cast<MockVfs *>(ctx);
    if (handle) {
        std::free(handle);
        --vfs->liveAllocs;
    }
}

static VfsOps make_mock_ops(MockVfs &vfs) {
    return VfsOps{ &vfs, &mock_stat_dir, &mock_open_file, &mock_read_file,
                   &mock_close_file, &mock_alloc64, &mock_free64 };
}

static void populate_synthetic_chip(uint32_t chipIdx, GarnetFwManifestEntry manifest[kFwIdCount],
                                    MockVfs &vfs) {
    const amdgpu::AsicInfo *asic = amdgpu::asic_by_id(
        chipIdx == 0u ? amdgpu::AsicId::Navi48 : amdgpu::AsicId::Navi44);
    const amdgpu::AsicFwNames &n = asic->fw;
    const char *names[kFwIdCount] = {
        n.psp_sos, n.psp_ta, n.gc_imu, n.gc_pfp, n.gc_me, n.gc_mec, n.gc_mes,
        n.gc_mes1, n.gc_uni_mes, n.gc_rlc, n.gc_toc, n.smu, n.sdma, n.dcn_dmcub, n.vcn
    };
    for (uint32_t i = 0u; i < kFwIdCount; ++i) {
        GarnetFwManifestEntry &e = manifest[i];
        std::memset(&e, 0, sizeof(e));
        e.id = i;
        std::strncpy(e.name, names[i], sizeof(e.name) - 1u);
        const bool isUnused = (i == 6u || i == 7u || i == 10u);
        const bool isOptional = isUnused || (i == 13u || i == 14u);
        e.required = isOptional ? 0u : 1u;
        if (isUnused) continue;

        std::string fname = std::string(names[i]) + ".bin";
        std::strncpy(e.filename, fname.c_str(), sizeof(e.filename) - 1u);

        const size_t sz = 1024u + (chipIdx * 500u) + (i * 137u);
        std::vector<uint8_t> bytes(sz);
        for (size_t k = 0; k < sz; ++k) {
            bytes[k] = static_cast<uint8_t>((k * 29u + i * 7u + chipIdx * 53u) & 0xFFu);
        }
        e.expectedSize = static_cast<uint32_t>(sz);
        sha256_buffer(bytes.data(), bytes.size(), e.sha256);

        char fullPath[kFwPathCap];
        build_blob_path(e.filename, fullPath, sizeof(fullPath));
        MockFile mf;
        mf.bytes = bytes;
        mf.attrs = VnodeAttrs{ true, false, true, false, 0u, 0644u, sz };
        vfs.files[fullPath] = mf;
    }
}

static void test_external_cache_lifecycle_and_negatives() {
    GarnetFwManifestEntry n48Manifest[kFwIdCount];
    GarnetFwManifestEntry n44Manifest[kFwIdCount];
    MockVfs vfs;
    populate_synthetic_chip(0u, n48Manifest, vfs);
    populate_synthetic_chip(1u, n44Manifest, vfs);

    check("manifest_chip_complete Navi 48", manifest_chip_complete(n48Manifest));
    check("manifest_chip_complete Navi 44", manifest_chip_complete(n44Manifest));

    // 1. Happy path + S3 wired retention (0 VFS calls on wake)
    ExternalCache cache;
    cache.init_zero();
    VfsOps ops = make_mock_ops(vfs);
    check("Navi 44 initial load succeeds",
          cache.load_for_chip(1u, n44Manifest, ops) == FwLoadStatus::ReadyExternal);
    check("Navi 44 loaded 12 blobs", cache.loaded && cache.loadedBlobCount == 12u);
    check("Navi 44 VFS counts = 1 dir, 12 opens",
          cache.vfsDirCalls == 1u && cache.vfsOpenCalls == 12u);
    check("all 12 buffers 64-byte aligned", [&]() {
        for (uint32_t i = 0u; i < kFwIdCount; ++i) {
            if (cache.slots[i].data != nullptr &&
                (reinterpret_cast<uintptr_t>(cache.slots[i].data) & 63u) != 0u) return false;
        }
        return true;
    }());
    const uint8_t *sosPtrBeforeS3 = cache.slots[0].data;
    check("S3 resume reload returns ReadyExternal with ZERO VFS calls",
          cache.load_for_chip(1u, n44Manifest, ops) == FwLoadStatus::ReadyExternal &&
          cache.vfsDirCalls == 1u && cache.vfsOpenCalls == 12u &&
          cache.slots[0].data == sosPtrBeforeS3);
    check("no leaked handles after load", vfs.liveHandles == 0 && vfs.liveAllocs == 12);

    // Release frees all 12 wired buffers cleanly
    cache.release(ops);
    check("release frees all 12 wired buffers (0 liveAllocs)", vfs.liveAllocs == 0 && !cache.loaded);

    // 2. 1-bit corruption mid-load (GC_UNI_MES, slot 8) fails closed and frees prior 6 allocations
    {
        MockVfs badVfs = vfs;
        char targetPath[kFwPathCap];
        build_blob_path(n44Manifest[8].filename, targetPath, sizeof(targetPath));
        badVfs.files[targetPath].bytes[123] ^= 0x01u;

        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("1-bit flip fails closed with BlobHashMismatch",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobHashMismatch &&
              c.failedId == 8u && !c.loaded);
        check("1-bit flip rolls back all earlier allocations (0 leaks)",
              badVfs.liveAllocs == 0 && badVfs.liveHandles == 0);
    }

    // 3. Truncated blob fails closed before allocation
    {
        MockVfs badVfs = vfs;
        char targetPath[kFwPathCap];
        build_blob_path(n44Manifest[3].filename, targetPath, sizeof(targetPath));
        badVfs.files[targetPath].bytes.pop_back();
        badVfs.files[targetPath].attrs.size -= 1u;

        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("truncated blob fails closed with BlobSizeMismatch",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobSizeMismatch &&
              c.failedId == 3u && badVfs.liveAllocs == 0 && badVfs.liveHandles == 0);
    }

    // 4. Oversized blob fails closed
    {
        MockVfs badVfs = vfs;
        char targetPath[kFwPathCap];
        build_blob_path(n44Manifest[4].filename, targetPath, sizeof(targetPath));
        badVfs.files[targetPath].bytes.push_back(0xAAu);
        badVfs.files[targetPath].attrs.size += 1u;

        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("oversized blob fails closed with BlobSizeMismatch",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobSizeMismatch &&
              c.failedId == 4u && badVfs.liveAllocs == 0);
    }

    // 5. Symlinked blob (O_NOFOLLOW -> ELOOP) fails closed
    {
        MockVfs badVfs = vfs;
        char targetPath[kFwPathCap];
        build_blob_path(n44Manifest[0].filename, targetPath, sizeof(targetPath));
        badVfs.files[targetPath].failOpenSymlink = true;

        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("symlinked blob (O_NOFOLLOW) fails closed with BlobSymlink",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobSymlink &&
              c.failedId == 0u && badVfs.liveAllocs == 0);
    }

    // 6. Group-writable & non-root blob fail closed
    {
        MockVfs badVfs = vfs;
        char targetPath[kFwPathCap];
        build_blob_path(n44Manifest[5].filename, targetPath, sizeof(targetPath));
        badVfs.files[targetPath].attrs.mode = 0664u;

        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("group-writable blob fails closed with BlobBadAttrs",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobBadAttrs &&
              badVfs.liveAllocs == 0);

        badVfs.files[targetPath].attrs.mode = 0644u;
        badVfs.files[targetPath].attrs.uid = 501u;
        check("non-root blob fails closed with BlobBadAttrs",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobBadAttrs &&
              badVfs.liveAllocs == 0);
    }

    // 7. Missing required blob fails closed; missing optional VCN succeeds with 11 blobs;
    //    tampered optional VCN fails closed!
    {
        MockVfs badVfs = vfs;
        char smuPath[kFwPathCap];
        build_blob_path(n44Manifest[11].filename, smuPath, sizeof(smuPath));
        badVfs.files.erase(smuPath);

        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("missing required SMU blob fails closed with BlobMissing",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobMissing &&
              c.failedId == 11u && badVfs.liveAllocs == 0);
    }
    {
        MockVfs optVfs = vfs;
        char vcnPath[kFwPathCap];
        build_blob_path(n44Manifest[14].filename, vcnPath, sizeof(vcnPath));
        optVfs.files.erase(vcnPath);

        ExternalCache c; c.init_zero();
        VfsOps oops = make_mock_ops(optVfs);
        check("absent optional VCN blob still loads 11 blobs",
              c.load_for_chip(1u, n44Manifest, oops) == FwLoadStatus::ReadyExternal &&
              c.loadedBlobCount == 11u && c.slots[14].data == nullptr);
        c.release(oops);
        check("absent optional VCN cleanup has 0 leaks", optVfs.liveAllocs == 0);
    }
    {
        MockVfs badVfs = vfs;
        char vcnPath[kFwPathCap];
        build_blob_path(n44Manifest[14].filename, vcnPath, sizeof(vcnPath));
        badVfs.files[vcnPath].bytes[0] ^= 0x80u;

        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("tampered optional VCN blob fails closed with BlobHashMismatch",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobHashMismatch &&
              c.failedId == 14u && badVfs.liveAllocs == 0);
    }

    // 8. Missing dir, bad dir attrs, alloc failure, read failure
    {
        MockVfs badVfs = vfs;
        badVfs.dirMissing = true;
        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("missing firmware dir fails closed with DirMissing",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::DirMissing);

        badVfs.dirMissing = false;
        badVfs.dirAttrs.mode = 0777u;
        check("world-writable firmware dir fails closed with DirBadAttrs",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::DirBadAttrs);
    }
    {
        MockVfs badVfs = vfs;
        badVfs.allocCalls = 0;
        badVfs.failAllocAtCall = 5;
        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("mid-load alloc failure rolls back cleanly",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobAllocFailed &&
              badVfs.liveAllocs == 0 && badVfs.liveHandles == 0);
    }
    {
        MockVfs badVfs = vfs;
        char sdmaPath[kFwPathCap];
        build_blob_path(n44Manifest[12].filename, sdmaPath, sizeof(sdmaPath));
        badVfs.files[sdmaPath].failRead = true;
        ExternalCache c; c.init_zero();
        VfsOps bops = make_mock_ops(badVfs);
        check("mid-load read failure rolls back cleanly",
              c.load_for_chip(1u, n44Manifest, bops) == FwLoadStatus::BlobReadFailed &&
              badVfs.liveAllocs == 0 && badVfs.liveHandles == 0);
    }
}

struct MockMountWait {
    uint32_t mountAtMs { 0u };
    bool     neverMount { false };
    bool     nonTransientError { false };
    uint32_t nowMs { 0u };
    std::vector<uint32_t> slices;
};

static bool mock_try_stat_once(void *ctx, const char *path, VnodeAttrs *outAttrs,
                               bool *outTransient, bool *outNotFound) {
    auto *m = static_cast<MockMountWait *>(ctx);
    if (std::strcmp(path, kFirmwareDirPath) != 0) {
        if (outNotFound) *outNotFound = true;
        return false;
    }
    if (m->nonTransientError) {
        if (outTransient) *outTransient = false;
        if (outNotFound) *outNotFound = false;
        return false;
    }
    if (!m->neverMount && m->nowMs >= m->mountAtMs) {
        if (outAttrs) *outAttrs = VnodeAttrs{ true, true, false, false, 0u, 0755u, 0ULL };
        return true;
    }
    if (outTransient) *outTransient = true;
    if (outNotFound) *outNotFound = true;
    return false;
}

static void mock_sleep_ms(void *ctx, uint32_t ms) {
    auto *m = static_cast<MockMountWait *>(ctx);
    m->slices.push_back(ms);
    m->nowMs += ms;
}

static void test_mount_wait_policy_and_retry() {
    // 1. Constants and stepped poll schedule (50 ms -> 100 ms -> 250 ms)
    check("mount wait budget expanded to 25 s", kFwMountWaitBudgetMs == 25000u);
    check("fast phase poll slice is 50 ms at 0 ms", next_mount_poll_slice_ms(0u, 25000u) == 50u);
    check("fast phase poll slice is 50 ms at 950 ms", next_mount_poll_slice_ms(950u, 25000u) == 50u);
    check("mid phase poll slice steps up to 100 ms at 1000 ms", next_mount_poll_slice_ms(1000u, 25000u) == 100u);
    check("mid phase poll slice is 100 ms at 4900 ms", next_mount_poll_slice_ms(4900u, 25000u) == 100u);
    check("slow phase poll slice steps up to 250 ms at 5000 ms", next_mount_poll_slice_ms(5000u, 25000u) == 250u);
    check("tail poll slice clamps cleanly to remaining budget", next_mount_poll_slice_ms(24900u, 25000u) == 100u);
    check("poll slice returns 0 at exact budget exhaustion", next_mount_poll_slice_ms(25000u, 25000u) == 0u);
    check("poll slice returns 0 past budget", next_mount_poll_slice_ms(30000u, 25000u) == 0u);

    // 2. Watchdog-coordinated mount wait budgets
    check("disabled boot deadline uses full 25 s mount budget",
          effective_mount_wait_budget_ms(0u, false) == 25000u &&
          effective_mount_wait_budget_ms(0u, true) == 25000u);
    check("default 30 s boot deadline uses full 25 s mount budget (with deadline extension)",
          effective_mount_wait_budget_ms(30000u, false) == 25000u);
    check("explicit 10 s boot deadline caps mount budget to 5 s (keeps 5 s bring-up headroom)",
          effective_mount_wait_budget_ms(10000u, true) == 5000u);
    check("explicit 15 s boot deadline caps mount budget to 5 s (keeps 10 s reserve)",
          effective_mount_wait_budget_ms(15000u, true) == 5000u);
    check("explicit 20 s boot deadline caps mount budget to 10 s (keeps 10 s reserve)",
          effective_mount_wait_budget_ms(20000u, true) == 10000u);
    check("explicit 35 s boot deadline allows full 25 s mount budget",
          effective_mount_wait_budget_ms(35000u, true) == 25000u);
    check("explicit 120 s boot deadline clamps mount budget to 25 s",
          effective_mount_wait_budget_ms(120000u, true) == 25000u);

    // 3. NVMe immediate mount: zero sleeps, 1 poll
    {
        MockMountWait m {};
        m.mountAtMs = 0u;
        VnodeAttrs attrs {};
        bool notFound = true;
        uint32_t waited = 99u, polls = 0u;
        check("NVMe immediate mount succeeds with 0 ms sleep and 1 poll",
              wait_for_fw_dir(kFirmwareDirPath, kFwMountWaitBudgetMs,
                              &mock_try_stat_once, &mock_sleep_ms, &m,
                              &attrs, &notFound, &waited, &polls) &&
              attrs.attrsValid && attrs.isDir && !notFound &&
              waited == 0u && polls == 1u && m.slices.empty());
    }

    // 4. Fast SSD mount at 350 ms stays in 50 ms fast phase (7 sleeps)
    {
        MockMountWait m {};
        m.mountAtMs = 350u;
        VnodeAttrs attrs {};
        bool notFound = false;
        uint32_t waited = 0u, polls = 0u;
        check("350 ms SSD mount succeeds in 50 ms fast phase without step-up penalty",
              wait_for_fw_dir(kFirmwareDirPath, kFwMountWaitBudgetMs,
                              &mock_try_stat_once, &mock_sleep_ms, &m,
                              &attrs, &notFound, &waited, &polls) &&
              waited == 350u && polls == 8u && m.slices.size() == 7u &&
              m.slices.front() == 50u && m.slices.back() == 50u);
    }

    // 5. Slow SATA/HDD / FileVault / APFS crash-replay mount at 22 s succeeds under 25 s budget
    {
        MockMountWait m {};
        m.mountAtMs = 22000u;
        VnodeAttrs attrs {};
        bool notFound = false;
        uint32_t waited = 0u, polls = 0u;
        const bool ok = wait_for_fw_dir(kFirmwareDirPath, kFwMountWaitBudgetMs,
                                        &mock_try_stat_once, &mock_sleep_ms, &m,
                                        &attrs, &notFound, &waited, &polls);
        check("22 s slow Data volume mount succeeds under 25 s budget",
              ok && !notFound && waited == 22000u &&
              !m.slices.empty() && m.slices.front() == 50u && m.slices.back() == 250u);
    }

    // 6. Permanent ENOENT exhausts at exact budgetMs without overshoot (140 sleeps = 20*50 + 40*100 + 80*250)
    {
        MockMountWait m {};
        m.neverMount = true;
        VnodeAttrs attrs {};
        bool notFound = false;
        uint32_t waited = 0u, polls = 0u;
        const bool ok = wait_for_fw_dir(kFirmwareDirPath, kFwMountWaitBudgetMs,
                                        &mock_try_stat_once, &mock_sleep_ms, &m,
                                        &attrs, &notFound, &waited, &polls);
        check("permanent ENOENT fails closed at exact 25 s ceiling (140 sleeps, 141 polls)",
              !ok && notFound && waited == 25000u && polls == 141u && m.slices.size() == 140u);
    }

    // 7. Non-transient error (e.g. EACCES/ELOOP) fails closed immediately with 0 ms sleep
    {
        MockMountWait m {};
        m.nonTransientError = true;
        VnodeAttrs attrs {};
        bool notFound = true;
        uint32_t waited = 99u, polls = 0u;
        const bool ok = wait_for_fw_dir(kFirmwareDirPath, kFwMountWaitBudgetMs,
                                        &mock_try_stat_once, &mock_sleep_ms, &m,
                                        &attrs, &notFound, &waited, &polls);
        check("non-transient VFS error fails closed on attempt 1 with 0 ms sleep",
              !ok && !notFound && waited == 0u && polls == 1u && m.slices.empty());
    }
}

static bool read_real_file(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    const std::streamsize sz = f.tellg();
    if (sz <= 0) return false;
    out.resize(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    return static_cast<bool>(f.read(reinterpret_cast<char *>(out.data()), sz));
}

static void test_real_firmware_directory(const char *fwDir) {
    GarnetFwManifestEntry manifests[kFwChips][kFwIdCount];
    MockVfs vfs;
    int realFilesLoaded = 0;

    for (uint32_t chipIdx = 0u; chipIdx < kFwChips; ++chipIdx) {
        const amdgpu::AsicInfo *asic = amdgpu::asic_by_id(
            chipIdx == 0u ? amdgpu::AsicId::Navi48 : amdgpu::AsicId::Navi44);
        const amdgpu::AsicFwNames &n = asic->fw;
        const char *names[kFwIdCount] = {
            n.psp_sos, n.psp_ta, n.gc_imu, n.gc_pfp, n.gc_me, n.gc_mec, n.gc_mes,
            n.gc_mes1, n.gc_uni_mes, n.gc_rlc, n.gc_toc, n.smu, n.sdma, n.dcn_dmcub, n.vcn
        };
        for (uint32_t i = 0u; i < kFwIdCount; ++i) {
            GarnetFwManifestEntry &e = manifests[chipIdx][i];
            std::memset(&e, 0, sizeof(e));
            e.id = i;
            std::strncpy(e.name, names[i], sizeof(e.name) - 1u);
            const bool isUnused = (i == 6u || i == 7u || i == 10u);
            const bool isOptional = isUnused || (i == 13u || i == 14u);
            e.required = isOptional ? 0u : 1u;
            if (isUnused) continue;

            std::string fname = std::string(names[i]) + ".bin";
            std::string diskPath = std::string(fwDir) + "/" + fname;
            std::vector<uint8_t> bytes;
            if (!read_real_file(diskPath, bytes)) continue;

            std::strncpy(e.filename, fname.c_str(), sizeof(e.filename) - 1u);
            e.expectedSize = static_cast<uint32_t>(bytes.size());
            sha256_buffer(bytes.data(), bytes.size(), e.sha256);

            char canonPath[kFwPathCap];
            build_blob_path(e.filename, canonPath, sizeof(canonPath));
            if (vfs.files.find(canonPath) == vfs.files.end()) {
                ++realFilesLoaded;
                MockFile mf;
                mf.bytes = std::move(bytes);
                mf.attrs = VnodeAttrs{ true, false, true, false, 0u, 0644u, e.expectedSize };
                vfs.files[canonPath] = std::move(mf);
            }
        }
    }

    if (realFilesLoaded == 0) {
        std::printf("note: no real firmware blobs in %s; skipping real-blob pass\n", fwDir);
        return;
    }

    check("real firmware dir has all 22 RDNA 4 blobs (Navi 44 + Navi 48 + DCN + VCN)",
          realFilesLoaded == 22);

    VfsOps ops = make_mock_ops(vfs);
    ExternalCache cache;
    cache.init_zero();

    // Verify real Navi 44 (12 blobs: 10 GC/PSP/SMU/SDMA + DCN_DMUB + VCN)
    check("real Navi 44 manifest complete", manifest_chip_complete(manifests[1]));
    check("real Navi 44 loads & SHA-256 verifies all 12 blobs",
          cache.load_for_chip(1u, manifests[1], ops) == FwLoadStatus::ReadyExternal &&
          cache.loadedBlobCount == 12u);
    check("real Navi 44 S3 resume executes 0 VFS calls",
          cache.load_for_chip(1u, manifests[1], ops) == FwLoadStatus::ReadyExternal &&
          cache.vfsDirCalls == 1u && cache.vfsOpenCalls == 12u);

    // Switch to real Navi 48 (12 blobs)
    check("real Navi 48 manifest complete", manifest_chip_complete(manifests[0]));
    check("real Navi 48 loads & SHA-256 verifies all 12 blobs",
          cache.load_for_chip(0u, manifests[0], ops) == FwLoadStatus::ReadyExternal &&
          cache.loadedBlobCount == 12u);
    check("real Navi 48 S3 resume executes 0 VFS calls",
          cache.load_for_chip(0u, manifests[0], ops) == FwLoadStatus::ReadyExternal &&
          cache.vfsDirCalls == 2u && cache.vfsOpenCalls == 24u);

    cache.release(ops);
    check("real firmware cleanup leaves 0 live allocations", vfs.liveAllocs == 0);

    // 1-bit tamper on real dcn_4_0_1_dmcub.bin fails closed
    char dmubPath[kFwPathCap];
    build_blob_path("dcn_4_0_1_dmcub.bin", dmubPath, sizeof(dmubPath));
    vfs.files[dmubPath].bytes[4096] ^= 0x04u;
    check("1-bit tamper on real dcn_4_0_1_dmcub.bin fails closed",
          cache.load_for_chip(1u, manifests[1], ops) == FwLoadStatus::BlobHashMismatch &&
          cache.failedId == 13u && vfs.liveAllocs == 0);
}

int main(int argc, char **argv) {
    test_sha256_fips_vectors();
    test_path_and_attrs_policy();
    test_external_cache_lifecycle_and_negatives();
    test_mount_wait_policy_and_retry();
    if (argc > 1 && argv[1] && argv[1][0] != '\0') {
        test_real_firmware_directory(argv[1]);
    }
    std::printf("fw_vfs_loader_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed ? 1 : 0;
}
