// garnet_command_buffer.m - GarnetMetal modular compilation unit.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#include "garnet_arguments_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_buffer_registry.h"
#include "garnet_vram_surf.h"
#include "garnet_fencewait.h"
#include "garnet_commands_internal.h"
#include "../garnet-fx/garnet_fx_image_plan.h"
#include "garnet_tensor_pure.h"

@class RDNA4CommandBuffer;

static _Atomic uint32_t rdna4_gfx_inflight;
static _Atomic uint32_t rdna4_gfx_or_rt_ever_encoded;
static _Atomic uint64_t rdna4_managed_comp_seq_pub;
// Serializes cross-queue Managed dirty-range drain and RDNA4R.managedSeq updates.
// Lock order: {RDNA4R.qlock | RDNA4R.computeQlock} -> rdna4_managed_submit_mu -> queue._qmu.
static pthread_mutex_t rdna4_managed_submit_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t rdna4_managed_refresh_completed(uint64_t targetSeq) {
    uint64_t done = atomic_load_explicit(&RDNA4R.managedSeqCompleted, memory_order_acquire);
    if (garnet_managed_compute_wait_needed_ex(targetSeq, done) != 0 &&
        RDNA4R.getSemaphoreCounterValue && RDNA4R.managedSem != VK_NULL_HANDLE) {
        uint64_t curVal = 0ull;
        if (RDNA4R.getSemaphoreCounterValue(RDNA4R.dev, RDNA4R.managedSem, &curVal) == VK_SUCCESS &&
            curVal > done) {
            done = curVal;
            uint64_t prev = atomic_load_explicit(&RDNA4R.managedSeqCompleted, memory_order_relaxed);
            while (curVal > prev &&
                   !atomic_compare_exchange_weak_explicit(&RDNA4R.managedSeqCompleted, &prev, curVal,
                                                          memory_order_release, memory_order_relaxed)) {}
        }
    }
    return done;
}

GARNET_INTERNAL void rdna4_note_gfx_or_rt_encoded(void) {
    if (__builtin_expect(atomic_load_explicit(&rdna4_gfx_or_rt_ever_encoded, memory_order_relaxed) == 0u, 0))
        atomic_store_explicit(&rdna4_gfx_or_rt_ever_encoded, 1u, memory_order_release);
}
GARNET_INTERNAL uint32_t rdna4_gfx_or_rt_ever_encoded_load(void) {
    return atomic_load_explicit(&rdna4_gfx_or_rt_ever_encoded, memory_order_acquire);
}

// CRC diagnostic, completion time (fence done, the copy ran): A1, B, A2. Returns the record the present step uses for C (nil when the check cannot run).
static rdna4crc_rec_t *rdna4s_crc_check(RDNA4Texture *dt, int slot, uint64_t seq) {
    const uint8_t *src = [dt rdna4IBase]; IOSurfaceRef ios = [dt rdna4IOSRef];
    uint8_t scratch[16384]; if (!src || !ios || RDNA4S.pitch > sizeof scratch || slot < 0 || slot >= RDNA4DF_MAX_SLOTS) return NULL;
    const int doslot = !atomic_load(&RDNA4C.noslot);
    const uint8_t *slotBase = NULL;
    if (doslot) {
        pthread_mutex_lock(&RDNA4S.mu);
        if (!RDNA4S.map[slot]) {
            void *m = NULL; VkResult mr = vkMapMemory(RDNA4R.dev, RDNA4S.mem[slot], 0, VK_WHOLE_SIZE, 0, &m);
            if (mr != VK_SUCCESS || !m) { if (!RDNA4C.mapfail++) RDNA4LOG_WARN("scanout: CRC diagnostic: vkMapMemory(slot %d) = %d: the slot CRC is skipped", slot, mr); pthread_mutex_unlock(&RDNA4S.mu); return NULL; }
            RDNA4S.map[slot] = m;
        }
        slotBase = RDNA4S.map[slot];
        pthread_mutex_unlock(&RDNA4S.mu);
    }
    rdna4crc_rec_t *r = calloc(1, sizeof *r); if (!r) return NULL;
    r->ios = (IOSurfaceRef)CFRetain(ios); r->base = src; r->pitch = RDNA4S.pitch; r->rowbytes = RDNA4S.pitch; r->h = RDNA4S.ph; r->step = atomic_load(&RDNA4C.step); r->sid = IOSurfaceGetID(ios); r->slot = slot; r->seq = seq;
    rdna4crc_samp_t a2, b; uint64_t t0 = rdna4_now(), ts = 0;
    rdna4crc_sample(&r->a1, src, r->pitch, r->rowbytes, r->h, r->step, scratch);
    if (doslot) { uint64_t t1 = rdna4_now(); rdna4crc_sample(&b, slotBase, r->pitch, r->rowbytes, r->h, r->step, scratch); ts = rdna4_now() - t1; }
    rdna4crc_sample(&a2, src, r->pitch, r->rowbytes, r->h, r->step, scratch);
    uint64_t dtn = rdna4_now() - t0;
    pthread_mutex_lock(&RDNA4C.mu);
    int later = 0; for (int i = 0; i < 8; i++) if (RDNA4C.surf[i].sid == r->sid) { later = RDNA4C.surf[i].seq > seq; break; }
    int f = rdna4crc_account(&RDNA4C.st, &r->a1, &a2, doslot ? &b : NULL, dtn, ts, later); r->unst = (f & RDNA4CRC_F_UNSTABLE) != 0;
    int lg = f && RDNA4C.st.logged < 20 ? (int)++RDNA4C.st.logged : 0;
    pthread_mutex_unlock(&RDNA4C.mu);
    if (lg) {
        uint32_t d1[8] = { 0 }, d2[8] = { 0 }; int n1 = doslot ? rdna4crc_diff(&r->a1, &b, d1, 8) : 0, n2 = rdna4crc_diff(&r->a1, &a2, d2, 8);
        RDNA4LOG_ERR("scanout: CRC MISMATCH #%d: seq %llu surface %u slot %d step %u:%s%s slot!=src rows %d (y: %u %u %u %u), src-unstable rows %d (y: %u %u %u %u), %s, check cost %.0f us (slot read %.0f us)", lg, (unsigned long long)seq, r->sid, slot, r->step,
               (f & RDNA4CRC_F_SLOT_NE) ? " SLOT_NE_SRC" : "", (f & RDNA4CRC_F_UNSTABLE) ? " SRC_UNSTABLE" : "", n1, d1[0], n1 > 1 ? d1[1] : 0, n1 > 2 ? d1[2] : 0, n1 > 3 ? d1[3] : 0,
               n2, d2[0], n2 > 1 ? d2[1] : 0, n2 > 2 ? d2[2] : 0, n2 > 3 ? d2[3] : 0,
               later ? "a LATER command buffer for this surface was submitted" : "NO later command buffer: written outside our command buffers", dtn / 1000.0, ts / 1000.0);
    }
    return r;
}

// 11h.6 IOSurface coherency. Path (a) stays in GENERAL after its first submitted transition. Path (b) uploads at first use and copies
// back after writes. Uploads run outside render passes, and both paths make writes visible to the host before completing.
// Both run at GPU execution time, so CPU writes made before commit are seen and the CPU sees the result after the completion handler / waitUntilCompleted.
static NSUInteger rdna4_linear_image_span(RDNA4Texture *texture) {
    return ([texture height] - 1) * [texture rdna4IOSBytesPerRow] + [texture width] * [texture bytesPerPixel];
}
static NSUInteger rdna4_linear_init_scratch_length(RDNA4CommandSegment *segment) {
    NSUInteger scratchLength = 0;
    if (!segment) return 0;
    for (RDNA4Texture *texture in segment->touches) {
        if (![texture rdna4IOSLinearNeedsInit]) continue;
        const NSUInteger bytes = rdna4_linear_image_span(texture);
        scratchLength = MAX(scratchLength, bytes);
    }
    return scratchLength;
}
static void rdna4_ios_linear_init(VkCommandBuffer cmd, RDNA4Texture *texture, RDNA4Buffer *saved, NSUInteger bytes) {
    rdna4_full_barrier(cmd);
    VkBufferCopy copy = { .srcOffset = [texture rdna4IOSOffset], .dstOffset = [saved rdna4VkOffset], .size = bytes };
    vkCmdCopyBuffer(cmd, [texture rdna4IOSBuffer], [saved vkBuffer], 1, &copy);
    rdna4_full_barrier(cmd);
    rdna4_image_transition(cmd, texture, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = { .bufferOffset = [saved rdna4VkOffset],
        .bufferRowLength = (uint32_t)([texture rdna4IOSBytesPerRow] / [texture bytesPerPixel]),
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { (uint32_t)[texture width], (uint32_t)[texture height], 1 } };
    vkCmdCopyBufferToImage(cmd, [saved vkBuffer], [texture vkImage], VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    rdna4_full_barrier(cmd);
    VkMemoryBarrier host = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
}
static BOOL rdna4_record_linear_images(VkCommandBuffer init, RDNA4CommandSegment *segment, RDNA4Buffer *saved, NSError **error) {
    for (RDNA4Texture *texture in segment->touches)
        if ([texture rdna4IOSLinearNeedsInit])
            rdna4_ios_linear_init(init, texture, saved, rdna4_linear_image_span(texture));
    VkResult result = vkEndCommandBuffer(init);
    if (result == VK_SUCCESS) return YES;
    if (error) *error = rdna4_err(55, [NSString stringWithFormat:@"IOSurface initialization command end = %d", result]);
    return NO;
}
static void rdna4_ios_upload(RDNA4CommandBuffer *cb, RDNA4Texture *t) {
    id tb = [t buffer];
    if ([tb isKindOfClass:[RDNA4Buffer class]] && [(RDNA4Buffer *)tb rdna4ManagedHasDirty])
        (void)[cb rdna4FlushManagedBuffer:(RDNA4Buffer *)tb endPass:nil];
    VkCommandBuffer cmd = [cb vk];
    if ([t rdna4VramSurfCached]) {
        IOSurfaceRef ios = [t rdna4IOSRef];
        const uint32_t seed = ios ? IOSurfaceGetSeed(ios) : 0u;
        if (!rdna4_vs_needs_upload([t rdna4VramSurfId], seed, YES, NO, NO)) return;
        rdna4_full_barrier(cmd);
        const VkImageLayout dstLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        rdna4_tex_to(cmd, t, dstLay);
        VkBufferImageCopy bic = { .bufferOffset = [t rdna4IOSOffset], .bufferRowLength = (uint32_t)([t rdna4IOSBytesPerRow] / [t bytesPerPixel]), .bufferImageHeight = 0,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)[t width], (uint32_t)[t height], 1 } };
        vkCmdCopyBufferToImage(cmd, [t rdna4IOSBuffer], [t vkImage], dstLay, 1, &bic);
        [t rdna4SetLastWriterWasGfxAttachment:NO];
        rdna4_full_barrier(cmd);
        [cb rdna4NoteFullBarrier];
        return;
    }
    rdna4_full_barrier(cmd);
    if ([t rdna4IOSLinear]) { [cb rdna4NoteFullBarrier]; return; }
    IOSurfaceRef pathBIos = rdna4_vs_enabled() ? [t rdna4IOSRef] : NULL;
    const uint32_t pathBSeed = pathBIos ? IOSurfaceGetSeed(pathBIos) : 0u;
    const VkImageLayout dstLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rdna4_image_transition(cmd, t, VK_IMAGE_LAYOUT_UNDEFINED, dstLay);
    VkBufferImageCopy bic = { .bufferOffset = [t rdna4IOSOffset], .bufferRowLength = (uint32_t)([t rdna4IOSBytesPerRow] / [t bytesPerPixel]), .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)[t width], (uint32_t)[t height], 1 } };
    vkCmdCopyBufferToImage(cmd, [t rdna4IOSBuffer], [t vkImage], dstLay, 1, &bic);
    [t rdna4SetLastWriterWasGfxAttachment:NO];
    rdna4_full_barrier(cmd);
    [cb rdna4NoteFullBarrier];
    if (pathBIos) {
        [t rdna4PathBSetSeed:pathBSeed];
        rdna4_vs_note_pathb(NO);
    }
}
GARNET_INTERNAL BOOL rdna4_ios_writeback_ex(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync) {
    if (rdna4nc_drop_write(t, RDNA4NC_WRITEBACK, "IOSurface write-back", "BlitCommandEncoder")) return NO;
    if (![t rdna4IsIOS]) return YES;   // P6: a base-less display texture is in _iow but has no host copy
    if ([t rdna4VramSurfCached]) {
        IOSurfaceRef ios = [t rdna4IOSRef];
        const uint32_t seed = ios ? IOSurfaceGetSeed(ios) : 0u;
        const BOOL doSync = forceSync || rdna4_vs_sync_wb_on() || rdna4s_crc_on();
        if (!doSync) {
            rdna4_vs_note_write([t rdna4VramSurfId], seed, NO);
            return YES;   // WindowServer VRAM surface cache: stays resident in OPTIMAL VRAM; 50 ms idle timer handles host quiescence
        }
        const VkImageLayout srcLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if ([t layout] == srcLay) {
            VkMemoryBarrier pre = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, NULL, 0, NULL);
        }
        rdna4_tex_to(cmd, t, srcLay);
        VkBufferImageCopy bic = { .bufferOffset = [t rdna4IOSOffset], .bufferRowLength = (uint32_t)([t rdna4IOSBytesPerRow] / [t bytesPerPixel]), .bufferImageHeight = 0,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)[t width], (uint32_t)[t height], 1 } };
        vkCmdCopyImageToBuffer(cmd, [t vkImage], srcLay, [t rdna4IOSBuffer], 1, &bic);
        [t rdna4SetLastWriterWasGfxAttachment:NO];
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        rdna4_vs_note_write([t rdna4VramSurfId], seed, YES);
        return YES;
    }
    id tb = [t buffer];
    const BOOL isManagedDual = ([tb isKindOfClass:[RDNA4Buffer class]] && [(RDNA4Buffer *)tb rdna4ManagedDual]) ? YES : NO;
    if (![t rdna4IOSLinear]) {
        const VkImageLayout srcLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if ([t layout] == srcLay) {
            VkMemoryBarrier pre = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, NULL, 0, NULL);
        }
        rdna4_tex_to(cmd, t, srcLay);
        VkBufferImageCopy bic = { .bufferOffset = [t rdna4IOSOffset], .bufferRowLength = (uint32_t)([t rdna4IOSBytesPerRow] / [t bytesPerPixel]), .bufferImageHeight = 0,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (uint32_t)[t width], (uint32_t)[t height], 1 } };
        vkCmdCopyImageToBuffer(cmd, [t vkImage], srcLay, [t rdna4IOSBuffer], 1, &bic);
        [t rdna4SetLastWriterWasGfxAttachment:NO];
    }
    if (garnet_ios_writeback_needs_host_sync(isManagedDual ? 1 : 0)) {
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    return YES;
}
GARNET_INTERNAL void rdna4_host_visibility_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
// P6: the D-copy of a display texture that has only a VkImage (protected IOSurface, no CPU mapping): image -> scanout slot buffer. Layout: the image is moved to TRANSFER_SRC_OPTIMAL with rdna4_tex_to
// (a full-memory barrier from its current tracked layout, which is what the last render pass / blit left it in; [t layout] is updated, so a later pass starts from TRANSFER_SRC like after rdna4_ios_writeback);
// the caller brackets this with rdna4_full_barrier (writes before, slot writes visible after). Same plan as rdna4s_record_copy: full = one region of the whole image; D2 partial = the base slot first
// (buffer -> buffer), a WAW barrier, then the rect from the image at the same byte offsets (rdna4df_img_region). The image is the plane's size and 4 bytes per texel (checked before the slot is taken).
static void rdna4s_record_copy_img(VkCommandBuffer cmd, RDNA4Texture *t, const rdna4df_plan_t *pl) {
    int slot = pl->slot; rdna4df_imgreg_t g;
    const rdna4x_desc_t *const xd = rdna4x_desc((uint32_t)pl->inst);   // bundle 15: the instance's geometry for an HDMI plan
    const uint32_t gw = xd ? xd->w : RDNA4S.pw, gh = xd ? xd->h : RDNA4S.ph, gp = xd ? xd->pitch_bytes : RDNA4S.pitch;
    VkDeviceSize all = (VkDeviceSize)gp * gh;
    rdna4df_rect_t full = { 0, 0, (int32_t)gw, (int32_t)gh };
    const VkImageLayout srcLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rdna4_tex_to(cmd, t, srcLay);
    if (pl->base >= 0) {
        VkBufferCopy bc = { .srcOffset = 0, .dstOffset = 0, .size = all }; vkCmdCopyBuffer(cmd, RDNA4S.buf[pl->base], RDNA4S.buf[slot], 1, &bc);
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);   // WAW: the region copy must land after the base copy
    }
    if (!rdna4df_img_region(pl->base >= 0 ? pl->rect : full, gw, gh, gp, 4, &g)) return;   // empty partial rectangle: only the base copy (same as the buffer path); full frames were validated by rdna4df_img_ok
    VkBufferImageCopy bic = { .bufferOffset = g.buf_off, .bufferRowLength = g.row_len, .bufferImageHeight = 0, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { (int32_t)g.x, (int32_t)g.y, 0 }, .imageExtent = { g.w, g.h, 1 } };
    vkCmdCopyImageToBuffer(cmd, [t vkImage], srcLay, xd ? RDNA4XI(pl->inst).buf[slot] : RDNA4S.buf[slot], 1, &bic);   // the planned instance's slot buffer
    [t rdna4SetLastWriterWasGfxAttachment:NO];
    atomic_fetch_add(&rdna4s_imgcopies, 1);
}
// Build 16 (P1): the touch of an IOSurface texture `t` by command buffer `cb`: retains it, takes the F3 use count, and does what the aliasing rules (garnet_ioalias.h) demand before the caller's own commands:
//   * a PATH (b) writer that another wrapper of the same surface range touches is copied back NOW (and leaves the end-of-command-buffer write-back list), so the pages are current;
//   * a path (b) toucher whose image is stale (another wrapper wrote since) uploads again, even if it was touched before in this command buffer.
// endPass (may be NULL) is called, once, before the first recorded command: a render encoder ends its Vulkan render pass there (a copy cannot be recorded inside one).
// WindowServer and the kill file /private/tmp/garnet-noioalias keep build 14's rule exactly (upload at the first touch that needs the contents) and only COUNT the cases the rules would have acted on.
// Returns YES when commands were recorded. The caller guarantees [t rdna4IsIOS].
GARNET_INTERNAL BOOL rdna4_ios_touch(RDNA4CommandBuffer *cb, RDNA4Texture *t, BOOL need, BOOL write, void (^endPass)(void)) {
    const BOOL first = [cb rdna4IOFirstTouch:t];
    t = [t rootResource];   // Views share one image: a second first-use upload would overwrite earlier GPU writes.
    const rdna4ia_act d = [cb rdna4IOAlias:t need:need write:write];
    BOOL did = NO;
    if (!rdna4_ioalias_acts()) {
        if (d.flush) atomic_fetch_add(&RDNA4LED.iaWsFlush, 1);
        if (d.reupload) atomic_fetch_add(&RDNA4LED.iaWsReup, 1);
        if (first && need) {
            if ([t rdna4VramSurfCached]) {
                IOSurfaceRef ios = [t rdna4IOSRef];
                if (!rdna4_vs_peek_needs_upload([t rdna4VramSurfId], ios ? IOSurfaceGetSeed(ios) : 0u)) {
                    rdna4_vs_note_upload_skip();
                    return did;
                }
            } else if (rdna4_vs_enabled() && ![t rdna4IOSLinear]) {
                IOSurfaceRef ios = [t rdna4IOSRef];
                if (ios) {
                    if (!write && [t layout] != VK_IMAGE_LAYOUT_UNDEFINED &&
                        !garnet_vs_pathb_should_upload([t rdna4PathBSeedState], IOSurfaceGetSeed(ios))) {
                        rdna4_vs_note_pathb(YES);
                        return did;
                    }
                    if (write) [t rdna4PathBInvalidate];
                }
            }
            if (endPass) endPass(); rdna4_ios_upload(cb, t); did = YES;
        } else if (write && ![t rdna4VramSurfCached] && ![t rdna4IOSLinear]) {
            [t rdna4PathBInvalidate];
        }
        return did;
    }
    if (d.flush) {
        RDNA4Texture *x = [cb rdna4IOTex:d.flush];
        if (x && [x rdna4IsIOS]) {
            if (endPass) endPass();
            [cb rdna4FlushPendingBarrierForAll];
            if (!rdna4_ios_writeback([cb vk], x)) {
                [cb rdna4CBTraceSurface:x use:"writeback-refused"];
                [cb rdna4Fail:@"IOSurface alias write-back destination is read-only"];
                return NO;
            }
            [cb rdna4NoteHostWriteback:x];
            rdna4_full_barrier([cb vk]);       // ... and the transfer write must be visible to whatever the GPU does next with those pages
            [cb rdna4NoteFullBarrier];
            [cb rdna4IOUnwrite:x];             // the end-of-command-buffer write-back must not copy the (now older) image over a later writer
            atomic_fetch_add(&RDNA4LED.iaFlush, 1); did = YES;
        }
    }
    if (d.upload) {
        if (endPass) endPass();
        rdna4_ios_upload(cb, t);
        if (d.reupload) atomic_fetch_add(&RDNA4LED.iaReup, 1);
        did = YES;
    }
    return did;
}
// Call OUTSIDE a render pass. needContents NO = the caller clears the whole texture, so the upload is skipped.
GARNET_INTERNAL void rdna4_ios_usek(RDNA4CommandBuffer *cb, RDNA4Texture *t, BOOL needContents, BOOL write, uint32_t kind) {
    if (![t rdna4IsIOS]) {
        if ([t rdna4DispImgOnly]) {   // P6: a protected display surface has no host copy to upload or write back; it only needs to be retained and recorded as written so the D-copy reads its image
            (void)[cb rdna4IOFirstTouch:t];
            if (needContents) [cb rdna4CBRead:t];
            if (write) { [cb rdna4IOWritten:t]; if (kind) [cb rdna4DispNote:t bits:kind pso:nil]; }
        }
        return;
    }
    (void)rdna4_ios_touch(cb, t, needContents, write, NULL);   // build 16 (P1): the upload / flush decision; was: first touch && needContents -> upload
    if (write && !needContents && [t rdna4VramSurfCached]) {
        IOSurfaceRef ios = [t rdna4IOSRef];
        rdna4_vs_note_full_clear([t rdna4VramSurfId], ios ? IOSurfaceGetSeed(ios) : 0u);
    }
    if (needContents) [cb rdna4CBRead:t];
    if (write) { [cb rdna4IOWritten:t]; if (kind) [cb rdna4DispNote:t bits:kind pso:nil]; }
}

_Static_assert((int)VK_TIMEOUT == RDNA4FW_TIMEOUT, "VK_TIMEOUT == RDNA4FW_TIMEOUT");


@class GarnetASHandle;


GARNET_INTERNAL dispatch_queue_t rdna4_fence_wait_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INTERACTIVE, 0);
        queue = dispatch_queue_create("rdna4.fence-wait", attr);
    });
    return queue;
}

GARNET_INTERNAL int rdna4_fence_wait_slice(void *ctx, uint64_t timeoutNs) {
    rdna4_fence_wait_ctx *w = (rdna4_fence_wait_ctx *)ctx;
    return (int)vkWaitForFences(RDNA4R.dev, 1, &w->fence, VK_TRUE, timeoutNs);
}

GARNET_INTERNAL void rdna4_fence_wait_pending(void *ctx, int slices) {
    const rdna4_fence_wait_ctx *w = (const rdna4_fence_wait_ctx *)ctx;
    const uint64_t now = rdna4_now();
    const uint64_t elapsedMs = now > w->t1 ? (now - w->t1) / 1000000ULL : 0ULL;
    RDNA4LOG_WARN("FENCE PENDING: command buffer %llu has not completed after %llu ms (%d slice(s))",
                  (unsigned long long)w->cbid, (unsigned long long)elapsedMs, slices);
}

typedef struct {
    BOOL earlySchedule;
    BOOL noWsCompletion;
    BOOL wsCompletionAll;
} RDNA4CBKillFlags;

static RDNA4CBKillFlags rdna4_cb_kill_flags(void) {
    static RDNA4CBKillFlags flags;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        flags.earlySchedule = rdna4_sb_access_exists("/private/tmp/garnet-early-schedule");
        flags.noWsCompletion = rdna4_sb_access_exists("/private/tmp/garnet-no-ws-completion");
        flags.wsCompletionAll = rdna4_sb_access_exists("/private/tmp/garnet-ws-completion-all");
    });
    return flags;
}

@interface GarnetFXRetirement : NSObject {
@public
    id owner;
    garnet_fx_submission_t submission;
}
@end

@implementation GarnetFXRetirement
- (void)dealloc {
    if (submission.release) submission.release(submission.context);
}
@end

// Minimal _MTLCommandQueue subclass implementing -device so _MTLCommandBuffer
// init succeeds without allocating Vulkan command pools for Metal 4 recordings.
@interface RDNA4MTL4SuperQueue : _MTLCommandQueue {
    id<MTLDevice> _mtl4Dev;
}
- (instancetype)initWithMetal4Device:(id<MTLDevice>)device;
@end

@implementation RDNA4MTL4SuperQueue
- (instancetype)initWithMetal4Device:(id<MTLDevice>)device {
    id desc = nil;
    if (@available(macOS 15.0, *)) desc = [MTLCommandQueueDescriptor new];
    if (!(self = [super initWithDevice:device descriptor:desc])) return nil;
    _mtl4Dev = device;
    return self;
}
- (id<MTLDevice>)device { return _mtl4Dev; }
@end

