#include "garnet_fsr3_reflect.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    SPV_MAGIC = 0x07230203u,
    SPV_VERSION_1_4 = 0x00010400u,
    SPV_OP_NAME = 5,
    SPV_OP_ENTRY_POINT = 15,
    SPV_OP_EXECUTION_MODE = 16,
    SPV_OP_TYPE_INT = 21,
    SPV_OP_TYPE_FLOAT = 22,
    SPV_OP_TYPE_VECTOR = 23,
    SPV_OP_TYPE_MATRIX = 24,
    SPV_OP_TYPE_IMAGE = 25,
    SPV_OP_TYPE_SAMPLER = 26,
    SPV_OP_TYPE_ARRAY = 28,
    SPV_OP_TYPE_RUNTIME_ARRAY = 29,
    SPV_OP_TYPE_STRUCT = 30,
    SPV_OP_TYPE_POINTER = 32,
    SPV_OP_CONSTANT = 43,
    SPV_OP_VARIABLE = 59,
    SPV_OP_DECORATE = 71,
    SPV_OP_MEMBER_DECORATE = 72,
    SPV_EXEC_MODEL_GL_COMPUTE = 5,
    SPV_EXEC_MODE_LOCAL_SIZE = 17,
    SPV_STORAGE_UNIFORM_CONSTANT = 0,
    SPV_STORAGE_UNIFORM = 2,
    SPV_STORAGE_PUSH_CONSTANT = 9,
    SPV_STORAGE_STORAGE_BUFFER = 12,
    SPV_DEC_BLOCK = 2,
    SPV_DEC_BUFFER_BLOCK = 3,
    SPV_DEC_ARRAY_STRIDE = 6,
    SPV_DEC_MATRIX_STRIDE = 7,
    SPV_DEC_BINDING = 33,
    SPV_DEC_DESCRIPTOR_SET = 34,
    SPV_DEC_OFFSET = 35,
    SPV_DIM_2D = 1,
};

static VkFormat storage_format(uint32_t format) {
    switch (format) {
    case 1: return VK_FORMAT_R32G32B32A32_SFLOAT;   // Rgba32f
    case 2: return VK_FORMAT_R16G16B16A16_SFLOAT;   // Rgba16f
    case 3: return VK_FORMAT_R32_SFLOAT;            // R32f
    case 4: return VK_FORMAT_R8G8B8A8_UNORM;        // Rgba8
    case 7: return VK_FORMAT_R16G16_SFLOAT;         // Rg16f
    case 9: return VK_FORMAT_R16_SFLOAT;            // R16f
    case 13: return VK_FORMAT_R8G8_UNORM;           // Rg8
    case 15: return VK_FORMAT_R8_UNORM;             // R8
    case 26: return VK_FORMAT_R16G16_SINT;          // Rg16i
    case 33: return VK_FORMAT_R32_UINT;             // R32ui
    case 39: return VK_FORMAT_R8_UINT;              // R8ui
    default: return VK_FORMAT_UNDEFINED;
    }
}

typedef struct {
    uint16_t op;
    uint8_t flags;
    uint8_t storage_class;
    uint32_t a, b, c, d, e;
    uint32_t set, binding;
    uint32_t stride;
    uint32_t name_pc, name_words;
    uint32_t member_pc, member_count;
} spv_id;

enum {
    ID_IN_INTERFACE = 1u << 0,
    ID_HAS_SET = 1u << 1,
    ID_HAS_BINDING = 1u << 2,
    ID_BLOCK = 1u << 3,
    ID_BUFFER_BLOCK = 1u << 4,
    ID_HAS_NAME = 1u << 5,
    ID_HAS_CONST = 1u << 6,
};

typedef struct {
    uint32_t struct_id;
    uint32_t member;
    uint32_t offset;
} spv_member_offset;

static bool string_len_in_words(const uint32_t *words, size_t word_count, size_t *out_len) {
    const char *text = (const char *)words;
    const size_t max_bytes = word_count * sizeof(uint32_t);
    for (size_t i = 0; i < max_bytes; ++i) {
        if (text[i] == '\0') {
            *out_len = i;
            return true;
        }
    }
    return false;
}

static bool find_member_offset(const spv_member_offset *offsets, size_t count, uint32_t struct_id, uint32_t member,
                               uint32_t *out) {
    for (size_t i = 0; i < count; ++i) {
        if (offsets[i].struct_id == struct_id && offsets[i].member == member) {
            *out = offsets[i].offset;
            return true;
        }
    }
    return false;
}

