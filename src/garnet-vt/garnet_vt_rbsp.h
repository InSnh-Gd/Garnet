#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct rbsp {
    const uint8_t *next;
    size_t remaining, consumed;
    uint8_t byte, bits, zeros;
    bool invalid;
};

static inline uint32_t read_bits(struct rbsp *reader, unsigned count) {
    uint32_t value = 0;
    for (unsigned index = 0; index < count; ++index) {
        if (!reader->bits) {
            if (!reader->remaining || reader->invalid) {
                reader->invalid = true;
                return 0;
            }
            reader->byte = *reader->next++;
            --reader->remaining;
            if (reader->zeros == 2 && reader->byte <= 3) {
                if (reader->byte != 3 || !reader->remaining || *reader->next > 3) {
                    reader->invalid = true;
                    return 0;
                }
                reader->byte = *reader->next++;
                --reader->remaining;
                reader->zeros = 0;
            }
            reader->zeros = reader->byte ? 0 : reader->zeros + 1;
            reader->bits = 8;
        }
        value = (value << 1) | ((reader->byte >> --reader->bits) & 1u);
        ++reader->consumed;
    }
    return value;
}

static inline uint32_t read_ue(struct rbsp *reader, uint32_t maximum) {
    unsigned zeros = 0;
    while (!read_bits(reader, 1)) {
        if (reader->invalid || ++zeros == 32) {
            reader->invalid = true;
            return 0;
        }
    }
    const uint32_t value = (1u << zeros) - 1u + read_bits(reader, zeros);
    if (value > maximum) {
        reader->invalid = true;
        return 0;
    }
    return value;
}

static inline int32_t read_se(struct rbsp *reader, int32_t minimum, int32_t maximum) {
    const uint32_t code = read_ue(reader, UINT32_MAX - 1u);
    const int32_t value = (code & 1u) ? (int32_t)(code / 2 + 1) : -(int32_t)(code / 2);
    if (value < minimum || value > maximum) {
        reader->invalid = true;
        return 0;
    }
    return value;
}

static inline bool rbsp_finished(struct rbsp reader) {
    if (read_bits(&reader, 1) != 1 || reader.remaining) return false;
    return read_bits(&reader, reader.bits) == 0 && !reader.invalid;
}