@implementation RDNA4CommandBuffer
- (BOOL)rdna4IOFirstTouch:(RDNA4Texture *)t {
    RDNA4Texture *backing = [t rootResource];
    if (backing != t) [self rdna4Retain:t];
    t = backing;
    BOOL first = YES;
    if (_curSegment) {
        if (!_curSegment->touches) _curSegment->touches = [NSMutableArray array];
        first = [_curSegment->touches indexOfObjectIdenticalTo:t] == NSNotFound;
        if (first && [t rdna4VramSurfCached]) {
            const uint64_t vsId = [t rdna4VramSurfId];
            if (vsId) {
                for (RDNA4Texture *prev in _curSegment->touches) {
                    if ([prev rdna4VramSurfCached] && [prev rdna4VramSurfId] == vsId) { first = NO; break; }
                }
            }
        }
        if (first) [_curSegment->touches addObject:t];
    }
    if (!_iot) { _iot = [NSMutableArray array]; _iow = [NSMutableArray array]; }
    if ([_iot indexOfObjectIdenticalTo:t] == NSNotFound) {
        [_iot addObject:t]; [self rdna4Retain:t];
        rdna4_led_latch();
        if ([t rdna4UCSurface]) {   // F3: from the first touch until the command buffer is finished with the GPU the surface is use-counted (rdna4UCRelease); a buffer-backed texture has no surface and no ledger entry
            (void)rdna4uc_take(&_uc, RDNA4LED.ucMode, (void *)[t rdna4UCSurface], rdna4_uc_inc, NULL);
            rdna4_led_touch(t, 1); _ucLive = YES;
        }
        if ([t rdna4VramSurfCached]) {
            const uint64_t vsId = [t rdna4VramSurfId];
            if (vsId) {
                if (!_vsActive) _vsActive = [NSMutableArray array];
                NSNumber *num = @(vsId);
                if ([_vsActive indexOfObject:num] == NSNotFound) {
                    [_vsActive addObject:num];
                    rdna4_vs_cb_begin(vsId);
                }
            }
        }
    }
    return first;
}
- (rdna4ia_act)rdna4IOAlias:(RDNA4Texture *)t need:(BOOL)need write:(BOOL)w {
    t = [t rootResource];
    uint32_t sid = 0; uint64_t off = 0; [t rdna4AliasKey:&sid off:&off];
    return rdna4ia_touch(&_ia, sid, off, (uintptr_t)(__bridge void *)t, [t rdna4IOSLinear] ? 0 : 1, need ? 1 : 0, w ? 1 : 0);
}
- (RDNA4Texture *)rdna4IOTex:(uintptr_t)key { for (RDNA4Texture *x in _iot) if ((uintptr_t)(__bridge void *)x == key) return x; return nil; }
- (void)rdna4IOUnwrite:(RDNA4Texture *)t {
    [_iow removeObjectIdenticalTo:t];
    [_eventDirty removeObjectIdenticalTo:t];
}   // P1: flushed (copied back) mid-command-buffer: a later write-back must not copy the older image over a newer writer
// F3: release each use count once after completion, device loss, or no submission.
// Unresolved submissions remain retained and cannot reach dealloc.
- (void)rdna4VSRelease {
    if (!_vsActive.count) return;
    NSArray<NSNumber *> *ids = [_vsActive copy];
    [_vsActive removeAllObjects];
    for (NSNumber *n in ids) rdna4_vs_cb_end(n.unsignedLongLongValue);
}
- (void)rdna4UCRelease {
    [self rdna4VSRelease];
    if (!_ucLive) return;
    _ucLive = NO;
    rdna4uc_release(&_uc, rdna4_uc_dec, NULL);
    for (RDNA4Texture *t in _iot) if ([t rdna4UCSurface]) rdna4_led_touch(t, -1);
}
- (uint64_t)rdna4TBegin { return _tBeg; }
- (BOOL)rdna4IsFrame { return _frame; }
- (void)rdna4CBTraceSurface:(RDNA4Texture *)texture use:(const char *)use {
    if (!rdna4cbl_on()) return;
    texture = [texture rootResource];
    const BOOL readOnly = [texture rdna4HostReadOnly], display = [texture rdna4IsDisp];
    const MTLPixelFormat pf = [texture pixelFormat];
    const BOOL traceFmt = (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB ||
                           pf == MTLPixelFormatBGR10A2Unorm || pf == MTLPixelFormatRGBA16Float ||
                           pf == MTLPixelFormatBGR10_XR || pf == MTLPixelFormatBGR10_XR_sRGB ||
                           pf == MTLPixelFormatBGRA10_XR || pf == MTLPixelFormatBGRA10_XR_sRGB);
    if ((!readOnly && !display) || !traceFmt) return;
    IOSurfaceRef surface = [texture rdna4UCSurface];
    pthread_mutex_lock(&RDNA4CB.mu);
    rdna4cbl_line_locked("T t=%llu cb=%llu tex=%p base=%p sid=%u disp=%d ro=%d size=%lux%lu pitch=%zu use=%s",
        (unsigned long long)rdna4_now(), (unsigned long long)_cbid, (__bridge void *)texture, (const void *)[texture rdna4IBase],
        surface ? IOSurfaceGetID(surface) : 0, display, readOnly, (unsigned long)texture.width, (unsigned long)texture.height,
        [texture rdna4IOSBytesPerRow], use);
    pthread_mutex_unlock(&RDNA4CB.mu);
}
- (void)rdna4IOWritten:(RDNA4Texture *)t {
    t = [t rootResource];
    [self rdna4CBTraceSurface:t use:"write"];
    // IOSurfaces (both path (a) linear and path (b) copy-back) are imported
    // outside IOAccelerator fence tracking. Do not publish the command buffer as
    // scheduled until its GPU fence and host-visibility barrier complete; a
    // WindowServer, CA Whippet, or CPU capture consumer may read the surface as
    // soon as scheduled is visible. The /private/tmp/garnet-early-schedule kill
    // file restores early scheduling.
    // WindowServer Class 1/2 surfaces resident in OPTIMAL VRAM surface cache stay on
    // the single RDNA4R.q queue (scanout waits on the terminal fence in
    // rdna4DispDone, capture stacks are excluded by garnet_vs_symbol_is_capture,
    // and CPU getBytes/synchronizeResource waits on active_cbs). Skipping
    // deferred didSchedule lets WindowServer overlap CPU encoding of the next
    // pass with GPU execution of the previous one.
    const BOOL wsVram = rdna4_is_ws() && [t rdna4VramSurfCached] && !rdna4_vs_sync_wb_on();
    if ([t rdna4IsIOS] && !wsVram &&
        !rdna4_cb_kill_flags().earlySchedule && !_scheduleAfterPublish) {
        _scheduleAfterPublish = YES;
        RDNA4_ONCE("scheduled publication deferred until IOSurface write completes");
    }
    // rdna4Finish selects the last display write, including a revisit through a view.
    [_iow removeObjectIdenticalTo:t];
    [_iow addObject:t];
    if (!_eventDirty) _eventDirty = [NSMutableArray array];
    if ([_eventDirty indexOfObjectIdenticalTo:t] == NSNotFound) [_eventDirty addObject:t];
    if ([t rdna4IsIOS] && [t rdna4IOSRef]) _ncbw = rdna4cb_addsid(_cbw, _ncbw, RDNA4CB_MAXW, IOSurfaceGetID([t rdna4IOSRef]));
    else if ([t rdna4DispImgOnly]) _ncbw = rdna4cb_addsid(_cbw, _ncbw, RDNA4CB_MAXW, [t rdna4DispSid]);   // P6: the transaction correlation also sees protected display surfaces
}
- (void)rdna4CBRead:(RDNA4Texture *)t {
    [self rdna4CBTraceSurface:t use:"read"];
    IOSurfaceRef surface = [t rdna4IOSRef];
    if (!surface) {
        if (![t rdna4DispImgOnly]) return;
        _ncbr = rdna4cb_addsid(_cbr, _ncbr, RDNA4CB_MAXR, [t rdna4DispSid]);
        RDNA4Texture *root = [t rootResource];
        if (!_curSegment || !(rdna4_is_ws() || rdna4s_testmode()) || [_curSegment->displayImageOverwrites containsObject:root]) return;
        if (!_curSegment->displayImageReads)
            _curSegment->displayImageReads = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
        [_curSegment->displayImageReads addObject:root];
        return;
    }
    const uint32_t sid = IOSurfaceGetID(surface);
    _ncbr = rdna4cb_addsid(_cbr, _ncbr, RDNA4CB_MAXR, sid);
    if (!_curSegment || !(rdna4_is_ws() || rdna4s_testmode()) ||
        _curSegment->displaySourceOverwrites[@(sid)] == [t rootResource]) return;
    if (!_curSegment->displaySourceReads) _curSegment->displaySourceReads = [NSMutableIndexSet indexSet];
    [_curSegment->displaySourceReads addIndex:sid];
}
static void rdna4_commit_stamp_object(NSHashTable *stamped, id o) {
    if (!o || [stamped containsObject:o]) return;
    if ([o respondsToSelector:@selector(rdna4CommitBegin)]) {
        [stamped addObject:o];
        [o rdna4CommitBegin];
    }
    if ([o isKindOfClass:[RDNA4Texture class]]) {
        RDNA4Texture *tx = (RDNA4Texture *)o;
        id root = [tx rootResource];
        if (root && root != o) rdna4_commit_stamp_object(stamped, root);
        id buf = [tx buffer];
        if (buf && buf != o) rdna4_commit_stamp_object(stamped, buf);
    }
}
static inline void rdna4_emit_seg_barrier_plan(VkCommandBuffer cmd, const garnet_seg_barrier_plan_t *p) {
    if (!cmd || !p || !p->emit) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = p->src_access,
        .dstAccessMask = p->dst_access,
    };
    vkCmdPipelineBarrier(cmd, p->src_stage, p->dst_stage, 0, 1, &mb, 0, NULL, 0, NULL);
}
- (void)rdna4CommitStampResources {
    NSHashTable *stamped = [NSHashTable hashTableWithOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPointerPersonality];
    for (id o in _refs) rdna4_commit_stamp_object(stamped, o);
    for (id o in _iot) rdna4_commit_stamp_object(stamped, o);
    for (id o in _residencyHeapResources) rdna4_commit_stamp_object(stamped, o);
    for (id<RDNA4ResidencySnapshotInternal> snap in _residencySnapshots) {
        for (id o in [snap rdna4Allocations]) rdna4_commit_stamp_object(stamped, o);
    }
    for (RDNA4CommandSegment *seg in _segments) {
        for (id o in seg->commandRefs) rdna4_commit_stamp_object(stamped, o);
        for (id o in seg->argumentRefs) rdna4_commit_stamp_object(stamped, o);
    }
    os_unfair_lock_lock(&_commitLock);
    const int prev = atomic_load_explicit(&_commitState, memory_order_relaxed);
    if (prev == 0) {
        _commitStamped = stamped;
        atomic_store_explicit(&_commitState, 1, memory_order_release);
        stamped = nil;
    }
    os_unfair_lock_unlock(&_commitLock);
    for (id o in stamped) [o rdna4CommitEnd];
}
- (void)rdna4CommitTrackLate:(id)o {
    if (!o || ![o respondsToSelector:@selector(rdna4CommitBegin)]) return;
    os_unfair_lock_lock(&_commitLock);
    if (atomic_load_explicit(&_commitState, memory_order_relaxed) == 1 && _commitStamped && ![_commitStamped containsObject:o]) {
        [_commitStamped addObject:o];
        [o rdna4CommitBegin];
    }
    os_unfair_lock_unlock(&_commitLock);
}
- (void)rdna4CommitComplete {
    os_unfair_lock_lock(&_commitLock);
    NSHashTable *stamped = _commitStamped;
    _commitStamped = nil;
    atomic_store_explicit(&_commitState, 2, memory_order_release);
    os_unfair_lock_unlock(&_commitLock);
    for (id o in stamped) [o rdna4CommitEnd];
}
// Stage 0b. -commit is stamped, logged, then handed to Metal's own implementation unchanged.
- (void)commit {
    [self rdna4AttachQueueResidencySnapshots];
    [self rdna4CommitStampResources];
    _tcommit = rdna4_now();
    [self rdna4DisplayCommit];
    if (rdna4cbl_on()) {
        uint64_t tid = 0; pthread_threadid_np(NULL, &tid);
        char w[160], r[256]; rdna4cbl_sids(w, sizeof w, _cbw, _ncbw); rdna4cbl_sids(r, sizeof r, _cbr, _ncbr);
        pthread_mutex_lock(&RDNA4CB.mu);
        rdna4cb_commit(&RDNA4CB.trk, _cbid, (uint64_t)(uintptr_t)(__bridge void *)_nq, _tcommit, _cbw, _ncbw, _cbr, _ncbr);
        rdna4cbl_line_locked("C t=%llu cb=%llu q=%#llx tid=%llu w=%s r=%s", (unsigned long long)_tcommit, (unsigned long long)_cbid, (unsigned long long)(uintptr_t)(__bridge void *)_nq, (unsigned long long)tid, w, r);
        pthread_mutex_unlock(&RDNA4CB.mu);
    }
    [super commit];
}
- (void)commitAndHold { [self commit]; }
- (void)rdna4DisplayCommit {
    pthread_mutex_lock(&RDNA4S.mu);
    BOOL woke = NO;
    BOOL compCommitted = NO;
    for (int i = 0; i < _ndw; i++) {
        if (!_shaderFallback && !(_dw[i].mask & (RDNA4DF_W_DRAW_FINAL | RDNA4DF_W_DRAW_COMP))) continue;
        const uint32_t sid = [_dw[i].t rdna4DispSid];
        if (!sid || _displayCommits[i].sid) continue;
        rdna4dc_commit_add(&RDNA4S.commits, &_displayCommits[i], sid, _tcommit);
        rdna4dc_commit_invalidate(&RDNA4S.sm, sid, _tcommit);
        for (int inst = 1; inst <= 2; inst++) rdna4dc_commit_invalidate(&RDNA4XI(inst).sm, sid, _tcommit);
        if (_dw[i].mask & RDNA4DF_W_DRAW_FINAL)
            rdna4df_hold_adapt_note_final_commit(&RDNA4S.holdAdapt, sid, _tcommit);
        else if (_dw[i].mask & RDNA4DF_W_DRAW_COMP) {
            rdna4df_hold_adapt_note_comp(&RDNA4S.holdAdapt, sid, _tcommit);
            compCommitted = YES;
        }
        woke = YES;
    }
    if (woke) pthread_cond_broadcast(&RDNA4S.holdCond);
    pthread_mutex_unlock(&RDNA4S.mu);
#ifndef GARNET_DISPLAY_LATE_ONLY
    if (compCommitted) rdna4_schedule_kick();
#else
    (void)compCommitted;
#endif
}
- (void)rdna4DisplayUncommit {
    pthread_mutex_lock(&RDNA4S.mu);
    for (int i = 0; i < 4; i++) rdna4dc_commit_remove(&RDNA4S.commits, &_displayCommits[i]);
    pthread_mutex_unlock(&RDNA4S.mu);
}
// WindowServer sends this private selector instead of -commit: its display swap
// follows immediately, so "scheduled" is not enough to make the composited
// surface safe for scanout. Wait for the terminal fence in WindowServer; apps
// keep Metal's normal submit-only contract. The kill file preserves the old
// behaviour for A/B diagnosis without another source change.
- (void)waitUntilScheduled {
    const BOOL wasSync = __atomic_exchange_n(&_syncCommit, YES, __ATOMIC_ACQ_REL);
    if (!wasSync && _nq && rdna4_is_ws() &&
        atomic_load_explicit(&_scheduledDelivered, memory_order_acquire) == 0 &&
        _prepared && _dslot >= 0 && _dcls == RDNA4DF_C_FINAL) {
        rdna4_schedule_kick();
    }
    [super waitUntilScheduled];
}
- (BOOL)commitAndWaitUntilSubmitted {
    const BOOL ws = rdna4_is_ws();
    const RDNA4CBKillFlags kf = ws ? rdna4_cb_kill_flags() : (RDNA4CBKillFlags){0};
    __atomic_store_n(&_syncCommit, YES, __ATOMIC_RELEASE);
    [self commit];
    BOOL scanoutActive = NO;
    if (ws && !kf.noWsCompletion && !kf.wsCompletionAll && [self rdna4IsFrame]) {
        pthread_mutex_lock(&RDNA4S.mu);
        scanoutActive = (RDNA4S.sm.state == RDNA4DF_ACTIVE);
        pthread_mutex_unlock(&RDNA4S.mu);
    }
    if (garnet_qp_ws_needs_completion_wait(ws ? 1 : 0, kf.noWsCompletion ? 1 : 0,
                                           kf.wsCompletionAll ? 1 : 0, [self rdna4IsFrame] ? 1 : 0,
                                           scanoutActive ? 1 : 0, _dlate ? 1 : 0)) {
        RDNA4_ONCE("WindowServer commitAndWaitUntilSubmitted: waiting for GPU completion on display frames");
        // A display frame's completion wait is on WindowServer's frame path: when it
        // takes long, the picture on the monitor stops changing for exactly that long.
        // Log it (and how long) so a frozen screen is attributed to this wait instead
        // of being guessed at from missing presents.
        const uint64_t tw = rdna4_now();
        [self waitUntilCompleted];
        const uint64_t waited = rdna4_now() - tw;
        if (waited > 500000000ull) RDNA4LOG_WARN("FRAME WAIT STALL: WindowServer waited %.1f ms for command buffer %llu (%lu segment(s), status %lu): the display shows the previous frame until it returns",
                                                 (double)waited / 1e6, (unsigned long long)_cbid, (unsigned long)_segments.count,
                                                 (unsigned long)[self status]);
    } else {
        if (ws && scanoutActive && !kf.noWsCompletion)
            RDNA4_ONCE("WindowServer commitAndWaitUntilSubmitted: active scanout flip owns presentation; pipelining via waitUntilScheduled");
        else if (ws && kf.noWsCompletion)
            RDNA4_ONCE("WindowServer commitAndWaitUntilSubmitted: completion wait disabled");
        [self waitUntilScheduled];
    }
    return [self status] != MTLCommandBufferStatusError;
}
- (void)rdna4CBSubmit:(uint64_t)tq {
    if (!rdna4cbl_on()) return;
    rdna4cb_inv_t inv[RDNA4CB_MAXINV]; uint64_t sq = 0, tid = 0; pthread_threadid_np(NULL, &tid);
    char w[160], r[256]; rdna4cbl_sids(w, sizeof w, _cbw, _ncbw); rdna4cbl_sids(r, sizeof r, _cbr, _ncbr);
    uint64_t t = rdna4_now(), q = (uint64_t)(uintptr_t)(__bridge void *)_nq;
    pthread_mutex_lock(&RDNA4CB.mu);
    uint32_t n = rdna4cb_submit(&RDNA4CB.trk, _cbid, q, t, _cbw, _ncbw, _cbr, _ncbr, inv, RDNA4CB_MAXINV, &sq);
    rdna4cba_submit(&RDNA4CB.activity);
    rdna4cbl_line_locked("S t=%llu tq=%llu cb=%llu q=%#llx tid=%llu sub=%llu dseq=%llu cmt=%llu cls=%s disp=%u slot=%d w=%s r=%s inv=%u", (unsigned long long)t, (unsigned long long)tq, (unsigned long long)_cbid, (unsigned long long)q,
        (unsigned long long)tid, (unsigned long long)sq, (unsigned long long)_dseq, (unsigned long long)_tcommit, _cbcls ? rdna4df_cls_name[_cbcls - 1] : "-", _cbdsid, _dslot, w, r, n);
    for (uint32_t i = 0; i < n && i < RDNA4CB_MAXINV && RDNA4CB.inv_logged < RDNA4_CBLOG_INV_LOGGED; i++) {
        RDNA4CB.inv_logged++;
        rdna4cbl_line_locked("I t=%llu rd_cb=%llu rd_q=%#llx rd_sub=%llu sid=%u wr_cb=%llu wr_q=%#llx wr_commit=%llu", (unsigned long long)t, (unsigned long long)inv[i].reader_id, (unsigned long long)inv[i].reader_queue,
            (unsigned long long)inv[i].reader_sub, inv[i].sid, (unsigned long long)inv[i].writer_id, (unsigned long long)inv[i].writer_queue, (unsigned long long)inv[i].writer_commit);
        RDNA4LOG_WARN("cblog: INVERSION #%llu: cb %llu (queue %#llx, submit #%llu) reads IOSurface %u whose writer cb %llu (queue %#llx, committed earlier) is not yet submitted", (unsigned long long)RDNA4CB.inv_logged,
            (unsigned long long)inv[i].reader_id, (unsigned long long)inv[i].reader_queue, (unsigned long long)inv[i].reader_sub, inv[i].sid, (unsigned long long)inv[i].writer_id, (unsigned long long)inv[i].writer_queue);
    }
    pthread_mutex_unlock(&RDNA4CB.mu);
}
- (void)rdna4CBDropWithError:(NSError *)error fault:(VkResult)fault {
    if (!rdna4cbl_on()) return;
    const char *phase = error && error == _encErr ? "encode" : "pre-submit";
    pthread_mutex_lock(&RDNA4CB.mu);
    rdna4cb_drop(&RDNA4CB.trk, _cbid);
    rdna4cba_result(&RDNA4CB.activity, 0);
    rdna4cbl_line_locked("D t=%llu cb=%llu phase=%s code=%ld vk=%d", (unsigned long long)rdna4_now(),
        (unsigned long long)_cbid, phase, (long)error.code, (int)fault);
    pthread_mutex_unlock(&RDNA4CB.mu);
}
- (void)rdna4CBFence:(int)vkr {
    if (!rdna4cbl_on()) return;
    pthread_mutex_lock(&RDNA4CB.mu);
    rdna4cba_result(&RDNA4CB.activity, vkr == VK_SUCCESS);
    rdna4cbl_line_locked("F t=%llu cb=%llu q=%#llx vk=%d", (unsigned long long)rdna4_now(), (unsigned long long)_cbid, (unsigned long long)(uintptr_t)(__bridge void *)_nq, vkr);
    pthread_mutex_unlock(&RDNA4CB.mu);
}
// native #12 P1: records HOW a display surface is written by this command buffer (OR-ed bits per surface; the pipeline names of every draw, deduplicated).
- (void)rdna4NoteShaderFallback { _shaderFallback = YES; }
- (void)rdna4DispNote:(RDNA4Texture *)t bits:(uint32_t)bits pso:(RDNA4RenderPipelineState *)p {
    t = [t rootResource];
    if (![t rdna4IsDisp]) return;
    int k = -1; for (int i = 0; i < _ndw; i++) if (_dw[i].t == t) { k = i; break; }
    if (k < 0) { if (_ndw >= 4) return; k = _ndw++; _dw[k].t = t; _dw[k].mask = 0; _dw[k].lastpso = NULL; _dw[k].fns[0] = 0; memset(&_dw[k].wr, 0, sizeof _dw[k].wr); }
    _dw[k].mask |= bits;
    if (bits & RDNA4DF_W_CLEAR) rdna4df_dmg_set_full(&_dw[k].wr.all);   // a clear load wrote the whole surface (for D2 it counts only when a presentable draw follows in the same pass: see rdna4DispDraw)
    if (bits & (RDNA4DF_W_BLIT | RDNA4DF_W_COMPUTE)) { rdna4df_dmg_set_full(&_dw[k].wr.all); rdna4df_dmg_set_full(&_dw[k].wr.pres); }   // unknown extent: the whole surface
    if (p && _dw[k].lastpso != (__bridge const void *)p) {
        _dw[k].lastpso = (__bridge const void *)p;
        if (RDNA4DO.on && atomic_load(&rdna4_dw_logged) >= 20) return;   // P5b: fns is only ever printed by the first 20 "scanout: display write" lines; nothing else reads it
        char one[140]; snprintf(one, sizeof one, "%s/%s ", [p rdna4VName], [p rdna4FName]);
        if (!strstr(_dw[k].fns, one) && strlen(_dw[k].fns) + strlen(one) < sizeof _dw[k].fns) strlcat(_dw[k].fns, one, sizeof _dw[k].fns);
    }
}
// native #12 D1: one draw on display surface t. `all` collects every draw (statistics); `pres` only the presentable ones (GPUPass, SkyLight composite; never ColorFill) plus, for the first such draw
// of a pass whose load action was Clear, the whole surface. The first presentable draw's first sampled IOSurface texture is the "source" (what GPUPass reads).
- (void)rdna4DispDraw:(RDNA4Texture *)t bits:(uint32_t)bits rect:(rdna4df_rect_t)r w:(uint32_t)w h:(uint32_t)h clear:(BOOL)clr src:(RDNA4Texture *)src vp:(MTLViewport)vp sc:(MTLScissorRect)sc {
    t = [t rootResource]; src = [src rootResource];
    int k = -1; for (int i = 0; i < _ndw; i++) if (_dw[i].t == t) { k = i; break; }
    if (k < 0) return;
    rdna4df_wr_t *wr = &_dw[k].wr;
    rdna4df_dmg_add_draw(&wr->all, r, w, h);
    if (!wr->vp_set) { wr->vp_set = 1; wr->vp[0] = vp.originX; wr->vp[1] = vp.originY; wr->vp[2] = vp.width; wr->vp[3] = vp.height; wr->sc[0] = (int64_t)sc.x; wr->sc[1] = (int64_t)sc.y; wr->sc[2] = (int64_t)sc.width; wr->sc[3] = (int64_t)sc.height; }
    if (bits & (RDNA4DF_W_DRAW_FINAL | RDNA4DF_W_DRAW_COMP)) {
        rdna4df_dmg_add_draw(&wr->pres, r, w, h);
        if (clr) rdna4df_dmg_set_full(&wr->pres);
        if (!wr->src_kind && src && [src rdna4IOSRef]) {
            uint32_t a = IOSurfaceGetID([src rdna4IOSRef]), b = [t rdna4IOSRef] ? IOSurfaceGetID([t rdna4IOSRef]) : 0;
            wr->src_sid = a; wr->src_w = (uint32_t)src.width; wr->src_h = (uint32_t)src.height;
            wr->src_kind = a == b ? 3 : [src rdna4IsDisp] ? 2 : 1;
        }
    }
}
- (instancetype)initWithQueue:(id)q retainedReferences:(BOOL)r {
    self = [super initWithQueue:q retainedReferences:r];
    if (!self) return nil;
    pthread_mutex_init(&_smu, NULL);
    _commitLock = OS_UNFAIR_LOCK_INIT;
    _cbid = atomic_fetch_add(&rdna4cb_ids, 1) + 1; rdna4cbl_start();
    _dslot = -1; _nq = q; _refs = [NSMutableArray array];
    _residencySnapshots = [NSMutableArray array];
    _residencyHeapResources = [NSMutableSet set];
    _segments = [NSMutableArray array];
    NSError *segmentError = nil;
    if (![self rdna4OpenSegment:&segmentError]) {
        RDNA4LOG_ERR("command buffer segment allocation failed: %s", segmentError.localizedDescription.UTF8String);
        return nil;
    }
    _tBeg = rdna4_now();
    _pser = rdna4_fence_open();   // P1: fence-gated pool/backing reuse; unconditional for heap retirement when the pool is OFF
    if (!_pser) {
        RDNA4LOG_ERR("command buffer refused: GPU retirement timeline is unavailable (allocation failure)");
        return nil;
    }
    RDNA4LOGR("RDNA4CommandBuffer %p: vk %p begun", (__bridge void *)self, (void *)_vk);
    return self;
}
- (instancetype)initWithMetal4Device:(id<MTLDevice>)device command:(VkCommandBuffer)command {
    // _MTLCommandBuffer asserts a non-nil queue implementing -device; avoid Vulkan pool overhead.
    id superQueue = [[RDNA4MTL4SuperQueue alloc] initWithMetal4Device:device];
    if (!superQueue || !(self = [super initWithQueue:superQueue retainedReferences:YES])) return nil;
    pthread_mutex_init(&_smu, NULL);
    _commitLock = OS_UNFAIR_LOCK_INIT;
    _cbid = atomic_fetch_add(&rdna4cb_ids, 1) + 1;
    _dslot = -1;
    _mtl4Device = device;
    _vk = command;
    _native.blocked = true;
    _curSegment = [RDNA4CommandSegment new];
    _curSegment->vk = command;
    _segments = [NSMutableArray arrayWithObject:_curSegment];
    _refs = [NSMutableArray array];
    _residencySnapshots = [NSMutableArray array];
    _residencyHeapResources = [NSMutableSet set];
    _segmentSerial = 1;
    _pser = rdna4_fence_open();
    return _pser ? self : nil;
}
- (BOOL)rdna4NeedsMetal4LinearInit {
    return rdna4_linear_init_scratch_length(_curSegment) != 0;
}
- (BOOL)rdna4FinishMetal4RecordingWithLinearInit:(VkCommandBuffer)linearInit {
    _ended = YES;
    if (_encErr) return NO;
    const NSUInteger scratchLength = rdna4_linear_init_scratch_length(_curSegment);
    if (scratchLength) {
        NSError *initErr = nil;
        RDNA4Buffer *saved = linearInit ? [[RDNA4Buffer alloc] initWithDevice:[self device] length:scratchLength
            options:MTLResourceStorageModePrivate | RDNA4_OPT_NOZERO error:&initErr] : nil;
        if (!saved || !rdna4_record_linear_images(linearInit, _curSegment, saved, &initErr)) {
            [self rdna4Fail:initErr.localizedDescription ?: @"Metal 4 linear IOSurface initialization failed"];
            return NO;
        }
        [_curSegment->commandRefs addObject:saved];
        _curSegment->linearInit = linearInit;
    }
    [self rdna4FlushEventWrites:_vk];
    if (_encErr) return NO;
    rdna4_full_barrier(_vk);
    NSError *error = nil;
    if (!rdna4_argument_summary_owners_encode(_curSegment->argumentIntents, _vk,
            &_curSegment->argumentSummaryAttempts, &error)) {
        [self rdna4Fail:error.localizedDescription ?: @"Metal 4 argument summary encoding failed"];
        return NO;
    }
    rdna4_host_visibility_barrier(_vk);
    _curSegment->ended = YES;
    return YES;
}
- (void)rdna4CollectMetal4SurfaceIDs:(NSMutableSet<NSNumber *> *)surfaceIDs {
    for (RDNA4Texture *texture in _iot) {
        IOSurfaceRef surface = [texture rdna4UCSurface];
        if (surface) [surfaceIDs addObject:@((uint32_t)IOSurfaceGetID(surface))];
    }
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    if (!_mtl4Device) {
        [super addScheduledHandler:block];
        return;
    }
    pthread_mutex_lock(&_smu);
    if (!_mtl4ScheduledHandlers) _mtl4ScheduledHandlers = [NSMutableArray array];
    [_mtl4ScheduledHandlers addObject:[block copy]];
    pthread_mutex_unlock(&_smu);
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    if (!_mtl4Device) {
        [super addCompletedHandler:block];
        return;
    }
    pthread_mutex_lock(&_smu);
    if (!_mtl4CompletedHandlers) _mtl4CompletedHandlers = [NSMutableArray array];
    [_mtl4CompletedHandlers addObject:[block copy]];
    pthread_mutex_unlock(&_smu);
}
- (void)rdna4DrainMetal4Handlers:(BOOL)completed {
    NSArray<MTLCommandBufferHandler> *handlers = nil;
    pthread_mutex_lock(&_smu);
    NSMutableArray<MTLCommandBufferHandler> *list = completed ? _mtl4CompletedHandlers : _mtl4ScheduledHandlers;
    if (list.count) {
        handlers = [list copy];
        [list removeAllObjects];
    }
    pthread_mutex_unlock(&_smu);
    for (MTLCommandBufferHandler handler in handlers)
        handler((id<MTLCommandBuffer>)self);
}
- (void)rdna4PublishMetal4Submission:(uint64_t)epoch {
    [self rdna4CommitStampResources];
    _submitAttempted = YES;
    _curSegment->submitted = YES;
    _curSegment->argumentSubmissionEpoch = epoch;
    if (_curSegment->linearInit) {
        for (RDNA4Texture *texture in _curSegment->touches)
            if ([texture rdna4IOSLinearNeedsInit]) [texture rdna4IOSLinearDidSubmit];
    }
    for (id intent in _curSegment->argumentIntents) rdna4_argument_sampler_submit(intent, epoch);
    [self rdna4DrainMetal4Handlers:NO];
}
- (void)rdna4RetireMetal4Recording {
    _curSegment->vk = _vk = VK_NULL_HANDLE;
    _curSegment->linearInit = VK_NULL_HANDLE;
    _curSegment->done = YES;
    [self rdna4DrainMetal4Handlers:YES];
    [self rdna4SignalSegment:_curSegment];
    [self rdna4PoolDone];
}
- (NSArray<RDNA4FenceCheckpoint *> *)rdna4Metal4FenceUpdates {
    return _curSegment ? [_curSegment->fenceUpdates copy] : @[];
}
- (NSArray<RDNA4FenceCheckpoint *> *)rdna4Metal4FenceWaits {
    return _curSegment ? [_curSegment->fenceWaits copy] : @[];
}
- (void)rdna4FailMetal4FenceUpdates:(VkResult)fault {
    [self rdna4DrainMetal4Handlers:YES];
    [self rdna4FailPendingFenceUpdates:fault];
}
- (void)rdna4AttachLogState:(RDNA4LogState *)logState {
    if (!logState || _logState) return;
    _logState = logState;
    _logRingBuf = [logState rdna4AcquireRingBuffer];
    _logRingOwned = (_logRingBuf != nil);
    if (_logRingBuf) _logDicts = [NSMutableArray array];
}
- (void)rdna4AttachSharedLogState:(RDNA4LogState *)logState
                       ringBuffer:(RDNA4Buffer *)ringBuf
                     dictionaries:(NSMutableArray<RDNA4LogDictionary *> *)dicts {
    _logState = logState;
    _logRingBuf = ringBuf;
    _logRingOwned = NO;
    _logDicts = dicts;
}
- (uint64_t)rdna4LogBufferAddress {
    if (!_logRingBuf) return 0ull;
    [self rdna4RetainEncoded:_logRingBuf];
    return [_logRingBuf gpuAddress];
}
- (void)rdna4RecordLogDictionary:(RDNA4LogDictionary *)dict {
    if (!dict || !_logDicts) return;
    if (![_logDicts containsObject:dict]) [_logDicts addObject:dict];
}
- (void)rdna4DrainLogState {
    if (!_logRingOwned || !_logState || !_logRingBuf) return;
    RDNA4LogState *ls = _logState;
    RDNA4Buffer *ring = _logRingBuf;
    NSArray<RDNA4LogDictionary *> *dicts = _logDicts;
    _logRingOwned = NO;
    _logRingBuf = nil;
    _logDicts = nil;
    [ls rdna4FinishRingBuffer:ring drain:YES dictionaries:dicts];
}
- (void)rdna4ReleaseLogState {
    if (!_logRingOwned || !_logState || !_logRingBuf) return;
    RDNA4LogState *ls = _logState;
    RDNA4Buffer *ring = _logRingBuf;
    _logRingOwned = NO;
    _logRingBuf = nil;
    _logDicts = nil;
    [ls rdna4FinishRingBuffer:ring drain:NO dictionaries:nil];
}
- (void)dealloc {
    [_mtl4ScheduledHandlers removeAllObjects];
    [_mtl4CompletedHandlers removeAllObjects];
    [self rdna4ReleaseLogState];
    [self rdna4CommitComplete];
    [self rdna4DisplayUncommit];
    [self rdna4ClearHostActions];
    if (!_submitAttempted) [self rdna4CancelUnsubmittedArgumentIntents];
    [self rdna4FailPendingFenceUpdates:VK_ERROR_UNKNOWN];
    [self rdna4UCRelease]; rdna4uc_free(&_uc); rdna4ia_destroy(&_ia);   // build 16
    free(_native.ops);
    for (uint32_t j = 0; j < _noj; j++) free(_oj[j].o); free(_oj);   // build 18 (P2): bookkeeping of passes that never resolved
    if (RDNA4R.ok) {
        if (_pser && !_fence && !_submitAttempted) rdna4_fence_close(_pser);   // P1: never submitted (a submitted one is closed by its completion block; a hung one stays open)
        for (RDNA4CommandSegment *segment in _segments)
            for (NSValue *v in segment->descriptorPools) {
                VkDescriptorPool dp_ = (VkDescriptorPool)v.pointerValue;
                if (!(RDNA4P.on && rdna4_dp_give(dp_)))
                    vkDestroyDescriptorPool(RDNA4R.dev, dp_, NULL);
            }
        for (NSValue *v in _qpools) vkDestroyQueryPool(RDNA4R.dev, (VkQueryPool)v.pointerValue, NULL);   // build 18 (P2)
        if (_dslot >= 0) { int s = _dslot; _dslot = -1; rdna4s_complete(_dinst, s, VK_ERROR_UNKNOWN, 0, 0, NULL, 0, 0); }   // never presented
        for (RDNA4CommandSegment *segment in _segments) {
            if (!segment->fence) continue;
            if ((!segment->submitted || segment->done) && !segment->retirementUnknown)
                rdna4_fence_give(segment->fence);
            else
                vkDestroyFence(RDNA4R.dev, segment->fence, NULL);
            segment->fence = VK_NULL_HANDLE;
        }
        if (_segments.count && _nq) {
            VkCommandBuffer *commands = calloc(_segments.count, 4 * sizeof *commands);
            VkCommandBuffer *compCommands = calloc(_segments.count, 3 * sizeof *compCommands);
            if (commands && compCommands) {
                uint32_t count = 0, compCount = 0;
                for (RDNA4CommandSegment *segment in _segments) {
                    const BOOL reusable = (!segment->submitted || segment->done) && !segment->retirementUnknown;
                    if (segment->isComputeQueue) {
                        if (segment->vk) {
                            if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveComputeCmdBuf:segment->vk];
                            else compCommands[compCount++] = segment->vk;
                        }
                        if (segment->managedInit) {
                            if (segment->managedInitIsGfx) {
                                if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveCmdBuf:segment->managedInit];
                                else commands[count++] = segment->managedInit;
                            } else {
                                if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveComputeCmdBuf:segment->managedInit];
                                else compCommands[compCount++] = segment->managedInit;
                            }
                        }
                        if (segment->linearInit) {
                            if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveComputeCmdBuf:segment->linearInit];
                            else compCommands[compCount++] = segment->linearInit;
                        }
                    } else {
                        if (segment->vk) {
                            if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveCmdBuf:segment->vk];
                            else commands[count++] = segment->vk;
                        }
                        if (segment->managedInit) {
                            if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveCmdBuf:segment->managedInit];
                            else commands[count++] = segment->managedInit;
                        }
                        if (segment->linearInit) {
                            if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveCmdBuf:segment->linearInit];
                            else commands[count++] = segment->linearInit;
                        }
                    }
                    if (segment->dispCopyVk) {
                        if (reusable && rdna4_cmd_pool_active()) [_nq rdna4GiveCmdBuf:segment->dispCopyVk];
                        else commands[count++] = segment->dispCopyVk;
                    }
                }
                if (count) {
                    rdna4_qlock();
                    vkFreeCommandBuffers(RDNA4R.dev, [_nq pool], count, commands);
                    pthread_mutex_unlock(&RDNA4R.qlock);
                }
                if (compCount && [_nq computePool]) {
                    rdna4_compute_qlock();
                    vkFreeCommandBuffers(RDNA4R.dev, [_nq computePool], compCount, compCommands);
                    pthread_mutex_unlock(&RDNA4R.computeQlock);
                }
            }
            free(commands);
            free(compCommands);
        }
    }
    [self rdna4VSRelease];
    free(_renderScratch);
    _renderScratch = NULL;
    [_reusableBindings clear];
    _reusableBindings = nil;
    for (RDNA4CommandSegment *segment in _segments) {
        segment->dispCopyPending = NO;
        segment->dispCopyTex = nil;
    }
    pthread_mutex_destroy(&_smu);
}
RDNA4_DNR(RDNA4CommandBuffer)
- (BOOL)rdna4OpenSegment:(NSError **)err {
    if (_mtl4Device) {
        if (err) *err = rdna4_err(55, @"Metal 4 recording cannot allocate a second command segment");
        return NO;
    }
    VkCommandBuffer vk = VK_NULL_HANDLE;
    if (_nq) {
        vk = [_nq rdna4TakeCmdBuf:err];
    } else {
        VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = VK_NULL_HANDLE, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        rdna4_qlock();
        VkResult ar = vkAllocateCommandBuffers(RDNA4R.dev, &ai, &vk);
        pthread_mutex_unlock(&RDNA4R.qlock);
        if (ar != VK_SUCCESS) {
            if (err) *err = rdna4_err(55, [NSString stringWithFormat:@"vkAllocateCommandBuffers(segment) = %d", ar]);
            return NO;
        }
    }
    if (!vk) return NO;
    RDNA4CommandSegment *segment = [RDNA4CommandSegment new];
    segment->vk = vk;
    [_segments addObject:segment];
    _curSegment = segment; _vk = vk;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VkResult r = vkBeginCommandBuffer(vk, &bi);
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(55, [NSString stringWithFormat:@"vkBeginCommandBuffer(segment) = %d", r]);
        return NO;
    }
    /*
     * A descriptor pool cannot be shared across command buffers while either
     * one can be in flight. The previous segment keeps its pools until its
     * fence; this segment starts with a fresh allocation pool.
     */
    _pool = VK_NULL_HANDLE;
    rdna4dc_cb_reset_segment(&_dcCache);
    ++_segmentSerial;
    if (!_segmentSerial) ++_segmentSerial;
    return YES;
}

