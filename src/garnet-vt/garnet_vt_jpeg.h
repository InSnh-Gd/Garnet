#pragma once

#include "garnet_vt_jpeg_pure.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Standard ITU-T T.81 Annex K DHT segment size (2-byte marker + 2-byte length
 * + DC luma + DC chroma + AC luma + AC chroma tables = 420 bytes).
 */
#define GARNET_VT_JPEG_ANNEX_K_DHT_BYTES 420u

struct garnet_vt_jpeg_submit_plan {
    struct garnet_vt_jpeg_info info;
    struct garnet_vt_jpeg_plan plan;
    uint32_t ibWords[GARNET_VT_JPEG_MAX_IB_DWORDS];
    size_t ibDwords;
};

/*
 * Inject standard ITU-T T.81 Annex K Huffman tables immediately before SOS for
 * baseline MJPEG frames that omit DHT. Writes the complete JPEG into `dst`.
 */
enum garnet_vt_jpeg_status garnet_vt_jpeg_inject_default_huffman(
    const uint8_t *src, size_t srcBytes,
    uint8_t *dst, size_t dstCapacity, size_t *outBytes);

/*
 * Parse a baseline JPEG bitstream, plan its VCN 5.0 output surface layout, and
 * build the corresponding JPEG 5.0 JRBC indirect buffer.
 */
enum garnet_vt_jpeg_status garnet_vt_jpeg_prepare_decode(
    const uint8_t *bitstream, size_t bitstreamBytes,
    bool allowDefaultHuffman,
    enum garnet_vt_jpeg_output_format outFmt,
    uint32_t swizzleMode,
    const struct garnet_vt_jpeg_roi *crop,
    uint64_t bitstreamVa,
    uint64_t outputVa,
    struct garnet_vt_jpeg_submit_plan *outSubmit);

#ifdef __cplusplus
}
#endif
