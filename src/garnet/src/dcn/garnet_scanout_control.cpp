// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "dcn_scanout_internal.hpp"

namespace {

constexpr uint32_t kGcrWindowBytes = 0x40000u;
constexpr uint32_t kGcrLineWords = 64u;
constexpr uint32_t kGcrLineTotal = kGcrWindowBytes / (kGcrLineWords * 4u);
constexpr uint32_t kGcrPageLineSpan = 16u;
constexpr uint32_t kPoisonSentinel = 0xdeadbeefu;
constexpr uint32_t kStagedBackingErr = 17u;
constexpr uint64_t kFnvOffsetBasis = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

int classify_color_bar(uint32_t pixelVal) {
    static constexpr uint32_t kPalette[8] = {
        0x00ffffffu, 0x00ffff00u, 0x0000ffffu, 0x0000ff00u,
        0x00ff00ffu, 0x00ff0000u, 0x000000ffu, 0x00000000u,
    };
    const uint32_t rgb = pixelVal & 0x00ffffffu;
    for (int idx = 0; idx < 8; ++idx) {
        if (rgb == kPalette[idx]) return idx;
    }
    return -1;
}

uint64_t pack_rect_word(uint32_t dstX, uint32_t dstY, uint32_t width, uint32_t height) {
    return (static_cast<uint64_t>(dstX) << 48) |
           (static_cast<uint64_t>(dstY) << 32) |
           (static_cast<uint64_t>(width) << 16) |
           static_cast<uint64_t>(height);
}

void write_reply_words(uint64_t *dstOut, unsigned dstCap, const uint64_t *srcWords, unsigned srcCount) {
    if (!dstOut) return;
    const unsigned limit = dstCap < srcCount ? dstCap : srcCount;
    for (unsigned idx = 0; idx < limit; ++idx) {
        dstOut[idx] = srcWords[idx];
    }
}

uint32_t fill_and_dispatch_row_copy(amdgpu::DeviceContext &ctx,
                                    amdgpu::SDMAInstance &sdma,
                                    const RDNA4ScanoutGeom &geom,
                                    uint64_t fbVramOff,
                                    const RDNA4ScanoutPlan &plan,
                                    uint32_t baseFence,
                                    uint64_t *waitUsOut,
                                    uint32_t *fenceSeenOut,
                                    uint32_t *chunksOut,
                                    uint64_t *firstSrcMcOut,
                                    uint64_t *firstDstMcOut) {
    const uint32_t rowCount = plan.h;
    uint64_t *srcList = static_cast<uint64_t *>(IOMalloc(rowCount * sizeof(uint64_t)));
    uint64_t *dstList = static_cast<uint64_t *>(IOMalloc(rowCount * sizeof(uint64_t)));
    uint32_t *lenList = static_cast<uint32_t *>(IOMalloc(rowCount * sizeof(uint32_t)));

    uint32_t status = (!srcList || !dstList || !lenList) ? kScanStAlloc : kScanStOk;
    const uint64_t vramBaseMc = gBringup.gmc.vram_start;

    for (uint32_t rowIdx = 0; status == kScanStOk && rowIdx < rowCount; ++rowIdx) {
        const uint64_t dstRowOff = rdna4_scanout_row_dst(&plan, geom.rowBytes, rowIdx);
        if (!rdna4_scanout_row_dst_ok(fbVramOff, geom.fbLen, dstRowOff, plan.rowBytes)) {
            status = kScanStPlan;
            break;
        }
        srcList[rowIdx] = vramBaseMc + rdna4_scanout_row_src(&plan, rowIdx);
        dstList[rowIdx] = vramBaseMc + dstRowOff;
        lenList[rowIdx] = plan.rowBytes;
    }

    if (firstSrcMcOut) *firstSrcMcOut = (srcList && rowCount > 0u) ? srcList[0] : 0ull;
    if (firstDstMcOut) *firstDstMcOut = (dstList && rowCount > 0u) ? dstList[0] : 0ull;

    if (status == kScanStOk) {
        __atomic_fetch_add(&gScanoutWrites, 1u, __ATOMIC_SEQ_CST);
        status = scanout_sdma_copies_chunked(ctx, sdma, srcList, dstList, lenList, rowCount,
                                             baseFence, 1000u, waitUsOut, fenceSeenOut, chunksOut);
    }

    if (srcList) IOFree(srcList, rowCount * sizeof(uint64_t));
    if (dstList) IOFree(dstList, rowCount * sizeof(uint64_t));
    if (lenList) IOFree(lenList, rowCount * sizeof(uint32_t));
    return status;
}

uint32_t run_gcr_coherence_probe(amdgpu::DeviceContext &ctx,
                                 amdgpu::SDMAInstance &sdma,
                                 uint64_t packedArg,
                                 uint64_t *reply) {
    const bool useControlBuf = (rdna4_scanout7_off(packedArg) == 0ull);
    const bool enableGcr = (rdna4_scanout7_gcr(packedArg) != 0u);
    uint64_t srcVramOff = rdna4_scanout7_off(packedArg);
    const uint64_t modeFlags = static_cast<uint64_t>(enableGcr ? 1u : 0u) |
                               (static_cast<uint64_t>(useControlBuf ? 1u : 0u) << 1);

    uint32_t readPtr = 0u;
    uint32_t status = scanout_queue_check(ctx, sdma, &readPtr);
    if (status != kScanStOk) {
        reply[1] = modeFlags;
        reply[2] = srcVramOff;
        return status;
    }

    if (!useControlBuf) {
        const uint32_t srcCheck = rdna4_gcr_src_reason(
            srcVramOff, kGcrWindowBytes, ctx.vramSizeBytes,
            gBringup.gmc.vram_alloc.base(), gBringup.gmc.vram_alloc.size(),
            gBringup.gmc.vram_alloc_hi.base(), gBringup.gmc.vram_alloc_hi.size());
        if (srcCheck != kRDNA4GcrSrcOk) {
            const char *why = srcCheck == kRDNA4GcrSrcAlign ? "unaligned"
                            : srcCheck == kRDNA4GcrSrcRange ? "out-of-range"
                                                            : "pool-overlap";
            RDNA4LOG("scanout-gcr: rejected source %#llx (+%u B, %s; pools %#llx+%llu, %#llx+%llu; vram %llu)",
                     static_cast<unsigned long long>(srcVramOff), kGcrWindowBytes, why,
                     static_cast<unsigned long long>(gBringup.gmc.vram_alloc.base()),
                     static_cast<unsigned long long>(gBringup.gmc.vram_alloc.size()),
                     static_cast<unsigned long long>(gBringup.gmc.vram_alloc_hi.base()),
                     static_cast<unsigned long long>(gBringup.gmc.vram_alloc_hi.size()),
                     static_cast<unsigned long long>(ctx.vramSizeBytes));
            reply[1] = modeFlags;
            reply[2] = srcVramOff;
            if (srcCheck == kRDNA4GcrSrcAlign) return kScanStGcrAlign;
            if (srcCheck == kRDNA4GcrSrcRange) return kScanStGcrRange;
            return kScanStGcrOverlap;
        }
    }

    amdgpu::VRAMAllocation scratchAlloc {};
    amdgpu::VRAMAllocation ctrlAlloc {};
    const bool allocOk = gBringup.gmc.vram_alloc.alloc(kGcrWindowBytes, 65536u, &scratchAlloc) &&
                         (!useControlBuf || gBringup.gmc.vram_alloc.alloc(kGcrWindowBytes, 65536u, &ctrlAlloc));
    if (!allocOk) {
        RDNA4LOG("scanout-gcr: vram pool exhausted for %u B probe (free %llu B)",
                 kGcrWindowBytes, static_cast<unsigned long long>(gBringup.gmc.vram_alloc.bytes_free()));
        scanout_free_vram(scratchAlloc);
        scanout_free_vram(ctrlAlloc);
        reply[1] = modeFlags;
        reply[2] = srcVramOff;
        return kScanStAlloc;
    }

    const uint64_t vramStart = gBringup.gmc.vram_start;
    const uint64_t scratchOff = scratchAlloc.gpu_va - vramStart;
    if (!amdgpu::bar0_range_ok(ctx, scratchOff, kGcrWindowBytes) ||
        (useControlBuf && !amdgpu::bar0_range_ok(ctx, ctrlAlloc.gpu_va - vramStart, kGcrWindowBytes))) {
        scanout_free_vram(scratchAlloc);
        scanout_free_vram(ctrlAlloc);
        reply[1] = modeFlags;
        reply[2] = srcVramOff;
        return kScanStAlloc;
    }

    if (useControlBuf) {
        srcVramOff = ctrlAlloc.gpu_va - vramStart;
        for (uint64_t wordBase = 0u; wordBase < kGcrWindowBytes / 4u; wordBase += kGcrLineWords) {
            uint32_t lineBuf[kGcrLineWords];
            for (uint32_t lane = 0u; lane < kGcrLineWords; ++lane) {
                lineBuf[lane] = 0x5a5a0000u | static_cast<uint32_t>((wordBase + lane) & 0xffffu);
            }
            if (!rdna4_vram_write_mm(srcVramOff + wordBase * 4u, lineBuf, kGcrLineWords)) {
                RDNA4LOG("scanout-gcr: control MM write failed at +%#llx",
                         static_cast<unsigned long long>(wordBase * 4u));
                scanout_free_vram(scratchAlloc);
                scanout_free_vram(ctrlAlloc);
                reply[1] = modeFlags;
                reply[2] = srcVramOff;
                return kScanStSourceCtl;
            }
        }
        amdgpu::amdgpu_hdp_flush(ctx);
    }

    uint64_t waitUs = 0ull;
    uint32_t fenceVal = 0u;
    status = scanout_sdma_copy_linear_gcr(ctx, sdma, vramStart + srcVramOff, vramStart + scratchOff,
                                          kGcrWindowBytes, enableGcr, 0x5CA12000u, 1000u,
                                          &waitUs, &fenceVal);

    uint32_t exactLines = 0u;
    uint32_t mixedLines = 0u;
    uint32_t allDiffLines = 0u;
    uint32_t mismatchWords = 0u;
    uint32_t loggedDiffs = 0u;
    uint32_t diffIdx[8] = {};
    uint32_t diffSrc[8] = {};
    uint32_t diffDst[8] = {};
    uint64_t diffPageBits = 0ull;

    if (status == kScanStOk) {
        for (uint32_t line = 0u; line < kGcrLineTotal; ++line) {
            const uint64_t byteOff = static_cast<uint64_t>(line) * (kGcrLineWords * 4u);
            uint32_t srcWords[kGcrLineWords] = {};
            uint32_t dstWords[kGcrLineWords] = {};
            const bool srcOk = rdna4_vram_read_mm(srcVramOff + byteOff, srcWords, kGcrLineWords);
            const bool dstOk = rdna4_vram_read_mm(scratchOff + byteOff, dstWords, kGcrLineWords);
            uint32_t lineBad = 0u;
            for (uint32_t lane = 0u; lane < kGcrLineWords; ++lane) {
                if (srcOk && dstOk && srcWords[lane] == dstWords[lane]) continue;
                ++lineBad;
                ++mismatchWords;
                diffPageBits |= 1ull << (line / kGcrPageLineSpan);
                if (loggedDiffs < 8u) {
                    diffIdx[loggedDiffs] = line * kGcrLineWords + lane;
                    diffSrc[loggedDiffs] = srcWords[lane];
                    diffDst[loggedDiffs] = dstWords[lane];
                    ++loggedDiffs;
                }
            }
            if (lineBad == 0u) ++exactLines;
            else if (lineBad == kGcrLineWords) ++allDiffLines;
            else ++mixedLines;
        }
    }

    const uint32_t pktDwords = rdna4_sdma_linear_copy_dwords(enableGcr);
    reply[1] = modeFlags;
    reply[2] = srcVramOff;
    reply[3] = scratchOff;
    reply[4] = waitUs | (static_cast<uint64_t>(pktDwords) << 32);
    reply[5] = static_cast<uint64_t>(exactLines) |
               (static_cast<uint64_t>(mixedLines) << 16) |
               (static_cast<uint64_t>(allDiffLines) << 32);
    reply[6] = mismatchWords;
    reply[7] = diffPageBits;

    RDNA4LOG("scanout-gcr: mode7 %s gcr=%s src=%#llx(mc=%#llx) dst=%#llx(mc=%#llx) st=%u fence=%#010x %lluus "
             "dw=%u lines=%u/%u/%u(%u) diffDw=%u pages=%#018llx",
             useControlBuf ? "control" : "plane", enableGcr ? "on" : "off",
             static_cast<unsigned long long>(srcVramOff),
             static_cast<unsigned long long>(vramStart + srcVramOff),
             static_cast<unsigned long long>(scratchOff),
             static_cast<unsigned long long>(vramStart + scratchOff),
             status, fenceVal, static_cast<unsigned long long>(waitUs), pktDwords,
             exactLines, mixedLines, allDiffLines, kGcrLineTotal, mismatchWords,
             static_cast<unsigned long long>(diffPageBits));
    for (uint32_t idx = 0u; idx < loggedDiffs; ++idx) {
        RDNA4LOG("scanout-gcr: diff[%u/%u] dw=%u src=%#010x dst=%#010x",
                 idx, loggedDiffs, diffIdx[idx], diffSrc[idx], diffDst[idx]);
    }

    scanout_free_vram(scratchAlloc);
    scanout_free_vram(ctrlAlloc);
    return status;
}

uint32_t run_restore_saved_rect(amdgpu::DeviceContext &ctx,
                                const RDNA4ScanoutGeom &geom,
                                uint64_t fbVramOff) {
    if (!gScanoutSave) return kScanStNoSave;
    for (uint32_t row = 0u; row < gScanoutSaveH; ++row) {
        for (uint32_t col = 0u; col < gScanoutSaveW; ++col) {
            const uint64_t dstOff = fbVramOff +
                                    static_cast<uint64_t>(gScanoutSaveY + row) * geom.rowBytes +
                                    static_cast<uint64_t>(gScanoutSaveX + col) * 4u;
            if (!rdna4_scanout_row_dst_ok(fbVramOff, geom.fbLen, dstOff, 4u)) continue;
            amdgpu::WBAR0_32(ctx, dstOff, gScanoutSave[row * gScanoutSaveW + col]);
        }
    }
    RDNA4LOG("scanout: restored %ux%u rect at (%u,%u) via BAR0",
             gScanoutSaveW, gScanoutSaveH, gScanoutSaveX, gScanoutSaveY);
    return kScanStOk;
}

void run_content_digest(amdgpu::DeviceContext &ctx,
                        const RDNA4ScanoutGeom &geom,
                        uint64_t fbVramOff,
                        uint64_t *reply) {
    uint32_t barMatches = 0u;
    uint32_t barDiffs = 0u;
    for (uint32_t row = 0u; row < kScanPcH; ++row) {
        for (uint32_t col = 0u; col < kScanPcW; ++col) {
            const uint64_t pxOff = fbVramOff +
                                   static_cast<uint64_t>(kScanPcY + row) * geom.rowBytes +
                                   static_cast<uint64_t>(kScanPcX + col) * 4u;
            if (amdgpu::RBAR0_32(ctx, pxOff) == rdna4_pc_pixel(col, row, kScanPcW)) {
                ++barMatches;
            } else {
                ++barDiffs;
            }
        }
    }

    uint64_t hash = kFnvOffsetBasis;
    uint32_t litCount = 0u;
    uint32_t transitions = 0u;
    uint32_t sampleTotal = 0u;
    for (uint32_t row = 0u; row < geom.height; row += 4u) {
        uint32_t prevPx = amdgpu::RBAR0_32(ctx, fbVramOff + static_cast<uint64_t>(row) * geom.rowBytes);
        for (uint32_t col = 0u; col < geom.width; col += 4u) {
            const uint32_t curPx = amdgpu::RBAR0_32(
                ctx, fbVramOff + static_cast<uint64_t>(row) * geom.rowBytes + static_cast<uint64_t>(col) * 4u);
            hash = (hash ^ curPx) * kFnvPrime;
            if (curPx & 0x00ffffffu) ++litCount;
            if (curPx != prevPx) {
                ++transitions;
                prevPx = curPx;
            }
            ++sampleTotal;
        }
    }

    const uint32_t probeX[5] = { geom.width / 2u, 16u, geom.width - 17u, 16u, geom.width - 17u };
    const uint32_t probeY[5] = { geom.height / 2u, 16u, 16u, geom.height - 17u, geom.height - 17u };
    for (unsigned idx = 0u; idx < 5u; ++idx) {
        const uint64_t pxOff = fbVramOff +
                               static_cast<uint64_t>(probeY[idx]) * geom.rowBytes +
                               static_cast<uint64_t>(probeX[idx]) * 4u;
        reply[7 + idx] = amdgpu::RBAR0_32(ctx, pxOff);
    }

    reply[1] = barMatches;
    reply[2] = kScanPcW * kScanPcH;
    reply[3] = hash;
    reply[4] = litCount;
    reply[5] = transitions;
    reply[6] = sampleTotal;
    reply[12] = barDiffs;

    RDNA4LOG("scanout: digest rect(%u,%u %ux%u) bars=%u diff=%u samples=%u lit=%u delta=%u fnv=%#018llx "
             "center=%#010x corners=%#010x/%#010x/%#010x/%#010x",
             kScanPcX, kScanPcY, kScanPcW, kScanPcH, barMatches, barDiffs, sampleTotal, litCount,
             transitions, static_cast<unsigned long long>(hash),
             static_cast<uint32_t>(reply[7]), static_cast<uint32_t>(reply[8]),
             static_cast<uint32_t>(reply[9]), static_cast<uint32_t>(reply[10]),
             static_cast<uint32_t>(reply[11]));
}

void run_thumbnail_capture(amdgpu::DeviceContext &ctx,
                           const RDNA4ScanoutGeom &geom,
                           uint64_t fbVramOff,
                           uint64_t *reply) {
    static constexpr uint32_t kThumbCols = 64u;
    static constexpr uint32_t kThumbRows = 36u;
    static const char kHexDigits[] = "0123456789abcdef";
    static uint64_t thumbSeq = 0ull;

    const uint32_t cellW = geom.width / kThumbCols;
    const uint32_t cellH = geom.height / kThumbRows;
    uint64_t hash = kFnvOffsetBasis;
    uint64_t lumaTotal = 0ull;
    uint32_t litCells = 0u;
    uint32_t peakLuma = 0u;

    ++thumbSeq;
    RDNA4LOG("scanout-thumb: BEGIN #%llu %ux%u cells of %ux%u px from %ux%u scanout",
             static_cast<unsigned long long>(thumbSeq), kThumbCols, kThumbRows,
             cellW, cellH, geom.width, geom.height);

    for (uint32_t row = 0u; row < kThumbRows; ++row) {
        char rowHex[kThumbCols * 6u + 1u];
        for (uint32_t col = 0u; col < kThumbCols; ++col) {
            uint64_t accR = 0ull;
            uint64_t accG = 0ull;
            uint64_t accB = 0ull;
            uint64_t count = 0ull;
            for (uint32_t py = row * cellH; py < (row + 1u) * cellH; py += 3u) {
                for (uint32_t px = col * cellW; px < (col + 1u) * cellW; px += 3u) {
                    const uint32_t val = amdgpu::RBAR0_32(
                        ctx, fbVramOff + static_cast<uint64_t>(py) * geom.rowBytes + static_cast<uint64_t>(px) * 4u);
                    accR += (val >> 16) & 0xffu;
                    accG += (val >> 8) & 0xffu;
                    accB += val & 0xffu;
                    ++count;
                }
            }
            const uint32_t avgR = count ? static_cast<uint32_t>(accR / count) : 0u;
            const uint32_t avgG = count ? static_cast<uint32_t>(accG / count) : 0u;
            const uint32_t avgB = count ? static_cast<uint32_t>(accB / count) : 0u;
            const uint32_t rgb = (avgR << 16) | (avgG << 8) | avgB;
            hash = (hash ^ rgb) * kFnvPrime;
            const uint32_t luma = (299u * avgR + 587u * avgG + 114u * avgB) / 1000u;
            lumaTotal += luma;
            if (rgb != 0u) ++litCells;
            if (luma > peakLuma) peakLuma = luma;
            for (unsigned nib = 0u; nib < 6u; ++nib) {
                rowHex[col * 6u + nib] = kHexDigits[(rgb >> (20u - 4u * nib)) & 0xfu];
            }
        }
        rowHex[kThumbCols * 6u] = '\0';
        RDNA4LOG("scanout-thumb: #%llu row %02u %s",
                 static_cast<unsigned long long>(thumbSeq), row, rowHex);
    }

    const uint32_t totalCells = kThumbCols * kThumbRows;
    RDNA4LOG("scanout-thumb: END #%llu fnv=%#018llx lit=%u/%u peak=%u mean=%llu.%03llu",
             static_cast<unsigned long long>(thumbSeq), static_cast<unsigned long long>(hash),
             litCells, totalCells, peakLuma,
             static_cast<unsigned long long>(lumaTotal / totalCells),
             static_cast<unsigned long long>((lumaTotal * 1000u / totalCells) % 1000u));

    reply[1] = kThumbCols;
    reply[2] = kThumbRows;
    reply[3] = hash;
    reply[4] = litCells;
    reply[5] = peakLuma;
    reply[6] = (lumaTotal * 1000u) / totalCells;
}

uint32_t run_detile_self_test(amdgpu::DeviceContext &ctx,
                              amdgpu::SDMAInstance &sdma,
                              amdgpu::VRAMAllocation &bufTiledSrc,
                              amdgpu::VRAMAllocation &bufLinear,
                              amdgpu::VRAMAllocation &bufTiledDst,
                              uint64_t *reply) {
    static constexpr uint32_t kTestW = 256u;
    static constexpr uint32_t kTestH = 256u;
    static constexpr uint32_t kPixelCount = kTestW * kTestH;
    const uint64_t linearBytes = static_cast<uint64_t>(kPixelCount) * 4u;
    const uint64_t tiledBytes = rdna4_addr3_64kb_2d_bytes_4bpe(kTestW, kTestH);

    uint32_t readPtr = 0u;
    uint32_t status = scanout_queue_check(ctx, sdma, &readPtr);
    RDNA4LOG("scanout-tiled: queue0 init=%d en=%d wptr=%llu(idx=%u) rptr=%#x st=%u",
             sdma.inited, sdma.enabled, static_cast<unsigned long long>(sdma.wptr),
             static_cast<uint32_t>(sdma.wptr & sdma.ring_ptr_mask), readPtr, status);
    if (status != kScanStOk) return status;

    if (!gBringup.gmc.vram_alloc.alloc(tiledBytes, 65536u, &bufTiledSrc) ||
        !gBringup.gmc.vram_alloc.alloc(linearBytes, 65536u, &bufLinear) ||
        !gBringup.gmc.vram_alloc.alloc(tiledBytes, 65536u, &bufTiledDst)) {
        return kScanStAlloc;
    }

    const uint64_t vramStart = gBringup.gmc.vram_start;
    const uint64_t tiledSrcOff = bufTiledSrc.gpu_va - vramStart;
    const uint64_t linearOff = bufLinear.gpu_va - vramStart;
    const uint64_t tiledDstOff = bufTiledDst.gpu_va - vramStart;
    if (!amdgpu::bar0_range_ok(ctx, tiledSrcOff, tiledBytes) ||
        !amdgpu::bar0_range_ok(ctx, linearOff, linearBytes) ||
        !amdgpu::bar0_range_ok(ctx, tiledDstOff, tiledBytes) ||
        (tiledSrcOff & 0xffffu) != 0u || (tiledDstOff & 0xffffu) != 0u) {
        return kScanStAlloc;
    }

    uint32_t displacedCount = 0u;
    for (uint32_t row = 0u; row < kTestH; ++row) {
        for (uint32_t col = 0u; col < kTestW; ++col) {
            const uint64_t swzOff = rdna4_addr3_64kb_2d_off_4bpe(col, row, kTestW);
            if (swzOff != (static_cast<uint64_t>(row) * kTestW + col) * 4u) ++displacedCount;
            amdgpu::WBAR0_32(ctx, tiledSrcOff + swzOff, rdna4_tile_probe_pixel(col, row));
        }
    }
    for (uint64_t idx = 0u; idx < linearBytes / 4u; ++idx) {
        amdgpu::WBAR0_32(ctx, linearOff + idx * 4u, kPoisonSentinel);
    }
    for (uint64_t idx = 0u; idx < tiledBytes / 4u; ++idx) {
        amdgpu::WBAR0_32(ctx, tiledDstOff + idx * 4u, kPoisonSentinel);
    }
    amdgpu::amdgpu_hdp_flush(ctx);

    reply[2] = tiledSrcOff;
    reply[3] = (static_cast<uint64_t>(kTestW) << 16) | kTestH;
    reply[7] = displacedCount;

    // Pre-copy verification of tiled source pattern and linear poison sentinel.
    {
        uint32_t srcMmErr = 0u;
        uint32_t srcBarErr = 0u;
        uint32_t poisonErr = 0u;
        uint32_t firstBadIdx = 0xffffffffu;
        uint32_t firstBadVal = 0u;
        bool mmReadOk = true;

        for (uint32_t base = 0u; base < kPixelCount && mmReadOk; base += 64u) {
            uint32_t words[64] = {};
            if (!rdna4_vram_read_mm(tiledSrcOff + static_cast<uint64_t>(base) * 4u, words, 64u)) {
                mmReadOk = false;
                break;
            }
            for (uint32_t lane = 0u; lane < 64u; ++lane) {
                const uint32_t got = words[lane];
                const uint32_t px = got & 0xffffu;
                const uint32_t py = got >> 16;
                const bool match = (px < kTestW && py < kTestH &&
                                    rdna4_addr3_64kb_2d_off_4bpe(px, py, kTestW) ==
                                        static_cast<uint64_t>(base + lane) * 4u);
                if (!match) {
                    if (firstBadIdx == 0xffffffffu) {
                        firstBadIdx = base + lane;
                        firstBadVal = got;
                    }
                    ++srcMmErr;
                }
            }
        }
        for (uint32_t idx = 0u; idx < kPixelCount; ++idx) {
            const uint32_t got = amdgpu::RBAR0_32(ctx, tiledSrcOff + static_cast<uint64_t>(idx) * 4u);
            const uint32_t px = got & 0xffffu;
            const uint32_t py = got >> 16;
            if (!(px < kTestW && py < kTestH &&
                  rdna4_addr3_64kb_2d_off_4bpe(px, py, kTestW) == static_cast<uint64_t>(idx) * 4u)) {
                ++srcBarErr;
            }
            if (amdgpu::RBAR0_32(ctx, linearOff + static_cast<uint64_t>(idx) * 4u) != kPoisonSentinel) {
                ++poisonErr;
            }
        }

        RDNA4LOG("scanout-tiled: alloc tiled=%#llx(mc=%#llx,%lluB) lin=%#llx(mc=%#llx) tiled2=%#llx "
                 "nonLinear=%u/%u precheck mm=%s(%u) bar=%u first=%u:%#010x poisonErr=%u",
                 static_cast<unsigned long long>(tiledSrcOff),
                 static_cast<unsigned long long>(bufTiledSrc.gpu_va),
                 static_cast<unsigned long long>(tiledBytes),
                 static_cast<unsigned long long>(linearOff),
                 static_cast<unsigned long long>(bufLinear.gpu_va),
                 static_cast<unsigned long long>(tiledDstOff),
                 displacedCount, kPixelCount, mmReadOk ? "ok" : "err", srcMmErr, srcBarErr,
                 firstBadIdx == 0xffffffffu ? 0u : firstBadIdx, firstBadVal, poisonErr);

        reply[9] = static_cast<uint64_t>(srcMmErr) |
                   (static_cast<uint64_t>(srcBarErr) << 16) |
                   (static_cast<uint64_t>(poisonErr) << 32);
        if (!mmReadOk || srcMmErr || srcBarErr || poisonErr) return kScanStSourceCtl;
    }

    RDNA4ScanoutTiledPlan plan {};
    plan.fbOff = linearOff;
    plan.srcOff = tiledSrcOff;
    plan.surfW = kTestW;
    plan.surfH = kTestH;
    plan.swizzle = amdgpu::kAddr3_64KB_2D;
    plan.elementLog2 = 2u;
    plan.linPitch = kTestW;
    plan.linSlice = kPixelCount;
    plan.w = kTestW;
    plan.h = kTestH;

    uint32_t detileErr = 0xffffffffu;
    uint32_t tileBackErr = 0xffffffffu;
    uint32_t subRectErr = 0xffffffffu;
    uint32_t reDetileErr = 0xffffffffu;

    // Pass 1: detile CPU-populated tiled buffer into linear destination.
    {
        uint64_t waitUs = 0ull;
        uint32_t fenceVal = 0u;
        status = scanout_sdma_tiled_copy(ctx, sdma, &plan, vramStart + tiledSrcOff,
                                         vramStart + linearOff, true, 0x5CA11D00u, 1000u,
                                         &waitUs, &fenceVal);
        reply[4] = waitUs;

        uint32_t mmBad = 0u;
        uint32_t barBad = 0u;
        uint32_t poisonLeft = 0u;
        uint32_t firstIdx = 0u;
        uint32_t firstVal = 0u;
        uint32_t sampleCount = 0u;
        uint32_t sampleIdx[6] = {};
        uint32_t sampleGot[6] = {};
        uint32_t addrBitHist[18] = {};
        uint32_t bucketHist[32] = {};
        uint64_t minAddr = ~0ull;
        uint64_t maxAddr = 0ull;
        bool mmOk = true;

        if (status == kScanStOk) {
            for (uint32_t base = 0u; base < kPixelCount && mmOk; base += 64u) {
                uint32_t words[64] = {};
                if (!rdna4_vram_read_mm(linearOff + static_cast<uint64_t>(base) * 4u, words, 64u)) {
                    mmOk = false;
                    break;
                }
                for (uint32_t lane = 0u; lane < 64u; ++lane) {
                    const uint32_t idx = base + lane;
                    const uint32_t dx = idx % kTestW;
                    const uint32_t dy = idx / kTestW;
                    if (words[lane] == rdna4_tile_probe_pixel(dx, dy)) continue;
                    if (mmBad == 0u) {
                        firstIdx = idx;
                        firstVal = words[lane];
                    }
                    ++mmBad;
                    if (words[lane] == kPoisonSentinel) ++poisonLeft;
                    if (sampleCount < 6u) {
                        sampleIdx[sampleCount] = idx;
                        sampleGot[sampleCount] = words[lane];
                        ++sampleCount;
                    }
                    const uint64_t srcAddr = rdna4_addr3_64kb_2d_off_4bpe(dx, dy, kTestW);
                    if (srcAddr < minAddr) minAddr = srcAddr;
                    if (srcAddr > maxAddr) maxAddr = srcAddr;
                    for (unsigned bit = 0u; bit < 18u; ++bit) {
                        if (srcAddr & (1ull << bit)) ++addrBitHist[bit];
                    }
                    ++bucketHist[(srcAddr >> 13) & 31u];
                }
            }
            for (uint32_t idx = 0u; idx < kPixelCount; ++idx) {
                if (amdgpu::RBAR0_32(ctx, linearOff + static_cast<uint64_t>(idx) * 4u) !=
                    rdna4_tile_probe_pixel(idx % kTestW, idx / kTestW)) {
                    ++barBad;
                }
            }
        }

        detileErr = (status == kScanStOk && mmOk) ? mmBad : 0xffffffffu;
        reply[1] = static_cast<uint64_t>(mmBad) | (static_cast<uint64_t>(barBad) << 32);
        reply[6] = (static_cast<uint64_t>(firstIdx) << 32) | firstVal;

        RDNA4LOG("scanout-tiled: detile st=%u fence=%#010x %lluus mm=%s bad=%u/%u poison=%u barBad=%u",
                 status, fenceVal, static_cast<unsigned long long>(waitUs),
                 mmOk ? "ok" : "err", mmBad, kPixelCount, poisonLeft, barBad);
        if (sampleCount > 0u) {
            for (unsigned idx = 0u; idx < sampleCount; ++idx) {
                const uint32_t sx = sampleIdx[idx] % kTestW;
                const uint32_t sy = sampleIdx[idx] / kTestW;
                const uint64_t addr = rdna4_addr3_64kb_2d_off_4bpe(sx, sy, kTestW);
                uint32_t srcWord = 0u;
                (void)rdna4_vram_read_mm(tiledSrcOff + addr, &srcWord, 1u);
                RDNA4LOG("scanout-tiled: sample[%u] (%u,%u) got=%#010x exp=%#010x addr=%#07llx src=%#010x",
                         idx, sx, sy, sampleGot[idx], rdna4_tile_probe_pixel(sx, sy),
                         static_cast<unsigned long long>(addr), srcWord);
            }
            RDNA4LOG("scanout-tiled: span=%#07llx..%#07llx n=%u bits[2..9]=%u/%u/%u/%u/%u/%u/%u/%u "
                     "bits[10..17]=%u/%u/%u/%u/%u/%u/%u/%u",
                     static_cast<unsigned long long>(minAddr == ~0ull ? 0ull : minAddr),
                     static_cast<unsigned long long>(maxAddr), mmBad,
                     addrBitHist[2], addrBitHist[3], addrBitHist[4], addrBitHist[5],
                     addrBitHist[6], addrBitHist[7], addrBitHist[8], addrBitHist[9],
                     addrBitHist[10], addrBitHist[11], addrBitHist[12], addrBitHist[13],
                     addrBitHist[14], addrBitHist[15], addrBitHist[16], addrBitHist[17]);
            for (unsigned grp = 0u; grp < 4u; ++grp) {
                const unsigned base = grp * 8u;
                RDNA4LOG("scanout-tiled: 8k[%u..%u] %u,%u,%u,%u,%u,%u,%u,%u",
                         base, base + 7u,
                         bucketHist[base + 0u], bucketHist[base + 1u], bucketHist[base + 2u], bucketHist[base + 3u],
                         bucketHist[base + 4u], bucketHist[base + 5u], bucketHist[base + 6u], bucketHist[base + 7u]);
            }
        }
        if (status != kScanStOk) return status;
    }

    // Pass 2: tile CPU-written linear image into tiledDstOff and verify layout.
    {
        uint32_t rp = 0u;
        status = scanout_queue_check(ctx, sdma, &rp);
        if (status != kScanStOk) {
            RDNA4LOG("scanout-tiled: queue busy before tile-back (st=%u rptr=%#x)", status, rp);
            return status;
        }
        for (uint32_t row = 0u; row < kTestH; ++row) {
            for (uint32_t col = 0u; col < kTestW; ++col) {
                amdgpu::WBAR0_32(ctx, linearOff + (static_cast<uint64_t>(row) * kTestW + col) * 4u,
                                 rdna4_tile_probe_pixel(col, row));
            }
        }
        amdgpu::amdgpu_hdp_flush(ctx);

        uint64_t waitUs = 0ull;
        uint32_t fenceVal = 0u;
        status = scanout_sdma_tiled_copy(ctx, sdma, &plan, vramStart + tiledDstOff,
                                         vramStart + linearOff, false, 0x5CA11D01u, 1000u,
                                         &waitUs, &fenceVal);
        reply[4] |= waitUs << 32;

        uint32_t bad = 0u;
        uint32_t poisonLeft = 0u;
        uint32_t fx = 0u;
        uint32_t fy = 0u;
        uint32_t fgot = 0u;
        if (status == kScanStOk) {
            for (uint32_t row = 0u; row < kTestH; ++row) {
                for (uint32_t col = 0u; col < kTestW; ++col) {
                    const uint32_t got = amdgpu::RBAR0_32(
                        ctx, tiledDstOff + rdna4_addr3_64kb_2d_off_4bpe(col, row, kTestW));
                    if (got == rdna4_tile_probe_pixel(col, row)) continue;
                    if (bad == 0u) {
                        fx = col;
                        fy = row;
                        fgot = got;
                    }
                    if (got == kPoisonSentinel) ++poisonLeft;
                    ++bad;
                }
            }
        }
        tileBackErr = (status == kScanStOk) ? bad : 0xffffffffu;
        reply[5] = bad;
        RDNA4LOG("scanout-tiled: tile-back st=%u fence=%#010x %lluus bad=%u/%u poison=%u first=(%u,%u):%#010x nonLin=%u",
                 status, fenceVal, static_cast<unsigned long long>(waitUs),
                 bad, kPixelCount, poisonLeft, fx, fy, fgot, displacedCount);
        if (status != kScanStOk) return status;
    }

    // Pass 3: detile SDMA-written tiled buffer to isolate host-vs-engine write visibility.
    {
        uint32_t rp = 0u;
        status = scanout_queue_check(ctx, sdma, &rp);
        if (status != kScanStOk) {
            RDNA4LOG("scanout-tiled: queue busy before sdma-src detile (st=%u rptr=%#x)", status, rp);
            return status;
        }
        for (uint64_t idx = 0u; idx < linearBytes / 4u; ++idx) {
            amdgpu::WBAR0_32(ctx, linearOff + idx * 4u, kPoisonSentinel);
        }
        amdgpu::amdgpu_hdp_flush(ctx);

        uint64_t waitUs = 0ull;
        uint32_t fenceVal = 0u;
        status = scanout_sdma_tiled_copy(ctx, sdma, &plan, vramStart + tiledDstOff,
                                         vramStart + linearOff, true, 0x5CA11D03u, 1000u,
                                         &waitUs, &fenceVal);
        uint32_t bad = 0u;
        uint32_t poisonLeft = 0u;
        uint32_t firstIdx = 0u;
        uint32_t firstVal = 0u;
        bool mmOk = true;
        if (status == kScanStOk) {
            for (uint32_t base = 0u; base < kPixelCount && mmOk; base += 64u) {
                uint32_t words[64] = {};
                if (!rdna4_vram_read_mm(linearOff + static_cast<uint64_t>(base) * 4u, words, 64u)) {
                    mmOk = false;
                    break;
                }
                for (uint32_t lane = 0u; lane < 64u; ++lane) {
                    const uint32_t idx = base + lane;
                    if (words[lane] == rdna4_tile_probe_pixel(idx % kTestW, idx / kTestW)) continue;
                    if (bad == 0u) {
                        firstIdx = idx;
                        firstVal = words[lane];
                    }
                    if (words[lane] == kPoisonSentinel) ++poisonLeft;
                    ++bad;
                }
            }
        }
        reDetileErr = (status == kScanStOk && mmOk) ? bad : 0xffffffffu;
        reply[8] = bad;
        RDNA4LOG("scanout-tiled: sdma-src detile src=%#llx st=%u fence=%#010x %lluus mm=%s bad=%u/%u poison=%u first=(%u,%u):%#010x",
                 static_cast<unsigned long long>(tiledDstOff), status, fenceVal,
                 static_cast<unsigned long long>(waitUs), mmOk ? "ok" : "err",
                 bad, kPixelCount, poisonLeft, firstIdx % kTestW, firstIdx / kTestW, firstVal);
        if (status != kScanStOk) return status;
    }

    // Pass 4: asymmetric sub-window detile from (128,128) 128x128 into linear (0,0).
    {
        RDNA4ScanoutTiledPlan subPlan = plan;
        subPlan.srcX = 128u;
        subPlan.srcY = 128u;
        subPlan.dstX = 0u;
        subPlan.dstY = 0u;
        subPlan.w = 128u;
        subPlan.h = 128u;

        uint32_t rp = 0u;
        status = scanout_queue_check(ctx, sdma, &rp);
        if (status != kScanStOk) {
            RDNA4LOG("scanout-tiled: queue busy before sub-rect check (st=%u rptr=%#x)", status, rp);
            return status;
        }
        for (uint64_t idx = 0u; idx < linearBytes / 4u; ++idx) {
            amdgpu::WBAR0_32(ctx, linearOff + idx * 4u, kPoisonSentinel);
        }
        amdgpu::amdgpu_hdp_flush(ctx);

        uint64_t waitUs = 0ull;
        uint32_t fenceVal = 0u;
        status = scanout_sdma_tiled_copy(ctx, sdma, &subPlan, vramStart + tiledSrcOff,
                                         vramStart + linearOff, true, 0x5CA11D02u, 1000u,
                                         &waitUs, &fenceVal);
        uint32_t bad = 0u;
        uint32_t guardClobbered = 0u;
        uint32_t fx = 0u;
        uint32_t fy = 0u;
        uint32_t fgot = 0u;
        bool mmOk = true;
        if (status == kScanStOk) {
            for (uint32_t row = 0u; row < subPlan.h && mmOk; ++row) {
                for (uint32_t col = 0u; col < subPlan.w; col += 64u) {
                    uint32_t words[64] = {};
                    const uint64_t rowAddr = linearOff +
                        (static_cast<uint64_t>(row) * subPlan.linPitch + col) * 4u;
                    if (!rdna4_vram_read_mm(rowAddr, words, 64u)) {
                        mmOk = false;
                        break;
                    }
                    for (uint32_t lane = 0u; lane < 64u; ++lane) {
                        if (words[lane] == rdna4_tile_probe_pixel(col + lane + subPlan.srcX,
                                                                  row + subPlan.srcY)) {
                            continue;
                        }
                        if (bad == 0u) {
                            fx = col + lane;
                            fy = row;
                            fgot = words[lane];
                        }
                        ++bad;
                    }
                }
            }
            for (uint32_t row = 0u; row < 4u; ++row) {
                uint32_t guardWord = 0u;
                const uint64_t guardAddr = linearOff +
                    (static_cast<uint64_t>(row) * subPlan.linPitch + subPlan.w) * 4u;
                if (rdna4_vram_read_mm(guardAddr, &guardWord, 1u) && guardWord != kPoisonSentinel) {
                    ++guardClobbered;
                }
            }
        }
        subRectErr = (status == kScanStOk && mmOk) ? bad : 0xffffffffu;
        reply[5] |= static_cast<uint64_t>(bad) << 32;
        reply[10] = guardClobbered;
        RDNA4LOG("scanout-tiled: sub-window (%u,%u) %ux%u pitch=%u st=%u fence=%#010x %lluus mm=%s bad=%u/%u "
                 "first=(%u,%u):%#010x guardClobber=%u/4",
                 subPlan.srcX, subPlan.srcY, subPlan.w, subPlan.h, subPlan.linPitch,
                 status, fenceVal, static_cast<unsigned long long>(waitUs),
                 mmOk ? "ok" : "err", bad, subPlan.w * subPlan.h, fx, fy, fgot, guardClobbered);
        if (status != kScanStOk) return status;
    }

    RDNA4LOG("scanout-tiled: summary detile=%u tileBack=%u sdmaSrc=%u subRect=%u total=%u",
             detileErr, tileBackErr, reDetileErr, subRectErr, kPixelCount);
    if (detileErr || tileBackErr || subRectErr || reDetileErr || reply[10]) {
        return kScanStReadback;
    }
    return kScanStOk;
}

uint32_t run_full_geometry_cases(amdgpu::DeviceContext &ctx,
                                 amdgpu::SDMAInstance &sdma,
                                 const RDNA4ScanoutGeom &geom,
                                 uint64_t *reply) {
    RDNA4FullCase ctrlCase {};
    RDNA4FullCase liveCase {};
    const uint32_t liveW = rdna4_live_dim(geom.width, 1920u);
    const uint32_t liveH = rdna4_live_dim(geom.height, 1080u);

    const uint32_t stCtrl = scanout_full_case(ctx, sdma, 256u, 256u, 0x5CA11F00u, &ctrlCase, false);
    const uint32_t stLive = scanout_full_case(ctx, sdma, liveW, liveH, 0x5CA11F10u, &liveCase, false);

    reply[1] = static_cast<uint64_t>(ctrlCase.tileWrong) | (static_cast<uint64_t>(ctrlCase.detWrong) << 32);
    reply[2] = static_cast<uint64_t>(ctrlCase.poison) | (static_cast<uint64_t>(ctrlCase.barMm) << 32);
    reply[3] = static_cast<uint64_t>(ctrlCase.tileSampled) | (static_cast<uint64_t>(ctrlCase.detSampled) << 32);
    reply[4] = static_cast<uint64_t>(liveCase.tileWrong) | (static_cast<uint64_t>(liveCase.detWrong) << 32);
    reply[5] = static_cast<uint64_t>(liveCase.poison) | (static_cast<uint64_t>(liveCase.barMm) << 32);
    reply[6] = static_cast<uint64_t>(liveCase.tileSampled) | (static_cast<uint64_t>(liveCase.detSampled) << 32);
    reply[7] = (static_cast<uint64_t>(ctrlCase.tileStatus) << 32) | ctrlCase.detStatus;
    reply[8] = (static_cast<uint64_t>(liveCase.tileStatus) << 32) | liveCase.detStatus;

    uint32_t status = stCtrl != kScanStOk ? stCtrl : (stLive != kScanStOk ? stLive : kScanStOk);
    if (status == kScanStOk && (ctrlCase.tileWrong || ctrlCase.detWrong || ctrlCase.poison)) {
        status = kScanStReadback;
    }

    RDNA4LOG("scanout-full: mode6 ctrl256 tile=%u/%u det=%u/%u poison=%u live(%ux%u) tile=%u/%u det=%u/%u "
             "poison=%u st=%u/%u,%u/%u -> %u",
             ctrlCase.tileWrong, ctrlCase.tileSampled, ctrlCase.detWrong, ctrlCase.detSampled,
             ctrlCase.poison, liveW, liveH, liveCase.tileWrong, liveCase.tileSampled,
             liveCase.detWrong, liveCase.detSampled, liveCase.poison,
             ctrlCase.tileStatus, ctrlCase.detStatus, liveCase.tileStatus, liveCase.detStatus, status);
    return status;
}

uint32_t run_uniform_dcc_probe(amdgpu::DeviceContext &ctx,
                               amdgpu::SDMAInstance &sdma,
                               uint64_t *reply) {
    RDNA4FullCase probeCase {};
    const uint32_t status = scanout_full_case(ctx, sdma, 1920u, 1080u, 0x5CA11F10u, &probeCase, true);
    reply[4] = static_cast<uint64_t>(probeCase.tileWrong) | (static_cast<uint64_t>(probeCase.detWrong) << 32);
    reply[5] = static_cast<uint64_t>(probeCase.poison) | (static_cast<uint64_t>(probeCase.barMm) << 32);
    reply[6] = static_cast<uint64_t>(probeCase.tileSampled) | (static_cast<uint64_t>(probeCase.detSampled) << 32);
    reply[8] = (static_cast<uint64_t>(probeCase.tileStatus) << 32) | probeCase.detStatus;

    RDNA4LOG("scanout-full: mode8 uniform=%#010x 1920x1080 tile=%u/%u det=%u/%u poison=%u st=%u/%u -> %u",
             static_cast<unsigned>(RDNA4_TILE_UNIFORM_PIXEL), probeCase.tileWrong, probeCase.tileSampled,
             probeCase.detWrong, probeCase.detSampled, probeCase.poison,
             probeCase.tileStatus, probeCase.detStatus, status);
    return status;
}

uint32_t run_positive_control(amdgpu::DeviceContext &ctx,
                              amdgpu::SDMAInstance &sdma,
                              const RDNA4ScanoutGeom &geom,
                              uint64_t fbVramOff,
                              amdgpu::VRAMAllocation &patAlloc,
                              amdgpu::VRAMAllocation &scratchAlloc,
                              uint64_t *reply) {
    ++gScanoutPcRuns;
    uint32_t readPtr = 0u;
    uint32_t status = scanout_queue_check(ctx, sdma, &readPtr);
    RDNA4LOG("scanout: queue0 init=%d en=%d wptr=%llu(idx=%u) rptr=%#x st=%u",
             sdma.inited, sdma.enabled, static_cast<unsigned long long>(sdma.wptr),
             static_cast<uint32_t>(sdma.wptr & sdma.ring_ptr_mask), readPtr, status);
    if (status != kScanStOk) return status;

    const uint32_t pixelCount = kScanPcW * kScanPcH;
    const uint32_t byteLen = pixelCount * 4u;
    if (!gBringup.gmc.vram_alloc.alloc(byteLen, 16384u, &patAlloc) ||
        !gBringup.gmc.vram_alloc.alloc(byteLen, 16384u, &scratchAlloc)) {
        return kScanStAlloc;
    }

    const uint64_t vramStart = gBringup.gmc.vram_start;
    const uint64_t patOff = patAlloc.gpu_va - vramStart;
    const uint64_t scratchOff = scratchAlloc.gpu_va - vramStart;
    if (!amdgpu::bar0_range_ok(ctx, patOff, byteLen) ||
        !amdgpu::bar0_range_ok(ctx, scratchOff, byteLen)) {
        return kScanStAlloc;
    }

    for (uint32_t row = 0u; row < kScanPcH; ++row) {
        for (uint32_t col = 0u; col < kScanPcW; ++col) {
            const uint64_t off = (static_cast<uint64_t>(row) * kScanPcW + col) * 4u;
            amdgpu::WBAR0_32(ctx, patOff + off, rdna4_pc_pixel(col, row, kScanPcW));
            amdgpu::WBAR0_32(ctx, scratchOff + off, kPoisonSentinel);
        }
    }
    amdgpu::amdgpu_hdp_flush(ctx);

    // Source pattern verification via BAR0 and MM window.
    {
        uint32_t barBad = 0u;
        uint32_t mmBad = 0u;
        uint32_t mmRow0[64] = {};
        for (uint32_t idx = 0u; idx < pixelCount; ++idx) {
            if (amdgpu::RBAR0_32(ctx, patOff + static_cast<uint64_t>(idx) * 4u) !=
                rdna4_pc_pixel(idx % kScanPcW, idx / kScanPcW, kScanPcW)) {
                ++barBad;
            }
        }
        const bool mmOk = rdna4_vram_read_mm(patOff, mmRow0, 64u);
        for (uint32_t col = 0u; col < 64u; ++col) {
            if (mmRow0[col] != rdna4_pc_pixel(col, 0u, kScanPcW)) ++mmBad;
        }
        RDNA4LOG("scanout: src=%#llx(mc=%#llx) dst=%#llx(mc=%#llx) %uB srcCheck bar=%u/%u mm=%s(%u/64 px16=%#010x)",
                 static_cast<unsigned long long>(patOff), static_cast<unsigned long long>(patAlloc.gpu_va),
                 static_cast<unsigned long long>(scratchOff), static_cast<unsigned long long>(scratchAlloc.gpu_va),
                 byteLen, barBad, pixelCount, mmOk ? "ok" : "err", mmBad, mmRow0[16]);
        if (barBad || !mmOk || mmBad) return kScanStSourceCtl;
    }

    // Preflight SDMA copy: pattern -> scratch, read back via BAR0 (3 passes) and MM window.
    {
        uint32_t poisonBeforeErr = 0u;
        for (uint32_t idx = 0u; idx < pixelCount; ++idx) {
            if (amdgpu::RBAR0_32(ctx, scratchOff + static_cast<uint64_t>(idx) * 4u) != kPoisonSentinel) {
                ++poisonBeforeErr;
            }
        }

        const uint64_t srcMc = patAlloc.gpu_va;
        const uint64_t dstMc = scratchAlloc.gpu_va;
        const uint32_t lenVal = byteLen;
        uint64_t waitUs = 0ull;
        uint32_t fenceVal = 0u;
        status = scanout_sdma_copies(ctx, sdma, &srcMc, &dstMc, &lenVal, 1u,
                                     0x5CA11ED0u, 500u, &waitUs, &fenceVal);

        uint32_t barPass1 = 0u;
        uint32_t barPass2 = 0u;
        uint32_t barPass3 = 0u;
        uint32_t mmBad = 0u;
        uint32_t poisonHits = 0u;
        uint32_t colorOnlyHits = 0u;
        uint32_t otherHits = 0u;
        uint32_t srcAfterErr = 0u;
        uint32_t firstIdx = 0u;
        uint32_t firstVal = 0u;
        uint32_t sampleCount = 0u;
        uint32_t sampleIdx[6] = {};
        uint32_t sampleGot[6] = {};
        uint32_t sampleExp[6] = {};
        uint32_t alienHits = 0u;
        uint32_t rowDeltaOverflow = 0u;
        uint32_t rowDeltaHist[7] = {};
        uint32_t barDeltaHist[16] = {};
        uint32_t rowErrCount[kScanPcH] = {};
        bool mmOk = true;

        if (status == kScanStOk) {
            for (uint32_t idx = 0u; idx < pixelCount; ++idx) {
                const uint32_t expected = rdna4_pc_pixel(idx % kScanPcW, idx / kScanPcW, kScanPcW);
                const uint32_t got = amdgpu::RBAR0_32(ctx, scratchOff + static_cast<uint64_t>(idx) * 4u);
                if (got == expected) continue;
                if (barPass1 == 0u) {
                    firstIdx = idx;
                    firstVal = got;
                }
                ++barPass1;
                if (got == kPoisonSentinel) {
                    ++poisonHits;
                } else if ((got & 0x00ffffffu) == (expected & 0x00ffffffu)) {
                    ++colorOnlyHits;
                } else {
                    ++otherHits;
                }
                if (sampleCount < 6u) {
                    sampleIdx[sampleCount] = idx;
                    sampleGot[sampleCount] = got;
                    sampleExp[sampleCount] = expected;
                    ++sampleCount;
                }
                ++rowErrCount[idx / kScanPcW];
                const int barIdx = classify_color_bar(got);
                const uint32_t srcRow = got >> 24;
                if (barIdx < 0 || srcRow >= kScanPcH) {
                    ++alienHits;
                    continue;
                }
                const int deltaRow = static_cast<int>(srcRow) - static_cast<int>(idx / kScanPcW);
                const int deltaBar = barIdx - static_cast<int>((idx % kScanPcW) / 32u);
                if (deltaRow >= -3 && deltaRow <= 3) ++rowDeltaHist[deltaRow + 3];
                else ++rowDeltaOverflow;
                ++barDeltaHist[(deltaBar + 8) & 15];
            }
            for (uint32_t idx = 0u; idx < pixelCount; ++idx) {
                if (amdgpu::RBAR0_32(ctx, scratchOff + static_cast<uint64_t>(idx) * 4u) !=
                    rdna4_pc_pixel(idx % kScanPcW, idx / kScanPcW, kScanPcW)) {
                    ++barPass2;
                }
            }
            amdgpu::amdgpu_hdp_flush(ctx);
            for (uint32_t idx = 0u; idx < pixelCount; ++idx) {
                if (amdgpu::RBAR0_32(ctx, scratchOff + static_cast<uint64_t>(idx) * 4u) !=
                    rdna4_pc_pixel(idx % kScanPcW, idx / kScanPcW, kScanPcW)) {
                    ++barPass3;
                }
            }
            for (uint32_t base = 0u; base < pixelCount && mmOk; base += 64u) {
                uint32_t words[64] = {};
                if (!rdna4_vram_read_mm(scratchOff + static_cast<uint64_t>(base) * 4u, words, 64u)) {
                    mmOk = false;
                    break;
                }
                for (uint32_t lane = 0u; lane < 64u; ++lane) {
                    const uint32_t idx = base + lane;
                    if (words[lane] != rdna4_pc_pixel(idx % kScanPcW, idx / kScanPcW, kScanPcW)) {
                        ++mmBad;
                    }
                }
            }
            for (uint32_t idx = 0u; idx < pixelCount; ++idx) {
                if (amdgpu::RBAR0_32(ctx, patOff + static_cast<uint64_t>(idx) * 4u) !=
                    rdna4_pc_pixel(idx % kScanPcW, idx / kScanPcW, kScanPcW)) {
                    ++srcAfterErr;
                }
            }
        }

        char rowMap[kScanPcH + 1u];
        for (uint32_t row = 0u; row < kScanPcH; ++row) {
            if (rowErrCount[row] == 0u) rowMap[row] = '.';
            else if (rowErrCount[row] >= kScanPcW) rowMap[row] = '#';
            else rowMap[row] = "0123456789abcdef"[(rowErrCount[row] * 16u) / kScanPcW];
        }
        rowMap[kScanPcH] = '\0';

        reply[4] = static_cast<uint64_t>(barPass1) | (static_cast<uint64_t>(mmBad) << 32);
        reply[5] = waitUs << 32;
        reply[1] |= (static_cast<uint64_t>(barPass2 & 0xffffu) << 16) |
                    (static_cast<uint64_t>(barPass3 & 0xffffu) << 32) |
                    (static_cast<uint64_t>(poisonHits & 0xffffu) << 48);
        reply[7] = (static_cast<uint64_t>(firstIdx) << 32) | firstVal;

        RDNA4LOG("scanout: preflight st=%u fence=%#010x %lluus bar1=%u/%u(poison=%u col=%u oth=%u) "
                 "bar2=%u bar3=%u mm=%s(%u/%u)",
                 status, fenceVal, static_cast<unsigned long long>(waitUs),
                 barPass1, pixelCount, poisonHits, colorOnlyHits, otherHits,
                 barPass2, barPass3, mmOk ? "ok" : "err", mmBad, pixelCount);
        RDNA4LOG("scanout: preflight rowmap=%s alien=%u dRow=%u/%u/%u/%u/%u/%u/%u(ovf=%u) "
                 "dBarLo=%u/%u/%u/%u/%u/%u/%u/%u dBarHi=%u/%u/%u/%u/%u/%u/%u/%u prePoisonErr=%u srcAfterErr=%u",
                 rowMap, alienHits,
                 rowDeltaHist[0], rowDeltaHist[1], rowDeltaHist[2], rowDeltaHist[3],
                 rowDeltaHist[4], rowDeltaHist[5], rowDeltaHist[6], rowDeltaOverflow,
                 barDeltaHist[0], barDeltaHist[1], barDeltaHist[2], barDeltaHist[3],
                 barDeltaHist[4], barDeltaHist[5], barDeltaHist[6], barDeltaHist[7],
                 barDeltaHist[8], barDeltaHist[9], barDeltaHist[10], barDeltaHist[11],
                 barDeltaHist[12], barDeltaHist[13], barDeltaHist[14], barDeltaHist[15],
                 poisonBeforeErr, srcAfterErr);
        for (uint32_t idx = 0u; idx < sampleCount; ++idx) {
            RDNA4LOG("scanout: preflight mismatch[%u] idx=%u got=%#010x exp=%#010x",
                     idx, sampleIdx[idx], sampleGot[idx], sampleExp[idx]);
        }
        if (status != kScanStOk) return status;
        if (!mmOk || mmBad) return kScanStPreflight;
    }

    // Plan live scanout rectangle, back up existing pixels, copy via SDMA, verify via MM window.
    RDNA4ScanoutPlan plan {};
    {
        const uint32_t planReason = rdna4_scanout_plan_rows(
            &geom, patOff, byteLen, kScanPcW, kScanPcH, kScanPcW * 4u, 0u, 0u,
            kScanPcX, kScanPcY, kScanPcW, kScanPcH, kScanMaxRows, &plan);
        reply[1] |= static_cast<uint64_t>(planReason) << 8;
        reply[3] = pack_rect_word(plan.dstX, plan.dstY, plan.w, plan.h);
        if (planReason || plan.w != kScanPcW || plan.h != kScanPcH) return kScanStPlan;
    }

    if (!gScanoutSave) {
        gScanoutSave = static_cast<uint32_t *>(IOMalloc(kScanPcW * kScanPcH * sizeof(uint32_t)));
    }
    if (gScanoutSave) {
        for (uint32_t row = 0u; row < plan.h; ++row) {
            const uint64_t rowBase = rdna4_scanout_row_dst(&plan, geom.rowBytes, row);
            for (uint32_t col = 0u; col < plan.w; ++col) {
                gScanoutSave[row * plan.w + col] = amdgpu::RBAR0_32(ctx, rowBase + static_cast<uint64_t>(col) * 4u);
            }
        }
        gScanoutSaveX = plan.dstX;
        gScanoutSaveY = plan.dstY;
        gScanoutSaveW = plan.w;
        gScanoutSaveH = plan.h;
    }

    {
        uint64_t srcList[kScanPcH];
        uint64_t dstList[kScanPcH];
        uint32_t lenList[kScanPcH];
        for (uint32_t row = 0u; row < plan.h; ++row) {
            const uint64_t dstOff = rdna4_scanout_row_dst(&plan, geom.rowBytes, row);
            if (!rdna4_scanout_row_dst_ok(fbVramOff, geom.fbLen, dstOff, plan.rowBytes)) {
                return kScanStPlan;
            }
            srcList[row] = vramStart + rdna4_scanout_row_src(&plan, row);
            dstList[row] = vramStart + dstOff;
            lenList[row] = plan.rowBytes;
        }
        uint64_t waitUs = 0ull;
        uint32_t fenceVal = 0u;
        status = scanout_sdma_copies(ctx, sdma, srcList, dstList, lenList, plan.h,
                                     0x5CA11ED1u, 1000u, &waitUs, &fenceVal);
        reply[5] |= waitUs;
        RDNA4LOG("scanout: positive-control %u rows x %u B mc=%#llx->%#llx rect=(%u,%u %ux%u) st=%u fence=%#010x %lluus",
                 plan.h, plan.rowBytes, static_cast<unsigned long long>(srcList[0]),
                 static_cast<unsigned long long>(dstList[0]), plan.dstX, plan.dstY, plan.w, plan.h,
                 status, fenceVal, static_cast<unsigned long long>(waitUs));
        if (status != kScanStOk) return status;
    }

    {
        uint32_t barBad = 0u;
        uint32_t firstIdx = 0u;
        uint32_t firstVal = 0u;
        for (uint32_t row = 0u; row < plan.h; ++row) {
            const uint64_t rowBase = rdna4_scanout_row_dst(&plan, geom.rowBytes, row);
            for (uint32_t col = 0u; col < plan.w; ++col) {
                const uint32_t got = amdgpu::RBAR0_32(ctx, rowBase + static_cast<uint64_t>(col) * 4u);
                if (got != rdna4_pc_pixel(col, row, kScanPcW)) {
                    if (barBad == 0u) {
                        firstIdx = row * plan.w + col;
                        firstVal = got;
                    }
                    ++barBad;
                }
            }
        }

        uint32_t mmBad = 0u;
        bool mmOk = true;
        for (uint32_t row = 0u; row < plan.h && mmOk; ++row) {
            const uint64_t rowBase = rdna4_scanout_row_dst(&plan, geom.rowBytes, row);
            for (uint32_t col = 0u; col < plan.w; col += 64u) {
                uint32_t words[64] = {};
                if (!rdna4_vram_read_mm(rowBase + static_cast<uint64_t>(col) * 4u, words, 64u)) {
                    mmOk = false;
                    break;
                }
                for (uint32_t lane = 0u; lane < 64u; ++lane) {
                    if (words[lane] != rdna4_pc_pixel(col + lane, row, kScanPcW)) ++mmBad;
                }
            }
        }

        reply[6] = static_cast<uint64_t>(barBad) | (static_cast<uint64_t>(mmBad) << 32);
        reply[7] = (static_cast<uint64_t>(firstIdx) << 32) | firstVal;

        static constexpr uint32_t kProbeX[4] = { 16u, 112u, 240u, 16u };
        static constexpr uint32_t kProbeY[4] = { 0u, 0u, 0u, 63u };
        for (unsigned idx = 0u; idx < 4u; ++idx) {
            const uint64_t pxOff = rdna4_scanout_row_dst(&plan, geom.rowBytes, kProbeY[idx]) +
                                   static_cast<uint64_t>(kProbeX[idx]) * 4u;
            const uint32_t got = amdgpu::RBAR0_32(ctx, pxOff);
            const uint32_t want = rdna4_pc_pixel(kProbeX[idx], kProbeY[idx], kScanPcW);
            reply[8 + idx] = (static_cast<uint64_t>(want) << 32) | got;
        }

        RDNA4LOG("scanout: rect-readback bar=%u/%u mm=%s(%u/%u) probes=%#010x/%#010x %#010x/%#010x "
                 "%#010x/%#010x %#010x/%#010x",
                 barBad, plan.w * plan.h, mmOk ? "ok" : "err", mmBad, plan.w * plan.h,
                 static_cast<uint32_t>(reply[8] >> 32), static_cast<uint32_t>(reply[8]),
                 static_cast<uint32_t>(reply[9] >> 32), static_cast<uint32_t>(reply[9]),
                 static_cast<uint32_t>(reply[10] >> 32), static_cast<uint32_t>(reply[10]),
                 static_cast<uint32_t>(reply[11] >> 32), static_cast<uint32_t>(reply[11]));
        if (!mmOk || mmBad) return kScanStReadback;
        gScanoutPcPassed = true;
        ++gScanoutCopies;
    }

    return kScanStOk;
}

} // namespace