- (BOOL)rdna4EndCurrentSegment:(NSError **)err {
    if (!_curSegment || _curSegment->ended) return YES;
    BOOL signals = _curSegment->signals.count != 0;
    BOOL writes = _eventDirty.count != 0;
    [self rdna4FlushEventWrites:_curSegment->vk];
    if (_encErr) { if (err) *err = _encErr; return NO; }
    [self rdna4FlushPendingBarrierForSegmentEnd:_curSegment];
    if (!rdna4_argument_summary_owners_encode(_curSegment->argumentIntents,
            _curSegment->vk, &_curSegment->argumentSummaryAttempts, err)) {
        if (!_encErr) _encErr = err && *err ? *err :
            rdna4_err(68, @"Private argument summary encoding failed");
        return NO;
    }
    if (_curSegment->argumentSummaryAttempts.count) _native.blocked = true;
    if (signals || writes) rdna4_host_visibility_barrier(_curSegment->vk);
    VkResult r = vkEndCommandBuffer(_curSegment->vk);
    _curSegment->ended = YES;
    if (r == VK_SUCCESS) {
        // A segment is a host-coherence boundary. Its alias state cannot outlive the
        // write-back above: the next segment starts from the current surface pages.
        rdna4ia_destroy(&_ia);
        rdna4ia_init(&_ia);
        return YES;
    }
    NSError *endError = rdna4_err(55, [NSString stringWithFormat:@"vkEndCommandBuffer(segment) = %d", r]);
    if (!_encErr) _encErr = endError;
    if (err) *err = endError;
    return NO;
}

- (BOOL)rdna4CurrentSegmentIsCompute {
    return _curSegment != nil && _curSegment->isComputeQueue;
}
- (BOOL)rdna4TrySwitchToComputeQueue {
    if (!RDNA4R.asyncComputeOn || !_nq || _ended || _encErr || !_curSegment) return NO;
    if ([_nq respondsToSelector:@selector(rdna4QueuePrefersGfx)] && [_nq rdna4QueuePrefersGfx]) return NO;
    if (![_nq respondsToSelector:@selector(rdna4OrderSemaphore)] || [_nq rdna4OrderSemaphore] == VK_NULL_HANDLE) return NO;
    const int syncItems = (_curSegment->waits.count || _curSegment->signals.count ||
                           _curSegment->fenceWaits.count || _curSegment->fenceUpdates.count) ? 1 : 0;
    if (!garnet_async_compute_can_switch_segment(
            RDNA4R.asyncComputeOn ? 1 : 0, rdna4_is_ws() ? 1 : 0,
            (uint32_t)_segments.count, _curSegment->ended ? 1 : 0,
            _curSegment->isComputeQueue ? 1 : 0, _curSegment->hasWork ? 1 : 0,
            _hasEvents ? 1 : 0, syncItems,
            _curSegment->argumentIntents.count ? 1 : 0,
            _curSegment->touches.count ? 1 : 0,
            _curSegment->hostOnly ? 1 : 0))
        return NO;
    NSError *err = nil;
    VkCommandBuffer compVk = [_nq rdna4TakeComputeCmdBuf:&err];
    if (!compVk) return NO;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (vkBeginCommandBuffer(compVk, &bi) != VK_SUCCESS) {
        [_nq rdna4GiveComputeCmdBuf:compVk];
        return NO;
    }
    VkCommandBuffer oldGfx = _curSegment->vk;
    (void)vkEndCommandBuffer(oldGfx);
    [_nq rdna4GiveCmdBuf:oldGfx];
    _curSegment->vk = compVk;
    _vk = compVk;
    _curSegment->isComputeQueue = YES;
    _native.blocked = true;
    ++_segmentSerial;
    if (!_segmentSerial) ++_segmentSerial;
    return YES;
}
- (void)rdna4PrepareBlitSegment {
    const int curComp = [self rdna4CurrentSegmentIsCompute] ? 1 : 0;
    const int lastComp = (_nq && [_nq respondsToSelector:@selector(rdna4OrderLastWasCompute)] &&
                          [_nq rdna4OrderLastWasCompute]) ? 1 : 0;
    const int prefGfx = (_nq && [_nq respondsToSelector:@selector(rdna4QueuePrefersGfx)] &&
                         [_nq rdna4QueuePrefersGfx]) ? 1 : 0;
    if (garnet_async_compute_blit_try_compute(curComp, lastComp, prefGfx)) {
        (void)[self rdna4TrySwitchToComputeQueue];
    }
}
- (void)rdna4EnsureGfxSegment {
    if (_nq && [_nq respondsToSelector:@selector(rdna4MarkQueueUsedGfx)]) [_nq rdna4MarkQueueUsedGfx];
    if (!_curSegment || !_curSegment->isComputeQueue || _curSegment->ended || _ended || _encErr) return;
    const BOOL pristine = !_curSegment->hasWork && !_curSegment->waits.count && !_curSegment->signals.count &&
                          !_curSegment->fenceWaits.count && !_curSegment->fenceUpdates.count &&
                          !_curSegment->argumentIntents.count && !_curSegment->touches.count;
    NSError *error = nil;
    if (pristine && _nq) {
        VkCommandBuffer gfxVk = [_nq rdna4TakeCmdBuf:&error];
        if (gfxVk) {
            VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
            if (vkBeginCommandBuffer(gfxVk, &bi) == VK_SUCCESS) {
                VkCommandBuffer oldComp = _curSegment->vk;
                (void)vkEndCommandBuffer(oldComp);
                [_nq rdna4GiveComputeCmdBuf:oldComp];
                _curSegment->vk = gfxVk;
                _vk = gfxVk;
                _curSegment->isComputeQueue = NO;
                ++_segmentSerial;
                if (!_segmentSerial) ++_segmentSerial;
                return;
            }
            [_nq rdna4GiveCmdBuf:gfxVk];
        }
    }
    if (![self rdna4EndCurrentSegment:&error] || ![self rdna4OpenSegment:&error])
        [self rdna4Fail:error.localizedDescription ?: @"cannot switch from compute segment to graphics segment"];
}

- (BOOL)rdna4HasArgumentWrites {
    return _curSegment && !_curSegment->ended &&
        rdna4_argument_summary_owners_needed(_curSegment->argumentIntents);
}
- (void)rdna4ArgumentCheckpoint {
    if (_encErr || ![self rdna4HasArgumentWrites]) return;
    if (_mtl4Device) {
        [self rdna4Fail:@"Metal 4 recording cannot split an argument checkpoint"];
        return;
    }
    NSError *error = nil;
    // A segment boundary allows retirement before a later event-blocked writer.
    // Recording never submits or waits for a producer here.
    _hasEvents = YES;
    _native.blocked = true;
    if (![self rdna4EndCurrentSegment:&error] || ![self rdna4OpenSegment:&error])
        [self rdna4Fail:error.localizedDescription ?: @"argument checkpoint failed"];
}

- (BOOL)rdna4EncodeOrderedHostAction:(BOOL (^)(NSError **))action error:(NSError **)error {
    if (_mtl4Device) {
        [self rdna4Fail:@"Metal 4 recording cannot run ordered host actions"];
        if (error) *error = _encErr;
        return NO;
    }
    if (_ended || _prepared || !_curSegment || _curSegment->ended) {
        NSError *failure = rdna4_err(66, @"ordered host action encoded after command-buffer encoding ended");
        if (error) *error = failure;
        [self rdna4Fail:failure.localizedDescription];
        return NO;
    }
    if (!action) {
        NSError *failure = rdna4_err(66, @"ordered host action block is nil");
        if (error) *error = failure;
        [self rdna4Fail:failure.localizedDescription];
        return NO;
    }
    if (_encErr) {
        if (error) *error = _encErr;
        return NO;
    }

    // This is a scheduling barrier even when the preceding Vulkan segment is empty:
    // the action must not run through the whole-command-buffer native fast path.
    _hasEvents = YES;
    _native.blocked = true;
    NSError *segmentError = nil;
    if (![self rdna4EndCurrentSegment:&segmentError]) {
        if (error) *error = segmentError;
        [self rdna4Fail:(segmentError.localizedDescription ?: @"cannot end segment before ordered host action")];
        return NO;
    }

    RDNA4CommandSegment *host = nil;
    @try {
        host = [RDNA4CommandSegment new];
        host->hostOnly = YES;
        host->ended = YES;
        host->hasWork = YES;
        host->hostAction = [action copy];
    } @catch (NSException *exception) {
        NSError *failure = rdna4_err(66, [NSString stringWithFormat:@"ordered host action allocation failed: %@",
                                         exception.reason ?: @"out of memory"]);
        if (error) *error = failure;
        [self rdna4Fail:failure.localizedDescription];
        return NO;
    }
    @try {
        [_segments addObject:host];
    } @catch (NSException *exception) {
        NSError *failure = rdna4_err(66, [NSString stringWithFormat:@"ordered host action enqueue failed: %@",
                                         exception.reason ?: @"out of memory"]);
        if (error) *error = failure;
        [self rdna4Fail:failure.localizedDescription];
        return NO;
    }

    if (![self rdna4OpenSegment:&segmentError]) {
        if (error) *error = segmentError;
        [self rdna4Fail:(segmentError.localizedDescription ?: @"cannot open segment after ordered host action")];
        return NO;
    }
    return YES;
}

- (void)rdna4ClearHostActions {
    for (RDNA4CommandSegment *segment in _segments)
        if (segment->hostOnly) segment->hostAction = nil;
}

- (void)rdna4NoteHostWriteback:(RDNA4Texture *)texture {
    if (!_curSegment) return;
    if (![texture rdna4IsIOS]) {
        if (![texture rdna4DispImgOnly] || !(rdna4_is_ws() || rdna4s_testmode())) return;
        if (!_curSegment->displayImageWrites)
            _curSegment->displayImageWrites = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
        [_curSegment->displayImageWrites addObject:[texture rootResource]];
        return;
    }
    if ([texture rdna4IOSLinear]) _curSegment->hostLinearWrites++;
    else _curSegment->hostWritebackCopies++;
    IOSurfaceRef surface = [texture rdna4IOSRef];
    if (!surface || !([texture rdna4IsDisp] || rdna4_is_ws() || rdna4s_testmode())) return;
    if (!_curSegment->displaySourceWrites) _curSegment->displaySourceWrites = [NSMutableIndexSet indexSet];
    [_curSegment->displaySourceWrites addIndex:IOSurfaceGetID(surface)];
}

- (void)rdna4NoteSurfaceOverwrite:(RDNA4Texture *)texture width:(uint32_t)width height:(uint32_t)height level:(uint32_t)level {
    if (!_curSegment || level || !(rdna4_is_ws() || rdna4s_testmode()) || [texture rootResource] != texture) return;
    if ([texture rdna4DispImgOnly]) {
        if (width != texture.width || height != texture.height) return;
        if (!_curSegment->displayImageOverwrites)
            _curSegment->displayImageOverwrites = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
        [_curSegment->displayImageOverwrites addObject:texture];
        return;
    }
    IOSurfaceRef surface = [texture rdna4IOSRef];
    if (!surface || IOSurfaceGetPlaneCount(surface) > 1 || width != IOSurfaceGetWidth(surface) ||
        height != IOSurfaceGetHeight(surface) || width != texture.width || height != texture.height) return;
    if (!_curSegment->displaySourceOverwrites) _curSegment->displaySourceOverwrites = [NSMutableDictionary dictionary];
    _curSegment->displaySourceOverwrites[@(IOSurfaceGetID(surface))] = texture;
}

- (void)rdna4FlushEventWrites:(VkCommandBuffer)vk {
    if (!_eventDirty.count) return;
    [self rdna4FlushPendingBarrierForAll];
    if (_curSegment) {
        _curSegment->barrierClean = NO;
        garnet_seg_barrier_note_write(&_curSegment->barrierState, GARNET_SEG_DIRTY_FULL);
    }
    // A CPU listener may touch the pages between segments, and a copy-path consumer
    // cannot wait for terminal completion. Make the pages current before the fence.
    RDNA4LOGR("segment boundary: host write-back for %lu IOSurface texture(s)", (unsigned long)_eventDirty.count);
    for (RDNA4Texture *t in _eventDirty) {
        if (!rdna4_ios_writeback_ex(vk, t, _hasEvents)) {
            [self rdna4CBTraceSurface:t use:"writeback-refused"];
            [self rdna4Fail:@"IOSurface write-back destination is read-only"];
            return;
        }
        [self rdna4NoteHostWriteback:t];
    }
    [_eventDirty removeAllObjects];
}

- (void)rdna4UpdateFence:(id)f {
    if (_ended || !_curSegment) { [self rdna4Fail:@"updateFence after the command buffer was finished"]; return; }
    if ([self rdna4Error]) return;
    if (![f isKindOfClass:[RDNA4Fence class]] || [(RDNA4Fence *)f device] != [self device]) {
        [self rdna4Fail:@"updateFence requires an RDNA4Fence from this device"];
        return;
    }
    [self rdna4EnsureGfxSegment];
    if ([self rdna4Error]) return;
    RDNA4FenceCheckpoint *checkpoint = [(RDNA4Fence *)f rdna4UpdateCheckpointForCB:_cbid];
    if (!checkpoint) { [self rdna4Fail:@"updateFence generation overflow"]; return; }
    [self rdna4Retain:f];
    [_curSegment->fenceUpdates addObject:checkpoint];
    _curSegment->hasWork = YES;
    _hasEvents = YES;
    _native.blocked = true;
    rdna4_full_barrier(_vk);
    [self rdna4NoteFullBarrier];
}

- (void)rdna4WaitForFence:(id)f {
    if (_ended || !_curSegment) { [self rdna4Fail:@"waitForFence after the command buffer was finished"]; return; }
    if ([self rdna4Error]) return;
    if (![f isKindOfClass:[RDNA4Fence class]] || [(RDNA4Fence *)f device] != [self device]) {
        [self rdna4Fail:@"waitForFence requires an RDNA4Fence from this device"];
        return;
    }
    [self rdna4EnsureGfxSegment];
    if ([self rdna4Error]) return;
    RDNA4FenceCheckpoint *checkpoint = [(RDNA4Fence *)f rdna4WaitCheckpoint];
    int state = atomic_load_explicit(&checkpoint->state, memory_order_acquire);
    if ((checkpoint->producerCBId && checkpoint->producerCBId == _cbid) || state == RDNA4FenceCheckpointReady) {
        // Intra-CB or already-satisfied fence dependency is ordered by an in-CB barrier; avoid splitting segments or blocking queue pipelining.
        [self rdna4Retain:f];
        _curSegment->hasWork = YES;
        _native.blocked = true;
        rdna4_full_barrier(_vk);
        [self rdna4NoteFullBarrier];
        return;
    }
    if (_mtl4Device) {
        if (state == RDNA4FenceCheckpointFailed) {
            [self rdna4Fail:@"Metal 4 fence producer failed"];
            return;
        }
        [_curSegment->fenceWaits addObject:checkpoint];
        [self rdna4Retain:f];
        _curSegment->hasWork = YES;
        _hasEvents = YES;
        _native.blocked = true;
        rdna4_full_barrier(_vk);
        [self rdna4NoteFullBarrier];
        return;
    }
    BOOL empty = !_curSegment->hasWork && !_curSegment->waits.count && !_curSegment->signals.count &&
                 !_curSegment->fenceWaits.count && !_curSegment->fenceUpdates.count &&
                 !_curSegment->argumentIntents.count;
    NSError *error = nil;
    if (!empty && (![self rdna4EndCurrentSegment:&error] || ![self rdna4OpenSegment:&error])) {
        [self rdna4Fail:error.localizedDescription ?: @"cannot split the command buffer at waitForFence"];
        return;
    }
    [_curSegment->fenceWaits addObject:checkpoint];
    [self rdna4Retain:f];
    _curSegment->hasWork = YES;
    _hasEvents = YES;
    _native.blocked = true;
    rdna4_full_barrier(_vk);
    [self rdna4NoteFullBarrier];
}

// MTLSharedEvent values live on the event. A plain MTLEvent has no public value API, so a weak token
// map holds the maximum value signaled by this backend. Each event call is a command-buffer segment
// boundary: the preceding segment carries signals, the following segment carries waits. A queue-local
// scheduler advances only that queue's head, while all logical queues share one ready-scan thread.
- (void)encodeSignalEvent:(id)e value:(uint64_t)v {
    if (_ended || !_curSegment) { [self rdna4Fail:@"encodeSignalEvent after the command buffer was finished"]; return; }
    if (!rdna4_event_is_shared(e) && ![e conformsToProtocol:@protocol(MTLEvent)]) {
        [self rdna4Fail:@"encodeSignalEvent: the object is not a Metal event"]; return;
    }
    [self rdna4EnsureGfxSegment];
    if ([self rdna4Error]) return;
    _hasEvents = YES; _native.blocked = true;
    [_curSegment->signals addObject:@[e, @(v)]];
    [self rdna4Retain:e];
    NSError *error = nil;
    if (![self rdna4EndCurrentSegment:&error] || ![self rdna4OpenSegment:&error])
        [self rdna4Fail:error.localizedDescription ?: @"cannot split the command buffer at encodeSignalEvent"];
}

- (void)encodeWaitForEvent:(id)e value:(uint64_t)v { [self encodeWaitForEvent:e value:v timeout:60000]; }
- (void)encodeWaitForEvent:(id)e value:(uint64_t)v timeout:(uint32_t)ms {
    if (_ended || !_curSegment) { [self rdna4Fail:@"encodeWaitForEvent after the command buffer was finished"]; return; }
    if (!rdna4_event_is_shared(e) && ![e conformsToProtocol:@protocol(MTLEvent)]) {
        [self rdna4Fail:@"encodeWaitForEvent: the object is not a Metal event"]; return;
    }
    [self rdna4EnsureGfxSegment];
    if ([self rdna4Error]) return;
    _hasEvents = YES; _native.blocked = true;
    BOOL empty = !_curSegment->hasWork && !_curSegment->waits.count && !_curSegment->signals.count &&
                 !_curSegment->fenceWaits.count && !_curSegment->fenceUpdates.count &&
                 !_curSegment->argumentIntents.count;
    NSError *error = nil;
    if (!empty && (![self rdna4EndCurrentSegment:&error] || ![self rdna4OpenSegment:&error])) {
        [self rdna4Fail:error.localizedDescription ?: @"cannot split the command buffer at encodeWaitForEvent"];
        return;
    }
    NSMutableArray *wait = [@[e, @(v), @(ms), @0] mutableCopy];
    [_curSegment->waits addObject:wait];
    [self rdna4Retain:e];
}

- (int)rdna4WaitsReady:(RDNA4CommandSegment *)segment error:(NSError **)err {
    BOOL fencePending = NO;
    for (RDNA4FenceCheckpoint *checkpoint in segment->fenceWaits) {
        int state = atomic_load_explicit(&checkpoint->state, memory_order_acquire);
        if (state == RDNA4FenceCheckpointReady) continue;
        if (state == RDNA4FenceCheckpointFailed) {
            int fault = atomic_load_explicit(&checkpoint->fault, memory_order_relaxed);
            if (err) *err = rdna4_err(59, [NSString stringWithFormat:
                @"waitForFence: producer update generation %llu failed (VkResult %d)",
                (unsigned long long)checkpoint->generation, fault]);
            return -1;
        }
        fencePending = YES;
    }
    for (NSMutableArray *w in segment->waits) {
        id event = w[0];
        uint64_t value = [w[1] unsignedLongLongValue];
        uint32_t timeoutMS = [w[2] unsignedIntValue];
        if (rdna4_event_value(event) >= value) continue;
        if (rdna4_event_failed(event, value)) {
            if (err) *err = rdna4_err(58, [NSString stringWithFormat:@"encodeWaitForEvent: producer for value %llu failed", (unsigned long long)value]);
            return -1;
        }
        uint64_t now = rdna4_now(), started = [w[3] unsignedLongLongValue];
        if (!started) { started = now; [w replaceObjectAtIndex:3 withObject:@(started)]; }
        if (now - started >= (uint64_t)timeoutMS * 1000000ULL) {
            if (err) *err = rdna4_err(57, [NSString stringWithFormat:@"encodeWaitForEvent: value %llu not signaled within %u ms", (unsigned long long)value, timeoutMS]);
            return -1;
        }
        return 0;
    }
    if (fencePending) return 0;
    return 1;
}

- (void)rdna4SignalSegment:(RDNA4CommandSegment *)segment {
    [self rdna4SignalSegment:segment releaseRefs:YES];
}
- (void)rdna4SignalSegment:(RDNA4CommandSegment *)segment releaseRefs:(BOOL)releaseRefs {
    if ((segment->hostWritebackCopies || segment->hostLinearWrites) && rdna4cbl_on()) {
        pthread_mutex_lock(&RDNA4CB.mu);
        rdna4cbl_line_locked("W t=%llu cb=%llu dseq=%llu copies=%lu linear=%lu", (unsigned long long)rdna4_now(),
            (unsigned long long)_cbid, (unsigned long long)_dseq, (unsigned long)segment->hostWritebackCopies,
            (unsigned long)segment->hostLinearWrites);
        rdna4cba_writeback(&RDNA4CB.activity);
        pthread_mutex_unlock(&RDNA4CB.mu);
    }
    // Completion is published only after both acceptance and a successful completion path.
    for (id intent in segment->argumentIntents) rdna4_argument_sampler_complete(intent);
    [segment->argumentIntents removeAllObjects];
    for (id attempt in segment->argumentSummaryAttempts) {
        NSError *error = nil;
        if (!rdna4_argument_summary_owners_finish(attempt, YES,
                segment->argumentSubmissionEpoch, &error)) {
            if (!_encErr) _encErr = error ?: rdna4_err(68,
                @"Private argument summary publication failed");
            RDNA4LOG("argument summary retained prior owners: %s",
                error.localizedDescription.UTF8String ?: "publication failed");
        }
    }
    segment->argumentSummaryAttempts = nil;
    // These immutable descriptor snapshots are used only by this segment.
    [segment->argumentPools removeAllObjects];
    if (releaseRefs) {
        [segment->argumentRefs removeAllObjects];
        [segment->commandRefs removeAllObjects];
        memset(segment->recentArgRefs, 0, sizeof segment->recentArgRefs);
        memset(segment->recentCmdRefs, 0, sizeof segment->recentCmdRefs);
    }
    if (segment->vk || segment->managedInit || segment->linearInit || segment->dispCopyVk) {
        if (segment->isComputeQueue) {
            if (rdna4_cmd_pool_active() && _nq) {
                if (segment->vk) [_nq rdna4GiveComputeCmdBuf:segment->vk];
                if (segment->managedInit && !segment->managedInitIsGfx) [_nq rdna4GiveComputeCmdBuf:segment->managedInit];
                if (segment->linearInit) [_nq rdna4GiveComputeCmdBuf:segment->linearInit];
            } else if (_nq && [_nq computePool]) {
                VkCommandBuffer commands[3];
                uint32_t count = 0;
                if (segment->vk) commands[count++] = segment->vk;
                if (segment->managedInit && !segment->managedInitIsGfx) commands[count++] = segment->managedInit;
                if (segment->linearInit) commands[count++] = segment->linearInit;
                if (count) {
                    rdna4_compute_qlock();
                    vkFreeCommandBuffers(RDNA4R.dev, [_nq computePool], count, commands);
                    pthread_mutex_unlock(&RDNA4R.computeQlock);
                }
            }
            if (segment->managedInit && segment->managedInitIsGfx) {
                if (rdna4_cmd_pool_active() && _nq) [_nq rdna4GiveCmdBuf:segment->managedInit];
                else if (_nq) {
                    rdna4_qlock();
                    vkFreeCommandBuffers(RDNA4R.dev, [_nq pool], 1, &segment->managedInit);
                    pthread_mutex_unlock(&RDNA4R.qlock);
                }
            }
            if (segment->dispCopyVk) {
                if (rdna4_cmd_pool_active() && _nq) [_nq rdna4GiveCmdBuf:segment->dispCopyVk];
                else if (_nq) {
                    rdna4_qlock();
                    vkFreeCommandBuffers(RDNA4R.dev, [_nq pool], 1, &segment->dispCopyVk);
                    pthread_mutex_unlock(&RDNA4R.qlock);
                }
            }
        } else if (rdna4_cmd_pool_active() && _nq) {
            if (segment->vk) [_nq rdna4GiveCmdBuf:segment->vk];
            if (segment->managedInit) [_nq rdna4GiveCmdBuf:segment->managedInit];
            if (segment->linearInit) [_nq rdna4GiveCmdBuf:segment->linearInit];
            if (segment->dispCopyVk) [_nq rdna4GiveCmdBuf:segment->dispCopyVk];
        } else {
            VkCommandBuffer commands[4];
            uint32_t count = 0;
            if (segment->vk) commands[count++] = segment->vk;
            if (segment->managedInit) commands[count++] = segment->managedInit;
            if (segment->linearInit) commands[count++] = segment->linearInit;
            if (segment->dispCopyVk) commands[count++] = segment->dispCopyVk;
            rdna4_qlock();
            vkFreeCommandBuffers(RDNA4R.dev, [_nq pool], count, commands);
            pthread_mutex_unlock(&RDNA4R.qlock);
        }
        if (_vk == segment->vk) _vk = VK_NULL_HANDLE;
        segment->vk = VK_NULL_HANDLE;
        segment->managedInit = VK_NULL_HANDLE;
        segment->managedInitIsGfx = NO;
        segment->linearInit = VK_NULL_HANDLE;
        segment->dispCopyVk = VK_NULL_HANDLE;
    }
    segment->dispCopyPending = NO;
    segment->dispCopyTex = nil;
    [self rdna4ReleaseSegmentDescriptorPools:segment];
    for (RDNA4FenceCheckpoint *checkpoint in segment->fenceUpdates) [checkpoint rdna4Ready];
    for (NSArray *s in segment->signals) {
        id event = s[0];
        uint64_t value = [s[1] unsignedLongLongValue];
        rdna4_event_set_value(event, value);
        RDNA4LOG("event signaled to %llu at its encoded segment", (unsigned long long)value);
    }
}

