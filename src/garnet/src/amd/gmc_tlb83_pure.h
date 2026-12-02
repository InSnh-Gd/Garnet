/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */
/* Pure spin-then-sleep TLB invalidation poller and diagnostic counters (switch 83). */

#ifndef RDNA4_GMC_TLB83_PURE_H
#define RDNA4_GMC_TLB83_PURE_H

#include <stdbool.h>
#include <stdint.h>

#define RDNA4_TLB83_OFF             0u
#define RDNA4_TLB83_ON              1u
#define RDNA4_TLB83_M_READ          2u
#define RDNA4_TLB83_M_BAD           3u

#define RDNA4_TLB83_SPIN_US         2000u
#define RDNA4_TLB83_SPIN_MAX_ITERS  2000u
#define RDNA4_TLB83_TIMEOUT_US      100000u
#define RDNA4_TLB83_SLEEP_STEP_US   1000u
#define RDNA4_TLB83_ACK_LINES       32u
#define RDNA4_TLB83_RB              6u

struct rdna4_tlb83_io {
    void     *ctx;
    uint32_t (*read)(void *ctx);
    uint64_t (*now_us)(void *ctx);
    void     (*delay_1us)(void *ctx);
    void     (*sleep_1ms)(void *ctx);
};

struct rdna4_tlb83_res {
    uint32_t ok;
    uint32_t value;
    uint32_t reads;
    uint32_t delays;
    uint32_t sleeps;
    uint32_t fell;
    uint64_t spin_us;
    uint64_t elapsed;
};

struct rdna4_tlb83_stats {
    uint64_t calls[2];
    uint64_t acked[2];
    uint64_t timeouts[2];
    uint64_t waitMax[2];
    uint64_t waitSum[2];
    uint64_t rd[RDNA4_TLB83_RB];
    uint64_t spinUs;
    uint64_t spinMax;
    uint64_t fell;
    uint64_t fellAcked;
    uint64_t contended;
    uint64_t ackLines;
    uint64_t ackUnlogged;
};

static inline uint32_t rdna4_tlb83_mode_of_m(uint32_t m) {
    if (m == 0u) return RDNA4_TLB83_M_READ;
    if (m == 1u) return RDNA4_TLB83_ON;
    if (m == 2u) return RDNA4_TLB83_OFF;
    return RDNA4_TLB83_M_BAD;
}

static inline uint32_t rdna4_tlb83_boot_mode(bool hasLock, uint32_t bootArgVal) {
    return (hasLock && bootArgVal != 0u) ? RDNA4_TLB83_ON : RDNA4_TLB83_OFF;
}

static inline const char *rdna4_tlb83_mode_name(uint32_t mode) {
    return (mode == RDNA4_TLB83_ON) ? "ON (spin 2ms + sleep)" : "OFF (sleep-only)";
}

static inline uint32_t rdna4_tlb83_rbucket(uint32_t reads) {
    if (reads <= 1u) return 0u;
    if (reads <= 3u) return 1u;
    if (reads <= 10u) return 2u;
    if (reads <= 100u) return 3u;
    if (reads <= 1000u) return 4u;
    return 5u;
}

static inline uint32_t rdna4_tlb83_c5(uint64_t v) {
    return (v > 99999ull) ? 99999u : static_cast<uint32_t>(v);
}

static inline uint32_t rdna4_tlb83_c7(uint64_t v) {
    return (v > 9999999ull) ? 9999999u : static_cast<uint32_t>(v);
}

static inline uint32_t rdna4_tlb83_poll(const struct rdna4_tlb83_io *io,
                                        uint32_t mask, uint32_t expected,
                                        uint64_t timeoutUs,
                                        struct rdna4_tlb83_res *out) {
    struct rdna4_tlb83_res r;
    r.ok      = 0u;
    r.value   = 0u;
    r.reads   = 0u;
    r.delays  = 0u;
    r.sleeps  = 0u;
    r.fell    = 0u;
    r.spin_us = 0ull;
    r.elapsed = 0ull;

    if (!io || !io->read || !io->now_us || !io->delay_1us || !io->sleep_1ms) {
        if (out) *out = r;
        return 0u;
    }

    const uint64_t spinCap = (timeoutUs < RDNA4_TLB83_SPIN_US) ? timeoutUs : RDNA4_TLB83_SPIN_US;
    const uint64_t t0 = io->now_us(io->ctx);

    /* Phase 1: bounded microsecond spin (capped by both wall time and delay count). */
    for (;;) {
        const uint32_t v = io->read(io->ctx);
        r.reads++;
        r.value = v;
        if ((v & mask) == expected) {
            r.ok = 1u;
            if (r.delays > 0u) {
                const uint64_t now = io->now_us(io->ctx);
                r.spin_us = (now >= t0) ? (now - t0) : spinCap;
                r.elapsed = r.spin_us;
            }
            if (out) *out = r;
            return 1u;
        }
        const uint64_t now = io->now_us(io->ctx);
        if (now < t0) {
            /* Monotonic clock stepped backward: abort spin immediately. */
            r.spin_us = spinCap;
            r.elapsed = spinCap;
            r.fell = 1u;
            break;
        }
        const uint64_t dt = now - t0;
        if (dt >= timeoutUs) {
            r.spin_us = dt;
            r.elapsed = dt;
            if (out) *out = r;
            return 0u;
        }
        if (dt >= spinCap || r.delays >= RDNA4_TLB83_SPIN_MAX_ITERS) {
            r.spin_us = dt;
            r.elapsed = dt;
            r.fell = 1u;
            break;
        }
        io->delay_1us(io->ctx);
        r.delays++;
    }

    /* Phase 2: 1 ms sleep fallback up to timeoutUs. */
    while (r.elapsed < timeoutUs) {
        io->sleep_1ms(io->ctx);
        r.sleeps++;
        r.elapsed += RDNA4_TLB83_SLEEP_STEP_US;
        const uint32_t v = io->read(io->ctx);
        r.reads++;
        r.value = v;
        if ((v & mask) == expected) {
            r.ok = 1u;
            if (out) *out = r;
            return 1u;
        }
    }

    if (out) *out = r;
    return 0u;
}