uint32_t rdna4_scanout_control(uint64_t selectorArg, uint64_t *replyOut, unsigned replyCap) {
    uint64_t reply[13] = {};
    rdna4_display_txn displayLease(rdna4peer::kLeaseLocalDisplay);
    const uint32_t mode = static_cast<uint32_t>(selectorArg & RDNA4_SCANOUT_MODE_MASK);
    uint32_t status = kScanStOk;

    if (!displayLease.ok) {
        reply[0] = kScanStNoContext;
        write_reply_words(replyOut, replyCap, reply, 13u);
        return kScanStNoContext;
    }

    if (!gBringup.dev || !gBringup.gmc.inited || !gScanoutLock) {
        status = kScanStNoContext;
    } else if (selectorArg != static_cast<uint64_t>(mode) && mode != 7u) {
        status = kScanStPlan;
    } else if (mode == RDNA4_SF_MODE || mode == RDNA4_SF_MODE_RELEASE) {
        // Full capture and release establish their own lock hierarchy before taking gScanoutLock.
        status = rdna4_scanout_full(mode, reply) ? kScanStFull : kScanStOk;
    } else {
        amdgpu::VRAMAllocation bufA {};
        amdgpu::VRAMAllocation bufB {};
        amdgpu::VRAMAllocation bufC {};
        RDNA4ScanoutGeom geom {};
        uint64_t fbOff = 0ull;

        IOLockLock(gScanoutLock);
        amdgpu::DeviceContext &ctx = *gBringup.dev;
        status = scanout_geometry(ctx, &geom);
        if (status == kScanStOk) {
            const uint32_t geomReason = rdna4_scanout_geom_check(&geom, &fbOff);
            reply[1] = geomReason;
            reply[2] = fbOff;
            RDNA4LOG("scanout: primaryFb phys=%#llx len=%#llx %ux%u pitch=%u depth=%u bar0=%#llx(%#llx) "
                     "vram=%#llx mc=%#llx/%#llx check=%u fbOff=%#llx",
                     static_cast<unsigned long long>(geom.fbPhys),
                     static_cast<unsigned long long>(geom.fbLen), geom.width, geom.height,
                     geom.rowBytes, geom.depth, static_cast<unsigned long long>(geom.bar0Phys),
                     static_cast<unsigned long long>(geom.bar0Size),
                     static_cast<unsigned long long>(geom.vramBase),
                     static_cast<unsigned long long>(gBringup.gmc.vram_start),
                     static_cast<unsigned long long>(ctx.vramMcBase), geomReason,
                     static_cast<unsigned long long>(fbOff));
            if (geomReason != 0u) {
                status = kScanStGeom;
            } else if (gBringup.gmc.vram_start != ctx.vramMcBase || ctx.vramMcBase == 0ull) {
                status = kScanStMcBase;
            }
        }

        if (status == kScanStOk && mode != 0u) {
            if (mode == 3u || mode == 4u) {
                const uint64_t activeOff = fm_displayed_off(fbOff, geom.fbLen);
                if (activeOff != fbOff) {
                    RDNA4LOG("scanout: mode %u reading active flip buffer vram+%#llx",
                             mode, static_cast<unsigned long long>(activeOff));
                }
                fbOff = activeOff;
            }
            amdgpu::SDMAInstance &sdma = gBringup.sdma.instance[0];
            switch (mode) {
                case 1u:
                    status = run_positive_control(ctx, sdma, geom, fbOff, bufA, bufB, reply);
                    break;
                case 2u:
                    status = run_restore_saved_rect(ctx, geom, fbOff);
                    break;
                case 3u:
                    run_content_digest(ctx, geom, fbOff, reply);
                    break;
                case 4u:
                    run_thumbnail_capture(ctx, geom, fbOff, reply);
                    break;
                case 5u:
                    status = run_detile_self_test(ctx, sdma, bufA, bufB, bufC, reply);
                    break;
                case 6u:
                    status = run_full_geometry_cases(ctx, sdma, geom, reply);
                    break;
                case 7u:
                    status = run_gcr_coherence_probe(ctx, sdma, selectorArg, reply);
                    break;
                case 8u:
                    status = run_uniform_dcc_probe(ctx, sdma, reply);
                    break;
                default:
                    status = kScanStPlan;
                    break;
            }
        }

        scanout_free_vram(bufA);
        scanout_free_vram(bufB);
        scanout_free_vram(bufC);
        if (status != kScanStOk && mode != 0u) {
            ++gScanoutRefusals;
            gScanoutLastReason = status;
        }
        IOLockUnlock(gScanoutLock);
    }

    reply[0] = status;
    if (mode != 3u && mode != 4u && mode != RDNA4_SF_MODE && mode != RDNA4_SF_MODE_RELEASE) {
        reply[12] = (gScanoutPcPassed ? 1ull : 0ull) |
                    (static_cast<uint64_t>(gScanoutPcRuns & 0xffffu) << 8) |
                    (static_cast<uint64_t>(gScanoutCopies & 0xffffu) << 24) |
                    (static_cast<uint64_t>(gScanoutRefusals & 0xffffu) << 40);
    }
    RDNA4LOG("scanout: mode=%u st=%u interlock=%s runs=%u copies=%u refusals=%u",
             mode, status, gScanoutPcPassed ? "ok" : "pending",
             gScanoutPcRuns, gScanoutCopies, gScanoutRefusals);
    write_reply_words(replyOut, replyCap, reply, 13u);
    return status;
}