- (void)rdna4ReleaseSegmentDescriptorPools:(RDNA4CommandSegment *)segment {
    if (!segment || !segment->descriptorPools.count) return;
    NSArray<NSValue *> *pools = [segment->descriptorPools copy];
    [segment->descriptorPools removeAllObjects];
    if (!RDNA4R.ok) return;
    for (NSValue *value in pools) {
        VkDescriptorPool pool = (VkDescriptorPool)value.pointerValue;
        if (_pool == pool) _pool = VK_NULL_HANDLE;
        if (!(RDNA4P.on && rdna4_dp_give(pool)))
            vkDestroyDescriptorPool(RDNA4R.dev, pool, NULL);
    }
}

- (void)rdna4FailPendingSignals {
    for (RDNA4CommandSegment *segment in _segments) {
        if (!segment->done && !segment->pruned) rdna4_event_fail_signals(segment->signals);
    }
}

- (void)rdna4FailPendingFenceUpdates:(VkResult)fault {
    if (fault == VK_SUCCESS) fault = VK_ERROR_UNKNOWN;
    for (RDNA4CommandSegment *segment in _segments)
        for (RDNA4FenceCheckpoint *checkpoint in segment->fenceUpdates)
            [checkpoint rdna4Fail:fault];
}

- (NSUInteger)protectionOptions { return _prot; }
- (void)setProtectionOptions:(NSUInteger)o { _prot = o; RDNA4_ONCE("cb setProtectionOptions: recorded only (no protected content)"); }
- (VkCommandBuffer)vk {
    _native.blocked = true;
    if (_curSegment) {
        _curSegment->hasWork = YES;
        _curSegment->barrierClean = NO;
        garnet_seg_barrier_note_write(&_curSegment->barrierState, GARNET_SEG_DIRTY_FULL);
    }
    return _vk;
}
- (VkCommandBuffer)rdna4TrackedVK {
    _native.blocked = true;
    if (_curSegment) _curSegment->hasWork = YES;
    return _vk;
}
- (VkCommandBuffer)rdna4BlitVK {
    if (_curSegment) _curSegment->hasWork = YES;
    return _vk;
}
- (void)rdna4NoteEndBarrier {
    if (_curSegment) {
        _curSegment->barrierClean = YES;
        garnet_seg_barrier_reset(&_curSegment->barrierState);
    }
}
- (void)rdna4NoteFullBarrier {
    if (_curSegment) {
        _curSegment->barrierClean = YES;
        garnet_seg_barrier_reset(&_curSegment->barrierState);
    }
}
- (void)rdna4NotePendingBarrier:(uint8_t)dirtyBits {
    if (_curSegment && dirtyBits) {
        _curSegment->barrierClean = NO;
        garnet_seg_barrier_note_write(&_curSegment->barrierState, dirtyBits);
    }
}
- (BOOL)rdna4HasPendingBarrierForComputeConcurrent:(BOOL)allowConcurrent {
    return _curSegment != nil &&
        garnet_seg_barrier_needs_flush_ex(&_curSegment->barrierState, GARNET_SEG_CONSUME_COMPUTE,
                                          allowConcurrent ? 1 : 0) != 0;
}
- (BOOL)rdna4HasPendingBarrierForCompute {
    return [self rdna4HasPendingBarrierForComputeConcurrent:NO];
}
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent {
    if (!_curSegment || !cmd) return;
    const garnet_seg_barrier_plan_t plan = garnet_seg_barrier_consume_ex(
        &_curSegment->barrierState, GARNET_SEG_CONSUME_COMPUTE,
        _curSegment->isComputeQueue ? 1 : 0, forceCompute ? 1 : 0, allowConcurrent ? 1 : 0);
    rdna4_emit_seg_barrier_plan(cmd, &plan);
}
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute {
    [self rdna4FlushPendingBarrierForCompute:cmd forceCompute:forceCompute concurrent:NO];
}
- (void)rdna4FlushPendingBarrierForTransferPreserveNative:(BOOL)preserveNative {
    if (!_curSegment) return;
    if (!garnet_seg_barrier_needs_flush(&_curSegment->barrierState, GARNET_SEG_CONSUME_TRANSFER)) return;
    const garnet_seg_barrier_plan_t plan = garnet_seg_barrier_consume(
        &_curSegment->barrierState, GARNET_SEG_CONSUME_TRANSFER,
        _curSegment->isComputeQueue ? 1 : 0, 0);
    if (!plan.emit) return;
    VkCommandBuffer cmd = preserveNative ? [self rdna4BlitVK] : [self rdna4TrackedVK];
    rdna4_emit_seg_barrier_plan(cmd, &plan);
}
- (void)rdna4FlushPendingBarrierForGraphics {
    if (!_curSegment) return;
    if (!garnet_seg_barrier_needs_flush(&_curSegment->barrierState, GARNET_SEG_CONSUME_GRAPHICS)) return;
    const garnet_seg_barrier_plan_t plan = garnet_seg_barrier_consume(
        &_curSegment->barrierState, GARNET_SEG_CONSUME_GRAPHICS,
        _curSegment->isComputeQueue ? 1 : 0, 0);
    if (!plan.emit) return;
    VkCommandBuffer cmd = [self rdna4TrackedVK];
    rdna4_emit_seg_barrier_plan(cmd, &plan);
}
- (void)rdna4FlushPendingBarrierForAll {
    if (!_curSegment) return;
    const garnet_seg_barrier_plan_t plan = garnet_seg_barrier_consume(
        &_curSegment->barrierState, GARNET_SEG_CONSUME_SEGMENT_END,
        _curSegment->isComputeQueue ? 1 : 0, 0);
    if (!plan.emit) return;
    VkCommandBuffer cmd = [self rdna4TrackedVK];
    rdna4_emit_seg_barrier_plan(cmd, &plan);
    _curSegment->barrierClean = YES;
}
- (void)rdna4FlushPendingBarrierForSegmentEnd:(RDNA4CommandSegment *)segment {
    if (!segment || !segment->vk) return;
    const int useCompScope = garnet_managed_barrier_use_compute_scope(
        segment->isComputeQueue ? 1 : 0, rdna4_gfx_or_rt_ever_encoded_load());
    const garnet_seg_barrier_plan_t plan = garnet_seg_barrier_consume(
        &segment->barrierState, GARNET_SEG_CONSUME_SEGMENT_END, useCompScope, 0);
    if (plan.emit) {
        rdna4_emit_seg_barrier_plan(segment->vk, &plan);
    } else if (!segment->barrierClean && segment->hasWork) {
        rdna4_full_barrier(segment->vk);
    }
    segment->barrierClean = YES;
}
- (BOOL)rdna4HasIOTouches {
    return _iot.count != 0;
}
- (BOOL)rdna4BufferTouch:(RDNA4Buffer *)buf write:(BOOL)write endPass:(void (^)(void))endPass {
    if (!buf || !_iot.count || _ended || _encErr) return NO;
    const BOOL acts = rdna4_ioalias_acts();
    RDNA4Heap *bufHeap = [buf rdna4ResourceHeap];
    const VkBuffer bvk = [buf vkBuffer];
    const uint64_t bOff = [buf rdna4VkOffset];
    const uint64_t bLen = (uint64_t)[buf length];
    BOOL didEndPass = NO, touched = NO;
    for (RDNA4Texture *t in _iot) {
        if (![t rdna4IsIOS] || [t rdna4IOSLinear]) continue;
        id tb = [t buffer];
        if (!tb) continue;
        BOOL match = (tb == buf);
        if (!match && bufHeap && [t rdna4ResourceHeap] == bufHeap) match = YES;
        if (!match && bvk != VK_NULL_HANDLE && [t rdna4IOSBuffer] == bvk) {
            const uint64_t tOff = [t rdna4IOSOffset];
            const uint64_t tSpan = (uint64_t)[t rdna4IOSBytesPerRow] * (uint64_t)[t height];
            if (bOff < tOff + tSpan && tOff < bOff + bLen) match = YES;
        }
        if (!match) continue;
        touched = YES;
        uint32_t sid = 0; uint64_t off = 0;
        [t rdna4AliasKey:&sid off:&off];
        const rdna4ia_act d = rdna4ia_touch(&_ia, sid, off, (uintptr_t)(__bridge void *)buf,
                                            0, 1, write ? 1 : 0);
        if (!acts && [t rdna4IOSRef]) continue;
        if (d.flush) {
            RDNA4Texture *x = [self rdna4IOTex:d.flush];
            if (x && [x rdna4IsIOS]) {
                if (endPass && !didEndPass) { endPass(); didEndPass = YES; }
                [self rdna4EnsureGfxSegment];
                if (_encErr) return touched;
                [self rdna4FlushPendingBarrierForAll];
                VkCommandBuffer cmd = [self vk];
                if (!rdna4_ios_writeback_ex(cmd, x, YES)) {
                    [self rdna4CBTraceSurface:x use:"writeback-refused"];
                    [self rdna4Fail:@"buffer-backed texture write-back destination is read-only"];
                    return touched;
                }
                [self rdna4NoteHostWriteback:x];
                rdna4_full_barrier(cmd);
                [self rdna4NoteFullBarrier];
                [self rdna4IOUnwrite:x];
                atomic_fetch_add(&RDNA4LED.iaFlush, 1);
            }
        } else if (write) {
            [self rdna4IOUnwrite:t];
        }
    }
    return touched;
}
- (void)rdna4SyncResourceNow:(id)resource {
    if (!resource || !_iot.count || _ended || _encErr) return;
    if ([resource isKindOfClass:[RDNA4Buffer class]]) {
        [self rdna4BufferTouch:(RDNA4Buffer *)resource write:NO endPass:nil];
        return;
    }
    if ([resource isKindOfClass:[RDNA4Texture class]]) {
        RDNA4Texture *t = [(RDNA4Texture *)resource rootResource];
        if ([t rdna4IsIOS] && ![t rdna4IOSLinear] && [_eventDirty containsObject:t]) {
            [self rdna4EnsureGfxSegment];
            if (_encErr) return;
            [self rdna4FlushPendingBarrierForAll];
            VkCommandBuffer cmd = [self vk];
            if (!rdna4_ios_writeback_ex(cmd, t, YES)) {
                [self rdna4CBTraceSurface:t use:"writeback-refused"];
                [self rdna4Fail:@"synchronizeResource write-back destination is read-only"];
                return;
            }
            [self rdna4NoteHostWriteback:t];
            rdna4_full_barrier(cmd);
            [self rdna4NoteFullBarrier];
            uint32_t sid = 0; uint64_t off = 0;
            [t rdna4AliasKey:&sid off:&off];
            rdna4ia_r *ir = rdna4ia_range(&_ia, sid, off);
            if (ir && ir->writer == (uintptr_t)(__bridge void *)t) ir->dirty = 0;
            [self rdna4IOUnwrite:t];
        }
    }
}
static BOOL rdna4_record_managed_buf_upload(VkCommandBuffer cmd, RDNA4Buffer *buf, BOOL needsZero,
                                            const garnet_managed_range_t *ranges, uint32_t count) {
    if (!cmd || !buf || (!needsZero && !count)) return NO;
    const VkBuffer src = [buf rdna4ShadowVkBuffer];
    const VkBuffer dst = [buf vkBuffer];
    if (src == VK_NULL_HANDLE || dst == VK_NULL_HANDLE) return NO;
    const VkDeviceSize srcBase = [buf rdna4ShadowVkOffset];
    const VkDeviceSize dstBase = [buf rdna4VkOffset];
    if (needsZero) {
        const NSUInteger len = [buf length];
        const NSUInteger whole = len & ~(NSUInteger)3;
        const NSUInteger tail = len - whole;
        if (whole && (dstBase & 3u) == 0u) {
            vkCmdFillBuffer(cmd, dst, dstBase, whole, 0u);
        } else if (whole) {
            VkBufferCopy wholeCopy = { srcBase, dstBase, whole };
            vkCmdCopyBuffer(cmd, src, dst, 1u, &wholeCopy);
        }
        if (tail) {
            VkBufferCopy tailCopy = { srcBase + whole, dstBase + whole, tail };
            vkCmdCopyBuffer(cmd, src, dst, 1u, &tailCopy);
        }
        if (count > 0u) {
            VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 1u, &mb, 0, NULL, 0, NULL);
        }
    }
    if (count > 0u && ranges) {
        VkBufferCopy copies[64];
        uint32_t pos = 0u;
        while (pos < count) {
            const uint32_t batch = (count - pos) > 64u ? 64u : (count - pos);
            for (uint32_t i = 0u; i < batch; i++) {
                copies[i] = (VkBufferCopy){
                    .srcOffset = srcBase + ranges[pos + i].offset,
                    .dstOffset = dstBase + ranges[pos + i].offset,
                    .size = ranges[pos + i].length,
                };
            }
            vkCmdCopyBuffer(cmd, src, dst, batch, copies);
            pos += batch;
        }
    }
    return YES;
}
- (BOOL)rdna4FlushManagedBuffer:(RDNA4Buffer *)buf endPass:(void (^)(void))endPass {
    // Regular Metal command buffers defer Managed uploads to submit-time managedInit under
    // RDNA4R.qlock so out-of-order commits, parked event waits, and multi-queue submissions
    // never steal dirty ranges from another command buffer. Only Metal 4 direct recordings
    // flush inline at encode time.
    if (!_mtl4Device || !buf || ![buf rdna4ManagedHasDirty] || _ended || _encErr) return NO;
    garnet_managed_range_t inlineRanges[GARNET_MANAGED_MAX_RANGES];
    garnet_managed_range_t *ranges = NULL;
    BOOL heapOwned = NO;
    BOOL needsZero = NO;
    const uint32_t count = [buf rdna4DrainManagedDirtyInline:inlineRanges max:GARNET_MANAGED_MAX_RANGES
                                                   outRanges:&ranges outHeapOwned:&heapOwned needsZero:&needsZero];
    if (!count && !needsZero) {
        if (heapOwned) free(ranges);
        return NO;
    }
    if ([buf rdna4ShadowVkBuffer] == VK_NULL_HANDLE || [buf vkBuffer] == VK_NULL_HANDLE) {
        if (heapOwned) free(ranges);
        return NO;
    }
    if (endPass) endPass();
    VkCommandBuffer cmd = [self rdna4TrackedVK];
    if (!cmd) {
        if (heapOwned) free(ranges);
        return NO;
    }
    const int isComp = (_curSegment && _curSegment->isComputeQueue) ? 1 : 0;
    const int useCompScope = garnet_managed_barrier_use_compute_scope(isComp, rdna4_gfx_or_rt_ever_encoded_load());
    if (_curSegment)
        (void)garnet_seg_barrier_consume(&_curSegment->barrierState, GARNET_SEG_CONSUME_TRANSFER, isComp, 0);
    const garnet_seg_barrier_plan_t pre = garnet_managed_pre_transfer_barrier_plan(useCompScope);
    rdna4_emit_seg_barrier_plan(cmd, &pre);
    const BOOL ok = rdna4_record_managed_buf_upload(cmd, buf, needsZero, ranges, count);
    if (heapOwned) free(ranges);
    if (!ok) return NO;
    [self rdna4RetainEncoded:buf];
    [self rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
    return YES;
}
// Caller MUST hold RDNA4R.qlock (isCompute == NO) or RDNA4R.computeQlock (isCompute == YES)
// plus rdna4_managed_submit_mu. Drains pending Managed dual-copy ranges right before
// vkQueueSubmit and records an explicit pre- and post-transfer barriered preamble.
// When isCompute == YES, preAllocCmd must be acquired before locking RDNA4R.computeQlock.
- (BOOL)rdna4PrepareManagedUploadsLocked:(RDNA4CommandSegment *)segment
                               isCompute:(BOOL)isCompute
                             preAllocCmd:(VkCommandBuffer)preAllocCmd
                             cmdConsumed:(BOOL *)cmdConsumed
                                   error:(NSError **)error {
    if (cmdConsumed) *cmdConsumed = NO;
    if (__builtin_expect(!garnet_managed_submit_flush_needed(
            rdna4_managed_any_dirty_count(), 0u,
            (segment != nil && !segment->pruned && segment->vk != VK_NULL_HANDLE) ? 1 : 0,
            segment ? (segment->hostOnly ? 1 : 0) : 1), 1))
        return YES;
    NSArray<RDNA4Buffer *> *snapshot = rdna4_managed_snapshot_dirty();
    if (!snapshot.count || !RDNA4R.ok) return YES;

    const int useCompScope = garnet_managed_barrier_use_compute_scope(
        isCompute ? 1 : 0, rdna4_gfx_or_rt_ever_encoded_load());
    VkCommandBuffer init = VK_NULL_HANDLE;
    BOOL recordedAny = NO;
    for (RDNA4Buffer *b in snapshot) {
        if (![b isKindOfClass:[RDNA4Buffer class]]) continue;
        garnet_managed_range_t inlineRanges[GARNET_MANAGED_MAX_RANGES];
        garnet_managed_range_t *ranges = NULL;
        BOOL heapOwned = NO;
        BOOL needsZero = NO;
        const uint32_t count = [b rdna4DrainManagedDirtyInline:inlineRanges max:GARNET_MANAGED_MAX_RANGES
                                                     outRanges:&ranges outHeapOwned:&heapOwned needsZero:&needsZero];
        if (!count && !needsZero) {
            if (heapOwned) free(ranges);
            continue;
        }
        if ([b rdna4ShadowVkBuffer] == VK_NULL_HANDLE || [b vkBuffer] == VK_NULL_HANDLE) {
            if (heapOwned) free(ranges);
            continue;
        }
        if (init == VK_NULL_HANDLE) {
            VkResult result = VK_SUCCESS;
            if (isCompute) {
                init = preAllocCmd;
                if (!init) result = VK_ERROR_OUT_OF_HOST_MEMORY;
                else if (cmdConsumed) *cmdConsumed = YES;
            } else if (_nq) {
                init = [_nq rdna4TakeCmdBufLocked:error];
                if (!init) result = VK_ERROR_OUT_OF_HOST_MEMORY;
            } else {
                result = VK_ERROR_INITIALIZATION_FAILED;
            }
            if (result == VK_SUCCESS) {
                segment->managedInit = init;
                segment->managedInitIsGfx = !isCompute;
                VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
                result = vkBeginCommandBuffer(init, &begin);
            }
            if (result != VK_SUCCESS) {
                if (heapOwned) free(ranges);
                if (error && !*error)
                    *error = rdna4_err(55, [NSString stringWithFormat:@"managed upload preamble begin = %d", result]);
                return NO;
            }
            // Explicit pre-transfer WAR/WAW barrier: wait for any in-flight prior command buffer
            // reading or writing _vkbuf before managedInit copies into _vkbuf.
            const garnet_seg_barrier_plan_t pre = garnet_managed_pre_transfer_barrier_plan(useCompScope);
            rdna4_emit_seg_barrier_plan(init, &pre);
        }
        const BOOL ok = rdna4_record_managed_buf_upload(init, b, needsZero, ranges, count);
        if (heapOwned) free(ranges);
        if (ok) {
            [segment->commandRefs addObject:b];
            recordedAny = YES;
        }
    }
    if (!recordedAny) {
        if (init != VK_NULL_HANDLE) {
            (void)vkEndCommandBuffer(init);
            if (_nq) {
                VkCommandPool freePool = isCompute ? [_nq computePool] : [_nq pool];
                if (freePool != VK_NULL_HANDLE)
                    vkFreeCommandBuffers(RDNA4R.dev, freePool, 1, &init);
            }
            segment->managedInit = VK_NULL_HANDLE;
            segment->managedInitIsGfx = NO;
        }
        return YES;
    }
    _native.blocked = true;
    const garnet_seg_barrier_plan_t post = garnet_managed_post_transfer_barrier_plan(useCompScope);
    rdna4_emit_seg_barrier_plan(init, &post);
    const VkResult endRes = vkEndCommandBuffer(init);
    if (endRes != VK_SUCCESS) {
        if (error) *error = rdna4_err(55, [NSString stringWithFormat:@"managed upload preamble end = %d", endRes]);
        return NO;
    }
    return YES;
}
- (BOOL)rdna4PrepareManagedUploadsGfxLocked:(RDNA4CommandSegment *)segment error:(NSError **)error {
    return [self rdna4PrepareManagedUploadsLocked:segment isCompute:NO
                                      preAllocCmd:VK_NULL_HANDLE cmdConsumed:NULL error:error];
}
- (void)rdna4SyncManagedBufferToHost:(RDNA4Buffer *)buf {
    if (!buf || ![buf rdna4ManagedDual] || _ended || _encErr) return;
    if (_mtl4Device && [buf rdna4ManagedHasDirty]) (void)[self rdna4FlushManagedBuffer:buf endPass:nil];
    const VkBuffer src = [buf vkBuffer];
    const VkBuffer dst = [buf rdna4ShadowVkBuffer];
    const NSUInteger len = [buf length];
    if (src == VK_NULL_HANDLE || dst == VK_NULL_HANDLE || !len) return;
    VkCommandBuffer cmd = [self rdna4TrackedVK];
    if (!cmd) return;
    const int isComp = (_curSegment && _curSegment->isComputeQueue) ? 1 : 0;
    const int useCompScope = garnet_managed_barrier_use_compute_scope(isComp, rdna4_gfx_or_rt_ever_encoded_load());
    if (_curSegment)
        (void)garnet_seg_barrier_consume(&_curSegment->barrierState, GARNET_SEG_CONSUME_TRANSFER, isComp, 0);
    const garnet_seg_barrier_plan_t pre = garnet_managed_pre_transfer_barrier_plan(useCompScope);
    rdna4_emit_seg_barrier_plan(cmd, &pre);
    VkBufferCopy bc = {
        .srcOffset = [buf rdna4VkOffset],
        .dstOffset = [buf rdna4ShadowVkOffset],
        .size = (VkDeviceSize)len,
    };
    vkCmdCopyBuffer(cmd, src, dst, 1u, &bc);
    [self rdna4RetainEncoded:buf];
    [self rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
}
- (id)rdna4TrackFXEncoder:(id)encoder {
    if (!rdna4_is_ws()) _fxEncoder = encoder;
    return encoder;
}
- (VkResult)rdna4EncodeFX:(const GarnetFXImageBinding *)bindings count:(NSUInteger)count
                   fence:(id<MTLFence>)fence history:(RDNA4Fence *)history owner:(id)owner record:(GarnetFXRecord)record {
    enum { maxImages = 16 };
    if (!bindings || !count || count > maxImages || !record || !owner || rdna4_is_ws() ||
        _ended || _encErr || !_curSegment || _curSegment->ended || !_vk)
        return VK_ERROR_INITIALIZATION_FAILED;
    id device = [self device];
    if (fence && (![fence isKindOfClass:RDNA4Fence.class] || [fence device] != device))
        return VK_ERROR_INITIALIZATION_FAILED;

    RDNA4Texture *textures[maxImages] = {nil};
    garnet_fx_image_t images[maxImages] = {0};
    VkImageLayout previous[maxImages] = {0}, after[maxImages] = {0};
    for (NSUInteger index = 0; index < count; ++index) {
        id<MTLTexture> texture = bindings[index].texture;
        VkFormat format = bindings[index].storageFormat;
        BOOL writable = format != VK_FORMAT_UNDEFINED;
        if (!texture && !writable) continue;
        if (![texture isKindOfClass:RDNA4Texture.class] || [texture device] != device)
            return VK_ERROR_INITIALIZATION_FAILED;
        textures[index] = (RDNA4Texture *)texture;
        if (![textures[index] rdna4FXImage:&images[index] writable:writable] ||
            (writable && images[index].format != format)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        for (NSUInteger prior = 0; prior < index; ++prior) {
            if (!textures[prior] || (!writable && bindings[prior].storageFormat == VK_FORMAT_UNDEFINED)) continue;
            IOSurfaceRef surface = [textures[index] rdna4IOSRef];
            if (images[index].image == images[prior].image ||
                [textures[index] rdna4ResourceAliases:textures[prior]] ||
                (surface && surface == [textures[prior] rdna4IOSRef]))
                return VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    GarnetFXRetirement *retirement = [GarnetFXRetirement new];
    if (!retirement) return VK_ERROR_OUT_OF_HOST_MEMORY;
    retirement->owner = owner;

    id<MTLCommandEncoder> encoder = _fxEncoder;
    _fxEncoder = nil;
    [encoder endEncoding];
    [self rdna4EnsureGfxSegment];
    if (fence) [self rdna4WaitForFence:fence];
    if (history) [self rdna4WaitForFence:history];
    if (_encErr) return VK_ERROR_INITIALIZATION_FAILED;

    for (NSUInteger index = 0; index < count; ++index)
        if (textures[index]) previous[index] = [textures[index] layout];
    VkResult result = VK_SUCCESS;
    for (NSUInteger index = 0; index < count; ++index) {
        RDNA4Texture *texture = textures[index];
        if (!texture) continue;
        BOOL writable = bindings[index].storageFormat != VK_FORMAT_UNDEFINED;
        [self rdna4RetainEncoded:texture];
        rdna4_ios_usek(self, texture, !writable, writable, RDNA4DF_W_COMPUTE);
        if (_encErr) { result = VK_ERROR_INITIALIZATION_FAILED; break; }
        images[index].layout = [texture layout];
        result = garnet_fx_image_plan(&images[index], [texture rdna4IOSLinear] || RDNA4R.unifiedLayouts, bindings[index].storageFormat, &after[index]);
        if (result != VK_SUCCESS) break;
    }
    if (result == VK_SUCCESS) {
        VkCommandBuffer command = [self vk];
        rdna4_full_barrier(command);
        for (NSUInteger index = 0; index < count; ++index)
            if (textures[index]) {
                rdna4_tex_to(command, textures[index], images[index].layout);
                [textures[index] rdna4SetLastWriterWasGfxAttachment:NO];
            }
        [self rdna4RetainEncoded:retirement];
        result = record(command, images, &retirement->submission);
        if (result == VK_SUCCESS) {
            for (NSUInteger index = 0; index < count; ++index)
                if (textures[index]) rdna4_tex_to(command, textures[index], after[index]);
            rdna4_full_barrier(command);
            if (fence) [self rdna4UpdateFence:fence];
            if (history) [self rdna4UpdateFence:history];
            if (_encErr) result = VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (result != VK_SUCCESS) {
        for (NSUInteger index = 0; index < count; ++index)
            [textures[index] setLayout:previous[index]];
        [self rdna4Fail:[NSString stringWithFormat:@"MetalFX recording failed (%d)", result]];
    }
    return result;
}
- (void)rdna4NativeRecord:(RDNA4NativeOp)op { rdna4_native_record(&_native, op); }
- (BOOL)rdna4NativeEligible {
    if (_curSegment && _curSegment->isComputeQueue) return NO;
    if (_nq && [_nq respondsToSelector:@selector(rdna4OrderLastWasCompute)] && [_nq rdna4OrderLastWasCompute]) return NO;
    if (rdna4_managed_any_dirty_count() != 0u ||
        atomic_load_explicit(&RDNA4R.managedPrepActive, memory_order_acquire) != 0u) return NO;
    const uint64_t pubCompManagedSeq = atomic_load_explicit(&rdna4_managed_comp_seq_pub, memory_order_acquire);
    if (garnet_managed_compute_wait_needed_ex(pubCompManagedSeq, rdna4_managed_refresh_completed(pubCompManagedSeq)) != 0)
        return NO;
    // Never drain an active graphics queue with vkQueueWaitIdle under RDNA4R.qlock; fall back to pipelined Vulkan transfer.
    if (atomic_load_explicit(&rdna4_gfx_inflight, memory_order_acquire) > 0u) return NO;
    return !_native.blocked && _native.count && !_iot.count &&
        rdna4_vkQueueWaitIdle && rdna4_native_bridge.copy && rdna4_native_bridge.fill && rdna4_native_bridge.wait;
}
- (int)rdna4NativeExecute:(bool *)fallback {
    return rdna4_native_execute(&_native, rdna4_native_bridge, RDNA4R.dev, fallback);
}
- (id)device { return _mtl4Device ?: [_nq device]; }
- (VkFence)fence { return _fence; }
- (void)setFence:(VkFence)f { _fence = f; }
- (uint64_t)rdna4CBId { return _cbid; }
- (void)rdna4Retain:(id)o {
    if (!o) return;
    [_refs addObject:o];
    if (atomic_load_explicit(&_commitState, memory_order_acquire) == 1) [self rdna4CommitTrackLate:o];
}
- (void)rdna4RetainArgument:(id)object {
    if (!object) return;
    RDNA4CommandSegment *seg = _curSegment;
    if (!seg || seg->ended) {
        [self rdna4Fail:@"argument snapshot has no open command segment"];
        return;
    }
    const void *ptr = (__bridge const void *)object;
    for (uint32_t i = 0; i < 8u; i++) if (seg->recentArgRefs[i] == ptr) return;
    [seg->argumentRefs addObject:object];
    seg->recentArgRefs[seg->recentArgPos++ & 7u] = ptr;
    if (atomic_load_explicit(&_commitState, memory_order_acquire) == 1) [self rdna4CommitTrackLate:object];
}
- (void)rdna4RetainEncoded:(id)object {
    if (!object) return;
    RDNA4CommandSegment *seg = _curSegment;
    if (!seg || seg->ended) {
        [self rdna4Fail:@"encoded resource snapshot has no open command segment"];
        return;
    }
    const void *ptr = (__bridge const void *)object;
    for (uint32_t i = 0; i < 8u; i++) if (seg->recentCmdRefs[i] == ptr) return;
    [seg->commandRefs addObject:object];
    seg->recentCmdRefs[seg->recentCmdPos++ & 7u] = ptr;
    if (atomic_load_explicit(&_commitState, memory_order_acquire) == 1) [self rdna4CommitTrackLate:object];
}
- (uint64_t)rdna4SegmentSerial { return _segmentSerial; }
- (rdna4dc_cbcache *)rdna4DrawCache { return &_dcCache; }
- (BOOL)rdna4HasResidency {
    return _residencySnapshots.count != 0 || _residencyHeapResources.count != 0 || [_nq rdna4HasResidencySets];
}
- (void)rdna4UseResource:(id)resource usage:(NSUInteger)usage {
    if (_encErr) return;
    Class icbCls = objc_getClass("RDNA4IndirectCommandBuffer");
    BOOL isICB = icbCls && [resource isKindOfClass:icbCls];
    Class asCls = objc_getClass("GarnetAccelerationStructure");
    BOOL isAS = asCls && [resource isKindOfClass:asCls];
    Class iftCls = objc_getClass("RDNA4IntersectionFunctionTable");
    BOOL isIFT = iftCls && [resource isKindOfClass:iftCls];
    Class vftCls = objc_getClass("RDNA4VisibleFunctionTable");
    BOOL isVFT = vftCls && [resource isKindOfClass:vftCls];
    if ((!(isICB || isAS || isIFT || isVFT || [resource isKindOfClass:[RDNA4Buffer class]] || [resource isKindOfClass:[RDNA4Texture class]])) ||
        [(id<MTLResource>)resource device] != [self device] || !usage || (usage & ~(NSUInteger)7)) {
        [self rdna4Fail:@"useResource has an invalid resource, device or usage"];
        return;
    }
    [self rdna4RetainEncoded:resource];
    if (isICB) {
        id backing = [(id<RDNA4ICBInternal>)resource rdna4GPUBacking];
        if (backing) [self rdna4RetainEncoded:backing];
    } else if (isAS) {
        id handle = [(id<GarnetASInternal>)resource rdna4CurrentHandle];
        if (handle) [self rdna4RetainEncoded:handle];
        id primData = [(id<GarnetASInternal>)resource rdna4CurrentPrimData];
        if (primData) [self rdna4RetainEncoded:primData];
    } else if (isIFT) {
        [(RDNA4IntersectionFunctionTable *)resource rdna4RetainIntoCommandBuffer:self];
    } else if (isVFT) {
        [(RDNA4VisibleFunctionTable *)resource rdna4RetainIntoCommandBuffer:self];
    }
}
- (void)rdna4UseHeap:(id)heap {
    if (_encErr) return;
    Class spHeapCls = objc_getClass("RDNA4SparseHeap");
    BOOL isSparseHeap = spHeapCls && [heap isKindOfClass:spHeapCls];
    if ((!(isSparseHeap || [heap isKindOfClass:[RDNA4Heap class]])) || [heap device] != [self device]) {
        [self rdna4Fail:@"useHeap has an invalid heap or device"]; return;
    }
    [self rdna4RetainEncoded:heap];
    if (!isSparseHeap) {
        Class asCls = objc_getClass("GarnetAccelerationStructure");
        for (id resource in [heap rdna4LiveResources]) {
            if (![resource isAliasable]) {
                [self rdna4RetainEncoded:resource];
                if (asCls && [resource isKindOfClass:asCls]) {
                    id handle = [(id<GarnetASInternal>)resource rdna4CurrentHandle];
                    if (handle) [self rdna4RetainEncoded:handle];
                    id primData = [(id<GarnetASInternal>)resource rdna4CurrentPrimData];
                    if (primData) [self rdna4RetainEncoded:primData];
                }
            }
        }
    }
}
- (void)rdna4AttachResidencySnapshot:(id)snapshot {
    if (!snapshot || ![snapshot respondsToSelector:@selector(rdna4Allocations)]) return;
    if (!_residencySnapshots) _residencySnapshots = [NSMutableArray array];
    if (!_residencyHeapResources) _residencyHeapResources = [NSMutableSet set];
    if ([_residencySnapshots indexOfObjectIdenticalTo:snapshot] == NSNotFound)
        [_residencySnapshots addObject:snapshot];
    for (id alloc in [(id<RDNA4ResidencySnapshotInternal>)snapshot rdna4Allocations]) {
        if ([alloc isKindOfClass:[RDNA4Heap class]]) {
            for (id resource in [(RDNA4Heap *)alloc rdna4LiveResources]) {
                if (![resource isAliasable]) [_residencyHeapResources addObject:resource];
            }
        }
    }
}
- (void)rdna4AttachQueueResidencySnapshots {
    if (_nq) {
        for (id snap in [_nq rdna4ResidencySetSnapshots])
            [self rdna4AttachResidencySnapshot:snap];
    }
#if __has_include(<Metal/MTL4ArgumentTable.h>)
    if (_mtl4Device) {
        for (id snap in rdna4_mtl4_queue_residency_snapshots(_mtl4Device))
            [self rdna4AttachResidencySnapshot:snap];
    }
#endif
}
- (void)useResidencySet:(id)residencySet {
    if (_encErr || !residencySet) return;
    if (![residencySet respondsToSelector:@selector(rdna4CommittedSnapshot)] ||
        ![residencySet respondsToSelector:@selector(device)] ||
        [residencySet device] != [self device]) {
        [self rdna4Fail:@"useResidencySet has an invalid residency set or device"];
        return;
    }
    [self rdna4AttachResidencySnapshot:[(id<RDNA4ResidencySetInternal>)residencySet rdna4CommittedSnapshot]];
}
- (void)useResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    if (_encErr || !count) return;
    if (!residencySets) {
        [self rdna4Fail:@"useResidencySets:count: has a NULL array"];
        return;
    }
    for (NSUInteger i = 0; i < count; i++) [self useResidencySet:residencySets[i]];
}
- (NSSet *)rdna4ResidencyDeclaredResources {
    [self rdna4AttachQueueResidencySnapshots];
    if (!_residencySnapshots.count && !_residencyHeapResources.count) return [NSSet set];
    NSMutableSet *out = [NSMutableSet set];
    for (id<RDNA4ResidencySnapshotInternal> snap in _residencySnapshots) {
        for (id allocation in [snap rdna4Allocations]) {
            if ([allocation isKindOfClass:[RDNA4Buffer class]] && [allocation isAliasable]) continue;
            [out addObject:allocation];
        }
    }
    for (id resource in _residencyHeapResources) {
        if ([resource isKindOfClass:[RDNA4Buffer class]] && [resource isAliasable]) continue;
        [out addObject:resource];
    }
    return out;
}
- (void)rdna4Fail:(NSString *)why {
    RDNA4LOG_ERR("ENCODE ERROR (command buffer will complete with an error): %s", why.UTF8String);
    if (!_encErr) _encErr = rdna4_err(66, why);
}
- (NSError *)rdna4Error { return _encErr; }
- (void)rdna4DispDone:(VkResult)r {
    if (_dlate) {
        _dlate = NO;
        if (r == VK_SUCCESS) rdna4s_late_complete(_dtex, _dinst, _dseq, _dsid, _dcls, _tcommit);
        _dtex = nil;
    }
    [self rdna4DisplayUncommit];
    int s = _dslot; if (s < 0) return; _dslot = -1;
    rdna4crc_rec_t *rec = (_dcrc && r == VK_SUCCESS && _dtex && _dinst == 0) ? rdna4s_crc_check(_dtex, s, _dseq) : NULL;   // bundle 13: the CRC diagnostic is the DP's alone
    _dtex = nil;
    rdna4s_complete(_dinst, s, r, _dseq, _dsid, rec, _dcls, _tcommit);
}
- (void)rdna4DispSourceWrites:(RDNA4CommandSegment *)segment {
    NSIndexSet *sources = segment->displaySourceWrites;
    NSIndexSet *reads = segment->displaySourceReads;
    if (!sources.count && !reads.count && !segment->displayImageWrites.count && !segment->displayImageReads.count) return;
    const uint64_t seq = sources.count ? atomic_fetch_add(&RDNA4S.seq, 1) + 1 : 0;
    pthread_mutex_lock(&RDNA4S.mu);
    const uint64_t now = rdna4_now();
    // SkyLight ping-pongs composite surfaces (e.g. 1 <-> 3) without MTLLoadActionClear,
    // so unbounded taint permanently suppresses scanout after any single transient fallback.
    // Expire taint after a fallback-quiet window and cap continuous suppression.
    if (RDNA4S.incompleteLastFallbackNs && now >= RDNA4S.incompleteLastFallbackNs &&
        now - RDNA4S.incompleteLastFallbackNs >= RDNA4DF_INCOMPLETE_QUIET_NS) {
        if (RDNA4S.incompleteSources.count || RDNA4S.incompleteImages.count) {
            RDNA4LOG("scanout: clearing incomplete display taint (%lu surface(s), %lu image(s)) after %.0f ms without shader fallback",
                     (unsigned long)RDNA4S.incompleteSources.count,
                     (unsigned long)RDNA4S.incompleteImages.count,
                     (double)(now - RDNA4S.incompleteLastFallbackNs) / 1e6);
            [RDNA4S.incompleteSources removeAllIndexes];
            [RDNA4S.incompleteImages removeAllObjects];
        }
        RDNA4S.incompleteSinceNs = 0;
        RDNA4S.incompleteLastFallbackNs = 0;
        RDNA4S.incompleteCapLogged = NO;
    }
    BOOL suppressFallback = _shaderFallback;
    if (_shaderFallback) {
        if (!RDNA4S.incompleteSinceNs) RDNA4S.incompleteSinceNs = now;
        RDNA4S.incompleteLastFallbackNs = now;
    }
    if (RDNA4S.incompleteSinceNs && now >= RDNA4S.incompleteSinceNs &&
        now - RDNA4S.incompleteSinceNs >= RDNA4DF_INCOMPLETE_MAX_NS) {
        suppressFallback = NO;
        if (RDNA4S.incompleteSources.count || RDNA4S.incompleteImages.count || !RDNA4S.incompleteCapLogged) {
            if (!RDNA4S.incompleteCapLogged) {
                RDNA4S.incompleteCapLogged = YES;
                RDNA4LOG_WARN("scanout: shader-fallback suppression cap (%.0f ms) reached; resuming presentation",
                              (double)(now - RDNA4S.incompleteSinceNs) / 1e6);
            }
            [RDNA4S.incompleteSources removeAllIndexes];
            [RDNA4S.incompleteImages removeAllObjects];
        }
    }
    if (!_displayIncomplete && RDNA4S.incompleteSources.count) {
        for (NSUInteger sid = reads.firstIndex; reads && sid != NSNotFound; sid = [reads indexGreaterThanIndex:sid]) {
            if (![RDNA4S.incompleteSources containsIndex:sid]) continue;
            _displayIncomplete = YES;
            RDNA4LOGR("scanout: command buffer %llu reads incomplete IOSurface %lu", (unsigned long long)_cbid, (unsigned long)sid);
            break;
        }
    }
    if (!_displayIncomplete && segment->displayImageReads.count &&
        [RDNA4S.incompleteImages intersectsHashTable:segment->displayImageReads]) {
        _displayIncomplete = YES;
        RDNA4LOGR("scanout: command buffer %llu reads an incomplete GPU-only IOSurface image", (unsigned long long)_cbid);
    }
    const BOOL incomplete = suppressFallback || _displayIncomplete;
    for (RDNA4Texture *image in segment->displayImageWrites) {
        if (incomplete) {
            if (!RDNA4S.incompleteImages) RDNA4S.incompleteImages = [NSHashTable hashTableWithOptions:
                NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality];
            [RDNA4S.incompleteImages addObject:image];
        } else if ([segment->displayImageOverwrites containsObject:image]) {
            [RDNA4S.incompleteImages removeObject:image];
        }
    }
    if (incomplete && sources.count && !RDNA4S.incompleteSources) RDNA4S.incompleteSources = [NSMutableIndexSet indexSet];
    for (NSUInteger sid = sources.firstIndex; sources && sid != NSNotFound; sid = [sources indexGreaterThanIndex:sid]) {
        if (incomplete) [RDNA4S.incompleteSources addIndex:sid];
        else if (segment->displaySourceOverwrites[@(sid)]) [RDNA4S.incompleteSources removeIndex:sid];
        const BOOL rejected = [RDNA4S.incompleteSources containsIndex:sid];
        for (int inst = 0; inst <= 2; ++inst) {
            rdna4df_t *sm = inst ? &RDNA4XI(inst).sm : &RDNA4S.sm;
            if (rejected) rdna4df_submit_rejected_write(sm, (uint32_t)sid, seq);
            else rdna4df_invalidate_deferred_source(sm, (uint32_t)sid, seq);
        }
    }
    pthread_mutex_unlock(&RDNA4S.mu);
}
- (void)rdna4DispSeq {
    if (_shaderFallback && _ndw) {
        _dseq = atomic_fetch_add(&RDNA4S.seq, 1) + 1;
        pthread_mutex_lock(&RDNA4S.mu);
        for (int writeIndex = 0; writeIndex < _ndw; ++writeIndex) {
            const uint32_t sid = [_dw[writeIndex].t rdna4DispSid];
            rdna4df_submit_rejected_write(&RDNA4S.sm, sid, _dseq);
            for (int inst = 1; inst <= 2; ++inst)
                rdna4df_submit_rejected_write(&RDNA4XI(inst).sm, sid, _dseq);
        }
        pthread_mutex_unlock(&RDNA4S.mu);
        return;
    }
    if (_dslot >= 0 || _dlate || (_dcrc && _dtex)) _dseq = atomic_fetch_add(&RDNA4S.seq, 1) + 1;
    if ((_dslot >= 0 || _dlate) && (_dsid || _dcid)) {
        pthread_mutex_lock(&RDNA4S.mu);
        rdna4df_t *const dsm = rdna4x_desc((uint32_t)_dinst) ? &RDNA4XI(_dinst).sm : &RDNA4S.sm;
        const BOOL targetIncomplete = [_dtex rdna4DispImgOnly] ? [RDNA4S.incompleteImages containsObject:_dtex]
            : [RDNA4S.incompleteSources containsIndex:_dsid];
        if (_displayIncomplete || targetIncomplete) {
            _dlate = NO;
            _dcrc = NO;
            _cbcls = RDNA4DF_C_SHADER_FALLBACK + 1;
            if (_dslot >= 0) {
                dsm->poison[_dslot] = 1;
                dsm->head = -1;
                if (_dcid) {
                    dsm->last_sub_id = _dcid;
                    dsm->last_sub_valid = 0;
                }
            }
            pthread_mutex_unlock(&RDNA4S.mu);
            rdna4cbl_skip(_dsid, _dseq, _dslot, "incomplete-source", 0);
            return;
        }
        if (_dsid) rdna4df_submit(dsm, _dslot, _dsid, _dseq);
        if (_dslot >= 0) {
            dsm->sub_commit[_dslot] = _tcommit;
            if (rdna4dc_commit_newer(RDNA4S.commits, _dsid, _tcommit)) dsm->commit_sup[_dslot] = 1;
        }
        rdna4df_chain_submit(dsm, _dslot, _dcid, _dbid);
        if (_dsid) pthread_cond_broadcast(&RDNA4S.holdCond);
        pthread_mutex_unlock(&RDNA4S.mu);
    }
    if (_dcrc && _dtex && [_dtex rdna4IOSRef]) rdna4s_crc_note(IOSurfaceGetID([_dtex rdna4IOSRef]), _dseq);   // CRC diagnostic: which surface this submission wrote
}   // call with the submit lock held, right before vkQueueSubmit
- (void)rdna4PrepareForSubmission {
    if (_prepared) return;
    _startTime = rdna4_now();
    NSError *error = nil;
    if (![self rdna4Finish:&error])
        _prepareErr = error ?: _encErr ?: rdna4_err(55, @"command buffer preparation failed");
    _prepared = YES;
}
- (BOOL)rdna4PipelineEligible {
    RDNA4CommandSegment *seg = (_segments.count == 1) ? _segments.firstObject : nil;
    const BOOL hostOnly = seg ? (seg->hostOnly || seg->argumentIntents.count != 0) : YES;
    return garnet_qp_eligible(_hasEvents ? 1 : 0, (unsigned)_segments.count, hostOnly ? 1 : 0,
                              [self rdna4NativeEligible] ? 1 : 0, _prepared ? 1 : 0,
                              _prepareErr != nil ? 1 : 0) != 0;
}
- (BOOL)rdna4HasEvents { return _hasEvents; }
- (BOOL)rdna4MayDeferFinal {
    RDNA4CommandSegment *seg = (_segments.count == 1) ? _segments.firstObject : nil;
    return rdna4_is_ws() && !__atomic_load_n(&_syncCommit, __ATOMIC_ACQUIRE) && _dslot >= 0 && _dcls == RDNA4DF_C_FINAL &&
           seg && (seg->dispCopyVk != VK_NULL_HANDLE || seg->dispCopyPending);
}
- (uint64_t)rdna4FinalDeferNs {
    if (![self rdna4MayDeferFinal]) return 0;
    int armed = 0, dmg = 0, sup = 0;
    uint64_t pairGap = 0;
    pthread_mutex_lock(&RDNA4S.mu);
    rdna4df_t *const dsm = rdna4x_desc((uint32_t)_dinst) ? &RDNA4XI(_dinst).sm : &RDNA4S.sm;
    armed = RDNA4S.holdAdapt.armed;
    pairGap = RDNA4S.holdAdapt.pair_gap_ns;
    dmg = dsm->damage;
    sup = rdna4df_is_superseded(dsm, _dslot) ||
          (_dsid && rdna4dc_commit_newer(RDNA4S.commits, _dsid, _tcommit));
    pthread_mutex_unlock(&RDNA4S.mu);
    return garnet_qp_final_defer_ns(1, 1, 1, 0, armed, dmg, 0, sup, pairGap, _tcommit, rdna4_now());
}
- (uint32_t)rdna4DisplayTargetSid {
    return _dsid;
}
// Layout-preserving image -> scanout slot copy for elidable dispCopyVk and deferred late copies:
// transitions savedLayout -> TRANSFER_SRC_OPTIMAL and restores savedLayout inside the same command buffer
// without mutating [t layout], so eliding dispCopyVk never causes VkImageLayout divergence or DCC UB.
GARNET_INTERNAL void rdna4s_record_copy_img_preserve(VkCommandBuffer cmd, RDNA4Texture *t, const rdna4df_plan_t *pl, VkImageLayout savedLayout) {
    const int slot = pl->slot;
    rdna4df_imgreg_t g;
    const rdna4x_desc_t *const xd = rdna4x_desc((uint32_t)pl->inst);
    const uint32_t gw = xd ? xd->w : RDNA4S.pw, gh = xd ? xd->h : RDNA4S.ph, gp = xd ? xd->pitch_bytes : RDNA4S.pitch;
    VkBuffer *const slotBufs = xd ? RDNA4XI(pl->inst).buf : RDNA4S.buf;
    const VkDeviceSize all = (VkDeviceSize)gp * gh;
    const rdna4df_rect_t full = { 0, 0, (int32_t)gw, (int32_t)gh };
    const VkImage img = [t vkImage];
    const VkImageLayout srcLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (savedLayout != srcLay) {
        VkImageMemoryBarrier toSrc = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = savedLayout, .newLayout = srcLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &toSrc);
    } else {
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &mb, 0, NULL, 0, NULL);
    }
    if (pl->base >= 0) {
        VkBufferCopy bc = { .srcOffset = 0, .dstOffset = 0, .size = all };
        vkCmdCopyBuffer(cmd, slotBufs[pl->base], slotBufs[slot], 1, &bc);
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &mb, 0, NULL, 0, NULL);
    }
    if (rdna4df_img_region(pl->base >= 0 ? pl->rect : full, gw, gh, gp, 4, &g)) {
        VkBufferImageCopy bic = { .bufferOffset = g.buf_off, .bufferRowLength = g.row_len, .bufferImageHeight = 0,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)g.x, (int32_t)g.y, 0 }, .imageExtent = { g.w, g.h, 1 } };
        vkCmdCopyImageToBuffer(cmd, img, srcLay, slotBufs[slot], 1, &bic);
        atomic_fetch_add(&rdna4s_imgcopies, 1);
    }
    if (savedLayout != srcLay) {
        VkImageMemoryBarrier back = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = srcLay, .newLayout = savedLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, NULL, 0, NULL, 1, &back);
    } else {
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 1, &mb, 0, NULL, 0, NULL);
    }
}

