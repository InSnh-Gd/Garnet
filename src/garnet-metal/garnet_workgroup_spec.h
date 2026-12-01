#ifndef GARNET_WORKGROUP_SPEC_H
#define GARNET_WORKGROUP_SPEC_H

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_spvrefl.h"

enum {
    RDNA4_WG_MAX_SLOTS = 32,
    RDNA4_WG_FIRST_SPEC = 3,
    RDNA4_WG_MAX_WORDS = 16u * 1024u * 1024u,
};

typedef struct {
    uint32_t metal_index;
    uint32_t spec_id;
    uint32_t elem_bytes;
    uint32_t default_elems;
} RDNA4WorkgroupSlot;

typedef struct {
    uint32_t count;
    RDNA4WorkgroupSlot slots[RDNA4_WG_MAX_SLOTS];
} RDNA4WorkgroupSpec;

static inline uint32_t rdna4_wg_round_up(uint32_t value, uint32_t align) {
    if (!align || align == 1u) return value;
    uint32_t rem = value % align;
    if (!rem) return value;
    uint32_t add = align - rem;
    if (value > UINT32_MAX - add) return 0;
    return value + add;
}

/* Compute allocation size and alignment for a Workgroup SPIR-V type using Metal/AIR rules. */
static inline int rdna4_wg_type_size_align(const RDNA4sMod *m, uint32_t ty, int depth,
                                           uint32_t *size_out, uint32_t *align_out) {
    if (!m || !size_out || !align_out || depth > 32 || ty == 0 || ty >= m->bound) return 0;
    const RDNA4sId *x = &m->id[ty];
    switch (x->op) {
    case 20: /* OpTypeBool */
        *size_out = 4u;
        *align_out = 4u;
        return 1;
    case 21: /* OpTypeInt */
    case 22: /* OpTypeFloat */ {
        if (x->width == 0 || x->width > 64u || (x->width & 7u) != 0) return 0;
        uint32_t bytes = x->width / 8u;
        *size_out = bytes;
        *align_out = bytes;
        return 1;
    }
    case 23: /* OpTypeVector */ {
        uint32_t es = 0, ea = 0;
        if (x->n < 2u || x->n > 16u || !rdna4_wg_type_size_align(m, x->elem, depth + 1, &es, &ea))
            return 0;
        uint32_t lanes_pow2 = 2u;
        while (lanes_pow2 < x->n) lanes_pow2 <<= 1u;
        if (es > UINT32_MAX / lanes_pow2) return 0;
        uint32_t align = lanes_pow2 * es;
        uint32_t raw = x->n * es;
        uint32_t size = rdna4_wg_round_up(raw, align);
        if (!size) return 0;
        *size_out = size;
        *align_out = align;
        return 1;
    }
    case 24: /* OpTypeMatrix */ {
        uint32_t cs = 0, ca = 0;
        if (!x->n || !rdna4_wg_type_size_align(m, x->elem, depth + 1, &cs, &ca)) return 0;
        uint32_t stride = rdna4_wg_round_up(cs, ca);
        if (!stride || stride > UINT32_MAX / x->n) return 0;
        *size_out = x->n * stride;
        *align_out = ca;
        return 1;
    }
    case 28: /* OpTypeArray */ {
        uint32_t es = 0, ea = 0;
        if (x->n >= m->bound || m->id[x->n].op != 43u || !m->id[x->n].cval) return 0;
        if (!rdna4_wg_type_size_align(m, x->elem, depth + 1, &es, &ea)) return 0;
        uint32_t stride = x->stride ? x->stride : rdna4_wg_round_up(es, ea);
        if (!stride || stride > UINT32_MAX / m->id[x->n].cval) return 0;
        *size_out = m->id[x->n].cval * stride;
        *align_out = ea;
        return 1;
    }
    case 30: /* OpTypeStruct */ {
        if (!x->n || !x->mem) return 0;
        uint32_t max_align = 1u;
        uint32_t off = 0u;
        uint32_t mx = 0u;
        for (uint32_t k = 0; k < x->n; ++k) {
            uint32_t ms = 0, ma = 0;
            if (!rdna4_wg_type_size_align(m, x->mem[k], depth + 1, &ms, &ma)) return 0;
            uint32_t alloc_ms = rdna4_wg_round_up(ms, ma);
            if (!alloc_ms) return 0;
            if (x->mem[k] < m->bound && m->id[x->mem[k]].op == 24u &&
                x->mstride && x->mstride[k] != 0xffffffffu) {
                uint32_t cols = m->id[x->mem[k]].n;
                if (!cols || x->mstride[k] > UINT32_MAX / cols) return 0;
                alloc_ms = cols * x->mstride[k];
            }
            if (ma > max_align) max_align = ma;
            if (x->moff && x->moff[k] != 0xffffffffu) {
                if (x->moff[k] > UINT32_MAX - alloc_ms) return 0;
                uint32_t end = x->moff[k] + alloc_ms;
                if (end > mx) mx = end;
            } else {
                off = rdna4_wg_round_up(off, ma);
                if (off > UINT32_MAX - alloc_ms) return 0;
                off += alloc_ms;
                if (off > mx) mx = off;
            }
        }
        uint32_t total = rdna4_wg_round_up(mx, max_align);
        if (!total) return 0;
        *size_out = total;
        *align_out = max_align;
        return 1;
    }
    default:
        return 0;
    }
}