void rdna4_scanout_verify_cells(amdgpu::DeviceContext &ctx,
                                uint64_t fbVramOff,
                                uint32_t dstPosX,
                                uint32_t dstPosY,
                                uint32_t copyW,
                                uint32_t copyH,
                                uint32_t linearPitch,
                                const RDNA4VerifySource &srcInfo) {
    if (copyW == 0u || copyH == 0u || linearPitch == 0u) return;

    uint64_t diffMap[RDNA4_DPG_VERIFY_MAP_WORDS] = {};
    uint32_t mismatchCount = 0u;
    uint32_t firstCell[RDNA4_DPG_VERIFY_FIRST] = {};
    uint32_t firstDst[RDNA4_DPG_VERIFY_FIRST] = {};
    uint32_t firstSrc[RDNA4_DPG_VERIFY_FIRST] = {};

    for (uint32_t cy = 0u; cy < RDNA4_DPG_VERIFY_CELLS; ++cy) {
        for (uint32_t cx = 0u; cx < RDNA4_DPG_VERIFY_CELLS; ++cx) {
            uint32_t px = 0u;
            uint32_t py = 0u;
            rdna4_dpg_cell16_centre(cx, cy, copyW, copyH, &px, &py);

            const uint64_t srcByteOff = srcInfo.tiled
                ? srcInfo.off + rdna4_addr3_64kb_2d_off_4bpe(srcInfo.srcX + px, srcInfo.srcY + py, srcInfo.surfW)
                : srcInfo.off + static_cast<uint64_t>(srcInfo.srcY + py) * srcInfo.stride +
                      static_cast<uint64_t>(srcInfo.srcX + px) * 4u;
            uint32_t srcPixel = 0u;
            const bool srcOk = rdna4_vram_read_mm(srcByteOff, &srcPixel, 1u);

            const uint64_t dstByteOff = fbVramOff +
                (static_cast<uint64_t>(dstPosY + py) * linearPitch + (dstPosX + px)) * 4u;
            const uint32_t dstPixel = amdgpu::RBAR0_32(ctx, dstByteOff);

            if (!srcOk || dstPixel != srcPixel) {
                rdna4_dpg_verify_map_set(diffMap, rdna4_dpg_cell16(px, py, copyW, copyH));
                if (mismatchCount < RDNA4_DPG_VERIFY_FIRST) {
                    firstCell[mismatchCount] = cy * RDNA4_DPG_VERIFY_CELLS + cx;
                    firstDst[mismatchCount] = dstPixel;
                    firstSrc[mismatchCount] = srcPixel;
                }
                ++mismatchCount;
            }
        }
    }

    RDNA4LOG("scanout-copy: grid16 %s %ux%u diff=%u/%u map=%016llx-%016llx-%016llx-%016llx",
             srcInfo.tiled ? "tiled" : "linear", copyW, copyH, mismatchCount, RDNA4_DPG_VERIFY_SAMPLES,
             static_cast<unsigned long long>(diffMap[0]), static_cast<unsigned long long>(diffMap[1]),
             static_cast<unsigned long long>(diffMap[2]), static_cast<unsigned long long>(diffMap[3]));
    const uint32_t logLimit = mismatchCount < RDNA4_DPG_VERIFY_FIRST ? mismatchCount : RDNA4_DPG_VERIFY_FIRST;
    for (uint32_t idx = 0u; idx < logLimit; ++idx) {
        RDNA4LOG("scanout-copy: grid16 diff[%u] cell=%u dst=%08x src=%08x",
                 idx, firstCell[idx], firstDst[idx], firstSrc[idx]);
    }
}