- (BOOL)rdna4Finish:(NSError **)err {
    if (_ended) return _encErr == nil;
    _ended = YES;
    if (_encErr) { if (err) *err = _encErr; return NO; }   // never submit a command buffer whose encoding failed
    // Only writes since the previous segment boundary. A signal segment already flushed and
    // cleared _eventDirty, so a CPU listener's later page changes cannot be overwritten here.
    [self rdna4FlushEventWrites:_vk];
    if (_encErr) { if (err) *err = _encErr; return NO; }
    {   // S5.2a: append barrier + copy (display texture's import -> a free scanout slot) + barrier; the completion block presents it
        RDNA4Texture *dt = nil; int nd = 0; uint32_t dmask = 0; const char *dfns = ""; BOOL dfinal = NO; const rdna4df_wr_t *dwr = NULL;
        int dmgon = rdna4s_damage_on();
        for (RDNA4Texture *t in _iow) if ([t rdna4IsDisp]) {   // the presented surface: the last presentable one (FINAL pass; with damage on also a SkyLight composite pass) in write order, else the last display surface written
            nd++; uint32_t m = 0; const char *f = ""; const rdna4df_wr_t *w = NULL;
            for (int i = 0; i < _ndw; i++) if (_dw[i].t == t) { m = _dw[i].mask; f = _dw[i].fns; w = &_dw[i].wr; break; }
            BOOL fin = (m & RDNA4DF_W_DRAW_FINAL) != 0 || (dmgon && (m & RDNA4DF_W_DRAW_COMP) != 0);
            if (!dt || fin || !dfinal) { dt = t; dmask = m; dfns = f; dfinal = fin; dwr = w; }
        }
        if (_shaderFallback) dmask |= RDNA4DF_W_SHADER_FALLBACK;
        if (nd > 1) { uint64_t m = atomic_fetch_add(&RDNA4S.multi, 1) + 1; if (m <= 8) RDNA4LOG("scanout: command buffer wrote %d display surfaces; the LAST one in write order is presented (study: frame-order ambiguity, #%llu)", nd, (unsigned long long)m); }
        if (dt) {
            _frame = YES; _cbcls = rdna4df_class(dmask) + 1; _cbdsid = [dt rdna4DispSid];
            BOOL imgsrc = [dt rdna4DispImgOnly];   // P6: a protected display surface: copy from its VkImage
            int pinst = 0, ptent = 0;   // bundle 13/15: the instance this frame is PLANNED for (0 = the DP, 1 = the monitor A, 2 = the monitor B) and whether the plan is only tentative (unknown surface: instance 0 only)
            BOOL take = rdna4s_disp_account(dmask, [dt rdna4DispSid], dfns, atomic_fetch_add(&RDNA4S.cbno, 1) + 1, dwr, &pinst, &ptent);   // native #12 P1/P2/D1: only a presentable frame takes a slot
            rdna4df_plan_t pl; pl.slot = -1; pl.inst = 0; pl.tent = 0;
            const rdna4x_desc_t *const pxd = rdna4x_desc((uint32_t)pinst);   // bundle 15: the planned instance's geometry (the DP's plane for instance 0)
            const uint32_t gw_ = pxd ? pxd->w : RDNA4S.pw, gh_ = pxd ? pxd->h : RDNA4S.ph, gp_ = pxd ? pxd->pitch_bytes : RDNA4S.pitch;
            const BOOL hdrPq = (!imgsrc && pinst == RDNA4X_PLAN_DP && rdna4s_hdr_surf_is_compute_pq([dt rdna4DispSid]));
            // bundle 17 (R-B1): the width / height check applies to EVERY frame, not only the image-sourced ones; a buffer-sourced frame (the surface's pages) also needs bytes-per-row == the plan's pitch (the copy reads pitch*height bytes of the surface)
            if (hdrPq) {
                const NSUInteger bpp = [dt bytesPerPixel];
                const NSUInteger sbpr = [dt rdna4IOSBytesPerRow];
                if (take && !((bpp == 4 || bpp == 8) && [dt width] == gw_ && [dt height] == gh_ && [dt rdna4Levels] == 1 && sbpr >= (NSUInteger)gw_ * bpp)) {
                    static _Atomic int rlHdr; if (atomic_fetch_add(&rlHdr, 1) < 8) RDNA4LOG_WARN("scanout: HDR display surface %u cannot be tone-mapped (%lux%lu bpp %lu bpr %lu; plan %ux%u): frame not copied", [dt rdna4DispSid], (unsigned long)[dt width], (unsigned long)[dt height], (unsigned long)bpp, (unsigned long)sbpr, gw_, gh_);
                    take = NO;
                }
            } else if (take && !((imgsrc ? rdna4df_img_ok(gw_, gh_, gp_, 4) : (BOOL)YES) && [dt bytesPerPixel] == 4 && [dt width] == gw_ && [dt height] == gh_ && [dt rdna4Levels] == 1 && (imgsrc || [dt rdna4IOSBytesPerRow] == gp_))) {   // refuse before a slot is taken
                static _Atomic int rl; if (atomic_fetch_add(&rl, 1) < 8) RDNA4LOG_WARN("scanout: display surface %u cannot be copied to the slot (%lux%lu bpp %lu bpr %lu, %s; plan %ux%u pitch %u): frame not copied", [dt rdna4DispSid], (unsigned long)[dt width], (unsigned long)[dt height], (unsigned long)[dt bytesPerPixel], (unsigned long)(imgsrc ? 0 : [dt rdna4IOSBytesPerRow]), imgsrc ? "no CPU mapping" : "buffer source", gw_, gh_, gp_);
                take = NO; }
            const BOOL vramImgSrc = imgsrc || [dt rdna4VramSurfCached];
            const BOOL useVramImg = vramImgSrc && !hdrPq;
            if (take && useVramImg && !imgsrc && !rdna4df_img_ok(gw_, gh_, gp_, 4)) take = NO;
            int sl = take ? rdna4s_plan(dwr, pinst, ptent, &pl) : -1;
            // A mapped display copy reads the IOSurface pages (whether path (a) or (b)), so a CPU update
            // after the signal is visible without touching the texture. A protected display surface or a
            // VRAM-resident display surface copies directly from its OPTIMAL VkImage into the scanout slot.
            if (sl >= 0) {
                const VkImageLayout savedDispLayout = useVramImg ? [dt layout] : VK_IMAGE_LAYOUT_UNDEFINED;
                if (_nq && (!useVramImg || savedDispLayout != VK_IMAGE_LAYOUT_UNDEFINED)) {
                    // Defer dispCopyVk allocation and recording until submit time so superseded-elided
                    // frames (96%+ during compositing bursts) avoid wasted VkCommandBuffer churn.
                    _curSegment->dispCopyPending = YES;
                    _curSegment->dispCopyVramImg = useVramImg;
                    _curSegment->dispCopyPlan = pl;
                    _curSegment->dispCopyTex = dt;
                    _curSegment->dispCopySavedLayout = savedDispLayout;
                } else {
                    rdna4_full_barrier(_vk);
                    if (useVramImg) rdna4s_record_copy_img(_vk, dt, &pl);
                    else rdna4s_record_copy(_vk, [dt rdna4DispBuf], [dt rdna4IOSOffset], &pl);
                    rdna4_full_barrier(_vk);
                }
                _dtex = dt; _dslot = sl; _dinst = pl.inst; _dcls = rdna4df_class(dmask); _dcid = pl.id; _dbid = pl.baseid; _dsid = [dt rdna4DispSid];
            }
            else if (take && !imgsrc) { _dlate = YES; _dtex = dt; _dinst = pinst; _dcls = rdna4df_class(dmask); _dsid = [dt rdna4DispSid]; }
            if (rdna4s_crc_on() && pinst == RDNA4X_PLAN_DP) { _dcrc = YES; _dtex = dt; }   // bundle 13: the CRC diagnostic reads the DP's slot: never a monitor B frame
        }
    }
    NSError *endError = nil;
    if (![self rdna4EndCurrentSegment:&endError]) { [self rdna4DispDone:VK_ERROR_UNKNOWN]; if (err) *err = endError; return NO; }
    if (_segments.count > 1 && _curSegment == _segments.lastObject && !_curSegment->hasWork &&
        !_curSegment->waits.count && !_curSegment->signals.count && !_curSegment->fenceWaits.count &&
        !_curSegment->fenceUpdates.count && !_curSegment->argumentIntents.count &&
        !_iow.count && !_iot.count)
        _curSegment->pruned = YES;
    for (RDNA4CommandSegment *segment in _segments.reverseObjectEnumerator) {
        if (segment->pruned) continue;
        segment->terminal = YES;
        break;
    }
    return YES;
}

- (void)rdna4EnsureScheduledWithError:(NSError *)err {
    if (_scheduleAfterPublish && err == nil) return;
    if (atomic_exchange(&_scheduledDelivered, 1)) return;
    [self didScheduleWithStartTime:_startTime endTime:rdna4_now() error:err];
    RDNA4LOGR("didSchedule sent (ok=%d)", err == nil);
}

- (BOOL)rdna4ClaimTerminal {
    return atomic_exchange(&_terminalClaimed, 1) == 0;
}
- (void)rdna4ReleaseCompletionRefs {
    // Release retained resources AFTER commandBufferDidComplete: so Metal
    // completion handlers still observe live resources during callback execution.
    [self rdna4ReleaseLogState];
    [_refs removeAllObjects];
    [_residencySnapshots removeAllObjects];
    [_residencyHeapResources removeAllObjects];
    if (_renderScratch && !_renderScratchInUse) {
        free(_renderScratch);
        _renderScratch = NULL;
    }
    if (_reusableBindings && !_reusableBindingsInUse) {
        [_reusableBindings clear];
        _reusableBindings = nil;
    }
    for (RDNA4CommandSegment *segment in _segments) {
        if (!segment->retirementUnknown) {
            [segment->argumentRefs removeAllObjects];
            [segment->commandRefs removeAllObjects];
            memset(segment->recentArgRefs, 0, sizeof segment->recentArgRefs);
            memset(segment->recentCmdRefs, 0, sizeof segment->recentCmdRefs);
            segment->dispCopyPending = NO;
            segment->dispCopyTex = nil;
        }
    }
}
- (void)rdna4DeliverTerminalSuccessWithQueue:(RDNA4CommandQueue *)queue {
    rdna4_capture_surfaces(_iot, _cbid);
    [self rdna4ClearHostActions];
    void (^done)(void) = ^{
        // Bump IOSurface seed after GPU write-back completes so WindowServer's Path (b)
        // seed-elided upload immediately detects cross-process Metal GPU redraws.
        for (RDNA4Texture *wt in self->_iow) {
            if ([wt rdna4VramSurfCached] || [wt rdna4HostReadOnly]) continue;
            IOSurfaceRef wios = [wt rdna4IOSRef];
            if (!wios || (rdna4_is_ws() && [wt rdna4IsDisp])) continue;
            if (IOSurfaceLock(wios, kIOSurfaceLockAvoidSync, NULL) == kIOReturnSuccess)
                IOSurfaceUnlock(wios, kIOSurfaceLockAvoidSync, NULL);
        }
        self->_scheduleAfterPublish = NO;
        [self rdna4EnsureScheduledWithError:nil];
        [self rdna4CBFence:VK_SUCCESS];
        [self rdna4DispDone:VK_SUCCESS];
        [self rdna4PoolDone];
        [self rdna4DrainLogState];
        [queue commandBufferDidComplete:self startTime:self->_startTime completionTime:rdna4_now() error:self->_encErr];
        [self rdna4ReleaseCompletionRefs];
        rdna4_mark_clean();
    };
    if ([queue respondsToSelector:@selector(rdna4EnqueueOrderedCompletion:failed:block:)])
        [queue rdna4EnqueueOrderedCompletion:self failed:NO block:done];
    else
        dispatch_async([queue rdna4CompletionQueue], ^{ done(); [queue rdna4DidComplete:self]; });
}

