#include "garnet_vt_nal.h"

#include <string.h>

VkResult garnet_vt_pack_nal_sample(uint32_t codec, uint32_t lengthBytes, garnet_vt_sample_reader readSample, const void *sample,
                                   size_t sampleBytes, uint8_t *bitstream, size_t capacity,
                                   uint32_t *sliceOffsets, uint32_t maxSlices, size_t *bytesWritten,
                                   uint32_t *sliceCount) {
    *bytesWritten = 0;
    *sliceCount = 0;
    if (codec != 'avc1' && codec != 'hvc1') return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (lengthBytes != 1 && lengthBytes != 2 && lengthBytes != 4)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool hevc = codec == 'hvc1';
    static const uint8_t startCode[] = {0, 0, 0, 1};
    if (capacity > UINT32_MAX) capacity = UINT32_MAX;
    uint32_t slices = 0;
    size_t output = 0;
    for (size_t offset = 0; offset < sampleBytes;) {
        uint8_t prefix[4];
        if (sampleBytes - offset < lengthBytes || !readSample(sample, offset, prefix, lengthBytes))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        uint32_t length = 0;
        for (uint32_t index = 0; index < lengthBytes; ++index)
            length = (length << 8) | prefix[index];
        offset += lengthBytes;
        uint8_t header[2];
        const size_t headerLength = hevc ? 2 : 1;
        if (length < headerLength || length > sampleBytes - offset ||
            !readSample(sample, offset, header, headerLength))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const size_t nalOffset = offset;
        offset += length;
        if (header[0] & 0x80u) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (hevc) {
            if ((header[0] & 1u) || (header[1] >> 3) || !(header[1] & 7u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            const uint8_t type = header[0] >> 1;
            /* Skip in-band VPS(32)/SPS(33)/PPS(34) and delimiter/filler/SEI(35..40); Vulkan Video takes slices only. */
            if (type >= 32 && type <= 40) continue;
            if (type > 9 && (type < 16 || type > 21)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        } else {
            const uint8_t type = header[0] & 31u;
            /* Skip in-band SEI(6)/SPS(7)/PPS(8)/AUD(9)/EOS(10..11)/filler(12)/SPS_EXT(13); Vulkan Video takes slices only. */
            if (type >= 6 && type <= 13) continue;
            if (type != 1 && type != 5) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        if (length == headerLength) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (slices == maxSlices || capacity - output < sizeof(startCode) ||
            capacity - output - sizeof(startCode) < length) return VK_INCOMPLETE;
        sliceOffsets[slices++] = (uint32_t)output;
        memcpy(bitstream + output, startCode, sizeof(startCode));
        output += sizeof(startCode);
        if (!readSample(sample, nalOffset, bitstream + output, length))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        output += length;
    }
    if (!slices) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *bytesWritten = output;
    *sliceCount = slices;
    return VK_SUCCESS;
}

VkResult garnet_vt_pack_encoded_nals(uint32_t codec, const uint8_t *annex, size_t annexBytes,
                                     uint8_t *sample, size_t capacity, size_t *bytesWritten) {
    *bytesWritten = 0;
    if (codec != 'avc1' && codec != 'hvc1') return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!annex || annexBytes > UINT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool hevc = codec == 'hvc1';
    size_t delimiter = 0;
    while (delimiter < annexBytes && !annex[delimiter]) ++delimiter;
    if (delimiter < 2 || delimiter == annexBytes || annex[delimiter] != 1) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    size_t output = 0;
    bool hasPicture = false;
    for (;;) {
        const size_t start = delimiter + 1;
        size_t zeros = 0;
        for (delimiter = start; delimiter < annexBytes; ++delimiter) {
            const uint8_t byte = annex[delimiter];
            if (!byte) ++zeros;
            else if (byte == 1 && zeros >= 2) break;
            else zeros = 0;
        }
        const size_t length = delimiter - zeros - start;
        if (length < (hevc ? 2u : 1u) || (annex[start] & 0x80u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (hevc) {
            if ((annex[start] & 1u) || (annex[start + 1] >> 3) || !(annex[start + 1] & 7u))
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            hasPicture |= (annex[start] >> 1) < 32;
        } else {
            const uint8_t type = annex[start] & 31u;
            if (!type || type >= 24) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            hasPicture |= type == 1 || type == 5;
        }
        if (UINT32_MAX - output < 4 || UINT32_MAX - output - 4 < length) return VK_ERROR_OUT_OF_HOST_MEMORY;
        if (sample) {
            if (capacity - output < 4 || capacity - output - 4 < length) return VK_INCOMPLETE;
            sample[output] = (uint8_t)(length >> 24);
            sample[output + 1] = (uint8_t)(length >> 16);
            sample[output + 2] = (uint8_t)(length >> 8);
            sample[output + 3] = (uint8_t)length;
            memcpy(sample + output + 4, annex + start, length);
        }
        output += 4 + length;
        if (delimiter == annexBytes) break;
    }
    if (!hasPicture) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *bytesWritten = output;
    return VK_SUCCESS;
}