uint32_t rdna4_scanout_copy_vram(uint64_t srcOff, uint64_t srcLen, uint32_t srcW, uint32_t srcH,
                                 uint32_t srcStride, uint32_t dstX, uint32_t dstY, uint32_t w,
                                 uint32_t h, uint64_t *out, unsigned count, bool verify) {
    uint64_t reply[11] = {};
    uint32_t status = kScanStOk;
    reply[2] = srcOff;

    rdna4_display_txn displayLease(rdna4peer::kLeaseLocalDisplay);
    if (!displayLease.ok) {
        reply[0] = kScanStNoContext;
        write_reply_words(out, count, reply, 11u);
        return kScanStNoContext;
    }

    const bool shouldLog = (gScanoutCopyCalls++ < kScanCopyLogBudget);
    if (!gBringup.dev || !gBringup.gmc.inited || !gScanoutLock) {
        reply[0] = kScanStNoContext;
        write_reply_words(out, count, reply, 11u);
        return kScanStNoContext;
    }
    if (!gScanoutPcPassed) {
        reply[0] = kScanStInterlock;
        ++gScanoutRefusals;
        gScanoutLastReason = kScanStInterlock;
        write_reply_words(out, count, reply, 11u);
        return kScanStInterlock;
    }

    IOLockLock(gScanoutLock);
    {
        amdgpu::DeviceContext &ctx = *gBringup.dev;
        RDNA4ScanoutGeom geom {};
        RDNA4ScanoutPlan plan {};
        uint64_t fbOff = 0ull;

        status = scanout_geometry(ctx, &geom);
        if (status == kScanStOk && rdna4_scanout_geom_check(&geom, &fbOff) != 0u) status = kScanStGeom;
        if (status == kScanStOk && gBringup.gmc.vram_start != ctx.vramMcBase) status = kScanStMcBase;
        if (status == kScanStOk) {
            const uint32_t planReason = rdna4_scanout_plan_rows(
                &geom, srcOff, srcLen, srcW, srcH, srcStride, 0u, 0u,
                dstX, dstY, w, h, kScanCopyMaxRows, &plan);
            reply[1] = planReason;
            reply[3] = pack_rect_word(plan.dstX, plan.dstY, plan.w, plan.h);
            if (planReason != 0u) status = kScanStPlan;
        }

        amdgpu::SDMAInstance &sdma = gBringup.sdma.instance[0];
        uint32_t readPtr = 0u;
        if (status == kScanStOk) status = scanout_queue_check(ctx, sdma, &readPtr);

        if (status == kScanStOk) {
            uint64_t waitUs = 0ull;
            uint32_t fenceVal = 0u;
            uint32_t chunks = 0u;
            uint64_t firstSrcMc = 0ull;
            uint64_t firstDstMc = 0ull;
            status = fill_and_dispatch_row_copy(ctx, sdma, geom, fbOff, plan, 0x5CA11E00u,
                                                &waitUs, &fenceVal, &chunks, &firstSrcMc, &firstDstMc);
            reply[4] = waitUs;
            if (shouldLog || (status != kScanStOk && gScanoutCopyFailLogs++ < kScanCopyFailLogBudget)) {
                RDNA4LOG("scanout-copy: linear src=%#llx(+%#llx) %ux%u stride=%u -> (%u,%u %ux%u) "
                         "rows=%u chunks=%u mc=%#llx->%#llx st=%u fence=%#010x %lluus call=#%u",
                         static_cast<unsigned long long>(srcOff), static_cast<unsigned long long>(srcLen),
                         srcW, srcH, srcStride, plan.dstX, plan.dstY, plan.w, plan.h, plan.h, chunks,
                         static_cast<unsigned long long>(firstSrcMc),
                         static_cast<unsigned long long>(firstDstMc),
                         status, fenceVal, static_cast<unsigned long long>(waitUs), gScanoutCopyCalls);
            }
        }

        if (status == kScanStOk && verify) {
            const bool srcInBar = amdgpu::bar0_range_ok(ctx, srcOff, srcLen);
            uint32_t mismatch = 0u;
            uint32_t compared = 0u;
            uint32_t patternMatches = 0u;
            const uint32_t edgeRows[2] = { 0u, plan.h - 1u };

            for (unsigned idx = 0u; idx < 2u; ++idx) {
                const uint64_t srcRow = rdna4_scanout_row_src(&plan, edgeRows[idx]);
                const uint64_t dstRow = rdna4_scanout_row_dst(&plan, geom.rowBytes, edgeRows[idx]);
                for (uint32_t col = 0u; col < plan.w; col += 64u) {
                    uint32_t srcChunk[64] = {};
                    const uint32_t span = (plan.w - col) < 64u ? (plan.w - col) : 64u;
                    bool readOk = true;
                    if (srcInBar) {
                        for (uint32_t lane = 0u; lane < span; ++lane) {
                            srcChunk[lane] = amdgpu::RBAR0_32(ctx, srcRow + static_cast<uint64_t>(col + lane) * 4u);
                        }
                    } else {
                        readOk = rdna4_vram_read_mm(srcRow + static_cast<uint64_t>(col) * 4u, srcChunk, span);
                    }
                    for (uint32_t lane = 0u; lane < span; ++lane) {
                        ++compared;
                        const uint32_t dstPx = amdgpu::RBAR0_32(ctx, dstRow + static_cast<uint64_t>(col + lane) * 4u);
                        if (!readOk || dstPx != srcChunk[lane]) ++mismatch;
                    }
                }
            }

            const uint32_t sx[3] = { 0u, plan.w / 2u, plan.w - 1u };
            const uint32_t sy[3] = { 0u, plan.h / 2u, plan.h - 1u };
            for (unsigned idx = 0u; idx < 3u; ++idx) {
                const uint32_t dstPx = amdgpu::RBAR0_32(
                    ctx, rdna4_scanout_row_dst(&plan, geom.rowBytes, sy[idx]) + static_cast<uint64_t>(sx[idx]) * 4u);
                const uint64_t srcPxOff = rdna4_scanout_row_src(&plan, sy[idx]) + static_cast<uint64_t>(sx[idx]) * 4u;
                uint32_t srcPx = 0u;
                if (srcInBar) srcPx = amdgpu::RBAR0_32(ctx, srcPxOff);
                else (void)rdna4_vram_read_mm(srcPxOff, &srcPx, 1u);
                reply[8 + idx] = (static_cast<uint64_t>(dstPx) << 32) | srcPx;
                if (srcPx == rdna4_client_pixel(sx[idx], sy[idx])) ++patternMatches;
            }

            reply[5] = mismatch;
            reply[6] = compared;
            reply[7] = (static_cast<uint64_t>(patternMatches) << 32) | 3u;
            if (shouldLog || mismatch != 0u) {
                RDNA4LOG("scanout-copy: readback rows 0/%u compared=%u src=%s diff=%u pat=%u/3 "
                         "p0=%#010x/%#010x p1=%#010x/%#010x p2=%#010x/%#010x",
                         plan.h - 1u, compared, srcInBar ? "bar0" : "mm", mismatch, patternMatches,
                         static_cast<uint32_t>(reply[8] >> 32), static_cast<uint32_t>(reply[8]),
                         static_cast<uint32_t>(reply[9] >> 32), static_cast<uint32_t>(reply[9]),
                         static_cast<uint32_t>(reply[10] >> 32), static_cast<uint32_t>(reply[10]));
            }
            if (mismatch != 0u) status = kScanStReadback;
            else ++gScanoutCopies;

            RDNA4VerifySource vsrc {};
            vsrc.off = plan.srcOff;
            vsrc.stride = plan.srcStride;
            vsrc.surfW = 0u;
            vsrc.srcX = plan.srcX;
            vsrc.srcY = plan.srcY;
            vsrc.tiled = 0;
            rdna4_scanout_verify_cells(ctx, plan.fbOff, plan.dstX, plan.dstY, plan.w, plan.h,
                                       geom.rowBytes / 4u, vsrc);

            if (shouldLog && mismatch == 0u) {
                const uint32_t probeRows[3] = { 0u, plan.h / 2u, plan.h - 1u };
                uint32_t lit[3] = {};
                uint32_t delta[3] = {};
                for (unsigned idx = 0u; idx < 3u; ++idx) {
                    const uint64_t rowBase = rdna4_scanout_row_dst(&plan, geom.rowBytes, probeRows[idx]);
                    uint32_t prevPx = amdgpu::RBAR0_32(ctx, rowBase);
                    for (uint32_t col = 0u; col < plan.w; ++col) {
                        const uint32_t curPx = amdgpu::RBAR0_32(ctx, rowBase + static_cast<uint64_t>(col) * 4u);
                        if (curPx & 0x00ffffffu) ++lit[idx];
                        if (curPx != prevPx) {
                            ++delta[idx];
                            prevPx = curPx;
                        }
                    }
                }
                RDNA4LOG("scanout-copy: frame rows=0/%u/%u lit=%u/%u/%u(%u) delta=%u/%u/%u",
                         plan.h / 2u, plan.h - 1u, lit[0], lit[1], lit[2], plan.w,
                         delta[0], delta[1], delta[2]);
            }
        }

        if (status != kScanStOk) {
            ++gScanoutRefusals;
            gScanoutLastReason = status;
        }
        reply[0] = status;
    }
    IOLockUnlock(gScanoutLock);

    write_reply_words(out, count, reply, 11u);
    return static_cast<uint32_t>(reply[0]);
}