static uint32_t type_byte_size(const uint32_t *code, const spv_id *ids, uint32_t bound,
                               const spv_member_offset *offsets, size_t offset_count, uint32_t type_id, unsigned depth) {
    if (!type_id || type_id >= bound || depth > 16) return 0;
    const spv_id *t = &ids[type_id];
    switch (t->op) {
    case SPV_OP_TYPE_INT:
    case SPV_OP_TYPE_FLOAT:
        return (t->a && (t->a % 8) == 0) ? t->a / 8 : 0;
    case SPV_OP_TYPE_VECTOR: {
        const uint32_t elem = type_byte_size(code, ids, bound, offsets, offset_count, t->a, depth + 1);
        if (!elem || !t->b || elem > UINT32_MAX / t->b) return 0;
        return elem * t->b;
    }
    case SPV_OP_TYPE_MATRIX: {
        const uint32_t col = t->stride
            ? t->stride
            : type_byte_size(code, ids, bound, offsets, offset_count, t->a, depth + 1);
        if (!col || !t->b || col > UINT32_MAX / t->b) return 0;
        return col * t->b;
    }
    case SPV_OP_TYPE_ARRAY: {
        if (!t->b || t->b >= bound || !(ids[t->b].flags & ID_HAS_CONST)) return 0;
        const uint32_t len = ids[t->b].a;
        const uint32_t elem = t->stride
            ? t->stride
            : type_byte_size(code, ids, bound, offsets, offset_count, t->a, depth + 1);
        if (!len || !elem || elem > UINT32_MAX / len) return 0;
        return elem * len;
    }
    case SPV_OP_TYPE_STRUCT: {
        if (!t->member_count) return 0;
        const uint32_t last = t->member_count - 1;
        uint32_t off = 0;
        if (!find_member_offset(offsets, offset_count, type_id, last, &off)) return 0;
        const uint32_t member_size = type_byte_size(code, ids, bound, offsets, offset_count,
                                                    code[t->member_pc + last], depth + 1);
        if (!member_size || off > UINT32_MAX - member_size) return 0;
        return off + member_size;
    }
    default:
        return 0;
    }
}

