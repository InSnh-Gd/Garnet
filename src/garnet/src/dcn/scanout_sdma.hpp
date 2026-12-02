// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_SCANOUT_SDMA_HPP
#define GARNET_DCN_SCANOUT_SDMA_HPP

#include <stdint.h>

class IOMemoryDescriptor;

void rdna4_scanout_sdma_init_locks(void);

uint32_t rdna4_scanout_live_dims(uint32_t *widthOut, uint32_t *heightOut);
bool rdna4_scanout_pc_passed(void);
uint32_t rdna4_scanout_control(uint64_t selectorArg, uint64_t *replyOut, unsigned replyCap);

uint32_t rdna4_scanout_copy_vram(uint64_t srcPhysAddr,
                                 uint64_t srcByteLen,
                                 uint32_t srcWidth,
                                 uint32_t srcHeight,
                                 uint32_t srcPitchBytes,
                                 uint32_t cropX,
                                 uint32_t cropY,
                                 uint32_t dstPosX,
                                 uint32_t dstPosY,
                                 uint32_t copyW,
                                 uint32_t copyH,
                                 uint64_t *replyOut,
                                 unsigned replyCap,
                                 bool verifyPixels = true);

uint32_t rdna4_scanout_copy_tiled(uint64_t srcPhysAddr,
                                  uint64_t srcByteLen,
                                  uint32_t surfaceW,
                                  uint32_t surfaceH,
                                  uint32_t tilingMode,
                                  uint32_t dstPosX,
                                  uint32_t dstPosY,
                                  uint32_t copyW,
                                  uint32_t copyH,
                                  uint64_t *replyOut,
                                  unsigned replyCap,
                                  bool verifyPixels = true,
                                  bool flushGcr = false);

uint32_t rdna4_scanout_copy_staged(IOMemoryDescriptor *srcDesc,
                                   uint32_t srcPitchBytes,
                                   uint32_t srcWidth,
                                   uint32_t srcHeight,
                                   uint32_t dstPosX,
                                   uint32_t dstPosY,
                                   uint32_t copyW,
                                   uint32_t copyH,
                                   uint64_t *replyOut,
                                   unsigned replyCap);

uint32_t rdna4_sdma_copy_linear_sync(uint64_t srcMcAddr,
                                     uint64_t dstMcAddr,
                                     uint32_t byteCount,
                                     uint32_t fenceToken,
                                     uint32_t waitMs);

uint32_t rdna4_scanfull_read(uint64_t byteOffset,
                             void *destBuf,
                             uint32_t maxBytes,
                             uint64_t *totalBytesOut,
                             uint64_t *seqOut);

uint32_t rdna4_fc_mode_now(void);
void rdna4_fc_set(uint32_t targetMode, uint64_t *extraWords, unsigned wordCount);
void rdna4_fc89_set(uint32_t targetMode, uint64_t *extraWords, unsigned wordCount);
void rdna4_fc89_report(uint64_t *reportOut, unsigned wordCount);
void rdna4_fc_copy_report(uint64_t *reportOut, unsigned wordCount);

uint32_t rdna4_fm_on(void);
uint32_t rdna4_fm_copy_buf(void);
uint32_t rdna4_fm_replay_blocked(void);
void rdna4_fm_disarm(void);
void rdna4_fm_note_withdrawal(void);
uint32_t rdna4_fm_control(uint32_t modeReq, uint32_t contRefusal);
uint32_t rdna4_fm_test(uint32_t iterations, uint64_t *replyOut, unsigned replyCap);
uint32_t rdna4_fm_present(uint64_t srcPhysAddr,
                          uint64_t srcByteLen,
                          uint32_t surfaceW,
                          uint32_t surfaceH,
                          uint32_t tilingMode,
                          uint32_t presentW,
                          uint32_t presentH,
                          bool useLinear,
                          bool verifyPixels,
                          bool flushGcr,
                          uint64_t presentSeq,
                          uint64_t *replyOut,
                          unsigned replyCap,
                          uint32_t *copyStatusOut);

#endif // GARNET_DCN_SCANOUT_SDMA_HPP