uint32_t rdna4_scanout_copy_tiled(uint64_t srcOff, uint64_t srcLen, uint32_t surfW, uint32_t surfH,
                                  uint32_t swizzle, uint32_t dstX, uint32_t dstY, uint32_t w,
                                  uint32_t h, uint64_t *out, unsigned count, bool verify, bool gcr) {
    uint64_t reply[11] = {};
    uint32_t status = kScanStOk;
    reply[2] = srcOff;
    reply[7] = static_cast<uint64_t>(swizzle) |
               (static_cast<uint64_t>(surfW) << 16) |
               (static_cast<uint64_t>(surfH) << 32);

    rdna4_display_txn displayLease(rdna4peer::kLeaseLocalDisplay);
    if (!displayLease.ok) {
        reply[0] = kScanStNoContext;
        write_reply_words(out, count, reply, 11u);
        return kScanStNoContext;
    }

    const bool shouldLog = (gScanoutCopyCalls++ < kScanCopyLogBudget);
    if (!gBringup.dev || !gBringup.gmc.inited || !gScanoutLock) {
        reply[0] = kScanStNoContext;
        write_reply_words(out, count, reply, 11u);
        return kScanStNoContext;
    }
    if (!gScanoutPcPassed) {
        reply[0] = kScanStInterlock;
        ++gScanoutRefusals;
        gScanoutLastReason = kScanStInterlock;
        write_reply_words(out, count, reply, 11u);
        return kScanStInterlock;
    }

    IOLockLock(gScanoutLock);
    {
        amdgpu::DeviceContext &ctx = *gBringup.dev;
        RDNA4ScanoutGeom geom {};
        RDNA4ScanoutTiledPlan plan {};
        uint64_t fbOff = 0ull;

        status = scanout_geometry(ctx, &geom);
        if (status == kScanStOk && rdna4_scanout_geom_check(&geom, &fbOff) != 0u) status = kScanStGeom;
        if (status == kScanStOk && gBringup.gmc.vram_start != ctx.vramMcBase) status = kScanStMcBase;
        if (status == kScanStOk) {
            const uint32_t planReason = rdna4_scanout_plan_tiled(
                &geom, srcOff, srcLen, surfW, surfH, swizzle, 0u, 0u, dstX, dstY, w, h, &plan);
            reply[1] = planReason;
            reply[3] = pack_rect_word(plan.dstX, plan.dstY, plan.w, plan.h);
            if (planReason != 0u) status = kScanStPlan;
        }

        amdgpu::SDMAInstance &sdma = gBringup.sdma.instance[0];
        uint32_t readPtr = 0u;
        if (status == kScanStOk) status = scanout_queue_check(ctx, sdma, &readPtr);
        if (status == kScanStOk && !rdna4_scanout_tiled_dst_ok(&plan, geom.fbLen)) status = kScanStPlan;

        uint64_t waitUs = 0ull;
        uint32_t fenceVal = 0u;
        if (status == kScanStOk) {
            __atomic_fetch_add(&gScanoutWrites, 1u, __ATOMIC_SEQ_CST);
            status = scanout_sdma_tiled_copy(ctx, sdma, &plan,
                                             gBringup.gmc.vram_start + plan.srcOff,
                                             gBringup.gmc.vram_start + plan.fbOff,
                                             true, 0x5CA11E80u, 1000u, &waitUs, &fenceVal, gcr);
        }
        reply[4] = waitUs;

        if (shouldLog || (status != kScanStOk && gScanoutCopyFailLogs++ < kScanCopyFailLogBudget)) {
            RDNA4LOG("scanout-copy: tiled src=%#llx(+%#llx) %ux%u swz=%u -> (%u,%u %ux%u) gcr=%u dw=%u "
                     "mc=%#llx->%#llx pitch=%u st=%u fence=%#010x %lluus call=#%u",
                     static_cast<unsigned long long>(srcOff), static_cast<unsigned long long>(srcLen),
                     surfW, surfH, swizzle, plan.dstX, plan.dstY, plan.w, plan.h, gcr ? 1u : 0u,
                     rdna4_sdma_tiled_copy_dwords(gcr),
                     static_cast<unsigned long long>(gBringup.gmc.vram_start + plan.srcOff),
                     static_cast<unsigned long long>(gBringup.gmc.vram_start + plan.fbOff),
                     plan.linPitch, status, fenceVal, static_cast<unsigned long long>(waitUs),
                     gScanoutCopyCalls);
        }

        if (status == kScanStOk && verify) {
            uint32_t mismatch = 0u;
            uint32_t compared = 0u;
            const uint32_t edgeRows[2] = { 0u, plan.h - 1u };
            for (unsigned idx = 0u; idx < 2u; ++idx) {
                for (uint32_t col = 0u; col < plan.w; ++col) {
                    const uint64_t srcByteOff = plan.srcOff +
                        rdna4_addr3_64kb_2d_off_4bpe(col + plan.srcX, edgeRows[idx] + plan.srcY, plan.surfW);
                    const uint64_t dstByteOff = plan.fbOff +
                        (static_cast<uint64_t>(plan.dstY + edgeRows[idx]) * plan.linPitch + plan.dstX + col) * 4u;
                    uint32_t srcPx = 0u;
                    ++compared;
                    if (!rdna4_vram_read_mm(srcByteOff, &srcPx, 1u) || amdgpu::RBAR0_32(ctx, dstByteOff) != srcPx) {
                        ++mismatch;
                    }
                }
            }

            const uint32_t sx[3] = { 0u, plan.w / 2u, plan.w - 1u };
            const uint32_t sy[3] = { 0u, plan.h / 2u, plan.h - 1u };
            for (unsigned idx = 0u; idx < 3u; ++idx) {
                const uint64_t srcByteOff = plan.srcOff +
                    rdna4_addr3_64kb_2d_off_4bpe(sx[idx] + plan.srcX, sy[idx] + plan.srcY, plan.surfW);
                const uint64_t dstByteOff = plan.fbOff +
                    (static_cast<uint64_t>(plan.dstY + sy[idx]) * plan.linPitch + plan.dstX + sx[idx]) * 4u;
                uint32_t srcPx = 0u;
                (void)rdna4_vram_read_mm(srcByteOff, &srcPx, 1u);
                reply[8 + idx] = (static_cast<uint64_t>(amdgpu::RBAR0_32(ctx, dstByteOff)) << 32) | srcPx;
            }

            reply[5] = mismatch;
            reply[6] = compared;
            RDNA4LOG("scanout-copy: tiled readback rows 0/%u compared=%u diff=%u "
                     "p0=%#010x/%#010x p1=%#010x/%#010x p2=%#010x/%#010x",
                     plan.h - 1u, compared, mismatch,
                     static_cast<uint32_t>(reply[8] >> 32), static_cast<uint32_t>(reply[8]),
                     static_cast<uint32_t>(reply[9] >> 32), static_cast<uint32_t>(reply[9]),
                     static_cast<uint32_t>(reply[10] >> 32), static_cast<uint32_t>(reply[10]));
            if (mismatch != 0u) status = kScanStReadback;
            else ++gScanoutCopies;

            RDNA4VerifySource vsrc {};
            vsrc.off = plan.srcOff;
            vsrc.stride = 0u;
            vsrc.surfW = plan.surfW;
            vsrc.srcX = plan.srcX;
            vsrc.srcY = plan.srcY;
            vsrc.tiled = 1;
            rdna4_scanout_verify_cells(ctx, plan.fbOff, plan.dstX, plan.dstY, plan.w, plan.h,
                                       plan.linPitch, vsrc);
        }

        if (status != kScanStOk) {
            ++gScanoutRefusals;
            gScanoutLastReason = status;
        }
        reply[0] = status;
    }
    IOLockUnlock(gScanoutLock);

    write_reply_words(out, count, reply, 11u);
    return static_cast<uint32_t>(reply[0]);
}