static inline int rdna4_wg_spec_id_in_module(const uint32_t *words, size_t count, uint32_t spec_id) {
    for (size_t pos = 5; pos < count;) {
        const uint32_t opcode = words[pos] & 0xffffu;
        const uint32_t size = words[pos] >> 16;
        if (!size || pos + size > count) break;
        if (opcode == 71u && size == 4u && words[pos + 2] == 1u && words[pos + 3] == spec_id)
            return 1;
        pos += size;
    }
    return 0;
}

typedef struct {
    uint32_t var_id;
    uint32_t ptr_id;
    uint32_t array_id;
    uint32_t elem_id;
    uint32_t len_id;
    uint32_t len_type;
    uint32_t default_elems;
    uint32_t elem_bytes;
    uint32_t array_stride;
    uint32_t metal_index;
    uint32_t spec_id;
    uint32_t spec_const_id;
    uint32_t new_array_id;
    uint32_t new_ptr_id;
    size_t var_pos;
    size_t array_pos;
    int after_iface;
    int can_clone;
} RDNA4WgCand;

/*
 * Rewrite a compute SPIR-V module's [[threadgroup(n)]] Workgroup array variable(s)
 * to use OpSpecConstant lengths so setThreadgroupMemoryLength:atIndex: can size
 * shared memory dynamically at pipeline specialization time.
 *
 * `metal_indices[0..meta_count-1]` lists the Metal threadgroup buffer indices
 * from .meta.json ordered by entry parameter index (matching stage_input emission).
 *
 * Returns 1 and populates *output, *output_count, *spec_out on rewrite;
 * returns 0 (leaving *output == NULL) when the module has no matching
 * threadgroup buffer variables or cannot be rewritten safely.
 */