static inline void rdna4_tlb83_note_on(struct rdna4_tlb83_stats *s,
                                       const struct rdna4_tlb83_res *r,
                                       uint64_t waitUs, uint32_t contended) {
    if (!s || !r) return;
    __atomic_add_fetch(&s->calls[1], 1ull, __ATOMIC_RELAXED);
    if (r->ok) {
        __atomic_add_fetch(&s->acked[1], 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&s->rd[rdna4_tlb83_rbucket(r->reads)], 1ull, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&s->timeouts[1], 1ull, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&s->spinUs, r->spin_us, __ATOMIC_RELAXED);
    uint64_t prevSpinMax = __atomic_load_n(&s->spinMax, __ATOMIC_RELAXED);
    while (r->spin_us > prevSpinMax &&
           !__atomic_compare_exchange_n(&s->spinMax, &prevSpinMax, r->spin_us,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (r->fell) {
        __atomic_add_fetch(&s->fell, 1ull, __ATOMIC_RELAXED);
        if (r->ok) __atomic_add_fetch(&s->fellAcked, 1ull, __ATOMIC_RELAXED);
    }
    if (contended) __atomic_add_fetch(&s->contended, 1ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->waitSum[1], waitUs, __ATOMIC_RELAXED);
    uint64_t prevWaitMax = __atomic_load_n(&s->waitMax[1], __ATOMIC_RELAXED);
    while (waitUs > prevWaitMax &&
           !__atomic_compare_exchange_n(&s->waitMax[1], &prevWaitMax, waitUs,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static inline void rdna4_tlb83_note_off(struct rdna4_tlb83_stats *s,
                                        uint32_t acked, uint64_t waitUs) {
    if (!s) return;
    __atomic_add_fetch(&s->calls[0], 1ull, __ATOMIC_RELAXED);
    if (acked) __atomic_add_fetch(&s->acked[0], 1ull, __ATOMIC_RELAXED);
    else       __atomic_add_fetch(&s->timeouts[0], 1ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->waitSum[0], waitUs, __ATOMIC_RELAXED);
    uint64_t prevWaitMax = __atomic_load_n(&s->waitMax[0], __ATOMIC_RELAXED);
    while (waitUs > prevWaitMax &&
           !__atomic_compare_exchange_n(&s->waitMax[0], &prevWaitMax, waitUs,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static inline uint32_t rdna4_tlb83_ack_line(struct rdna4_tlb83_stats *s) {
    if (!s) return 0u;
    const uint64_t n = __atomic_add_fetch(&s->ackLines, 1ull, __ATOMIC_RELAXED);
    if (n <= RDNA4_TLB83_ACK_LINES) return 1u;
    __atomic_add_fetch(&s->ackUnlogged, 1ull, __ATOMIC_RELAXED);
    return 0u;
}

#define RDNA4_TLB83_REPORT1_FMT \
    "tlb83: mode=%s%s | ON calls=%u ack=%u to=%u max=%uus | OFF calls=%u ack=%u to=%u max=%uus"
#define RDNA4_TLB83_REPORT1_ARGS(s, modeStr, howStr) \
    (modeStr), (howStr), \
    rdna4_tlb83_c7((s)->calls[1]), rdna4_tlb83_c7((s)->acked[1]), rdna4_tlb83_c5((s)->timeouts[1]), rdna4_tlb83_c7((s)->waitMax[1]), \
    rdna4_tlb83_c7((s)->calls[0]), rdna4_tlb83_c7((s)->acked[0]), rdna4_tlb83_c5((s)->timeouts[0]), rdna4_tlb83_c7((s)->waitMax[0])

#define RDNA4_TLB83_REPORT2_FMT \
    "tlb83: rd=[%u,%u,%u,%u,%u,%u] spinMax=%uus fell=%u(ack=%u) cont=%u"
#define RDNA4_TLB83_REPORT2_ARGS(s) \
    rdna4_tlb83_c7((s)->rd[0]), rdna4_tlb83_c7((s)->rd[1]), rdna4_tlb83_c7((s)->rd[2]), \
    rdna4_tlb83_c7((s)->rd[3]), rdna4_tlb83_c7((s)->rd[4]), rdna4_tlb83_c7((s)->rd[5]), \
    rdna4_tlb83_c7((s)->spinMax), rdna4_tlb83_c7((s)->fell), rdna4_tlb83_c7((s)->fellAcked), \
    rdna4_tlb83_c7((s)->contended)

#define RDNA4_TLB83_REPORT3_FMT \
    "tlb83: lock=%s ack-lines: logged %u of the first 32 (suppressed=%u)"
#define RDNA4_TLB83_REPORT3_ARGS(s, lockStr) \
    (lockStr), \
    (unsigned)((s)->ackLines < RDNA4_TLB83_ACK_LINES ? (s)->ackLines : RDNA4_TLB83_ACK_LINES), \
    rdna4_tlb83_c7((s)->ackUnlogged)

#endif /* RDNA4_GMC_TLB83_PURE_H */