uint32_t rdna4_scanout_copy_staged(IOMemoryDescriptor *md, uint32_t srcStride, uint32_t srcW,
                                   uint32_t srcH, uint32_t dstX, uint32_t dstY, uint32_t w,
                                   uint32_t h, uint64_t *out, unsigned count) {
    uint64_t reply[11] = {};
    uint32_t status = kScanStOk;

    rdna4_display_txn displayLease(rdna4peer::kLeaseLocalDisplay);
    if (!displayLease.ok) {
        reply[0] = kScanStNoContext;
        write_reply_words(out, count, reply, 11u);
        return kScanStNoContext;
    }

    const bool shouldLog = (gScanoutCopyCalls++ < kScanCopyLogBudget);
    if (!gBringup.dev || !gBringup.gmc.inited || !gScanoutLock) {
        reply[0] = kScanStNoContext;
        write_reply_words(out, count, reply, 11u);
        return kScanStNoContext;
    }
    if (!gScanoutPcPassed) {
        reply[0] = kScanStInterlock;
        ++gScanoutRefusals;
        gScanoutLastReason = kScanStInterlock;
        write_reply_words(out, count, reply, 11u);
        return kScanStInterlock;
    }

    IOLockLock(gScanoutLock);
    {
        amdgpu::DeviceContext &ctx = *gBringup.dev;
        amdgpu::VRAMAllocation stagingAlloc {};
        uint32_t *rowBuf = nullptr;
        bool backingPrepared = false;
        RDNA4ScanoutGeom geom {};
        RDNA4ScanoutPlan plan {};
        uint64_t fbOff = 0ull;

        const uint32_t copyW = w < srcW ? w : srcW;
        const uint32_t copyH = h < srcH ? h : srcH;
        const uint64_t reqBytes = static_cast<uint64_t>(srcH - 1u) * srcStride +
                                  static_cast<uint64_t>(srcW) * 4u;

        status = scanout_geometry(ctx, &geom);
        if (status == kScanStOk && rdna4_scanout_geom_check(&geom, &fbOff) != 0u) status = kScanStGeom;
        if (status == kScanStOk && gBringup.gmc.vram_start != ctx.vramMcBase) status = kScanStMcBase;
        if (status == kScanStOk &&
            (!md || md->getLength() < reqBytes || copyW == 0u || copyH == 0u || srcStride < srcW * 4u)) {
            status = kStagedBackingErr;
        }

        if (status == kScanStOk) {
            const IOReturn prepRet = md->prepare();
            backingPrepared = (prepRet == kIOReturnSuccess);
            if (shouldLog || !backingPrepared) {
                RDNA4LOG("scanout-staged: desc=%p prepare=%#x prepId=%#llx",
                         md, prepRet, static_cast<unsigned long long>(md->getPreparationID()));
            }
            if (!backingPrepared) status = kStagedBackingErr;
        }

        const uint32_t stageBytes = copyW * copyH * 4u;
        if (status == kScanStOk &&
            (!gBringup.gmc.vram_alloc.alloc(stageBytes, 16384u, &stagingAlloc) ||
             stagingAlloc.gpu_va < gBringup.gmc.vram_start ||
             !amdgpu::bar0_range_ok(ctx, stagingAlloc.gpu_va - gBringup.gmc.vram_start, stageBytes))) {
            status = kScanStAlloc;
        }
        const uint64_t stageOff = stagingAlloc.size ? (stagingAlloc.gpu_va - gBringup.gmc.vram_start) : 0ull;
        reply[2] = stageOff;

        if (status == kScanStOk) {
            const uint32_t planReason = rdna4_scanout_plan_rows(
                &geom, stageOff, stageBytes, copyW, copyH, copyW * 4u, 0u, 0u,
                dstX, dstY, copyW, copyH, kScanCopyMaxRows, &plan);
            reply[1] = planReason;
            reply[3] = pack_rect_word(plan.dstX, plan.dstY, plan.w, plan.h);
            if (planReason != 0u || plan.w != copyW || plan.h != copyH) status = kScanStPlan;
        }

        if (status == kScanStOk) {
            rowBuf = static_cast<uint32_t *>(IOMalloc(copyW * sizeof(uint32_t)));
            if (!rowBuf) status = kScanStAlloc;
            for (uint32_t row = 0u; status == kScanStOk && row < copyH; ++row) {
                if (md->readBytes(static_cast<IOByteCount>(row) * srcStride, rowBuf, copyW * 4u) != copyW * 4u) {
                    status = kStagedBackingErr;
                    break;
                }
                amdgpu::bar0_memcpy_to_vram(ctx, stageOff + static_cast<uint64_t>(row) * copyW * 4u,
                                            rowBuf, copyW * 4u);
            }
            amdgpu::amdgpu_hdp_flush(ctx);

            if (status == kScanStOk) {
                uint32_t stageBad = 0u;
                const uint32_t checkRows[2] = { 0u, copyH - 1u };
                for (unsigned idx = 0u; idx < 2u; ++idx) {
                    md->readBytes(static_cast<IOByteCount>(checkRows[idx]) * srcStride, rowBuf, copyW * 4u);
                    for (uint32_t col = 0u; col < copyW; ++col) {
                        const uint64_t off = stageOff + (static_cast<uint64_t>(checkRows[idx]) * copyW + col) * 4u;
                        if (amdgpu::RBAR0_32(ctx, off) != rowBuf[col]) ++stageBad;
                    }
                }
                if (shouldLog || stageBad != 0u) {
                    RDNA4LOG("scanout-staged: desc=%p(%s len=%#llx) %ux%u stride=%u -> stage=%#llx(mc=%#llx) "
                             "%ux%u checkRows=0/%u bad=%u",
                             md, md->getMetaClass()->getClassName(),
                             static_cast<unsigned long long>(md->getLength()),
                             srcW, srcH, srcStride, static_cast<unsigned long long>(stageOff),
                             static_cast<unsigned long long>(stagingAlloc.gpu_va),
                             copyW, copyH, copyH - 1u, stageBad);
                }
                if (stageBad != 0u) status = kScanStSourceCtl;

                if (shouldLog && status == kScanStOk) {
                    const uint32_t sampleRows[5] = { 0u, copyH / 4u, copyH / 2u, (3u * copyH) / 4u, copyH - 1u };
                    uint32_t lit[5] = {};
                    uint32_t lead[5] = {};
                    uint32_t changes[5] = {};
                    for (unsigned idx = 0u; idx < 5u; ++idx) {
                        md->readBytes(static_cast<IOByteCount>(sampleRows[idx]) * srcStride, rowBuf, copyW * 4u);
                        lead[idx] = rowBuf[0];
                        uint32_t prevPx = rowBuf[0];
                        for (uint32_t col = 0u; col < copyW; ++col) {
                            if (rowBuf[col] & 0x00ffffffu) ++lit[idx];
                            if (rowBuf[col] != prevPx) {
                                ++changes[idx];
                                prevPx = rowBuf[col];
                            }
                        }
                    }
                    const uint32_t cx[5] = { copyW / 2u, 16u, copyW - 17u, 16u, copyW - 17u };
                    const uint32_t cy[5] = { copyH / 2u, 16u, 16u, copyH - 17u, copyH - 17u };
                    uint32_t cornerVal[5] = {};
                    for (unsigned idx = 0u; idx < 5u; ++idx) {
                        md->readBytes(static_cast<IOByteCount>(cy[idx]) * srcStride +
                                      static_cast<IOByteCount>(cx[idx]) * 4u,
                                      &cornerVal[idx], 4u);
                    }
                    RDNA4LOG("scanout-staged: backing rows=0/%u/%u/%u/%u lit=%u/%u/%u/%u/%u(%u) "
                             "delta=%u/%u/%u/%u/%u lead=%#010x/%#010x/%#010x/%#010x/%#010x "
                             "probes=%#010x/%#010x/%#010x/%#010x/%#010x",
                             copyH / 4u, copyH / 2u, (3u * copyH) / 4u, copyH - 1u,
                             lit[0], lit[1], lit[2], lit[3], lit[4], copyW,
                             changes[0], changes[1], changes[2], changes[3], changes[4],
                             lead[0], lead[1], lead[2], lead[3], lead[4],
                             cornerVal[0], cornerVal[1], cornerVal[2], cornerVal[3], cornerVal[4]);
                }
            }
        }

        amdgpu::SDMAInstance &sdma = gBringup.sdma.instance[0];
        uint32_t readPtr = 0u;
        if (status == kScanStOk) status = scanout_queue_check(ctx, sdma, &readPtr);

        if (status == kScanStOk) {
            uint64_t waitUs = 0ull;
            uint32_t fenceVal = 0u;
            uint32_t chunks = 0u;
            uint64_t firstSrcMc = 0ull;
            uint64_t firstDstMc = 0ull;
            status = fill_and_dispatch_row_copy(ctx, sdma, geom, fbOff, plan, 0x5CA11F00u,
                                                &waitUs, &fenceVal, &chunks, &firstSrcMc, &firstDstMc);
            reply[4] = waitUs;
            if (shouldLog || (status != kScanStOk && gScanoutCopyFailLogs++ < kScanCopyFailLogBudget)) {
                RDNA4LOG("scanout-staged: sdma %u rows x %u B chunks=%u mc=%#llx->%#llx (%u,%u %ux%u) "
                         "st=%u fence=%#010x %lluus call=#%u",
                         plan.h, plan.rowBytes, chunks, static_cast<unsigned long long>(firstSrcMc),
                         static_cast<unsigned long long>(firstDstMc), plan.dstX, plan.dstY,
                         plan.w, plan.h, status, fenceVal, static_cast<unsigned long long>(waitUs),
                         gScanoutCopyCalls);
            }
        }

        if (status == kScanStOk) {
            uint32_t mismatch = 0u;
            uint32_t compared = 0u;
            uint32_t patternMatches = 0u;
            const uint32_t edgeRows[2] = { 0u, plan.h - 1u };
            for (unsigned idx = 0u; idx < 2u; ++idx) {
                md->readBytes(static_cast<IOByteCount>(edgeRows[idx]) * srcStride, rowBuf, copyW * 4u);
                const uint64_t dstRow = rdna4_scanout_row_dst(&plan, geom.rowBytes, edgeRows[idx]);
                for (uint32_t col = 0u; col < plan.w; ++col) {
                    ++compared;
                    if (amdgpu::RBAR0_32(ctx, dstRow + static_cast<uint64_t>(col) * 4u) != rowBuf[col]) {
                        ++mismatch;
                    }
                }
            }

            const uint32_t sx[3] = { 0u, plan.w / 2u, plan.w - 1u };
            const uint32_t sy[3] = { 0u, plan.h / 2u, plan.h - 1u };
            for (unsigned idx = 0u; idx < 3u; ++idx) {
                const uint32_t dstPx = amdgpu::RBAR0_32(
                    ctx, rdna4_scanout_row_dst(&plan, geom.rowBytes, sy[idx]) + static_cast<uint64_t>(sx[idx]) * 4u);
                uint32_t srcPx = 0u;
                md->readBytes(static_cast<IOByteCount>(sy[idx]) * srcStride +
                              static_cast<IOByteCount>(sx[idx]) * 4u,
                              &srcPx, 4u);
                reply[8 + idx] = (static_cast<uint64_t>(dstPx) << 32) | srcPx;
                if (srcPx == rdna4_client_pixel(sx[idx], sy[idx])) ++patternMatches;
            }

            reply[5] = mismatch;
            reply[6] = compared;
            reply[7] = (static_cast<uint64_t>(patternMatches) << 32) | 3u;
            if (shouldLog || mismatch != 0u) {
                RDNA4LOG("scanout-staged: readback rows 0/%u diff=%u/%u pat=%u/3 "
                         "p0=%#010x/%#010x p1=%#010x/%#010x p2=%#010x/%#010x",
                         plan.h - 1u, mismatch, compared, patternMatches,
                         static_cast<uint32_t>(reply[8] >> 32), static_cast<uint32_t>(reply[8]),
                         static_cast<uint32_t>(reply[9] >> 32), static_cast<uint32_t>(reply[9]),
                         static_cast<uint32_t>(reply[10] >> 32), static_cast<uint32_t>(reply[10]));
            }
            if (mismatch != 0u) status = kScanStReadback;
            else ++gScanoutCopies;
        }

        if (rowBuf) IOFree(rowBuf, copyW * sizeof(uint32_t));
        if (backingPrepared) md->complete();
        scanout_free_vram(stagingAlloc);
        if (status != kScanStOk) {
            ++gScanoutRefusals;
            gScanoutLastReason = status;
        }
        reply[0] = status;
    }
    IOLockUnlock(gScanoutLock);

    write_reply_words(out, count, reply, 11u);
    return static_cast<uint32_t>(reply[0]);
}

bool rdna4_scanout_pc_passed(void) {
    return gScanoutPcPassed;
}