static inline int rdna4_wg_specialize(const RDNA4sMod *module, const uint32_t *words,
                                      size_t count, const uint32_t *metal_indices,
                                      uint32_t meta_count, uint32_t **output,
                                      size_t *output_count, RDNA4WorkgroupSpec *spec_out) {
    if (output) *output = NULL;
    if (output_count) *output_count = 0;
    if (spec_out) memset(spec_out, 0, sizeof(*spec_out));
    if (!module || !words || !output || !output_count || !spec_out ||
        count < 5 || count > RDNA4_WG_MAX_WORDS || !metal_indices ||
        !meta_count || meta_count > RDNA4_WG_MAX_SLOTS ||
        !module->has_ep || module->ep_model != 5u)
        return 0;

    uint32_t seen_metal_mask = 0;
    for (uint32_t i = 0; i < meta_count; ++i) {
        if (metal_indices[i] >= RDNA4_WG_MAX_SLOTS) return 0;
        uint32_t bit = 1u << metal_indices[i];
        if (seen_metal_mask & bit) return 0;
        seen_metal_mask |= bit;
    }

    size_t first_type = 0, first_func = 0, first_iface_var = 0;
    RDNA4WgCand all_wg[RDNA4_WG_MAX_SLOTS * 2];
    uint32_t total_wg = 0, post_iface_wg = 0;
    uint32_t *null_type = NULL;
    size_t *drop_positions = NULL;
    uint32_t drop_count = 0;
    uint32_t *result = NULL;
    int ok = 0;

    null_type = (uint32_t *)calloc((size_t)module->bound + 1u, sizeof(*null_type));
    if (!null_type) goto done;

    for (size_t pos = 5; pos < count;) {
        const uint32_t opcode = words[pos] & 0xffffu;
        const uint32_t size = words[pos] >> 16;
        if (!size || pos + size > count) goto done;
        if (!first_type && ((opcode >= 19u && opcode <= 39u) || opcode == 5341u))
            first_type = pos;
        if (!first_func && opcode == 54u)
            first_func = pos;
        if (!first_func) {
            if (opcode == 46u && size == 3u && words[pos + 2] < module->bound)
                null_type[words[pos + 2]] = words[pos + 1];
            if (opcode == 59u && size >= 4u) {
                const uint32_t ptr_id = words[pos + 1];
                const uint32_t var_id = words[pos + 2];
                const uint32_t sc = words[pos + 3];
                if (sc != 4u && sc != 6u && sc != 7u) {
                    if (!first_iface_var) first_iface_var = pos;
                } else if (sc == 4u) {
                    if (ptr_id >= module->bound || var_id >= module->bound) goto done;
                    const RDNA4sId *ptr = &module->id[ptr_id];
                    if (ptr->op == 32u && ptr->sc == 4u && ptr->elem < module->bound) {
                        const RDNA4sId *arr = &module->id[ptr->elem];
                        if (arr->op == 28u && arr->elem < module->bound && arr->n < module->bound &&
                            module->id[arr->n].op == 43u && module->id[arr->n].cval > 0u) {
                            if (total_wg >= sizeof(all_wg) / sizeof(all_wg[0])) goto done;
                            RDNA4WgCand *c = &all_wg[total_wg++];
                            memset(c, 0, sizeof(*c));
                            c->var_id = var_id;
                            c->ptr_id = ptr_id;
                            c->array_id = ptr->elem;
                            c->elem_id = arr->elem;
                            c->len_id = arr->n;
                            c->default_elems = module->id[arr->n].cval;
                            c->array_stride = arr->stride;
                            c->var_pos = pos;
                            c->after_iface = (first_iface_var != 0);
                            if (c->after_iface) post_iface_wg++;
                        }
                    }
                }
            }
        }
        pos += size;
    }

    if (!first_type || !first_func) goto done;

    RDNA4WgCand chosen[RDNA4_WG_MAX_SLOTS];
    uint32_t chosen_count = 0;
    if (total_wg == meta_count) {
        for (uint32_t i = 0; i < total_wg; ++i) chosen[chosen_count++] = all_wg[i];
    } else if (total_wg > meta_count && post_iface_wg == meta_count) {
        for (uint32_t i = 0; i < total_wg; ++i)
            if (all_wg[i].after_iface) chosen[chosen_count++] = all_wg[i];
    } else {
        goto done;
    }
    if (chosen_count != meta_count) goto done;

    /* Locate OpConstant length types, OpTypeArray positions, element sizes, and free SpecIds. */
    uint32_t next_spec = RDNA4_WG_FIRST_SPEC;
    for (uint32_t i = 0; i < chosen_count; ++i) {
        chosen[i].metal_index = metal_indices[i];
        uint32_t es = 0, ea = 0;
        if (!rdna4_wg_type_size_align(module, chosen[i].elem_id, 0, &es, &ea)) goto done;
        uint32_t stride = chosen[i].array_stride ? chosen[i].array_stride : rdna4_wg_round_up(es, ea);
        if (!stride) goto done;
        chosen[i].elem_bytes = stride;
        while (rdna4_wg_spec_id_in_module(words, count, next_spec)) {
            if (next_spec == UINT32_MAX) goto done;
            next_spec++;
        }
        chosen[i].spec_id = next_spec++;
        chosen[i].can_clone = 1;
    }

    for (size_t pos = first_type; pos < first_func;) {
        const uint32_t opcode = words[pos] & 0xffffu;
        const uint32_t size = words[pos] >> 16;
        if (!size || pos + size > first_func) goto done;
        if (opcode == 43u && size == 4u) {
            const uint32_t cid = words[pos + 2];
            const uint32_t cty = words[pos + 1];
            for (uint32_t i = 0; i < chosen_count; ++i) {
                if (chosen[i].len_id == cid) chosen[i].len_type = cty;
            }
        } else if (opcode == 28u && size == 4u) {
            const uint32_t aid = words[pos + 1];
            for (uint32_t i = 0; i < chosen_count; ++i) {
                if (chosen[i].array_id == aid) chosen[i].array_pos = pos;
            }
        }
        pos += size;
    }

    for (uint32_t i = 0; i < chosen_count; ++i) {
        if (!chosen[i].array_pos || chosen[i].array_pos < first_type ||
            !chosen[i].len_type || chosen[i].len_type >= module->bound ||
            module->id[chosen[i].len_type].op != 21u || module->id[chosen[i].len_type].width != 32u)
            goto done;
    }

    /* Find entry-block zero_initialize_workgroup_memory prologue stores (+ barrier if all cleared). */
    drop_positions = (size_t *)calloc((size_t)chosen_count + 2u, sizeof(*drop_positions));
    if (!drop_positions) goto done;
    {
        int in_entry = 0;
        for (size_t pos = first_func; pos < count;) {
            const uint32_t opcode = words[pos] & 0xffffu;
            const uint32_t size = words[pos] >> 16;
            if (!size || pos + size > count) goto done;
            if (opcode == 54u && size == 5u) {
                in_entry = (words[pos + 2] == module->ep_id);
            } else if (in_entry && opcode == 248u && size == 2u) {
                size_t scan = pos + size;
                while (scan < count) {
                    const uint32_t sop = words[scan] & 0xffffu;
                    const uint32_t ssz = words[scan] >> 16;
                    if (!ssz || scan + ssz > count) goto done;
                    if (sop == 59u && ssz >= 4u && words[scan + 3] == 7u) {
                        scan += ssz;
                        continue;
                    }
                    break;
                }
                uint32_t total_zero_stores = 0, removed_zero_stores = 0;
                while (scan < count) {
                    const uint32_t sop = words[scan] & 0xffffu;
                    const uint32_t ssz = words[scan] >> 16;
                    if (!ssz || scan + ssz > count) goto done;
                    if (sop == 62u && ssz == 3u) {
                        const uint32_t dst = words[scan + 1];
                        const uint32_t val = words[scan + 2];
                        if (dst < module->bound && val < module->bound &&
                            module->id[dst].op == 59u && module->id[dst].sc == 4u &&
                            module->id[dst].elem < module->bound &&
                            null_type[val] != 0u &&
                            null_type[val] == module->id[module->id[dst].elem].elem) {
                            total_zero_stores++;
                            for (uint32_t i = 0; i < chosen_count; ++i) {
                                if (chosen[i].var_id == dst) {
                                    if (drop_count < chosen_count) drop_positions[drop_count++] = scan;
                                    removed_zero_stores++;
                                    break;
                                }
                            }
                            scan += ssz;
                            continue;
                        }
                    }
                    break;
                }
                if (removed_zero_stores > 0u && removed_zero_stores == total_zero_stores &&
                    scan < count) {
                    const uint32_t bop = words[scan] & 0xffffu;
                    const uint32_t bsz = words[scan] >> 16;
                    if (bop == 224u && bsz == 4u && scan + bsz <= count) {
                        const uint32_t s1 = words[scan + 1];
                        const uint32_t s2 = words[scan + 2];
                        const uint32_t sem = words[scan + 3];
                        if (s1 == s2 && s1 < module->bound && sem < module->bound &&
                            module->id[s1].op == 43u && module->id[s1].cval == 2u &&
                            module->id[sem].op == 43u && module->id[sem].cval == 264u) {
                            drop_positions[drop_count++] = scan;
                        }
                    }
                }
                break;
            }
            pos += size;
        }
    }

    /* Check all function-body uses of each chosen Workgroup variable to decide clone vs in-place. */
    for (size_t pos = first_func; pos < count;) {
        const uint32_t opcode = words[pos] & 0xffffu;
        const uint32_t size = words[pos] >> 16;
        if (!size || pos + size > count) goto done;
        int is_dropped = 0;
        for (uint32_t d = 0; d < drop_count; ++d) {
            if (drop_positions[d] == pos) { is_dropped = 1; break; }
        }
        if (!is_dropped) {
            for (uint32_t opi = 1; opi < size; ++opi) {
                const uint32_t ref = words[pos + opi];
                for (uint32_t i = 0; i < chosen_count; ++i) {
                    if (ref != chosen[i].var_id) continue;
                    /* OpAccessChain (65) / OpInBoundsAccessChain (66) base pointer is operand 3. */
                    if ((opcode == 65u || opcode == 66u) && opi == 3u) continue;
                    chosen[i].can_clone = 0;
                }
            }
        }
        pos += size;
    }

    /* Any slot that cannot clone must have an unshared OpTypeArray (not shared with another var/type). */
    for (uint32_t i = 0; i < chosen_count; ++i) {
        if (chosen[i].can_clone) continue;
        for (uint32_t j = 0; j < chosen_count; ++j) {
            if (i != j && chosen[i].array_id == chosen[j].array_id) goto done;
        }
        for (size_t pos = first_type; pos < first_func;) {
            const uint32_t opcode = words[pos] & 0xffffu;
            const uint32_t size = words[pos] >> 16;
            if (!size || pos + size > first_func) goto done;
            if (opcode == 32u && size == 4u && words[pos + 3] == chosen[i].array_id &&
                words[pos + 1] != chosen[i].ptr_id)
                goto done;
            if (opcode == 28u && size == 4u && words[pos + 2] == chosen[i].array_id)
                goto done;
            if (opcode == 30u) {
                for (uint32_t m = 2; m < size; ++m)
                    if (words[pos + m] == chosen[i].array_id) goto done;
            }
            if (opcode == 59u && size >= 4u && words[pos + 1] == chosen[i].ptr_id &&
                words[pos + 2] != chosen[i].var_id)
                goto done;
            pos += size;
        }
    }

    uint32_t next_id = module->bound;
    size_t extra_words = 0;
    for (uint32_t i = 0; i < chosen_count; ++i) {
        if (next_id > UINT32_MAX - 4u) goto done;
        chosen[i].spec_const_id = next_id++;
        extra_words += 4u; /* OpDecorate SpecId */
        extra_words += 4u; /* OpSpecConstant */
        if (chosen[i].can_clone) {
            chosen[i].new_array_id = next_id++;
            chosen[i].new_ptr_id = next_id++;
            extra_words += 8u; /* OpTypeArray + OpTypePointer */
            if (chosen[i].array_stride) extra_words += 4u; /* OpDecorate ArrayStride */
        }
    }

    result = (uint32_t *)malloc((count + extra_words) * sizeof(*result));
    if (!result) goto done;

    size_t out_len = 5u;
    memcpy(result, words, 5u * sizeof(*words));

    for (size_t pos = 5u; pos < count;) {
        const uint32_t size = words[pos] >> 16;
        if (!size || pos + size > count) goto done;

        if (pos == first_type) {
            for (uint32_t i = 0; i < chosen_count; ++i) {
                result[out_len++] = (4u << 16) | 71u; /* OpDecorate SpecId */
                result[out_len++] = chosen[i].spec_const_id;
                result[out_len++] = 1u;
                result[out_len++] = chosen[i].spec_id;
                if (chosen[i].can_clone && chosen[i].array_stride) {
                    result[out_len++] = (4u << 16) | 71u; /* OpDecorate ArrayStride */
                    result[out_len++] = chosen[i].new_array_id;
                    result[out_len++] = 6u;
                    result[out_len++] = chosen[i].array_stride;
                }
            }
        }

        int dropped = 0;
        for (uint32_t d = 0; d < drop_count; ++d) {
            if (drop_positions[d] == pos) { dropped = 1; break; }
        }
        if (dropped) {
            pos += size;
            continue;
        }

        int handled = 0;
        for (uint32_t i = 0; i < chosen_count; ++i) {
            if (!chosen[i].can_clone && pos == chosen[i].array_pos) {
                result[out_len++] = (4u << 16) | 50u; /* OpSpecConstant */
                result[out_len++] = chosen[i].len_type;
                result[out_len++] = chosen[i].spec_const_id;
                result[out_len++] = chosen[i].default_elems;
                result[out_len++] = words[pos];
                result[out_len++] = words[pos + 1];
                result[out_len++] = words[pos + 2];
                result[out_len++] = chosen[i].spec_const_id;
                handled = 1;
                break;
            }
            if (chosen[i].can_clone && pos == chosen[i].var_pos) {
                result[out_len++] = (4u << 16) | 50u; /* OpSpecConstant */
                result[out_len++] = chosen[i].len_type;
                result[out_len++] = chosen[i].spec_const_id;
                result[out_len++] = chosen[i].default_elems;
                result[out_len++] = (4u << 16) | 28u; /* OpTypeArray */
                result[out_len++] = chosen[i].new_array_id;
                result[out_len++] = chosen[i].elem_id;
                result[out_len++] = chosen[i].spec_const_id;
                result[out_len++] = (4u << 16) | 32u; /* OpTypePointer Workgroup */
                result[out_len++] = chosen[i].new_ptr_id;
                result[out_len++] = 4u;
                result[out_len++] = chosen[i].new_array_id;
                result[out_len++] = words[pos];
                result[out_len++] = chosen[i].new_ptr_id;
                for (uint32_t k = 2; k < size; ++k) result[out_len++] = words[pos + k];
                handled = 1;
                break;
            }
        }
        if (!handled) {
            memcpy(result + out_len, words + pos, (size_t)size * sizeof(*words));
            out_len += size;
        }
        pos += size;
    }

    result[3] = next_id;
    spec_out->count = chosen_count;
    for (uint32_t i = 0; i < chosen_count; ++i) {
        spec_out->slots[i].metal_index = chosen[i].metal_index;
        spec_out->slots[i].spec_id = chosen[i].spec_id;
        spec_out->slots[i].elem_bytes = chosen[i].elem_bytes;
        spec_out->slots[i].default_elems = chosen[i].default_elems;
    }
    *output = result;
    *output_count = out_len;
    result = NULL;
    ok = 1;

done:
    free(result);
    free(drop_positions);
    free(null_type);
    return ok;
}