- (void)rdna4DeliverTerminalFailure:(NSError *)err queue:(RDNA4CommandQueue *)queue unresolved:(BOOL)unresolved fault:(VkResult)fault {
    [self rdna4ClearHostActions];
    [self rdna4CancelUnsubmittedArgumentIntents];
    [self rdna4FailPendingFenceUpdates:fault];
    [self rdna4FailPendingSignals];
    if (unresolved) rdna4_quarantine(self, fault == VK_SUCCESS ? VK_ERROR_UNKNOWN : fault);
    void (^done)(void) = ^{
        [self rdna4EnsureScheduledWithError:err];
        if (!unresolved) {
            [self rdna4PoolDone];
            if (self->_cbSubmitLogged) [self rdna4CBFence:(int)(fault == VK_SUCCESS ? VK_ERROR_UNKNOWN : fault)];
            else [self rdna4CBDropWithError:err fault:(fault == VK_SUCCESS ? VK_ERROR_UNKNOWN : fault)];
            [self rdna4DispDone:VK_ERROR_UNKNOWN];
        } else {
            [self rdna4CommitComplete];
            [self rdna4CBFence:(int)fault];
        }
        [queue commandBufferDidComplete:self startTime:self->_startTime completionTime:rdna4_now() error:err];
        if (!unresolved) [self rdna4ReleaseCompletionRefs];
    };
    if ([queue respondsToSelector:@selector(rdna4EnqueueOrderedCompletion:failed:block:)])
        [queue rdna4EnqueueOrderedCompletion:self failed:YES block:done];
    else
        dispatch_async([queue rdna4CompletionQueue], ^{ done(); [queue rdna4DidComplete:self]; });
}
- (void)rdna4TerminalSuccessWithQueue:(RDNA4CommandQueue *)queue {
    if (![self rdna4ClaimTerminal]) return;
    [self rdna4DeliverTerminalSuccessWithQueue:queue];
}
- (void)rdna4TerminalFailure:(NSError *)err queue:(RDNA4CommandQueue *)queue unresolved:(BOOL)unresolved fault:(VkResult)fault {
    if (![self rdna4ClaimTerminal]) return;
    [self rdna4DeliverTerminalFailure:err queue:queue unresolved:unresolved fault:fault];
}

// The completion of a segment: the fence result `r`, the delivered flag of the test
// hook and the (optional) error the wait already built. Runs ON the serial completion
// queue, so every delivery stays ordered.
- (void)rdna4FenceDone:(RDNA4CommandSegment *)segment queue:(RDNA4CommandQueue *)queue r:(VkResult)r t1:(uint64_t)t1 slices:(int)slices
             delivered:(BOOL)delivered werr:(NSError *)werr {
    if (r != VK_SUCCESS && !werr)
        werr = rdna4_err(54, [NSString stringWithFormat:@"the GPU fence = %d%s", r, r == VK_ERROR_DEVICE_LOST ? " (DEVICE_LOST)" : r == VK_TIMEOUT ? " (TIMEOUT: HUNG?)" : ""]);
    { uint64_t tg_ = rdna4_now() - t1; rdna4t_add(&T1.gpu, tg_); if (self->_frame) rdna4t_add(&T1.fgpu, tg_); }
    RDNA4LOGR("segment fence wait done = %d after %d slice(s)", r, slices);
    BOOL terminal = NO;
    BOOL terminalClaimed = NO;
    pthread_mutex_lock(&self->_smu);
    if (segment->gfxInflightCounted) {
        segment->gfxInflightCounted = NO;
        atomic_fetch_sub_explicit(&rdna4_gfx_inflight, 1u, memory_order_release);
    }
    if (r == VK_SUCCESS) segment->done = YES;
    terminal = segment->terminal;
    if (!delivered && (r != VK_SUCCESS || terminal)) terminalClaimed = [self rdna4ClaimTerminal];
    pthread_mutex_unlock(&self->_smu);
    if (r == VK_SUCCESS) {
        [self rdna4SignalSegment:segment releaseRefs:(delivered || !terminal)];
        if (delivered) {
            [self rdna4CBFence:VK_SUCCESS];
            [self rdna4DispDone:VK_SUCCESS];
            [self rdna4PoolDone];
            [self rdna4ReleaseCompletionRefs];
            [queue rdna4DidComplete:self];
            rdna4_mark_clean();
        } else if (terminalClaimed) {
            [self rdna4DeliverTerminalSuccessWithQueue:queue];
        } else if (!terminal) {
            pthread_mutex_lock(&self->_smu);
            self->_inFlight = NO;
            pthread_mutex_unlock(&self->_smu);
            [queue rdna4Kick];
        }
        return;
    }
    if (delivered) {
        [self rdna4CommitComplete];
        [self rdna4FailPendingFenceUpdates:r];
        rdna4_quarantine(self, r);
        if ([queue respondsToSelector:@selector(rdna4DidComplete:failed:)]) [queue rdna4DidComplete:self failed:YES];
        else [queue rdna4DidComplete:self];
        return;
    }
    if (terminalClaimed) [self rdna4DeliverTerminalFailure:werr queue:queue unresolved:YES fault:r];
}
// Production wait: run bounded vkWaitForFences slices on a concurrent waiter queue
// so a stuck fence never blocks the serial completion queue or other queues, and
// normal completions wake immediately from kernel n1c_wait (no 2 ms timer floor).
- (void)rdna4FenceWait:(RDNA4CommandSegment *)segment queue:(RDNA4CommandQueue *)queue {
    static _Atomic int testUsed;
    static long testMs = -1;
    if (testMs < 0) { const char *e = garnet_getenv("GARNET_TEST_TIMEOUT_MS", "RDNA4M_TEST_TIMEOUT_MS"); testMs = e ? atol(e) : 0; }
    BOOL testWait = testMs > 0 && atomic_exchange(&testUsed, 1) == 0;
    long tms = testMs;
    uint64_t t1 = _readyTime;
    uint64_t tenq = rdna4_now();
    if (!testWait) {
        dispatch_queue_t completionQueue = [queue rdna4CompletionQueue];
        const rdna4_fence_wait_ctx waitCtx = { .fence = segment->fence, .cbid = _cbid, .t1 = t1 };
        // Transfer +1 refs to completionQueue so the waiter thread never retains or
        // deallocates self/segment/queue after handoff.
        CFTypeRef cbRef = CFBridgingRetain(self);
        CFTypeRef segRef = CFBridgingRetain(segment);
        CFTypeRef qRef = CFBridgingRetain(queue);
        dispatch_async(rdna4_fence_wait_queue(), ^{
            rdna4t_add(&T1.wake, rdna4_now() - tenq);
            rdna4_fence_wait_ctx ctx = waitCtx;
            int slices = 0;
            const VkResult r = (VkResult)rdna4fw_wait_bounded(
                rdna4_fence_wait_slice, &ctx, 0, RDNA4FW_MAX_SLICES, RDNA4FW_SLICE_NS,
                rdna4_fence_wait_pending, &slices);
            if (r == VK_TIMEOUT) {
                const uint64_t now = rdna4_now();
                const uint64_t elapsedMs = now > t1 ? (now - t1) / 1000000ULL : 0ULL;
                RDNA4LOG_ERR("FENCE STALL: command buffer %llu: the GPU fence did not signal within %llu ms (%d slice(s)); failing this submission",
                             (unsigned long long)ctx.cbid, (unsigned long long)elapsedMs, slices);
            }
            dispatch_async(completionQueue, ^{
                RDNA4CommandBuffer *cb = (__bridge_transfer RDNA4CommandBuffer *)cbRef;
                RDNA4CommandSegment *seg = (__bridge_transfer RDNA4CommandSegment *)segRef;
                RDNA4CommandQueue *q = (__bridge_transfer RDNA4CommandQueue *)qRef;
                [cb rdna4FenceDone:seg queue:q r:r t1:t1 slices:slices delivered:NO werr:nil];
            });
        });
        return;
    }
    dispatch_async([queue rdna4CompletionQueue], ^{
        rdna4t_add(&T1.wake, rdna4_now() - tenq);
        NSError *werr = nil;
        VkResult r = vkWaitForFences(RDNA4R.dev, 1, &segment->fence, VK_TRUE, (uint64_t)tms * 1000000ULL);
        int slices = 1;
        BOOL delivered = NO;
        RDNA4LOG("TEST_TIMEOUT: first fence wait of %ld ms = %d", tms, r);
        if (r == VK_TIMEOUT && !self->_hasEvents && atomic_exchange(&self->_terminalClaimed, 1) == 0) {
            werr = rdna4_err(54, [NSString stringWithFormat:@"vkWaitForFences = %d (TIMEOUT after %ld ms; test hook, GPU still busy)", r, tms]);
            [queue commandBufferDidComplete:self startTime:t1 completionTime:rdna4_now() error:werr];
            RDNA4LOG("TEST_TIMEOUT: commandBufferDidComplete(error) sent; still waiting the fence before release");
            delivered = YES;
        }
        if (r == VK_TIMEOUT) {
            rdna4_fence_wait_ctx ctx = { .fence = segment->fence, .cbid = self->_cbid, .t1 = t1 };
            r = (VkResult)rdna4fw_wait_bounded(
                rdna4_fence_wait_slice, &ctx, slices, RDNA4FW_MAX_SLICES, RDNA4FW_SLICE_NS,
                NULL, &slices);
        }
        [self rdna4FenceDone:segment queue:queue r:r t1:t1 slices:slices delivered:delivered werr:werr];
    });
}

- (BOOL)rdna4PrepareLinearImages:(RDNA4CommandSegment *)segment error:(NSError **)error {
    const NSUInteger scratchLength = rdna4_linear_init_scratch_length(segment);
    if (!scratchLength) return YES;
    RDNA4Buffer *saved = [[RDNA4Buffer alloc] initWithDevice:[self device] length:scratchLength
        options:MTLResourceStorageModePrivate | RDNA4_OPT_NOZERO error:error];
    if (!saved) return NO;
    [segment->commandRefs addObject:saved];

    VkCommandBuffer init = VK_NULL_HANDLE;
    VkResult result = VK_SUCCESS;
    if (_nq) {
        init = segment->isComputeQueue ? [_nq rdna4TakeComputeCmdBuf:error] : [_nq rdna4TakeCmdBuf:error];
        if (!init) result = VK_ERROR_OUT_OF_HOST_MEMORY;
    } else {
        VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = VK_NULL_HANDLE, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        rdna4_qlock();
        result = vkAllocateCommandBuffers(RDNA4R.dev, &ai, &init);
        pthread_mutex_unlock(&RDNA4R.qlock);
    }
    if (result == VK_SUCCESS) {
        segment->linearInit = init;
        VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        result = vkBeginCommandBuffer(init, &begin);
    }
    if (result != VK_SUCCESS) {
        if (error) *error = rdna4_err(55, [NSString stringWithFormat:@"IOSurface initialization command begin = %d", result]);
        return NO;
    }
    return rdna4_record_linear_images(init, segment, saved, error);
}

- (BOOL)rdna4AdvanceWithQueue:(RDNA4CommandQueue *)queue {
    pthread_mutex_lock(&_smu);
    if (atomic_load(&_terminalClaimed) || _inFlight) {
        pthread_mutex_unlock(&_smu);
        return NO;
    }
    if (_prepareErr) {
        NSError *error = _prepareErr;
        BOOL claimed = [self rdna4ClaimTerminal];
        pthread_mutex_unlock(&_smu);
        if (claimed) [self rdna4DeliverTerminalFailure:error queue:queue unresolved:NO fault:VK_ERROR_UNKNOWN];
        return NO;
    }
    if (!_prepared) {
        NSError *error = rdna4_err(55, @"command buffer reached the scheduler without preparation");
        BOOL claimed = [self rdna4ClaimTerminal];
        pthread_mutex_unlock(&_smu);
        if (claimed) [self rdna4DeliverTerminalFailure:error queue:queue unresolved:NO fault:VK_ERROR_UNKNOWN];
        return NO;
    }
    RDNA4CommandSegment *segment = nil;
    while (_nextSegment < _segments.count) {
        segment = _segments[_nextSegment];
        if (!segment->pruned) break;
        _nextSegment++;
    }
    if (!segment || _nextSegment >= _segments.count) {
        NSError *error = rdna4_err(55, @"command buffer has no submit-ready segment");
        BOOL claimed = [self rdna4ClaimTerminal];
        pthread_mutex_unlock(&_smu);
        if (claimed) [self rdna4DeliverTerminalFailure:error queue:queue unresolved:NO fault:VK_ERROR_UNKNOWN];
        return NO;
    }
    VkResult fault = (VkResult)atomic_load(&rdna4_submit_fault);
    if (fault != VK_SUCCESS) {
        NSError *error = rdna4_err(53, @"An earlier GPU submission is unresolved; restart the process before submitting again");
        BOOL claimed = [self rdna4ClaimTerminal];
        pthread_mutex_unlock(&_smu);
        if (claimed) [self rdna4DeliverTerminalFailure:error queue:queue unresolved:NO fault:fault];
        return NO;
    }
    NSError *error = nil;
    int ready = [self rdna4WaitsReady:segment error:&error];
    if (ready == 0) {
        pthread_mutex_unlock(&_smu);
        return YES;
    }
    if (ready < 0) {
        BOOL claimed = [self rdna4ClaimTerminal];
        pthread_mutex_unlock(&_smu);
        if (claimed) [self rdna4DeliverTerminalFailure:error queue:queue unresolved:NO fault:VK_ERROR_UNKNOWN];
        return NO;
    }

    if (segment->hostOnly) {
        if (segment->hostActionAccepted) {
            BOOL terminal = segment->terminal;
            BOOL terminalClaimed = terminal ? [self rdna4ClaimTerminal] : NO;
            segment->done = YES;
            _nextSegment++;
            pthread_mutex_unlock(&_smu);
            if (terminal) {
                if (terminalClaimed) [self rdna4DeliverTerminalSuccessWithQueue:queue];
            } else {
                [queue rdna4Kick];
            }
            return NO;
        }
        if (segment->hostActionRunning) {
            pthread_mutex_unlock(&_smu);
            return YES;
        }

        BOOL (^action)(NSError **) = segment->hostAction;
        if (!action) {
            NSError *failure = rdna4_err(67, @"ordered host action has no runnable block");
            segment->hostActionAccepted = YES;
            segment->done = YES;
            _nextSegment++;
            BOOL claimed = [self rdna4ClaimTerminal];
            pthread_mutex_unlock(&_smu);
            if (claimed) [self rdna4DeliverTerminalFailure:failure queue:queue unresolved:NO fault:VK_ERROR_UNKNOWN];
            return NO;
        }

        segment->hostActionRunning = YES;
        segment->hostAction = nil;
        _inFlight = YES;
        pthread_mutex_unlock(&_smu);

        NSError *actionError = nil;
        BOOL accepted = NO;
        @try {
            accepted = action(&actionError);
        } @catch (NSException *exception) {
            actionError = rdna4_err(67, [NSString stringWithFormat:@"ordered host action raised: %@",
                                         exception.reason ?: @"unknown exception"]);
        }

        pthread_mutex_lock(&_smu);
        segment->hostActionRunning = NO;
        segment->hostActionAccepted = YES;
        segment->done = YES;
        _nextSegment++;
        _inFlight = NO;
        if (!accepted) {
            NSError *failure = actionError ?: rdna4_err(67, @"ordered host action was rejected without an error");
            BOOL claimed = [self rdna4ClaimTerminal];
            pthread_mutex_unlock(&_smu);
            if (claimed) [self rdna4DeliverTerminalFailure:failure queue:queue unresolved:NO fault:VK_ERROR_UNKNOWN];
            return NO;
        }

        BOOL terminal = segment->terminal;
        BOOL terminalClaimed = terminal ? [self rdna4ClaimTerminal] : NO;
        pthread_mutex_unlock(&_smu);
        if (terminal) {
            if (terminalClaimed) [self rdna4DeliverTerminalSuccessWithQueue:queue];
        } else {
            [queue rdna4Kick];
        }
        return NO;
    }

    if (![self rdna4PrepareLinearImages:segment error:&error]) {
        BOOL claimed = [self rdna4ClaimTerminal];
        pthread_mutex_unlock(&_smu);
        if (claimed) [self rdna4DeliverTerminalFailure:error ?: rdna4_err(55, @"IOSurface initialization failed")
            queue:queue unresolved:NO fault:VK_ERROR_UNKNOWN];
        return NO;
    }

    const VkSemaphore orderSem = (queue && [queue respondsToSelector:@selector(rdna4OrderSemaphore)])
        ? [queue rdna4OrderSemaphore] : VK_NULL_HANDLE;
    const BOOL submitCompute = segment->isComputeQueue && RDNA4R.asyncComputeOn &&
        RDNA4R.computeQ != VK_NULL_HANDLE && RDNA4R.managedSem != VK_NULL_HANDLE;
    // Resolve any cross-queue timeline dependency BEFORE acquiring RDNA4R.qlock / RDNA4R.computeQlock
    // so a blocking producer wait never stalls unrelated MTLCommandQueues on the process-wide queue lock.
    uint64_t preWait = 0u;
    if (orderSem != VK_NULL_HANDLE && RDNA4R.waitSemaphores &&
        [queue respondsToSelector:@selector(rdna4PendingCrossQueueWaitForCompute:)]) {
        preWait = [queue rdna4PendingCrossQueueWaitForCompute:submitCompute];
        if (preWait > 0u) {
            _inFlight = YES;
            pthread_mutex_unlock(&_smu);
            VkSemaphoreWaitInfo wi = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                .semaphoreCount = 1u,
                .pSemaphores = &orderSem,
                .pValues = &preWait,
            };
            const VkResult wr = RDNA4R.waitSemaphores(RDNA4R.dev, &wi, 30000000000ull);
            pthread_mutex_lock(&_smu);
            _inFlight = NO;
            if (wr != VK_SUCCESS) {
                if (wr != VK_TIMEOUT) atomic_store(&rdna4_submit_fault, (int)wr);
                error = rdna4_err(53, [NSString stringWithFormat:@"cross-queue timeline wait = %d", wr]);
                BOOL claimed = [self rdna4ClaimTerminal];
                pthread_mutex_unlock(&_smu);
                if (claimed) [self rdna4DeliverTerminalFailure:error queue:queue unresolved:NO fault:wr];
                return NO;
            }
        }
    }

    static int tlBatchDisabled = -1;
    if (tlBatchDisabled < 0) {
        const char *e = getenv("GARNET_NO_TIMELINE_BATCH");
        tlBatchDisabled = (e && e[0] == '1' && e[1] == '\0') ? 1 : 0;
    }
    static long tlTestMs = -1;
    if (tlTestMs < 0) {
        const char *e = garnet_getenv("GARNET_TEST_TIMEOUT_MS", "RDNA4M_TEST_TIMEOUT_MS");
        tlTestMs = e ? atol(e) : 0;
    }
    const BOOL useTimelineWaiter =
        garnet_qp_can_use_timeline_waiter(
            orderSem != VK_NULL_HANDLE ? 1 : 0,
            RDNA4R.waitSemaphores != NULL ? 1 : 0,
            RDNA4R.getSemaphoreCounterValue != NULL ? 1 : 0,
            rdna4_is_ws() ? 1 : 0,
            tlTestMs > 0 ? 1 : 0,
            1ULL,
            tlBatchDisabled) &&
        [queue respondsToSelector:@selector(rdna4EnqueueTimelineWait:segment:targetSeq:t1:)];
    VkFence fence = VK_NULL_HANDLE;
    VkResult r = VK_SUCCESS;
    if (!useTimelineWaiter) {
        r = rdna4_fence_take(&fence);
        if (r != VK_SUCCESS) {
            error = rdna4_err(52, [NSString stringWithFormat:@"vkCreateFence = %d", r]);
            BOOL claimed = [self rdna4ClaimTerminal];
            pthread_mutex_unlock(&_smu);
            if (claimed) [self rdna4DeliverTerminalFailure:error queue:queue unresolved:NO fault:r];
            return NO;
        }
    }
    segment->fence = fence;
    _fence = fence;
    const BOOL hasDispCopy = segment->dispCopyVk != VK_NULL_HANDLE || segment->dispCopyPending;
    const BOOL pendingNewerSameSid = (hasDispCopy && _dslot >= 0 && _dsid)
        ? [queue rdna4PendingHasNewerSid:_dsid after:self] : NO;
    BOOL submitAttempted = NO, nativeDone = NO, elidedDispCopy = NO;
    uint64_t argumentSubmissionEpoch = 0;
    uint64_t submittedOrderSeq = 0;
    if (rdna4_vs_enabled()) rdna4_vs_note_submit(rdna4_now());
    if (submitCompute) {
        // Dedicated compute queue: when dirty Managed dual-copy buffers exist and no GFX
        // ordering dependency or in-flight GFX work requires cross-queue serialization,
        // record managedInit on computeQ and submit [managedInit, linearInit, vk] in a
        // single vkQueueSubmit (avoiding cross-queue managedSem timeline waits).
        // Sequence dirtyNow strictly before prepNow (C11 function-arg evaluation is unsequenced).
        const uint32_t dirtyNow = rdna4_managed_any_dirty_count();
        const uint32_t prepNow = atomic_load_explicit(&RDNA4R.managedPrepActive, memory_order_acquire);
        const BOOL needManagedFlush = garnet_managed_submit_flush_needed(dirtyNow, prepNow, 1, 0) != 0;
        const BOOL hasCompPool = (_nq != nil && [_nq computePool] != VK_NULL_HANDLE);
        BOOL tryComputeManaged = NO;
        if (needManagedFlush && dirtyNow != 0u && hasCompPool) {
            const uint64_t pubGfxEarly = atomic_load_explicit(&RDNA4R.managedSeqPublished, memory_order_acquire);
            const uint64_t doneEarly = rdna4_managed_refresh_completed(pubGfxEarly);
            tryComputeManaged = garnet_managed_compute_single_submit_ok(
                1, preWait,
                atomic_load_explicit(&rdna4_gfx_inflight, memory_order_acquire),
                prepNow, pubGfxEarly, doneEarly, 1) != 0;
        }
        VkCommandBuffer preAllocCompInit = VK_NULL_HANDLE;
        if (tryComputeManaged) {
            preAllocCompInit = [_nq rdna4TakeComputeCmdBuf:&error];
            if (preAllocCompInit == VK_NULL_HANDLE) {
                error = nil;
                tryComputeManaged = NO;
            }
        }
        BOOL computeManagedHandled = NO;
        if (tryComputeManaged) {
            BOOL compInitConsumed = NO;
            rdna4_compute_qlock();
            r = (VkResult)atomic_load(&rdna4_submit_fault);
            if (r == VK_SUCCESS) {
                const uint32_t gfxInflight = atomic_load_explicit(&rdna4_gfx_inflight, memory_order_acquire);
                const uint32_t prepActive = atomic_load_explicit(&RDNA4R.managedPrepActive, memory_order_acquire);
                const uint64_t pubGfxSeq = atomic_load_explicit(&RDNA4R.managedSeqPublished, memory_order_acquire);
                const uint64_t doneSeq = rdna4_managed_refresh_completed(pubGfxSeq);
                if (garnet_managed_compute_single_submit_ok(1, preWait, gfxInflight, prepActive,
                                                            pubGfxSeq, doneSeq, 1)) {
                    atomic_fetch_add_explicit(&RDNA4R.managedPrepActive, 1u, memory_order_acq_rel);
                    pthread_mutex_lock(&rdna4_managed_submit_mu);
                    const uint32_t gfxInflight2 = atomic_load_explicit(&rdna4_gfx_inflight, memory_order_acquire);
                    const uint64_t pubGfxSeq2 = atomic_load_explicit(&RDNA4R.managedSeqPublished, memory_order_acquire);
                    const uint64_t doneSeq2 = rdna4_managed_refresh_completed(pubGfxSeq2);
                    if (garnet_managed_compute_single_submit_ok(1, preWait, gfxInflight2, 0u,
                                                                pubGfxSeq2, doneSeq2, 1)) {
                        computeManagedHandled = YES;
                        if (![self rdna4PrepareManagedUploadsLocked:segment isCompute:YES
                                                        preAllocCmd:preAllocCompInit
                                                        cmdConsumed:&compInitConsumed
                                                              error:&error]) {
                            r = VK_ERROR_OUT_OF_HOST_MEMORY;
                        }
                        if (r == VK_SUCCESS) {
                            if (!_cbSubmitLogged) {
                                [self rdna4CBSubmit:_startTime];
                                _cbSubmitLogged = YES;
                            }
                            VkCommandBuffer commands[3];
                            uint32_t cmdCount = 0;
                            if (segment->managedInit) commands[cmdCount++] = segment->managedInit;
                            if (segment->linearInit) commands[cmdCount++] = segment->linearInit;
                            commands[cmdCount++] = segment->vk;
                            VkSemaphore waitSems[1];
                            uint64_t waitVals[1];
                            VkPipelineStageFlags waitStages[1];
                            uint32_t waitCount = 0;
                            VkSemaphore sigSems[2];
                            uint64_t sigVals[2];
                            uint32_t sigCount = 0;
                            VkTimelineSemaphoreSubmitInfo tsi = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
                            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                .commandBufferCount = cmdCount, .pCommandBuffers = commands };
                            garnet_async_submit_order_t ord = { 0u, 0u };
                            if (orderSem != VK_NULL_HANDLE) {
                                ord = [queue rdna4NextOrderForCompute:YES];
                                submittedOrderSeq = ord.signal_value;
                                sigSems[sigCount] = orderSem;
                                sigVals[sigCount] = ord.signal_value;
                                sigCount++;
                                if (ord.wait_value > 0u) {
                                    waitSems[waitCount] = orderSem;
                                    waitVals[waitCount] = ord.wait_value;
                                    waitStages[waitCount] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
                                    waitCount++;
                                }
                            }
                            uint64_t sigCompManagedSeq = 0ull;
                            if (segment->managedInit != VK_NULL_HANDLE && RDNA4R.managedSem != VK_NULL_HANDLE) {
                                sigCompManagedSeq = ++RDNA4R.managedSeq;
                                sigSems[sigCount] = RDNA4R.managedSem;
                                sigVals[sigCount] = sigCompManagedSeq;
                                sigCount++;
                            }
                            if (waitCount > 0u) {
                                tsi.waitSemaphoreValueCount = waitCount;
                                tsi.pWaitSemaphoreValues = waitVals;
                                si.waitSemaphoreCount = waitCount;
                                si.pWaitSemaphores = waitSems;
                                si.pWaitDstStageMask = waitStages;
                                si.pNext = &tsi;
                            }
                            if (sigCount > 0u) {
                                tsi.signalSemaphoreValueCount = sigCount;
                                tsi.pSignalSemaphoreValues = sigVals;
                                si.signalSemaphoreCount = sigCount;
                                si.pSignalSemaphores = sigSems;
                                si.pNext = &tsi;
                            }
                            submitAttempted = YES;
                            r = vkQueueSubmit(RDNA4R.computeQ, 1, &si, fence);
                            if (r != VK_SUCCESS) atomic_store(&rdna4_submit_fault, (int)r);
                            else {
                                if (sigCompManagedSeq > 0ull)
                                    atomic_store_explicit(&rdna4_managed_comp_seq_pub, sigCompManagedSeq, memory_order_release);
                                if (segment->linearInit)
                                    for (RDNA4Texture *texture in segment->touches)
                                        if ([texture rdna4IOSLinearNeedsInit]) [texture rdna4IOSLinearDidSubmit];
                                argumentSubmissionEpoch = rdna4_argument_next_submission_epoch();
                            }
                        }
                    }
                    pthread_mutex_unlock(&rdna4_managed_submit_mu);
                    atomic_fetch_sub_explicit(&RDNA4R.managedPrepActive, 1u, memory_order_acq_rel);
                }
            } else {
                computeManagedHandled = YES;
            }
            pthread_mutex_unlock(&RDNA4R.computeQlock);
            if (!compInitConsumed && preAllocCompInit != VK_NULL_HANDLE)
                [_nq rdna4GiveComputeCmdBuf:preAllocCompInit];
        }
        if (!computeManagedHandled) {
        if (needManagedFlush) {
            rdna4_qlock();
            r = (VkResult)atomic_load(&rdna4_submit_fault);
            if (r == VK_SUCCESS &&
                (rdna4_managed_any_dirty_count() != 0u ||
                 atomic_load_explicit(&RDNA4R.managedPrepActive, memory_order_acquire) != 0u)) {
                atomic_fetch_add_explicit(&RDNA4R.managedPrepActive, 1u, memory_order_acq_rel);
                pthread_mutex_lock(&rdna4_managed_submit_mu);
                if (rdna4_managed_any_dirty_count() != 0u) {
                    if (![self rdna4PrepareManagedUploadsGfxLocked:segment error:&error]) {
                        r = VK_ERROR_OUT_OF_HOST_MEMORY;
                    } else if (segment->managedInit != VK_NULL_HANDLE) {
                        const uint64_t pubCompSeq = atomic_load_explicit(&rdna4_managed_comp_seq_pub, memory_order_acquire);
                        const uint64_t doneCompSeq = rdna4_managed_refresh_completed(pubCompSeq);
                        const uint64_t upSeq = ++RDNA4R.managedSeq;
                        VkPipelineStageFlags mWaitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
                        VkTimelineSemaphoreSubmitInfo mtsi = {
                            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                            .signalSemaphoreValueCount = 1u,
                            .pSignalSemaphoreValues = &upSeq,
                        };
                        VkSubmitInfo msi = {
                            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                            .pNext = &mtsi,
                            .commandBufferCount = 1u,
                            .pCommandBuffers = &segment->managedInit,
                            .signalSemaphoreCount = 1u,
                            .pSignalSemaphores = &RDNA4R.managedSem,
                        };
                        if (garnet_managed_compute_wait_needed_ex(pubCompSeq, doneCompSeq) != 0) {
                            mtsi.waitSemaphoreValueCount = 1u;
                            mtsi.pWaitSemaphoreValues = &pubCompSeq;
                            msi.waitSemaphoreCount = 1u;
                            msi.pWaitSemaphores = &RDNA4R.managedSem;
                            msi.pWaitDstStageMask = &mWaitStage;
                        }
                        submitAttempted = YES;
                        r = vkQueueSubmit(RDNA4R.q, 1, &msi, VK_NULL_HANDLE);
                        if (r == VK_SUCCESS)
                            atomic_store_explicit(&RDNA4R.managedSeqPublished, upSeq, memory_order_release);
                        else
                            atomic_store(&rdna4_submit_fault, (int)r);
                    }
                }
                pthread_mutex_unlock(&rdna4_managed_submit_mu);
                atomic_fetch_sub_explicit(&RDNA4R.managedPrepActive, 1u, memory_order_acq_rel);
            }
            pthread_mutex_unlock(&RDNA4R.qlock);
        }
        if (r == VK_SUCCESS) {
            rdna4_compute_qlock();
            r = (VkResult)atomic_load(&rdna4_submit_fault);
            if (r == VK_SUCCESS) {
                if (!_cbSubmitLogged) {
                    [self rdna4CBSubmit:_startTime];
                    _cbSubmitLogged = YES;
                }
                VkCommandBuffer commands[2];
                uint32_t cmdCount = 0;
                if (segment->linearInit) commands[cmdCount++] = segment->linearInit;
                commands[cmdCount++] = segment->vk;
                VkSemaphore waitSems[2];
                uint64_t waitVals[2];
                VkPipelineStageFlags waitStages[2];
                uint32_t waitCount = 0;
                VkTimelineSemaphoreSubmitInfo tsi = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
                VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                    .commandBufferCount = cmdCount, .pCommandBuffers = commands };
                garnet_async_submit_order_t ord = { 0u, 0u };
                if (orderSem != VK_NULL_HANDLE) {
                    ord = [queue rdna4NextOrderForCompute:YES];
                    submittedOrderSeq = ord.signal_value;
                    tsi.signalSemaphoreValueCount = 1u;
                    tsi.pSignalSemaphoreValues = &ord.signal_value;
                    si.pNext = &tsi;
                    si.signalSemaphoreCount = 1u;
                    si.pSignalSemaphores = &orderSem;
                    if (ord.wait_value > 0u) {
                        waitSems[waitCount] = orderSem;
                        waitVals[waitCount] = ord.wait_value;
                        waitStages[waitCount] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
                        waitCount++;
                    }
                }
                const uint64_t pubManagedSeq = atomic_load_explicit(&RDNA4R.managedSeqPublished, memory_order_acquire);
                const uint64_t doneManagedSeq = rdna4_managed_refresh_completed(pubManagedSeq);
                if (garnet_managed_compute_wait_needed_ex(pubManagedSeq, doneManagedSeq) != 0 &&
                    RDNA4R.managedSem != VK_NULL_HANDLE) {
                    waitSems[waitCount] = RDNA4R.managedSem;
                    waitVals[waitCount] = pubManagedSeq;
                    waitStages[waitCount] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                            VK_PIPELINE_STAGE_TRANSFER_BIT |
                                            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
                    waitCount++;
                    si.pNext = &tsi;
                }
                if (waitCount > 0u) {
                    tsi.waitSemaphoreValueCount = waitCount;
                    tsi.pWaitSemaphoreValues = waitVals;
                    si.waitSemaphoreCount = waitCount;
                    si.pWaitSemaphores = waitSems;
                    si.pWaitDstStageMask = waitStages;
                }
                submitAttempted = YES;
                r = vkQueueSubmit(RDNA4R.computeQ, 1, &si, fence);
                if (r != VK_SUCCESS) atomic_store(&rdna4_submit_fault, (int)r);
                else {
                    if (segment->linearInit)
                        for (RDNA4Texture *texture in segment->touches)
                            if ([texture rdna4IOSLinearNeedsInit]) [texture rdna4IOSLinearDidSubmit];
                    argumentSubmissionEpoch = rdna4_argument_next_submission_epoch();
                }
            }
            pthread_mutex_unlock(&RDNA4R.computeQlock);
        }
        }
    } else {
    uint64_t tLock = rdna4_now(); rdna4_qlock(); tLock = rdna4_now() - tLock;
    if (tLock > 250000000ull) RDNA4LOG_WARN("SUBMIT STALL: the queue lock was held for %.1f ms before command buffer %llu (a frame thread waits here: the display freezes)", (double)tLock / 1e6, (unsigned long long)_cbid);
    r = (VkResult)atomic_load(&rdna4_submit_fault);
    if (r == VK_SUCCESS) {
        [self rdna4DispSourceWrites:segment];
        if (_shaderFallback || (segment->terminal && !_dispSeqLogged)) {
            [self rdna4DispSeq];
            _dispSeqLogged = YES;
        }
        if (hasDispCopy && _dslot >= 0) {
            int elidedSlot = -1;
            pthread_mutex_lock(&RDNA4S.mu);
            rdna4df_t *const dsm = rdna4x_desc((uint32_t)_dinst) ? &RDNA4XI(_dinst).sm : &RDNA4S.sm;
            if (garnet_qp_should_elide_dcopy(1, _dslot, dsm->damage,
                                             rdna4df_is_superseded(dsm, _dslot),
                                             pendingNewerSameSid ? 1 : 0) &&
                dsm->inflight[_dslot]) {
                elidedSlot = _dslot;
                rdna4df_unsupersede(dsm, _dslot);
                rdna4df_release_slot(dsm, _dslot);
                dsm->superseded++;
                // Trailing RENDER_COMP commits already arm holdAdapt in rdna4DisplayCommit;
                // FINAL->FINAL elision must not re-arm hold or rewind last_final_tcommit.
                _dslot = -1; _dcid = 0; _dbid = 0;
            }
            pthread_mutex_unlock(&RDNA4S.mu);
            if (elidedSlot >= 0) {
                elidedDispCopy = YES;
                segment->dispCopyPending = NO;
                segment->dispCopyTex = nil;
                rdna4cbl_skip(_dsid, _dseq, elidedSlot, "superseded-elided", 0);
            }
        }
        if (!_cbSubmitLogged) {
            [self rdna4CBSubmit:_startTime];
            _cbSubmitLogged = YES;
        }
        if (!_hasEvents && [self rdna4NativeEligible]) {
            uint64_t tIdle = rdna4_now(); r = rdna4_vkQueueWaitIdle(RDNA4R.q); tIdle = rdna4_now() - tIdle;
            if (tIdle > 250000000ull) RDNA4LOG_WARN("SUBMIT STALL: vkQueueWaitIdle took %.1f ms on the native-buffer route (command buffer %llu)", (double)tIdle / 1e6, (unsigned long long)_cbid);
            if (r == VK_SUCCESS) {
                bool fallback = false;
                int nr = [self rdna4NativeExecute:&fallback];
                nativeDone = !fallback;
                if (nr) {
                    r = nr == -ETIMEDOUT ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
                    error = rdna4_err(53, [NSString stringWithFormat:@"native buffer operation = %d", nr]);
                }
            }
            if (r == VK_SUCCESS && nativeDone)
                argumentSubmissionEpoch = rdna4_argument_next_submission_epoch();
            if (r != VK_SUCCESS) {
                submitAttempted = YES;
                atomic_store(&rdna4_submit_fault, (int)r);
            }
        }
        if (r == VK_SUCCESS && !nativeDone && !elidedDispCopy && segment->dispCopyPending) {
            segment->dispCopyPending = NO;
            RDNA4Texture *dcTex = segment->dispCopyTex;
            segment->dispCopyTex = nil;
            VkCommandBuffer dcvk = _nq ? [_nq rdna4TakeCmdBufLocked:&error] : VK_NULL_HANDLE;
            if (!dcvk) {
                r = VK_ERROR_OUT_OF_HOST_MEMORY;
            } else {
                VkCommandBufferBeginInfo dcbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
                r = vkBeginCommandBuffer(dcvk, &dcbi);
                if (r == VK_SUCCESS) {
                    rdna4_full_barrier(dcvk);
                    if (segment->dispCopyVramImg)
                        rdna4s_record_copy_img_preserve(dcvk, dcTex, &segment->dispCopyPlan, segment->dispCopySavedLayout);
                    else
                        rdna4s_record_copy(dcvk, [dcTex rdna4DispBuf], [dcTex rdna4IOSOffset], &segment->dispCopyPlan);
                    rdna4_full_barrier(dcvk);
                    r = vkEndCommandBuffer(dcvk);
                }
                if (r == VK_SUCCESS) {
                    segment->dispCopyVk = dcvk;
                } else {
                    vkFreeCommandBuffers(RDNA4R.dev, [_nq pool], 1, &dcvk);
                    if (!error) error = rdna4_err(55, [NSString stringWithFormat:@"lazy dispCopyVk record = %d", r]);
                }
            }
        }
        BOOL managedPrepCounted = NO;
        BOOL managedLockHeld = NO;
        uint64_t sigManagedSeq = 0ull;
        if (r == VK_SUCCESS && !nativeDone &&
            (rdna4_managed_any_dirty_count() != 0u ||
             atomic_load_explicit(&RDNA4R.managedPrepActive, memory_order_acquire) != 0u)) {
            atomic_fetch_add_explicit(&RDNA4R.managedPrepActive, 1u, memory_order_acq_rel);
            managedPrepCounted = YES;
            pthread_mutex_lock(&rdna4_managed_submit_mu);
            managedLockHeld = YES;
            if (rdna4_managed_any_dirty_count() != 0u) {
                if (![self rdna4PrepareManagedUploadsGfxLocked:segment error:&error]) {
                    r = VK_ERROR_OUT_OF_HOST_MEMORY;
                } else if (segment->managedInit != VK_NULL_HANDLE && RDNA4R.managedSem != VK_NULL_HANDLE) {
                    sigManagedSeq = ++RDNA4R.managedSeq;
                }
            }
        }
        if (r == VK_SUCCESS && !nativeDone) {
            VkCommandBuffer commands[4];
            uint32_t cmdCount = 0;
            if (segment->managedInit) commands[cmdCount++] = segment->managedInit;
            if (segment->linearInit) commands[cmdCount++] = segment->linearInit;
            commands[cmdCount++] = segment->vk;
            if (segment->dispCopyVk && !elidedDispCopy) commands[cmdCount++] = segment->dispCopyVk;
            VkSemaphore waitSems[2];
            uint64_t waitVals[2];
            VkPipelineStageFlags waitStages[2];
            uint32_t waitCount = 0;
            VkSemaphore sigSems[2];
            uint64_t sigVals[2];
            uint32_t sigCount = 0;
            VkTimelineSemaphoreSubmitInfo tsi = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = cmdCount, .pCommandBuffers = commands };
            garnet_async_submit_order_t ord = { 0u, 0u };
            if (orderSem != VK_NULL_HANDLE) {
                ord = [queue rdna4NextOrderForCompute:NO];
                submittedOrderSeq = ord.signal_value;
                sigSems[sigCount] = orderSem;
                sigVals[sigCount] = ord.signal_value;
                sigCount++;
                if (ord.wait_value > 0u) {
                    waitSems[waitCount] = orderSem;
                    waitVals[waitCount] = ord.wait_value;
                    waitStages[waitCount] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                    waitCount++;
                }
            }
            const uint64_t pubCompManagedSeq = atomic_load_explicit(&rdna4_managed_comp_seq_pub, memory_order_acquire);
            const uint64_t doneCompManagedSeq = rdna4_managed_refresh_completed(pubCompManagedSeq);
            if (garnet_managed_compute_wait_needed_ex(pubCompManagedSeq, doneCompManagedSeq) != 0 &&
                RDNA4R.managedSem != VK_NULL_HANDLE) {
                waitSems[waitCount] = RDNA4R.managedSem;
                waitVals[waitCount] = pubCompManagedSeq;
                waitStages[waitCount] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                waitCount++;
            }
            if (sigManagedSeq > 0u) {
                sigSems[sigCount] = RDNA4R.managedSem;
                sigVals[sigCount] = sigManagedSeq;
                sigCount++;
            }
            if (waitCount > 0u) {
                tsi.waitSemaphoreValueCount = waitCount;
                tsi.pWaitSemaphoreValues = waitVals;
                si.waitSemaphoreCount = waitCount;
                si.pWaitSemaphores = waitSems;
                si.pWaitDstStageMask = waitStages;
                si.pNext = &tsi;
            }
            if (sigCount > 0u) {
                tsi.signalSemaphoreValueCount = sigCount;
                tsi.pSignalSemaphoreValues = sigVals;
                si.pNext = &tsi;
                si.signalSemaphoreCount = sigCount;
                si.pSignalSemaphores = sigSems;
            }
            submitAttempted = YES;
            r = vkQueueSubmit(RDNA4R.q, 1, &si, fence);
            if (r != VK_SUCCESS) atomic_store(&rdna4_submit_fault, (int)r);
            else {
                if (sigManagedSeq > 0u)
                    atomic_store_explicit(&RDNA4R.managedSeqPublished, sigManagedSeq, memory_order_release);
                segment->gfxInflightCounted = YES;
                atomic_fetch_add_explicit(&rdna4_gfx_inflight, 1u, memory_order_release);
                if (segment->linearInit)
                    for (RDNA4Texture *texture in segment->touches)
                        if ([texture rdna4IOSLinearNeedsInit]) [texture rdna4IOSLinearDidSubmit];
                argumentSubmissionEpoch = rdna4_argument_next_submission_epoch();
            }
        }
        if (managedLockHeld) pthread_mutex_unlock(&rdna4_managed_submit_mu);
        if (managedPrepCounted)
            atomic_fetch_sub_explicit(&RDNA4R.managedPrepActive, 1u, memory_order_acq_rel);
    }
    pthread_mutex_unlock(&RDNA4R.qlock);
    }
    if (elidedDispCopy && [queue respondsToSelector:@selector(rdna4NoteElidedDCopy)]) [queue rdna4NoteElidedDCopy];
    RDNA4LOGR("GPU segment submission result = %d (route=%s)", r, nativeDone ? "native-buffer" : "vulkan");
    if (submitAttempted || nativeDone) _submitAttempted = YES;
    if (r != VK_SUCCESS && !error) error = rdna4_err(53, [NSString stringWithFormat:@"GPU submission = %d", r]);
    if (r != VK_SUCCESS) {
        // A failed submit may have reached the GPU; only later, unattempted
        // segments can roll back their ownership while this one is quarantined.
        segment->retirementUnknown = submitAttempted;
        BOOL claimed = [self rdna4ClaimTerminal];
        pthread_mutex_unlock(&_smu);
        if (!claimed) return NO;
        [self rdna4EnsureScheduledWithError:error];
        [self rdna4DeliverTerminalFailure:error queue:queue unresolved:submitAttempted fault:r];
        return NO;
    }

    segment->submitted = YES;
    segment->argumentSubmissionEpoch = argumentSubmissionEpoch;
    // Encoding order is not submission order: attach the epoch only after the
    // native path or vkQueueSubmit has accepted this segment.
    _nextSegment++;
    _inFlight = YES;
    _readyTime = rdna4_now();
    rdna4_vs_note_submit(_readyTime);
    pthread_mutex_unlock(&_smu);
    // Buffer owner publication may wait for a setter or refinement. Never do
    // that while holding the command-buffer submit lock.
    for (id intent in segment->argumentIntents)
        rdna4_argument_sampler_submit(intent, argumentSubmissionEpoch);
    [self rdna4EnsureScheduledWithError:nil];
    if (nativeDone) {
        dispatch_async([queue rdna4CompletionQueue], ^{
            BOOL terminalClaimed = NO;
            pthread_mutex_lock(&self->_smu);
            segment->done = YES;
            BOOL terminal = segment->terminal;
            if (terminal) terminalClaimed = [self rdna4ClaimTerminal];
            pthread_mutex_unlock(&self->_smu);
            [self rdna4SignalSegment:segment releaseRefs:!terminal];
            if (terminal) {
                if (terminalClaimed) [self rdna4DeliverTerminalSuccessWithQueue:queue];
            } else {
                pthread_mutex_lock(&self->_smu);
                self->_inFlight = NO;
                pthread_mutex_unlock(&self->_smu);
                [queue rdna4Kick];
            }
        });
    } else {
        if (useTimelineWaiter && submittedOrderSeq > 0) {
            [queue rdna4EnqueueTimelineWait:self segment:segment targetSeq:submittedOrderSeq t1:_readyTime];
        } else {
            [self rdna4FenceWait:segment queue:queue];
        }
    }
    return NO;
}