bool garnet_fsr3_reflect(const uint32_t *code, size_t bytes, garnet_fsr3_shader_layout *layout) {
    if (!code || !layout || bytes < 5 * sizeof(*code) || bytes > GARNET_FSR3_MAX_MODULE_BYTES || bytes % sizeof(*code) ||
        code[0] != SPV_MAGIC || code[3] == 0 || code[3] > GARNET_FSR3_MAX_MODULE_BYTES / sizeof(*code))
        return false;

    const size_t words = bytes / sizeof(*code);
    const uint32_t version = code[1];
    const uint32_t bound = code[3];
    spv_id *ids = calloc(bound, sizeof(*ids));
    spv_member_offset *offsets = NULL;
    size_t offset_count = 0, offset_cap = 0;
    uint32_t vars[GARNET_FSR3_MAX_BINDINGS];
    uint32_t var_count = 0;
    bool ok = false;
    if (!ids) return false;

    uint32_t entry_count = 0, entry_id = 0;
    uint32_t local_size[3] = {0, 0, 0};
    bool has_push_constant = false;

    for (size_t pc = 5; pc < words;) {
        const uint32_t header = code[pc];
        const uint32_t wc = header >> 16;
        const uint32_t op = header & 0xffffu;
        if (wc == 0 || pc + wc > words) goto done;

        switch (op) {
        case SPV_OP_ENTRY_POINT: {
            if (wc < 4 || ++entry_count > 1 || code[pc + 1] != SPV_EXEC_MODEL_GL_COMPUTE) goto done;
            entry_id = code[pc + 2];
            if (!entry_id || entry_id >= bound) goto done;
            size_t name_len = 0;
            if (!string_len_in_words(&code[pc + 3], wc - 3, &name_len) || name_len != 2 ||
                memcmp(&code[pc + 3], "CS", 3) != 0)
                goto done;
            const size_t iface_start = pc + 3 + (name_len / sizeof(uint32_t)) + 1;
            for (size_t i = iface_start; i < pc + wc; ++i) {
                if (!code[i] || code[i] >= bound) goto done;
                ids[code[i]].flags |= ID_IN_INTERFACE;
            }
            break;
        }
        case SPV_OP_EXECUTION_MODE:
            if (wc >= 6 && code[pc + 1] == entry_id && code[pc + 2] == SPV_EXEC_MODE_LOCAL_SIZE) {
                local_size[0] = code[pc + 3];
                local_size[1] = code[pc + 4];
                local_size[2] = code[pc + 5];
            }
            break;
        case SPV_OP_NAME: {
            if (wc < 3 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            spv_id *slot = &ids[code[pc + 1]];
            slot->flags |= ID_HAS_NAME;
            slot->name_pc = (uint32_t)(pc + 2);
            slot->name_words = wc - 2;
            break;
        }
        case SPV_OP_DECORATE: {
            if (wc < 3 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            spv_id *slot = &ids[code[pc + 1]];
            switch (code[pc + 2]) {
            case SPV_DEC_BLOCK: slot->flags |= ID_BLOCK; break;
            case SPV_DEC_BUFFER_BLOCK: slot->flags |= ID_BUFFER_BLOCK; break;
            case SPV_DEC_ARRAY_STRIDE:
            case SPV_DEC_MATRIX_STRIDE:
                if (wc < 4) goto done;
                slot->stride = code[pc + 3];
                break;
            case SPV_DEC_BINDING:
                if (wc < 4) goto done;
                slot->flags |= ID_HAS_BINDING;
                slot->binding = code[pc + 3];
                break;
            case SPV_DEC_DESCRIPTOR_SET:
                if (wc < 4) goto done;
                slot->flags |= ID_HAS_SET;
                slot->set = code[pc + 3];
                break;
            }
            break;
        }
        case SPV_OP_MEMBER_DECORATE: {
            if (wc < 4 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            if (code[pc + 3] == SPV_DEC_OFFSET) {
                if (wc < 5) goto done;
                if (offset_count == offset_cap) {
                    const size_t next = offset_cap ? offset_cap * 2 : 64;
                    spv_member_offset *grown = realloc(offsets, next * sizeof(*offsets));
                    if (!grown) goto done;
                    offsets = grown;
                    offset_cap = next;
                }
                offsets[offset_count++] = (spv_member_offset){code[pc + 1], code[pc + 2], code[pc + 4]};
            }
            break;
        }
        case SPV_OP_TYPE_INT:
        case SPV_OP_TYPE_FLOAT:
            if (wc < 3 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            ids[code[pc + 1]].op = (uint16_t)op;
            ids[code[pc + 1]].a = code[pc + 2];
            break;
        case SPV_OP_TYPE_VECTOR:
        case SPV_OP_TYPE_MATRIX:
        case SPV_OP_TYPE_ARRAY:
            if (wc < 4 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            ids[code[pc + 1]].op = (uint16_t)op;
            ids[code[pc + 1]].a = code[pc + 2];
            ids[code[pc + 1]].b = code[pc + 3];
            break;
        case SPV_OP_TYPE_IMAGE:
            if (wc < 9 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            ids[code[pc + 1]].op = (uint16_t)op;
            ids[code[pc + 1]].a = code[pc + 3];  // Dim
            ids[code[pc + 1]].b = code[pc + 5];  // Arrayed
            ids[code[pc + 1]].c = code[pc + 6];  // MS
            ids[code[pc + 1]].d = code[pc + 7];  // Sampled
            ids[code[pc + 1]].e = code[pc + 8];  // ImageFormat
            break;
        case SPV_OP_TYPE_SAMPLER:
        case SPV_OP_TYPE_RUNTIME_ARRAY:
            if (wc < 2 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            ids[code[pc + 1]].op = (uint16_t)op;
            break;
        case SPV_OP_TYPE_STRUCT:
            if (wc < 2 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            ids[code[pc + 1]].op = (uint16_t)op;
            ids[code[pc + 1]].member_pc = (uint32_t)(pc + 2);
            ids[code[pc + 1]].member_count = wc - 2;
            break;
        case SPV_OP_TYPE_POINTER:
            if (wc < 4 || !code[pc + 1] || code[pc + 1] >= bound) goto done;
            ids[code[pc + 1]].op = (uint16_t)op;
            ids[code[pc + 1]].storage_class = (uint8_t)code[pc + 2];
            ids[code[pc + 1]].a = code[pc + 3];
            break;
        case SPV_OP_CONSTANT:
            if (wc >= 4 && code[pc + 2] && code[pc + 2] < bound) {
                ids[code[pc + 2]].flags |= ID_HAS_CONST;
                ids[code[pc + 2]].a = code[pc + 3];
            }
            break;
        case SPV_OP_VARIABLE: {
            if (wc < 4 || !code[pc + 1] || code[pc + 1] >= bound || !code[pc + 2] || code[pc + 2] >= bound) goto done;
            const uint32_t vid = code[pc + 2];
            const uint32_t sc = code[pc + 3];
            ids[vid].op = (uint16_t)op;
            ids[vid].a = code[pc + 1];
            ids[vid].storage_class = (uint8_t)sc;
            const bool active = version < SPV_VERSION_1_4 || (ids[vid].flags & ID_IN_INTERFACE);
            if (sc == SPV_STORAGE_PUSH_CONSTANT && active) has_push_constant = true;
            if (active && (sc == SPV_STORAGE_UNIFORM_CONSTANT || sc == SPV_STORAGE_UNIFORM ||
                           sc == SPV_STORAGE_STORAGE_BUFFER)) {
                if (var_count == GARNET_FSR3_MAX_BINDINGS) goto done;
                vars[var_count++] = vid;
            }
            break;
        }
        }
        pc += wc;
    }

    if (entry_count != 1 || !local_size[0] || !local_size[1] || !local_size[2] || has_push_constant || !var_count)
        goto done;

    bool occupied[194] = {0};
    layout->binding_count = 0;
    for (uint32_t i = 0; i < var_count; ++i) {
        const spv_id *var = &ids[vars[i]];
        if (!(var->flags & (ID_HAS_SET | ID_HAS_BINDING | ID_HAS_NAME)) ||
            (var->flags & (ID_HAS_SET | ID_HAS_BINDING | ID_HAS_NAME)) != (ID_HAS_SET | ID_HAS_BINDING | ID_HAS_NAME) ||
            var->set != 0 || var->binding >= 194 || occupied[var->binding])
            goto done;

        size_t name_len = 0;
        if (!string_len_in_words(&code[var->name_pc], var->name_words, &name_len) ||
            !name_len || name_len >= sizeof(layout->bindings[0].name))
            goto done;

        const spv_id *ptr = &ids[var->a];
        if (ptr->op != SPV_OP_TYPE_POINTER || !ptr->a || ptr->a >= bound) goto done;
        const uint32_t pointee_id = ptr->a;
        const spv_id *pointee = &ids[pointee_id];
        if (pointee->op == SPV_OP_TYPE_ARRAY || pointee->op == SPV_OP_TYPE_RUNTIME_ARRAY) goto done;

        const uint32_t slot = var->binding, bank = slot / 64;
        VkDescriptorType type;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t constant_bytes = 0;

        if (var->storage_class == SPV_STORAGE_UNIFORM_CONSTANT) {
            if (pointee->op == SPV_OP_TYPE_IMAGE) {
                if (pointee->a != SPV_DIM_2D || pointee->b != 0 || pointee->c != 0) goto done;
                if (pointee->d == 1) {
                    if (bank != 0) goto done;
                    type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                } else if (pointee->d == 2) {
                    format = storage_format(pointee->e);
                    if (bank != 1 || format == VK_FORMAT_UNDEFINED) goto done;
                    type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                } else {
                    goto done;
                }
            } else if (pointee->op == SPV_OP_TYPE_SAMPLER) {
                if (slot != 192 && slot != 193) goto done;
                type = VK_DESCRIPTOR_TYPE_SAMPLER;
            } else {
                goto done;
            }
        } else if (var->storage_class == SPV_STORAGE_UNIFORM) {
            if (pointee->op != SPV_OP_TYPE_STRUCT) goto done;
            if (pointee->flags & ID_BUFFER_BLOCK) {
                if (bank > 1) goto done;
                type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            } else if (pointee->flags & ID_BLOCK) {
                if (bank != 2) goto done;
                constant_bytes = type_byte_size(code, ids, bound, offsets, offset_count, pointee_id, 0);
                if (!constant_bytes) goto done;
                type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            } else {
                goto done;
            }
        } else {
            if (pointee->op != SPV_OP_TYPE_STRUCT || !(pointee->flags & ID_BLOCK) || bank > 1) goto done;
            type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        }

        occupied[slot] = true;
        garnet_fsr3_binding entry = {
            .slot = slot, .type = type, .storage_format = format, .constant_bytes = constant_bytes,
        };
        memcpy(entry.name, &code[var->name_pc], name_len + 1);
        uint32_t pos = layout->binding_count++;
        while (pos > 0 && layout->bindings[pos - 1].slot > entry.slot) {
            layout->bindings[pos] = layout->bindings[pos - 1];
            --pos;
        }
        layout->bindings[pos] = entry;
    }

    layout->local_size[0] = local_size[0];
    layout->local_size[1] = local_size[1];
    layout->local_size[2] = local_size[2];
    ok = true;
done:
    free(offsets);
    free(ids);
    return ok;
}