/*
 * Validate and convert setThreadgroupMemoryLength:atIndex: byte lengths into
 * per-slot element counts (0 = leave slot at its compiled OpSpecConstant default).
 * Returns 1 on valid dispatch, 0 on failure (reason in *why_out).
 */
static inline int rdna4_wg_plan_dispatch(const RDNA4WorkgroupSpec *spec,
                                         const uint64_t *lengths, uint32_t length_count,
                                         uint32_t shared_memory_limit, int luma_strict,
                                         const uint32_t local[3],
                                         uint32_t out_elems[RDNA4_WG_MAX_SLOTS],
                                         uint32_t *out_active_count,
                                         uint32_t *out_uncovered_mask,
                                         const char **why_out) {
    if (out_active_count) *out_active_count = 0;
    if (out_uncovered_mask) *out_uncovered_mask = 0;
    if (why_out) *why_out = NULL;
    if (out_elems) memset(out_elems, 0, RDNA4_WG_MAX_SLOTS * sizeof(*out_elems));

    uint32_t covered_mask = 0;
    uint64_t total_bytes = 0;
    uint32_t active = 0;

    if (spec && spec->count) {
        if (spec->count > RDNA4_WG_MAX_SLOTS) {
            if (why_out) *why_out = "threadgroup specialization slot count exceeds limit";
            return 0;
        }
        for (uint32_t s = 0; s < spec->count; ++s) {
            const RDNA4WorkgroupSlot *slot = &spec->slots[s];
            if (slot->metal_index >= RDNA4_WG_MAX_SLOTS || !slot->elem_bytes) {
                if (why_out) *why_out = "invalid threadgroup specialization slot metadata";
                return 0;
            }
            covered_mask |= 1u << slot->metal_index;
            uint64_t bytes = (lengths && slot->metal_index < length_count)
                ? lengths[slot->metal_index] : 0u;
            if (!bytes) continue;
            if (luma_strict && (bytes % slot->elem_bytes != 0u)) {
                if (why_out) *why_out = "luma threadgroup memory length is not a whole number of float4 elements or exceeds the device limit";
                return 0;
            }
            if (bytes < slot->elem_bytes) {
                if (why_out) *why_out = "threadgroup memory length is smaller than one element or overflows";
                return 0;
            }
            // Metal requires 16-byte alignment, not element-stride alignment: round up for
            // non-luma slots when bytes >= elem_bytes so the specialized array is never smaller than `bytes`.
            uint64_t elems = luma_strict
                ? (bytes / slot->elem_bytes)
                : ((bytes - 1u) / slot->elem_bytes + 1u);
            if (!elems || elems > UINT32_MAX || elems > (uint64_t)shared_memory_limit / slot->elem_bytes) {
                if (why_out) {
                    *why_out = luma_strict
                        ? "luma threadgroup memory length is not a whole number of float4 elements or exceeds the device limit"
                        : "threadgroup memory length exceeds the device limit";
                }
                return 0;
            }
            uint64_t alloc_bytes = elems * slot->elem_bytes;
            if (alloc_bytes > shared_memory_limit || total_bytes > shared_memory_limit - alloc_bytes) {
                if (why_out) {
                    *why_out = luma_strict
                        ? "luma threadgroup memory length is not a whole number of float4 elements or exceeds the device limit"
                        : "threadgroup memory length exceeds the device limit";
                }
                return 0;
            }
            total_bytes += alloc_bytes;
            if (luma_strict && local) {
                uint64_t invocations = (uint64_t)local[0] * (uint64_t)local[1] * (uint64_t)local[2];
                if (elems < invocations) {
                    if (why_out) *why_out = "luma threadgroup memory requires one float4 per invocation";
                    return 0;
                }
            }
            if (out_elems) out_elems[s] = (uint32_t)elems;
            active++;
        }
    }

    uint32_t uncovered = 0;
    if (lengths) {
        uint32_t limit = length_count < RDNA4_WG_MAX_SLOTS ? length_count : RDNA4_WG_MAX_SLOTS;
        for (uint32_t i = 0; i < limit; ++i) {
            if (lengths[i] && !(covered_mask & (1u << i))) uncovered |= 1u << i;
        }
    }
    if (out_active_count) *out_active_count = active;
    if (out_uncovered_mask) *out_uncovered_mask = uncovered;
    return 1;
}

#endif
