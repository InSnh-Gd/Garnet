#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct av1_bits {
    const uint8_t *data;
    size_t bits, index;
    bool invalid;
};

static inline unsigned av1_read(struct av1_bits *reader, unsigned width) {
    if (width > reader->bits - reader->index) {
        reader->invalid = true;
        return 0;
    }
    unsigned value = 0;
    while (width--) {
        size_t index = reader->index++;
        value = (value << 1) | ((reader->data[index / 8] >> (7 - index % 8)) & 1);
    }
    return value;
}