// build 18 (P2): hand a render pass its occlusion bookkeeping and RDNA4OCC_MAXQ reset-able query indices from this command buffer's pool (a pool holds 2 chunks; a new pool is made when it is used up).
// Returns the rdna4occ (owned by this command buffer; never nil once the buffer is usable). *qp == VK_NULL_HANDLE: no pool could be made, so the pass answers "visible" for every offset it selects.
- (rdna4occ *)rdna4OccNew:(RDNA4Buffer *)vb accumulate:(int)acc pool:(VkQueryPool *)qp base:(uint32_t *)base {
    rdna4occ *o = calloc(1, sizeof *o);
    if (!o) { *qp = VK_NULL_HANDLE; return NULL; }
    rdna4occ_init(o, (uint64_t)[vb length], acc);
    *qp = VK_NULL_HANDLE; *base = 0;
    if (RDNA4R.occOK) {
        if (!_qpCur || _qpUsed + RDNA4OCC_MAXQ > 2 * RDNA4OCC_MAXQ) {
            VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 2 * RDNA4OCC_MAXQ };
            VkQueryPool np = VK_NULL_HANDLE; VkResult r = vkCreateQueryPool(RDNA4R.dev, &qi, NULL, &np);
            if (r == VK_SUCCESS) { if (!_qpools) _qpools = [NSMutableArray array]; [_qpools addObject:[NSValue valueWithPointer:(void *)np]]; _qpCur = np; _qpUsed = 0; }
            else { RDNA4LOG("occlusion: vkCreateQueryPool = %d: this pass answers visible", r); _qpCur = VK_NULL_HANDLE; }
        }
        if (_qpCur) { *qp = _qpCur; *base = _qpUsed; _qpUsed += RDNA4OCC_MAXQ; }
    }
    if (*qp == VK_NULL_HANDLE) rdna4occ_dead(o);
    if (_noj == _coj) { uint32_t nc = _coj ? _coj * 2 : 4; void *nn = realloc(_oj, nc * sizeof *_oj); if (!nn) { free(o); *qp = VK_NULL_HANDLE; return NULL; } _oj = nn; _coj = nc; }
    _oj[_noj].o = o; _oj[_noj].qp = *qp; _oj[_noj].base = *base; _noj++;
    if (!_ojb) _ojb = [NSMutableArray array];
    [_ojb addObject:vb]; [self rdna4Retain:vb];
    if (!_ojSegs) _ojSegs = [NSMutableArray array];
    [_ojSegs addObject:(_curSegment ?: (id)[NSNull null])];
    return o;
}
// The GPU is finished with this command buffer (or it never ran): write every selected offset of every visibility buffer, once. Results are read WITHOUT waiting (a lost device must not hang the completion thread):
// only when the fence reads VK_SUCCESS are the queries read, with availability; anything else answers "visible" (the fail-safe in garnet_occ.h).
- (void)rdna4OccResolve {
    if (!_noj) return;
    BOOL ran = NO;
    if (RDNA4R.ok && RDNA4R.occOK && _fence != VK_NULL_HANDLE) ran = vkGetFenceStatus(RDNA4R.dev, _fence) == VK_SUCCESS;
    uint32_t nj = _noj; _noj = 0;
    for (uint32_t j = 0; j < nj; j++) {
        rdna4occ *o = _oj[j].o; RDNA4Buffer *vb = _ojb[j]; uint8_t *base = (uint8_t *)[vb contents];
        uint64_t res[RDNA4OCC_MAXQ]; BOOL ok = ran && _oj[j].qp != VK_NULL_HANDLE;
        if (RDNA4R.ok && RDNA4R.occOK && _oj[j].qp != VK_NULL_HANDLE && j < _ojSegs.count) {
            id segObj = _ojSegs[j];
            if ([segObj isKindOfClass:[RDNA4CommandSegment class]]) {
                RDNA4CommandSegment *seg = (RDNA4CommandSegment *)segObj;
                if (seg->done && !seg->retirementUnknown) ok = YES;
                else if (seg->submitted && (!seg->done || seg->retirementUnknown)) ok = NO;
            }
        }
        if (ok && o->nq) {
            uint64_t raw[2 * RDNA4OCC_MAXQ];   // (result, availability) pairs
            VkResult r = vkGetQueryPoolResults(RDNA4R.dev, _oj[j].qp, _oj[j].base, o->nq, sizeof raw, raw, 2 * sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (r != VK_SUCCESS) ok = NO;
            if (ok && !rdna4occ_read(o, raw, res)) ok = NO;   // an interval that is not available answers visible
        }
        if (!ok) RDNA4LOGR("occlusion: pass with %u offset(s) answered VISIBLE (fail-safe: fence %s, %u interval(s), overflow %d)", o->nu, ran ? "done" : "not done", o->nq, o->overflow);
        if (base && o->nu) {
            NSUInteger lo = NSUIntegerMax, hi = 0;
            for (uint32_t u = 0; u < o->nu; u++) {
                const NSUInteger off = (NSUInteger)o->u[u].off;
                uint64_t *slot = (uint64_t *)(void *)(base + off);
                *slot = rdna4occ_final(o, u, ok ? res : NULL, ok, *slot);
                if (off < lo) lo = off;
                if (off + sizeof(uint64_t) > hi) hi = off + sizeof(uint64_t);
            }
            if ([vb rdna4ManagedDual] && hi > lo)
                [vb didModifyRange:NSMakeRange(lo, hi - lo)];
        }
        RDNA4LOGR("occlusion: resolved %u interval(s) into %u offset(s) (%s)", o->nq, o->nu, o->accumulate ? "Accumulate" : "Reset");
        free(o); _oj[j].o = NULL;
    }
    [_ojb removeAllObjects];
    [_ojSegs removeAllObjects];
}
- (void)rdna4ArgumentIntent:(id)intent {
    if (!intent) { [self rdna4Fail:@"argument write intent allocation failed"]; return; }
    if (!_curSegment || _curSegment->ended) {
        rdna4_argument_sampler_abandon(intent);
        [self rdna4Fail:@"argument write intent has no open command segment"];
        return;
    }
    [_curSegment->argumentIntents addObject:intent];
    _curSegment->hasWork = YES;
}
- (void)rdna4ArgumentWrite:(id)buffer range:(NSRange)range candidates:(NSSet *)candidates fillOnly:(BOOL)fillOnly {
    if (!_curSegment || _curSegment->ended) {
        [self rdna4Fail:@"argument write intent has no open command segment"];
        return;
    }
    if (!buffer || !range.length) {
        [self rdna4Fail:@"argument write intent has an empty range"];
        return;
    }
    for (id intent in _curSegment->argumentIntents) {
        if (rdna4_argument_sampler_intent_matches(intent, buffer, range, fillOnly)) {
            rdna4_argument_sampler_add_candidates(intent, candidates);
            return;
        }
    }
    RDNA4ArgumentWriteIntent *created = rdna4_argument_sampler_intent(buffer, range, candidates,
                                                                     fillOnly);
    if (!created) {
        [self rdna4Fail:@"argument write intent range is invalid"];
        return;
    }
    [self rdna4RetainArgument:buffer];
    [self rdna4ArgumentIntent:created];
}
- (void)rdna4ArgumentWriteRanges:(id)buffer ranges:(NSArray<NSValue *> *)ranges candidates:(NSSet *)candidates {
    if (!_curSegment || _curSegment->ended) {
        [self rdna4Fail:@"argument write intent has no open command segment"];
        return;
    }
    if (!buffer || ![ranges isKindOfClass:[NSArray class]] || !ranges.count) {
        [self rdna4Fail:@"argument write intent has no ranges"];
        return;
    }
    NSMutableArray<NSValue *> *normalized = [NSMutableArray arrayWithCapacity:ranges.count];
    for (id value in ranges) {
        if (![value isKindOfClass:[NSValue class]]) {
            [self rdna4Fail:@"argument write intent has a non-range value"];
            return;
        }
        NSRange range = [(NSValue *)value rangeValue];
        if (!range.length || range.location > [buffer length] ||
            range.length > [buffer length] - range.location) {
            [self rdna4Fail:@"argument write intent range is invalid"];
            return;
        }
        [normalized addObject:[NSValue valueWithRange:range]];
    }
    [normalized sortUsingComparator:^NSComparisonResult(NSValue *left, NSValue *right) {
        NSRange a = left.rangeValue, b = right.rangeValue;
        if (a.location != b.location)
            return a.location < b.location ? NSOrderedAscending : NSOrderedDescending;
        return a.length < b.length ? NSOrderedAscending :
            a.length > b.length ? NSOrderedDescending : NSOrderedSame;
    }];
    NSMutableArray<NSValue *> *merged = [NSMutableArray arrayWithCapacity:normalized.count];
    for (NSValue *value in normalized) {
        NSRange next = value.rangeValue;
        if (merged.count && next.location <= NSMaxRange(merged.lastObject.rangeValue)) {
            NSRange current = merged.lastObject.rangeValue;
            NSUInteger end = MAX(NSMaxRange(current), NSMaxRange(next));
            merged[merged.count - 1] =
                [NSValue valueWithRange:NSMakeRange(current.location,
                                                    end - current.location)];
        } else {
            [merged addObject:value];
        }
    }
    NSRange first = merged.firstObject.rangeValue;
    NSRange last = merged.lastObject.rangeValue;
    NSRange envelope = NSMakeRange(first.location, NSMaxRange(last) - first.location);
    for (id intent in _curSegment->argumentIntents) {
        if (rdna4_argument_sampler_intent_matches_ranges(
                intent, buffer, envelope, merged, NO)) {
            rdna4_argument_sampler_add_candidates(intent, candidates);
            return;
        }
    }
    RDNA4ArgumentWriteIntent *created = rdna4_argument_sampler_intent_ranges(
        buffer, envelope, merged, candidates, NO);
    if (!created) {
        [self rdna4Fail:@"argument write intent ranges are invalid"];
        return;
    }
    [self rdna4RetainArgument:buffer];
    [self rdna4ArgumentIntent:created];
}
- (void)rdna4CancelUnsubmittedArgumentIntents {
    for (RDNA4CommandSegment *segment in _segments) {
        if (segment->submitted || segment->retirementUnknown) continue;
        for (id intent in segment->argumentIntents) rdna4_argument_sampler_abandon(intent);
        [segment->argumentIntents removeAllObjects];
        segment->argumentSummaryAttempts = nil;
        [segment->argumentPools removeAllObjects];
        [segment->argumentRefs removeAllObjects];
        [segment->commandRefs removeAllObjects];
        memset(segment->recentArgRefs, 0, sizeof segment->recentArgRefs);
        memset(segment->recentCmdRefs, 0, sizeof segment->recentCmdRefs);
        [self rdna4ReleaseSegmentDescriptorPools:segment];
    }
}
- (void)rdna4PoolDone {
    [self rdna4UCRelease]; [self rdna4OccResolve]; if (_pser) { rdna4_fence_close(_pser); _pser = 0; }
    [self rdna4CommitComplete];
    for (RDNA4CommandSegment *segment in _segments) {
        if (segment->fence && segment->done && !segment->retirementUnknown) {
            VkFence f = segment->fence;
            segment->fence = VK_NULL_HANDLE;
            if (_fence == f) _fence = VK_NULL_HANDLE;
            rdna4_fence_give(f);
        }
    }
    BOOL ringSafe = (_ring != nil && _nq != nil && [_ring length] == RDNA4X_V4_ARG_INLINE_CHUNK &&
                     rdna4_argument_sampler_owners(_ring, NO) == nil);
    if (ringSafe) {
        for (RDNA4CommandSegment *segment in _segments) {
            if (segment->retirementUnknown || (segment->submitted && !segment->done)) {
                ringSafe = NO;
                break;
            }
        }
    }
    if (ringSafe) [_nq rdna4GiveRingBuffer:_ring];
    _ring = nil;
    _argumentTable = nil;
    _ringUsed = 0;
    _argumentTableBytes = 0;
    _pool = VK_NULL_HANDLE;
    for (RDNA4CommandSegment *segment in _segments)
        [self rdna4ReleaseSegmentDescriptorPools:segment];
}
// Copies bytes into the command buffer's upload ring (Shared memory, 256-byte aligned: covers every storage/uniform offset alignment).
- (BOOL)rdna4Bytes:(const void *)p length:(NSUInteger)n buffer:(RDNA4Buffer * __strong *)ob offset:(NSUInteger *)oo {
    if ((n && !p) || n > NSUIntegerMax - 255) {
        [self rdna4Fail:@"upload byte count or source is invalid"]; return NO;
    }
    NSUInteger need = ((n ? n : 1) + 255) & ~(NSUInteger)255;
    // Align _ringUsed up to 256 in case 16-byte v4 ArgumentTable sub-allocations interleaved on _ring.
    NSUInteger off = (_ringUsed <= NSUIntegerMax - 255) ? ((_ringUsed + 255) & ~(NSUInteger)255) : NSUIntegerMax;
    if (!_ring || off > [_ring length] || need > [_ring length] - off) {
        NSError *e = nil; NSUInteger sz = need > RDNA4X_V4_ARG_INLINE_CHUNK ? need : RDNA4X_V4_ARG_INLINE_CHUNK;
        RDNA4Buffer *nb = (sz == RDNA4X_V4_ARG_INLINE_CHUNK && _nq) ? [_nq rdna4TakeRingBuffer] : nil;
        if (!nb) {
            nb = [[RDNA4Buffer alloc] initWithDevice:[self device] length:sz options:MTLResourceStorageModeShared | RDNA4_OPT_NOACCT | (RDNA4P.on ? RDNA4_OPT_NOZERO : 0) error:&e];   // P1: slab range / recycled, not a kernel BO per command buffer; every byte is written before use
        }
        if (!nb) { [self rdna4Fail:[NSString stringWithFormat:@"upload ring: %@", e.localizedDescription]]; return NO; }
        _ring = nb; _ringUsed = 0; off = 0;
    }
    [self rdna4RetainArgument:_ring];
    if (_encErr) return NO;
    memcpy((uint8_t *)[_ring contents] + off, p, n);
    *ob = _ring; *oo = off; _ringUsed = off + need;
    return YES;
}
// Sub-allocates a 16-byte-aligned ABI v4 ArgumentTable slice from the command buffer's Shared upload ring,
// falling back to a dedicated RDNA4Buffer only when size exceeds one inline ring chunk.
- (BOOL)rdna4V4AllocArgTable:(NSUInteger)size cpuPtr:(uint8_t **)outCpu gpuAddr:(uint64_t *)outGpu {
    if (!size || !outCpu || !outGpu) {
        [self rdna4Fail:@"v4 ArgumentTable allocation parameters invalid"]; return NO;
    }
    if (size <= RDNA4X_V4_ARG_INLINE_CHUNK) {
        size_t used = (size_t)_ringUsed, off = 0u;
        uint64_t gpu = 0ull;
        if (!_ring || ![_ring contents] ||
            !rdna4x_v4_arg_bump_alloc(&used, (size_t)[_ring length], (size_t)size,
                                      RDNA4X_V4_ARG_TABLE_ALIGN, [_ring gpuAddress], &off, &gpu)) {
            NSError *e = nil;
            RDNA4Buffer *nb = _nq ? [_nq rdna4TakeRingBuffer] : nil;
            if (!nb) {
                nb = [[RDNA4Buffer alloc] initWithDevice:[self device] length:RDNA4X_V4_ARG_INLINE_CHUNK
                                                 options:MTLResourceStorageModeShared | RDNA4_OPT_NOACCT | (RDNA4P.on ? RDNA4_OPT_NOZERO : 0) error:&e];
            }
            if (!nb || ![nb contents]) {
                [self rdna4Fail:[NSString stringWithFormat:@"v4 ArgumentTable ring: %@", e.localizedDescription ?: @"allocation failed"]];
                return NO;
            }
            _ring = nb; _ringUsed = 0; used = 0u;
            if (!rdna4x_v4_arg_bump_alloc(&used, (size_t)[_ring length], (size_t)size,
                                          RDNA4X_V4_ARG_TABLE_ALIGN, [_ring gpuAddress], &off, &gpu)) {
                [self rdna4Fail:@"v4 ArgumentTable inline sub-allocation failed"];
                return NO;
            }
        }
        _ringUsed = (NSUInteger)used;
        [self rdna4RetainEncoded:_ring];
        if (_encErr) return NO;
        *outCpu = (uint8_t *)[_ring contents] + off;
        *outGpu = gpu;
        return YES;
    }
    NSError *e = nil;
    RDNA4Buffer *fb = [[RDNA4Buffer alloc] initWithDevice:[self device] length:size
                                                  options:MTLResourceStorageModeShared | RDNA4_OPT_NOACCT | (RDNA4P.on ? RDNA4_OPT_NOZERO : 0) error:&e];
    const uint64_t gpu = fb ? [fb gpuAddress] : 0ull;
    if (!fb || ![fb contents] || !gpu || (gpu & (RDNA4X_V4_ARG_TABLE_ALIGN - 1u)) != 0ull) {
        [self rdna4Fail:[NSString stringWithFormat:@"v4 ArgumentTable buffer: %@", e.localizedDescription ?: @"allocation failed"]];
        return NO;
    }
    [self rdna4RetainEncoded:fb];
    if (_encErr) return NO;
    *outCpu = (uint8_t *)[fb contents];
    *outGpu = gpu;
    return YES;
}
- (VkDescriptorSet)rdna4AllocSet:(VkDescriptorSetLayout)l {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!_pool) {
            VkDescriptorPool reuse_ = rdna4_dp_take();   // P1: a fence-cleared, reset pool of an earlier command buffer (VK_NULL_HANDLE when OFF)
            if (reuse_) _pool = reuse_;
            else {
                VkResult r = rdna4_dp_create_tiered(&_pool);
                if (r != VK_SUCCESS) { [self rdna4Fail:[NSString stringWithFormat:@"vkCreateDescriptorPool = %d (all three pool sizes refused)", r]]; return VK_NULL_HANDLE; }
                rdna4_dp_created();
            }
            if (!_curSegment || _curSegment->ended) {
                if (!(RDNA4P.on && rdna4_dp_give(_pool)))
                    vkDestroyDescriptorPool(RDNA4R.dev, _pool, NULL);
                _pool = VK_NULL_HANDLE;
                [self rdna4Fail:@"descriptor pool has no open command segment"];
                return VK_NULL_HANDLE;
            }
            [_curSegment->descriptorPools
                addObject:[NSValue valueWithPointer:(void *)_pool]];
        }
        VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = _pool, .descriptorSetCount = 1, .pSetLayouts = &l };
        VkDescriptorSet s = VK_NULL_HANDLE; VkResult r = vkAllocateDescriptorSets(RDNA4R.dev, &ai, &s);
        if (r == VK_SUCCESS) return s;
        _pool = VK_NULL_HANDLE;   // exhausted or fragmented: the next attempt makes a new pool
    }
    [self rdna4Fail:@"vkAllocateDescriptorSets failed twice (descriptor pool)"];
    return VK_NULL_HANDLE;
}
// Writes the descriptors of one stage's set from the encoder's bound state (see the binding-model comment).
- (BOOL)rdna4FillSet:(VkDescriptorSet)set bindings:(const RDNA4PB *)pb count:(uint32_t)n state:(const RDNA4StageState *)st stage:(const char *)nm {
    return [self rdna4FillOrPushSet:set pushCmd:VK_NULL_HANDLE pushLayout:VK_NULL_HANDLE pushSet:0 bindings:pb count:n state:st stage:nm fromRender:NO];
}
- (BOOL)rdna4FillOrPushSet:(VkDescriptorSet)set pushCmd:(VkCommandBuffer)pushCmd pushLayout:(VkPipelineLayout)pushLayout pushSet:(uint32_t)pushSet bindings:(const RDNA4PB *)pb count:(uint32_t)n state:(const RDNA4StageState *)st stage:(const char *)nm fromRender:(BOOL)fromRender {
    enum { MAXW = 256, MAXI = 1024, FASTW = 16, FASTI = 24 };
    if (n > MAXW) { [self rdna4Fail:[NSString stringWithFormat:@"%s stage has %u descriptors (> %d)", nm, n, MAXW]]; return NO; }
    uint32_t needBI = 0, needII = 0, needTV = 0, needAS = 0;
    for (uint32_t i = 0; i < n; i++) {
        const RDNA4PB *p = &pb[i];
        uint32_t c = p->count;
        if (p->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || p->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            uint32_t add = (p->samplerCoordinateFlags || p->argumentTable || p->addressTable || p->rtPrimDataTable) ? 1u : c;
            if (add > MAXI - needBI) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: too many array descriptors", nm, p->binding]]; return NO; }
            needBI += add;
        } else if (p->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || p->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            if (c > MAXI - needTV) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: too many array descriptors", nm, p->binding]]; return NO; }
            needTV += c;
        } else if (p->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || p->type == VK_DESCRIPTOR_TYPE_SAMPLER ||
                   p->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || p->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            if (c > MAXI - needII) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: too many array descriptors", nm, p->binding]]; return NO; }
            needII += c;
        } else if (p->type == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR) {
            if (c > MAXI - needAS) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: too many array descriptors", nm, p->binding]]; return NO; }
            needAS += c;
        }
    }
    // Keep the hot path under one 4 KiB stack page to avoid x86_64 ___chkstk_darwin + 88 KiB frame setup per draw.
    VkWriteDescriptorSet wSmall[FASTW];
    VkDescriptorBufferInfo biSmall[FASTI];
    VkDescriptorImageInfo iiSmall[FASTI];
    __attribute__((cleanup(rdna4_free_ptr))) void *heapStorage = NULL;
    VkWriteDescriptorSet *w = wSmall;
    VkDescriptorBufferInfo *bi = biSmall;
    VkDescriptorImageInfo *ii = iiSmall;
    VkBufferView *texelViews = NULL;
    VkWriteDescriptorSetAccelerationStructureKHR *asw = NULL;
    VkAccelerationStructureKHR *ash = NULL;
    if (n > FASTW || needBI > FASTI || needII > FASTI || needTV > 0 || needAS > 0) {
        size_t sw = ((size_t)n * sizeof *w + 15u) & ~(size_t)15u;
        size_t sbi = ((size_t)needBI * sizeof *bi + 15u) & ~(size_t)15u;
        size_t sii = ((size_t)needII * sizeof *ii + 15u) & ~(size_t)15u;
        size_t stv = ((size_t)needTV * sizeof *texelViews + 15u) & ~(size_t)15u;
        size_t sasw = ((size_t)(needAS ? n : 0u) * sizeof *asw + 15u) & ~(size_t)15u;
        size_t sash = ((size_t)needAS * sizeof *ash + 15u) & ~(size_t)15u;
        size_t total = sw + sbi + sii + stv + sasw + sash;
        uint8_t *buf = total ? (uint8_t *)malloc(total) : NULL;
        if (total && !buf) { [self rdna4Fail:@"cannot allocate descriptor write scratch"]; return NO; }
        heapStorage = buf;
        w = (VkWriteDescriptorSet *)buf; buf += sw;
        bi = (VkDescriptorBufferInfo *)buf; buf += sbi;
        ii = (VkDescriptorImageInfo *)buf; buf += sii;
        texelViews = (VkBufferView *)buf; buf += stv;
        asw = (VkWriteDescriptorSetAccelerationStructureKHR *)buf; buf += sasw;
        ash = (VkAccelerationStructureKHR *)buf;
    }
    uint32_t nbi = 0, nii = 0, ntv = 0, nash = 0; id dev = [self device];
    uint64_t matrixAddress[3], matrixSize[3];
    uint32_t matrixCount = 0, matrixOutput = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) {
        const RDNA4PB *p = &pb[i];
        w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = p->binding, .descriptorCount = p->count, .descriptorType = p->type };
        switch (p->type) {
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
            if (p->samplerCoordinateFlags) {
                uint32_t flags[96] = {0};
                BOOL assigned[32] = {NO};
                for (uint32_t q = 0; q < n; ++q) {
                    const RDNA4PB *source = &pb[q];
                    if (source->type != VK_DESCRIPTOR_TYPE_SAMPLER) continue;
                    for (uint32_t k = 0; k < source->count; ++k) {
                        uint64_t logical = 0;
                        if (!rdna4_coordinate_band_index(source, k, &logical)) {
                            [self rdna4Fail:[NSString stringWithFormat:
                                @"%s sampler binding %u count %u crosses the 32-slot coordinate band",
                                nm, source->binding, source->count]];
                            return NO;
                        }
                        BOOL pixel = NO;
                        if (source->stat) {
                            pixel = source->pixelCoordinates;
                        } else {
                            id sampler = source->embedded
                                ? rdna4_embedded_resource(source, k, st, NO, dev)
                                : (logical < 16 ? st->smp[logical] : nil);
                            if (!sampler) {
                                if (source->embedded) {
                                    [self rdna4Fail:[NSString stringWithFormat:@"%s sampler(%llu): embedded argument-buffer token is missing, invalid, or was released before encoding", nm, (unsigned long long)logical]];
                                    return NO;
                                }
                                continue;
                            }
                            pixel = rdna4_sampler_object_pixel(sampler);
                            [self rdna4RetainArgument:sampler];
                        }
                        RDNA4CoordinateFlagResult merged =
                            rdna4_coordinate_flag_merge(flags, assigned, logical,
                                                        pixel);
                        if (merged != RDNA4CoordinateFlagOK) {
                            [self rdna4Fail:[NSString stringWithFormat:
                                @"%s sampler coordinate %s at logical index %llu",
                                nm,
                                merged == RDNA4CoordinateFlagConflict
                                    ? "sources disagree" : "index exceeds 32 slots",
                                (unsigned long long)logical]];
                            return NO;
                        }
                    }
                }
                RDNA4Buffer *table = nil; NSUInteger offset = 0;
                if (p->stageResourceMetadata) {
                    for (unsigned index = 32; index < 96; ++index) flags[index] = UINT32_MAX;
                    for (unsigned index = 0; index < p->nullShapeCount; ++index) {
                        unsigned access = p->nullShapeAccess[index];
                        uint32_t ordinal = p->nullShapeRemap[index];
                        if (!p->stageTokenTable && rdna4ns_access_is_image(access)) {
                            uint32_t base = _argumentTokenCounts[access == RDNA4NS_ACCESS_STORAGE];
                            if (ordinal > UINT32_MAX - base) {
                                [self rdna4Fail:@"null-shape descriptor index overflow"];
                                return NO;
                            }
                            ordinal += base;
                        } else if (p->stageTokenTable &&
                                   rdna4ns_access_is_texel(access)) {
                            unsigned category = access == RDNA4NS_ACCESS_STORAGE_TEXEL
                                ? 4u : 3u;
                            uint32_t base = _argumentTokenCounts[category];
                            if (base && rdna4ns_texel_null_index(
                                    base, ordinal, &ordinal) != RDNA4NS_OK) {
                                [self rdna4Fail:@"null texel descriptor index overflow"];
                                return NO;
                            }
                        }
                        flags[32 + index] = ordinal;
                    }
                }
                NSUInteger bytes = p->stageResourceMetadata ? sizeof flags : 32 * sizeof *flags;
                if (![self rdna4Bytes:flags length:bytes buffer:&table offset:&offset]) return NO;
                w[i].pBufferInfo = &bi[nbi];
                bi[nbi++] = (VkDescriptorBufferInfo){[table vkBuffer],
                    [table rdna4VkOffset] + offset, bytes};
                break;
            }
            if (p->argumentTable) {
                if (!_argumentTable) { [self rdna4Fail:@"GPU argument table was not prepared"]; return NO; }
                w[i].pBufferInfo = &bi[nbi];
                bi[nbi++] = (VkDescriptorBufferInfo){[_argumentTable vkBuffer], [_argumentTable rdna4VkOffset] + _argumentTableOffset, _argumentTableBytes};
                break;
            }
            if (p->addressTable) {
                rdna4_buffer_table addresses = {0};
                uint32_t omitStaleAliasable = 0;
                for (uint32_t j = 0; j < 31; ++j) {
                    RDNA4BufSlot slot = st->buf[j];
                    if (!slot.b) continue;
                    // Omit stale retired buffers in slots the translator proved this shader does not declare (e.g. MPS temp reuse).
                    if (p->hasDeclaredBufferSlots && !(p->declaredBufferSlots & (1u << j)) && [slot.b isAliasable]) {
                        omitStaleAliasable |= 1u << j;
                        continue;
                    }
                    uint64_t base = [slot.b gpuAddress];
                    if ([slot.b device] != dev || !rdna4_buffer_table_set(&addresses, j, base, slot.b.length, slot.off, [slot.b rdna4HostReadOnly])) {
                        [self rdna4Fail:@"buffer-address table contains an invalid bound resource"];
                        return NO;
                    }
                    [self rdna4RetainEncoded:slot.b];
                }
                RDNA4Buffer *table = nil; NSUInteger offset = 0;
                size_t tableBytes = p->addressTableVersion == RDNA4_BUFFER_TABLE_VERSION ? sizeof addresses : sizeof addresses.address;
                NSData *registry = nil;
                if (p->addressTableVersion == RDNA4_BUFFER_REGISTRY_VERSION) {
                    [self rdna4AttachQueueResidencySnapshots];
                    NSMutableSet *resources = [_bufferAddressResources mutableCopy] ?: [NSMutableSet set];
                    for (uint32_t j = 0; j < 31; ++j)
                        if (st->buf[j].b && !(omitStaleAliasable & (1u << j))) [resources addObject:st->buf[j].b];
                    for (uint32_t tensors = p->tensorDescriptorSlots; tensors; tensors &= tensors - 1) {
                        const RDNA4BufSlot slot = st->buf[__builtin_ctz(tensors)];
                        RDNA4Buffer *backing = nil;
#if __has_include(<Metal/MTL4Compiler.h>)
                        if (_mtl4Device && !slot.off) backing = rdna4_mtl4_tensor_backing(slot.b);
#endif
                        if (!backing) {
                            [self rdna4Fail:@"Metal 4 tensor binding requires a live tensor resource ID"];
                            return NO;
                        }
                        [resources addObject:backing];
                    }
                    for (id snap in _residencySnapshots) {
                        if ([snap respondsToSelector:@selector(rdna4AddBuffersToSet:device:)])
                            [(id<RDNA4ResidencySnapshotInternal>)snap rdna4AddBuffersToSet:resources device:dev];
                    }
                    for (id obj in _residencyHeapResources) {
                        if ([obj isKindOfClass:[RDNA4Buffer class]] && [(RDNA4Buffer *)obj device] == dev &&
                            ![obj isAliasable])
                            [resources addObject:obj];
                    }
                    if (!rdna4_buffer_registry_size(resources.count,
                            RDNA4R.lim.maxStorageBufferRange, &tableBytes)) {
                        [self rdna4Fail:@"buffer-address registry exceeds the backend buffer range or host allocation extent"];
                        return NO;
                    }
                    void *storage = malloc(tableBytes);
                    if (!storage) { [self rdna4Fail:@"cannot allocate buffer-address registry"]; return NO; }
                    BOOL valid = rdna4_buffer_registry_init(storage, tableBytes, &addresses,
                        resources.count, RDNA4R.lim.maxStorageBufferRange);
                    uint64_t row = 0;
                    for (RDNA4Buffer *buffer in resources) {
                        if (!valid) break;
                        id bufferDevice = [buffer device];
                        const BOOL aliasable = [buffer isAliasable];
                        valid = bufferDevice == dev && !aliasable &&
                            rdna4_buffer_registry_set(storage, tableBytes, row++,
                                [buffer gpuAddress], buffer.length, [buffer rdna4HostReadOnly]);
                        if (!valid) {
                            static _Atomic uint64_t registryRejectLogs;
                            if (atomic_fetch_add_explicit(&registryRejectLogs, 1, memory_order_relaxed) < 8) {
                                uint32_t slots = 0, descriptorSlots = 0;
                                for (uint32_t index = 0; index < 31; ++index)
                                    if (st->buf[index].b == buffer) slots |= 1u << index;
                                for (uint32_t index = 0; index < n; ++index) {
                                    const RDNA4PB *descriptor = &pb[index];
                                    if (descriptor->addressTable || descriptor->argumentTable ||
                                        descriptor->samplerCoordinateFlags || descriptor->rtPrimDataTable ||
                                        (descriptor->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                                         descriptor->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)) continue;
                                    uint32_t first = descriptor->argumentRoot ? descriptor->embeddedBuffer : descriptor->binding;
                                    for (uint32_t element = 0; first < 31 && element < descriptor->count && element < 31 - first; ++element)
                                        descriptorSlots |= 1u << (first + element);
                                }
                                RDNA4LOG_ERR("buffer-address registry rejects %p: cb %llu segment %llu stage %s "
                                             "gpu 0x%llx length %lu sameDevice %d aliasable %d "
                                             "slots 0x%x aliasableAtBind 0x%x descriptorSlots 0x%x snapshot %d",
                                             (__bridge void *)buffer, (unsigned long long)_cbid,
                                             (unsigned long long)_segmentSerial, nm,
                                             (unsigned long long)[buffer gpuAddress],
                                             (unsigned long)buffer.length, bufferDevice == dev, (int)aliasable,
                                             slots, slots & st->aliasableAtBindMask, slots & descriptorSlots,
                                             [_bufferAddressResources member:buffer] != nil);
                            }
                        }
                        [self rdna4RetainArgument:buffer];
                    }
                    if (!valid) {
                        free(storage);
                        [self rdna4Fail:@"buffer-address registry contains an invalid resource or overflowing range"];
                        return NO;
                    }
                    registry = [NSData dataWithBytesNoCopy:storage length:tableBytes freeWhenDone:YES];
                }
                if (![self rdna4Bytes:registry ? registry.bytes : &addresses length:tableBytes buffer:&table offset:&offset]) return NO;
                w[i].pBufferInfo = &bi[nbi];
                bi[nbi++] = (VkDescriptorBufferInfo){ [table vkBuffer], [table rdna4VkOffset] + offset, tableBytes };
                break;
            }
            if (p->rtPrimDataTable) {
                rdna4rt_stage_prim_table_t stageTable;
                if (!rdna4_rt_fill_stage_prim_table(self, dev, st ? &st->rt : NULL, &stageTable)) {
                    [self rdna4Fail:@"RT primitive data table could not be prepared"];
                    return NO;
                }
                RDNA4Buffer *table = nil; NSUInteger offset = 0;
                if (![self rdna4Bytes:&stageTable length:sizeof(stageTable) buffer:&table offset:&offset]) return NO;
                w[i].pBufferInfo = &bi[nbi];
                bi[nbi++] = (VkDescriptorBufferInfo){ [table vkBuffer], [table rdna4VkOffset] + offset, sizeof(stageTable) };
                break;
            }
            if (p->binding >= 32 && !p->argumentRoot) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: buffer descriptor outside the [[buffer(n)]] band 0..31 (synthetic address table? not supported)", nm, p->binding]]; return NO; }
            w[i].pBufferInfo = &bi[nbi];
            NSUInteger align = p->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ? RDNA4R.lim.minUniformBufferOffsetAlignment : RDNA4R.lim.minStorageBufferOffsetAlignment;
            for (uint32_t k = 0; k < p->count; k++) {
                uint32_t ix = (p->argumentRoot ? p->embeddedBuffer : p->binding) + k;
                RDNA4BufSlot s = ix < 31 ? st->buf[ix] : (RDNA4BufSlot){ 0 };
                RDNA4Buffer *b = s.b; NSUInteger off = s.off;
                if (p->tensorMatrixType) {
                    RDNA4Buffer *backing = nil;
#if __has_include(<Metal/MTL4Compiler.h>)
                    if (_mtl4Device && !off && [b device] == dev && matrixCount < 3)
                        backing = rdna4_mtl4_tensor_matrix_range(b, p->tensorMatrixType,
                            &matrixAddress[matrixCount], &matrixSize[matrixCount]);
#endif
                    if (!backing || (p->tensorMatrixWritable && [backing rdna4HostReadOnly])) {
                        [self rdna4Fail:@"Metal tensor matrix binding requires a live tensor with the requested access"];
                        return NO;
                    }
                    if (p->tensorMatrixWritable) matrixOutput = matrixCount;
                    ++matrixCount;
                    [self rdna4RetainEncoded:backing];
                }
                VkBuffer vkBuf; VkDeviceSize bVkOff; NSUInteger bLen; id bDev;
                if (b && fromRender) {
                    vkBuf = s.vkBuf; bVkOff = s.vkOff; bLen = s.len; bDev = s.dev;
                } else {
                    if (!b) { RDNA4LOGR("WARN %s buffer(%u) is used by the shader but was never bound: zero-filled dummy", nm, ix); b = rdna4_dummy_buffer(dev); off = 0; }
                    if (!b) { [self rdna4Fail:@"no dummy buffer"]; return NO; }
                    vkBuf = [b vkBuffer]; bVkOff = [b rdna4VkOffset]; bLen = [b length]; bDev = [b device];
                }
                uint64_t vkoff, viewSize;
                uint64_t viewLimit = p->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ? RDNA4R.lim.maxUniformBufferRange : RDNA4R.lim.maxStorageBufferRange;
                if (bDev != dev || !rdna4_buffer_view(bLen, off, bVkOff, align, viewLimit, &vkoff, &viewSize)) {
                    [self rdna4Fail:[NSString stringWithFormat:@"%s buffer(%u) descriptor range or alignment is invalid", nm, ix]]; return NO;
                }
                if (!fromRender || !s.b) [self rdna4RetainEncoded:b];
                bi[nbi++] = (VkDescriptorBufferInfo){ vkBuf, vkoff, viewSize };
            }
            break; }
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
            BOOL writable = p->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            uint32_t base = writable ? 480 : 32;
            if (p->binding < base || p->binding >= base + 128) {
                [self rdna4Fail:@"texel descriptor outside the texture binding band"]; return NO;
            }
            w[i].pTexelBufferView = &texelViews[ntv];
            for (uint32_t k = 0; k < p->count; ++k) {
                uint32_t index = p->binding - base + k;
                RDNA4Texture *t = p->embedded ? rdna4_embedded_resource(p, k, st, YES, dev) :
                    (index < 128 ? st->tex[index] : nil);
                if (![t isKindOfClass:[RDNA4Texture class]] || [t device] != dev ||
                    ![t rdna4IsTexel] || ![t rdna4TexelView] || [t isAliasable] ||
                    (writable && ![t rdna4TexelWritable])) {
                    [self rdna4Fail:@"texel descriptor needs a live compatible texture buffer"]; return NO;
                }
                unsigned component = [t rdna4IsUInt] ? RDNA4NS_COMP_UINT :
                    [t rdna4IsSInt] ? RDNA4NS_COMP_SINT : RDNA4NS_COMP_FLOAT;
                if (p->texelComponentKinds != (1u << component)) {
                    [self rdna4Fail:@"texture-buffer numeric class disagrees with the shader"]; return NO;
                }
                [self rdna4RetainEncoded:t];
                texelViews[ntv++] = [t rdna4TexelView];
            }
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            if (p->binding < 32 || p->binding >= 160) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: sampled image outside the texture band 32..159", nm, p->binding]]; return NO; }
            w[i].pImageInfo = &ii[nii];
            for (uint32_t k = 0; k < p->count; k++) {
                uint32_t ix = p->binding - 32 + k;
                RDNA4Texture *boundT = p->embedded ? (RDNA4Texture *)rdna4_embedded_resource(p, k, st, YES, dev) : (ix < 128 ? st->tex[ix] : nil);
                RDNA4Texture *t = boundT;
                if (!t && p->embedded) { [self rdna4Fail:[NSString stringWithFormat:@"%s texture(%u): embedded argument-buffer token is missing, invalid, or was released before encoding", nm, ix]]; return NO; }
                if (!t) { RDNA4LOGR("WARN %s texture(%u) is used by the shader but was never bound: 1x1 dummy", nm, ix); t = rdna4_dummy_texture(dev); }
                if (!t) { [self rdna4Fail:@"no dummy texture"]; return NO; }
                if ([t rdna4IsTexel]) { [self rdna4Fail:@"sampled image binding cannot use a texture buffer"]; return NO; }
                unsigned sampleKind = [t rdna4Samples] > 1 ? 2u : 1u;
                unsigned expectedKinds = p->imageSampleKinds ? p->imageSampleKinds : 1u;
                if (expectedKinds != sampleKind) {
                    [self rdna4Fail:[NSString stringWithFormat:
                        @"%s texture(%u): %lu samples do not match the shader image's multisample type", nm, ix, (unsigned long)[t rdna4Samples]]];
                    return NO;
                }
                if (!fromRender || p->embedded || !boundT) [self rdna4RetainEncoded:t];
                ii[nii++] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, [t vkView],
                    rdna4_use_layout(t, p->gpuArguments ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) };
            }
            break;
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            if (!p->comparisonSampler && (p->binding < 160 || p->binding >= 192)) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: sampler outside the normal/comparison bands", nm, p->binding]]; return NO; }
            w[i].pImageInfo = &ii[nii];
            for (uint32_t k = 0; k < p->count; k++) {
                VkSampler vs = p->stat;
                if (!vs) {
                    uint32_t ix = p->binding - (p->comparisonSampler ? 736 : 160) + k;
                    id s = p->embedded ? rdna4_embedded_resource(p, k, st, NO, dev) : (ix < 16 ? st->smp[ix] : nil);
                    if (!s && p->embedded) { [self rdna4Fail:[NSString stringWithFormat:@"%s sampler(%u): embedded argument-buffer token is missing, invalid, or was released before encoding", nm, ix]]; return NO; }
                    if (!s) { RDNA4LOGR("WARN %s sampler(%u) is used by the shader but was never bound: default nearest/clamp sampler", nm, ix); s = rdna4_dummy_sampler(dev); }
                    if (!s) { [self rdna4Fail:@"no dummy sampler"]; return NO; }
                    NSError *error = nil;
                    vs = rdna4_sampler_object_handle(s, p->comparisonSampler,
                        p->normalizedCoordinates, &error);
                    if (!vs) { [self rdna4Fail:error.localizedDescription ?: @"sampler representation unavailable"]; return NO; }
                    [self rdna4RetainArgument:s];
                }
                ii[nii++] = (VkDescriptorImageInfo){ vs, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
            }
            break;
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            if (p->binding < 480 || p->binding >= 608) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: storage image outside the band 480..607", nm, p->binding]]; return NO; }
            w[i].pImageInfo = &ii[nii];
            for (uint32_t k = 0; k < p->count; k++) {
                uint32_t ix = p->binding - 480 + k;
                RDNA4Texture *t = p->embedded ? (RDNA4Texture *)rdna4_embedded_resource(p, k, st, YES, dev) : (ix < 128 ? st->tex[ix] : nil);
                if (!t) { [self rdna4Fail:[NSString stringWithFormat:@"%s: writable texture(%u) is used by the shader but was never bound", nm, ix]]; return NO; }
                if ([t rdna4IsTexel]) { [self rdna4Fail:@"storage image binding cannot use a texture buffer"]; return NO; }
                [self rdna4RetainEncoded:t];
                VkImageView sv = [t rdna4StorageView];
                if (!sv) { [self rdna4Fail:[NSString stringWithFormat:@"%s: writable texture(%u) lacks storage-image backing", nm, ix]]; return NO; }
                ii[nii++] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, sv, VK_IMAGE_LAYOUT_GENERAL };   // storage images: identity-swizzle full-layer view
            }
            break;
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:   // 11e-2: [[color(n)]] = binding 192+n = the encoder's colour attachment n, read in place (GENERAL)
            if (p->binding < 192 || p->binding >= 200) { [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: input attachment outside the colour band 192..199", nm, p->binding]]; return NO; }
            w[i].pImageInfo = &ii[nii];
            for (uint32_t k = 0; k < p->count; k++) {
                uint32_t ix = p->binding - 192 + k; RDNA4Texture *t = ix < 8 ? st->att[ix] : nil;
                if (!t) { [self rdna4Fail:[NSString stringWithFormat:@"%s: [[color(%u)]] is read by the shader but the pass has no colour attachment %u", nm, ix, ix]]; return NO; }
                [self rdna4RetainEncoded:t];
                ii[nii++] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, [t rdna4AttViewLevel:0], VK_IMAGE_LAYOUT_GENERAL };
            }
            break;
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: {
            const rdna4rtr_stage_t rtStage = (nm && strstr(nm, "fragment") != NULL) ? RDNA4RTR_STAGE_FRAGMENT
                : (nm && strcmp(nm, "vertex") == 0) ? RDNA4RTR_STAGE_VERTEX : RDNA4RTR_STAGE_COMPUTE;
            if (!rdna4_rt_fill_accel_descriptor(self, dev, nm, rtStage, p->binding, p->count,
                                                &st->rt, st->rtAsRefl, &w[i], &asw[i], ash, &nash, needAS))
                return NO;
            break; }
        default: [self rdna4Fail:[NSString stringWithFormat:@"%s binding %u: descriptor type %d not supported (texel buffer)", nm, p->binding, p->type]]; return NO;
        }
    }
    if (matrixOutput != UINT32_MAX) {
        for (uint32_t index = 0; index < matrixCount; ++index) {
            if (index != matrixOutput && rdna4_tensor_ranges_overlap(matrixAddress[index], matrixSize[index],
                    matrixAddress[matrixOutput], matrixSize[matrixOutput])) {
                [self rdna4Fail:@"Metal tensor matrix output overlaps an input"];
                return NO;
            }
        }
    }
    if (pushCmd != VK_NULL_HANDLE) {
        RDNA4R.cmdPushDescSet(pushCmd, fromRender ? VK_PIPELINE_BIND_POINT_GRAPHICS : VK_PIPELINE_BIND_POINT_COMPUTE, pushLayout, pushSet, n, w);
    } else {
        vkUpdateDescriptorSets(RDNA4R.dev, n, w, 0, NULL);
    }
    return YES;
}
- (RDNA4RenderScratch *)rdna4AcquireRenderScratch:(BOOL *)ownedOut {
    if (!_renderScratchInUse) {
        if (!_renderScratch) _renderScratch = (RDNA4RenderScratch *)calloc(1, sizeof(RDNA4RenderScratch));
        if (_renderScratch) {
            _renderScratchInUse = YES;
            if (ownedOut) *ownedOut = NO;
            return _renderScratch;
        }
    }
    if (ownedOut) *ownedOut = YES;
    return (RDNA4RenderScratch *)calloc(1, sizeof(RDNA4RenderScratch));
}
- (void)rdna4ReleaseRenderScratch:(RDNA4RenderScratch *)sc owned:(BOOL)owned {
    if (!sc) return;
    rdna4_stage_reset(&sc->sv);
    rdna4_stage_reset(&sc->sf);
    if (owned) free(sc);
    else if (sc == _renderScratch) _renderScratchInUse = NO;
}
- (RDNA4ResourceBindings *)rdna4AcquireResourceBindings:(BOOL *)borrowedOut {
    if (!_reusableBindingsInUse) {
        if (!_reusableBindings) _reusableBindings = [RDNA4ResourceBindings new];
        if (_reusableBindings) {
            _reusableBindingsInUse = YES;
            if (borrowedOut) *borrowedOut = YES;
            return _reusableBindings;
        }
    }
    if (borrowedOut) *borrowedOut = NO;
    return [RDNA4ResourceBindings new];
}
- (void)rdna4ReleaseResourceBindings:(RDNA4ResourceBindings *)rb borrowed:(BOOL)borrowed {
    if (!rb) return;
    [rb clear];
    if (borrowed && rb == _reusableBindings) _reusableBindingsInUse = NO;
}
@end
