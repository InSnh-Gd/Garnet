#ifndef GI_NRC_COMMON_PURE_H
#define GI_NRC_COMMON_PURE_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/garnet_demo_common.h"

// =========================================================================
// Procedural Multi-Bounce Indoor Room (Cornell / Sponza-like Box + Pillars + Specular Sphere)
// =========================================================================

typedef struct {
    GDemoVec3 light_pos;
    GDemoVec3 light_color;
    float     light_half_x;
    float     light_half_z;
} GiNrcScene;

typedef struct {
    bool      hit;
    float     t;
    GDemoVec3 pos;
    GDemoVec3 normal;
    GDemoVec3 albedo;
    GDemoVec3 emission;
    float     roughness; // 0.1 = glossy/specular, 0.9 = matte diffuse
} GiNrcHit;

static inline GiNrcScene ginrc_scene_make(bool jumped) {
    GiNrcScene s;
    if (!jumped) {
        s.light_pos   = gdemo_v3(-0.38f, 0.985f, -0.05f);
        s.light_color = gdemo_v3(32.0f, 25.0f, 16.0f); // warm left area light
    } else {
        s.light_pos   = gdemo_v3(0.42f, 0.985f, 0.15f);
        s.light_color = gdemo_v3(14.0f, 24.0f, 36.0f); // cool right area light
    }
    s.light_half_x = 0.28f;
    s.light_half_z = 0.28f;
    return s;
}

static inline bool ginrc_intersect_aabb(GDemoVec3 ro, GDemoVec3 rd, GDemoVec3 bmin, GDemoVec3 bmax,
                                        float t_max, float *out_t, GDemoVec3 *out_n) {
    float tmin = 1e-4f, tmax = t_max;
    int hit_axis = -1;
    float hit_sign = 0.0f;
    const float o[3] = { ro.x, ro.y, ro.z };
    const float d[3] = { rd.x, rd.y, rd.z };
    const float mn[3] = { bmin.x, bmin.y, bmin.z };
    const float mx[3] = { bmax.x, bmax.y, bmax.z };
    for (int a = 0; a < 3; ++a) {
        if (fabsf(d[a]) < 1e-8f) {
            if (o[a] < mn[a] || o[a] > mx[a]) return false;
            continue;
        }
        float inv = 1.0f / d[a];
        float t0 = (mn[a] - o[a]) * inv;
        float t1 = (mx[a] - o[a]) * inv;
        float sgn = -1.0f;
        if (t0 > t1) { float tmp = t0; t0 = t1; t1 = tmp; sgn = 1.0f; }
        if (t0 > tmin) { tmin = t0; hit_axis = a; hit_sign = sgn; }
        if (t1 < tmax) tmax = t1;
        if (tmin > tmax) return false;
    }
    if (hit_axis < 0) return false;
    *out_t = tmin;
    *out_n = gdemo_v3(hit_axis == 0 ? hit_sign : 0.0f,
                      hit_axis == 1 ? hit_sign : 0.0f,
                      hit_axis == 2 ? hit_sign : 0.0f);
    return true;
}

static inline GiNrcHit ginrc_intersect_scene(const GiNrcScene *sc, GDemoVec3 ro, GDemoVec3 rd) {
    GiNrcHit h;
    memset(&h, 0, sizeof(h));
    h.t = 1e20f;

    // 1. Room walls: [-1, 1]^3
    const struct { int axis; float plane; float sign; float r, g, b; } walls[6] = {
        { 0, -1.0f,  1.0f, 0.78f, 0.14f, 0.12f }, // left red wall
        { 0,  1.0f, -1.0f, 0.14f, 0.72f, 0.24f }, // right green wall
        { 1, -1.0f,  1.0f, 0.72f, 0.70f, 0.66f }, // floor
        { 1,  1.0f, -1.0f, 0.74f, 0.74f, 0.72f }, // ceiling
        { 2, -1.0f,  1.0f, 0.74f, 0.72f, 0.68f }, // back wall
        { 2,  1.0f, -1.0f, 0.55f, 0.55f, 0.58f }, // front wall behind camera
    };
    const float ro_a[3] = { ro.x, ro.y, ro.z };
    const float rd_a[3] = { rd.x, rd.y, rd.z };
    for (int i = 0; i < 6; ++i) {
        float d = rd_a[walls[i].axis];
        if (fabsf(d) < 1e-7f) continue;
        float t = (walls[i].plane - ro_a[walls[i].axis]) / d;
        if (t <= 1e-4f || t >= h.t) continue;
        GDemoVec3 p = gdemo_v3_add(ro, gdemo_v3_scale(rd, t));
        if (p.x < -1.001f || p.x > 1.001f || p.y < -1.001f || p.y > 1.001f || p.z < -1.001f || p.z > 1.001f)
            continue;
        h.hit = true; h.t = t; h.pos = p;
        h.normal = gdemo_v3(walls[i].axis == 0 ? walls[i].sign : 0.0f,
                            walls[i].axis == 1 ? walls[i].sign : 0.0f,
                            walls[i].axis == 2 ? walls[i].sign : 0.0f);
        h.albedo = gdemo_v3(walls[i].r, walls[i].g, walls[i].b);
        h.emission = gdemo_v3(0, 0, 0);
        h.roughness = 0.88f;
        // Ceiling dynamic area light patch
        if (i == 3 &&
            fabsf(p.x - sc->light_pos.x) <= sc->light_half_x &&
            fabsf(p.z - sc->light_pos.z) <= sc->light_half_z) {
            h.emission = sc->light_color;
            h.albedo = gdemo_v3(0, 0, 0);
        }
    }

    // 2. Matte architectural pillar (left-back)
    float bt = 0.0f;
    GDemoVec3 bn;
    if (ginrc_intersect_aabb(ro, rd, gdemo_v3(-0.68f, -1.0f, -0.68f), gdemo_v3(-0.18f, 0.25f, -0.18f), h.t, &bt, &bn)) {
        h.hit = true; h.t = bt; h.pos = gdemo_v3_add(ro, gdemo_v3_scale(rd, bt));
        h.normal = bn; h.albedo = gdemo_v3(0.76f, 0.72f, 0.65f); h.emission = gdemo_v3(0, 0, 0); h.roughness = 0.85f;
    }

    // 3. Low bench (right-front)
    if (ginrc_intersect_aabb(ro, rd, gdemo_v3(0.15f, -1.0f, -0.25f), gdemo_v3(0.72f, -0.45f, 0.35f), h.t, &bt, &bn)) {
        h.hit = true; h.t = bt; h.pos = gdemo_v3_add(ro, gdemo_v3_scale(rd, bt));
        h.normal = bn; h.albedo = gdemo_v3(0.68f, 0.70f, 0.78f); h.emission = gdemo_v3(0, 0, 0); h.roughness = 0.35f;
    }

    // 4. Glossy sphere resting on bench
    GDemoVec3 sc_c = gdemo_v3(0.42f, -0.18f, 0.05f);
    float rad = 0.27f;
    GDemoVec3 oc = gdemo_v3_sub(ro, sc_c);
    float b = gdemo_v3_dot(oc, rd);
    float c = gdemo_v3_dot(oc, oc) - rad * rad;
    float disc = b * b - c;
    if (disc > 0.0f) {
        float st = -b - sqrtf(disc);
        if (st > 1e-4f && st < h.t) {
            h.hit = true; h.t = st; h.pos = gdemo_v3_add(ro, gdemo_v3_scale(rd, st));
            h.normal = gdemo_v3_norm(gdemo_v3_sub(h.pos, sc_c));
            h.albedo = gdemo_v3(0.84f, 0.76f, 0.62f);
            h.emission = gdemo_v3(0, 0, 0);
            h.roughness = 0.14f;
        }
    }
    return h;
}

static inline GDemoVec3 ginrc_sample_cosine_hemisphere(GDemoVec3 n, uint64_t *rng) {
    float u1 = gdemo_rand01(rng);
    float u2 = gdemo_rand01(rng);
    float r = sqrtf(u1);
    float phi = 6.28318530717958647692f * u2;
    float x = r * cosf(phi), y = r * sinf(phi), z = sqrtf(fmaxf(0.0f, 1.0f - u1));
    GDemoVec3 up = (fabsf(n.y) < 0.9f) ? gdemo_v3(0, 1, 0) : gdemo_v3(1, 0, 0);
    GDemoVec3 t = gdemo_v3_norm(gdemo_v3_cross(up, n));
    GDemoVec3 b = gdemo_v3_cross(n, t);
    return gdemo_v3_norm(gdemo_v3_add(gdemo_v3_add(gdemo_v3_scale(t, x), gdemo_v3_scale(b, y)), gdemo_v3_scale(n, z)));
}

static inline GDemoVec3 ginrc_sample_brdf_dir(GDemoVec3 n, GDemoVec3 wo, float roughness, uint64_t *rng) {
    GDemoVec3 diff = ginrc_sample_cosine_hemisphere(n, rng);
    if (roughness >= 0.75f) return diff;
    // Blend glossy reflection lobe with cosine hemisphere
    float ndo = gdemo_v3_dot(n, wo);
    GDemoVec3 refl = gdemo_v3_sub(gdemo_v3_scale(n, 2.0f * ndo), wo);
    GDemoVec3 dir = gdemo_v3_norm(gdemo_v3_add(gdemo_v3_scale(refl, 1.0f - roughness), gdemo_v3_scale(diff, roughness)));
    return (gdemo_v3_dot(dir, n) > 0.01f) ? dir : diff;
}

// Next-Event Estimation (direct area-light lighting with visibility shadow ray).
static inline GDemoVec3 ginrc_direct_light(const GiNrcScene *sc, const GiNrcHit *h, uint64_t *rng) {
    float lx = sc->light_pos.x + (gdemo_rand01(rng) * 2.0f - 1.0f) * sc->light_half_x;
    float lz = sc->light_pos.z + (gdemo_rand01(rng) * 2.0f - 1.0f) * sc->light_half_z;
    GDemoVec3 lp = gdemo_v3(lx, sc->light_pos.y - 0.002f, lz);
    GDemoVec3 to_l = gdemo_v3_sub(lp, h->pos);
    float d2 = gdemo_v3_dot(to_l, to_l);
    float dist = sqrtf(d2);
    if (dist < 1e-4f) return gdemo_v3(0, 0, 0);
    GDemoVec3 ldir = gdemo_v3_scale(to_l, 1.0f / dist);
    float ndl = gdemo_v3_dot(h->normal, ldir);
    float ldot = ldir.y; // dot(light_normal=(0,-1,0), -ldir) == +ldir.y
    if (ndl <= 0.0f || ldot <= 0.0f) return gdemo_v3(0, 0, 0);

    GDemoVec3 shadow_ro = gdemo_v3_add(h->pos, gdemo_v3_scale(h->normal, 1e-3f));
    GiNrcHit sh = ginrc_intersect_scene(sc, shadow_ro, ldir);
    if (sh.hit && sh.t < dist - 0.01f) return gdemo_v3(0, 0, 0);

    float area = 4.0f * sc->light_half_x * sc->light_half_z;
    float geom = (ndl * ldot * area) / (3.14159265f * fmaxf(d2, 0.04f));
    return gdemo_v3(h->albedo.x * sc->light_color.x * geom,
                    h->albedo.y * sc->light_color.y * geom,
                    h->albedo.z * sc->light_color.z * geom);
}

static inline GDemoVec3 ginrc_camera_ray(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                         float jx, float jy, GDemoVec3 *out_ro) {
    *out_ro = gdemo_v3(0.0f, 0.02f, 0.94f);
    float u = ((float)x + jx) / (float)w * 2.0f - 1.0f;
    float v = 1.0f - ((float)y + jy) / (float)h * 2.0f;
    float aspect = (float)w / (float)h;
    return gdemo_v3_norm(gdemo_v3(u * aspect * 0.72f, v * 0.72f, -1.0f));
}

// Exact multi-bounce CPU reference path tracer (4 bounces + NEE).
static inline void ginrc_render_reference(const GiNrcScene *sc, uint32_t w, uint32_t h,
                                          uint32_t spp, float *out_rgb) {
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint64_t rng = ((uint64_t)(y * w + x + 1u) * UINT64_C(0x9e3779b97f4a7c15)) ^ UINT64_C(0xbf58476d1ce4e5b9);
            GDemoVec3 sum = gdemo_v3(0, 0, 0);
            for (uint32_t s = 0u; s < spp; ++s) {
                GDemoVec3 ro;
                GDemoVec3 rd = ginrc_camera_ray(x, y, w, h, gdemo_rand01(&rng), gdemo_rand01(&rng), &ro);
                GDemoVec3 throughput = gdemo_v3(1, 1, 1);
                GDemoVec3 rad = gdemo_v3(0, 0, 0);
                for (int b = 0; b < 4; ++b) {
                    GiNrcHit hit = ginrc_intersect_scene(sc, ro, rd);
                    if (!hit.hit) break;
                    if (b == 0) {
                        rad.x += throughput.x * hit.emission.x;
                        rad.y += throughput.y * hit.emission.y;
                        rad.z += throughput.z * hit.emission.z;
                    }
                    if (hit.emission.x + hit.emission.y + hit.emission.z > 0.0f) break;
                    GDemoVec3 dl = ginrc_direct_light(sc, &hit, &rng);
                    rad.x += throughput.x * dl.x;
                    rad.y += throughput.y * dl.y;
                    rad.z += throughput.z * dl.z;

                    GDemoVec3 wo = gdemo_v3_scale(rd, -1.0f);
                    rd = ginrc_sample_brdf_dir(hit.normal, wo, hit.roughness, &rng);
                    ro = gdemo_v3_add(hit.pos, gdemo_v3_scale(hit.normal, 1e-3f));
                    throughput.x *= hit.albedo.x;
                    throughput.y *= hit.albedo.y;
                    throughput.z *= hit.albedo.z;
                }
                sum = gdemo_v3_add(sum, rad);
            }
            float inv = 1.0f / (float)spp;
            size_t idx = ((size_t)y * w + x) * 3u;
            out_rgb[idx + 0] = sum.x * inv;
            out_rgb[idx + 1] = sum.y * inv;
            out_rgb[idx + 2] = sum.z * inv;
        }
    }
}

// =========================================================================
// Mode A: Capsaicin GI-1.2 Spatial Hash Radiance Cache (Linear Probing + EMA + Eviction)
// =========================================================================

#define GI_HASH_PROBE_LEN 8u

typedef struct {
    uint64_t key;
    float    rad[3];
    uint32_t sample_count;
    uint32_t last_frame;
    uint32_t pad;
} GiHashCell;

typedef struct {
    uint32_t    capacity;     // power of 2
    uint32_t    mask;
    float       cell_size;
    float       ema_alpha;
    uint32_t    evict_age;
    uint64_t    insert_count;
    uint64_t    evict_count;
    uint64_t    collision_count;
    GiHashCell *cells;
} GiHashCache;

static inline bool gi_cache_init(GiHashCache *c, uint32_t capacity_pow2, float cell_size) {
    memset(c, 0, sizeof(*c));
    if (capacity_pow2 < 64u || (capacity_pow2 & (capacity_pow2 - 1u)) != 0u) return false;
    c->capacity = capacity_pow2;
    c->mask = capacity_pow2 - 1u;
    c->cell_size = cell_size;
    c->ema_alpha = 0.22f;
    c->evict_age = 16u;
    c->cells = (GiHashCell *)calloc(capacity_pow2, sizeof(GiHashCell));
    return c->cells != NULL;
}

static inline void gi_cache_free(GiHashCache *c) {
    if (!c) return;
    free(c->cells);
    memset(c, 0, sizeof(*c));
}

static inline uint64_t gi_hash_spatial_key(GDemoVec3 pos, GDemoVec3 normal, float cell_size) {
    int32_t qx = (int32_t)floorf(pos.x / cell_size);
    int32_t qy = (int32_t)floorf(pos.y / cell_size);
    int32_t qz = (int32_t)floorf(pos.z / cell_size);
    // 6-face dominant normal bucket (avoids light leaks across thin walls)
    uint32_t nbucket = 0u;
    if (fabsf(normal.x) >= fabsf(normal.y) && fabsf(normal.x) >= fabsf(normal.z))
        nbucket = (normal.x >= 0.0f) ? 0u : 1u;
    else if (fabsf(normal.y) >= fabsf(normal.z))
        nbucket = (normal.y >= 0.0f) ? 2u : 3u;
    else
        nbucket = (normal.z >= 0.0f) ? 4u : 5u;

    uint64_t k = ((uint64_t)(uint32_t)(qx + 4096) << 36) ^
                 ((uint64_t)(uint32_t)(qy + 4096) << 20) ^
                 ((uint64_t)(uint32_t)(qz + 4096) << 4) ^
                 (uint64_t)nbucket;
    // SplitMix64 avalanche; never returns 0 (reserved for empty).
    k += UINT64_C(0x9e3779b97f4a7c15);
    k = (k ^ (k >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    k = (k ^ (k >> 27)) * UINT64_C(0x94d049bb133111eb);
    k ^= (k >> 31);
    return k ? k : 1u;
}

static inline void gi_cache_update(GiHashCache *c, GDemoVec3 pos, GDemoVec3 normal,
                                   GDemoVec3 sample_rad, uint32_t frame) {
    uint64_t key = gi_hash_spatial_key(pos, normal, c->cell_size);
    uint32_t base = (uint32_t)(key & c->mask);
    int empty_slot = -1;
    int oldest_slot = -1;
    uint32_t oldest_frame = UINT32_MAX;

    for (uint32_t p = 0u; p < GI_HASH_PROBE_LEN; ++p) {
        uint32_t idx = (base + p) & c->mask;
        GiHashCell *cell = &c->cells[idx];
        if (cell->key == key) {
            uint32_t n = cell->sample_count + 1u;
            float w = (n <= 4u) ? (1.0f / (float)n) : c->ema_alpha;
            cell->rad[0] = (1.0f - w) * cell->rad[0] + w * sample_rad.x;
            cell->rad[1] = (1.0f - w) * cell->rad[1] + w * sample_rad.y;
            cell->rad[2] = (1.0f - w) * cell->rad[2] + w * sample_rad.z;
            cell->sample_count = n;
            cell->last_frame = frame;
            return;
        }
        if (cell->key == 0u) {
            if (empty_slot < 0) empty_slot = (int)idx;
            break;
        }
        c->collision_count++;
        if (cell->last_frame < oldest_frame) {
            oldest_frame = cell->last_frame;
            oldest_slot = (int)idx;
        }
    }
    int slot = empty_slot;
    if (slot < 0 && oldest_slot >= 0 && frame >= oldest_frame + c->evict_age) {
        slot = oldest_slot;
        c->evict_count++;
    }
    if (slot < 0 && oldest_slot >= 0) {
        // Under heavy pressure, evict oldest probe slot
        slot = oldest_slot;
        c->evict_count++;
    }
    if (slot >= 0) {
        GiHashCell *cell = &c->cells[slot];
        cell->key = key;
        cell->rad[0] = sample_rad.x;
        cell->rad[1] = sample_rad.y;
        cell->rad[2] = sample_rad.z;
        cell->sample_count = 1u;
        cell->last_frame = frame;
        c->insert_count++;
    }
}

static inline bool gi_cache_query(const GiHashCache *c, GDemoVec3 pos, GDemoVec3 normal, GDemoVec3 *out_rad) {
    uint64_t key = gi_hash_spatial_key(pos, normal, c->cell_size);
    uint32_t base = (uint32_t)(key & c->mask);
    for (uint32_t p = 0u; p < GI_HASH_PROBE_LEN; ++p) {
        uint32_t idx = (base + p) & c->mask;
        const GiHashCell *cell = &c->cells[idx];
        if (cell->key == key) {
            *out_rad = gdemo_v3(cell->rad[0], cell->rad[1], cell->rad[2]);
            return true;
        }
        if (cell->key == 0u) return false;
    }
    return false;
}

// Runs 1 frame of GI-1.2 (updates hash cache on 2nd-bounce suffix rays, renders 1st-bounce + cache query).
static inline void gi_cache_render_frame(GiHashCache *cache, const GiNrcScene *sc,
                                         uint32_t w, uint32_t h, uint32_t frame,
                                         float *out_rgb) {
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint64_t rng = ((uint64_t)(frame * 100003u + y * w + x + 1u) * UINT64_C(0x9e3779b97f4a7c15));
            GDemoVec3 ro;
            GDemoVec3 rd = ginrc_camera_ray(x, y, w, h, 0.5f, 0.5f, &ro);
            GiNrcHit h0 = ginrc_intersect_scene(sc, ro, rd);
            GDemoVec3 rad = gdemo_v3(0, 0, 0);
            if (h0.hit) {
                rad = gdemo_v3_add(rad, h0.emission);
                if (h0.emission.x + h0.emission.y + h0.emission.z <= 0.0f) {
                    rad = gdemo_v3_add(rad, ginrc_direct_light(sc, &h0, &rng));
                    // 1st bounce ray -> query spatial hash cache (and update cache via 2nd-bounce suffix!)
                    GDemoVec3 wo = gdemo_v3_scale(rd, -1.0f);
                    GDemoVec3 rd1 = ginrc_sample_brdf_dir(h0.normal, wo, h0.roughness, &rng);
                    GDemoVec3 ro1 = gdemo_v3_add(h0.pos, gdemo_v3_scale(h0.normal, 1e-3f));
                    GiNrcHit h1 = ginrc_intersect_scene(sc, ro1, rd1);
                    if (h1.hit && h1.emission.x + h1.emission.y + h1.emission.z <= 0.0f) {
                        GDemoVec3 d1 = ginrc_direct_light(sc, &h1, &rng);
                        // Bootstrap 2nd bounce from cache itself (infinite bounce GI-1.2 recursion)
                        GDemoVec3 rd2 = ginrc_sample_brdf_dir(h1.normal, gdemo_v3_scale(rd1, -1.0f), h1.roughness, &rng);
                        GDemoVec3 ro2 = gdemo_v3_add(h1.pos, gdemo_v3_scale(h1.normal, 1e-3f));
                        GiNrcHit h2 = ginrc_intersect_scene(sc, ro2, rd2);
                        GDemoVec3 ind1 = gdemo_v3(0, 0, 0);
                        if (h2.hit && h2.emission.x + h2.emission.y + h2.emission.z <= 0.0f) {
                            GDemoVec3 c2;
                            if (!gi_cache_query(cache, h2.pos, h2.normal, &c2))
                                c2 = ginrc_direct_light(sc, &h2, &rng);
                            ind1 = gdemo_v3(h1.albedo.x * c2.x, h1.albedo.y * c2.y, h1.albedo.z * c2.z);
                        }
                        GDemoVec3 sample_l1 = gdemo_v3_add(d1, ind1);
                        gi_cache_update(cache, h1.pos, h1.normal, sample_l1, frame);
                        GDemoVec3 l1;
                        if (!gi_cache_query(cache, h1.pos, h1.normal, &l1)) l1 = sample_l1;
                        rad.x += h0.albedo.x * l1.x;
                        rad.y += h0.albedo.y * l1.y;
                        rad.z += h0.albedo.z * l1.z;
                    }
                }
            }
            size_t idx = ((size_t)y * w + x) * 3u;
            out_rgb[idx + 0] = rad.x;
            out_rgb[idx + 1] = rad.y;
            out_rgb[idx + 2] = rad.z;
        }
    }
}

// =========================================================================
// Mode B: Batched WMMA Online Neural Radiance Cache (Multi-Res Hash Grid + 2x64 MLP + Adam)
// =========================================================================

#define NRC_HASH_LEVELS  4u
#define NRC_HASH_SIZE    1024u // per level (4096 total entries x 4 ch = 64 KiB)
#define NRC_HASH_CH      4u
#define NRC_IN_DIM       32u   // 16 multi-res hash features + 16 surface/direction features (16-aligned for WMMA)
#define NRC_HID_DIM      64u   // 2 hidden layers x 64 wide
#define NRC_OUT_DIM      16u   // 3 RGB radiance + 13 pad (16-aligned for WMMA)

static const float kNrcLevelRes[NRC_HASH_LEVELS] = { 4.0f, 8.0f, 16.0f, 32.0f };

typedef struct {
    float w0[NRC_IN_DIM * NRC_HID_DIM];
    float w1[NRC_HID_DIM * NRC_HID_DIM];
    float w2[NRC_HID_DIM * NRC_OUT_DIM];
} NrcWeights;

typedef struct {
    NrcWeights w;       // active training weights
    NrcWeights ema;     // temporally smoothed inference weights
    NrcWeights m;       // Adam 1st moment
    NrcWeights v;       // Adam 2nd moment
    float     *hash_tbl; // [NRC_HASH_LEVELS * NRC_HASH_SIZE * NRC_HASH_CH]
    uint32_t   step;
    float      lr;
    float      ema_beta;
} NrcModel;

typedef struct {
    GDemoVec3 pos;
    GDemoVec3 normal;
    GDemoVec3 view_dir;
    GDemoVec3 albedo;
    float     roughness;
    GDemoVec3 target_rad;
} NrcTrainSample;

static inline bool nrc_model_init(NrcModel *m) {
    memset(m, 0, sizeof(*m));
    m->hash_tbl = (float *)calloc(NRC_HASH_LEVELS * NRC_HASH_SIZE * NRC_HASH_CH, sizeof(float));
    if (!m->hash_tbl) return false;
    m->lr = 0.0035f;
    m->ema_beta = 0.75f;

    uint64_t rng = UINT64_C(0x123456789abcdef1);
    const float s0 = sqrtf(2.0f / (float)NRC_IN_DIM) * 0.5f;
    const float sh = sqrtf(2.0f / (float)NRC_HID_DIM) * 0.5f;
    for (size_t i = 0u; i < NRC_IN_DIM * NRC_HID_DIM; ++i)
        m->w.w0[i] = (gdemo_rand01(&rng) * 2.0f - 1.0f) * s0;
    for (size_t i = 0u; i < NRC_HID_DIM * NRC_HID_DIM; ++i)
        m->w.w1[i] = (gdemo_rand01(&rng) * 2.0f - 1.0f) * sh;
    for (size_t i = 0u; i < NRC_HID_DIM * NRC_OUT_DIM; ++i)
        m->w.w2[i] = (gdemo_rand01(&rng) * 2.0f - 1.0f) * sh;
    for (size_t i = 0u; i < NRC_HASH_LEVELS * NRC_HASH_SIZE * NRC_HASH_CH; ++i)
        m->hash_tbl[i] = (gdemo_rand01(&rng) * 2.0f - 1.0f) * 0.05f;
    m->ema = m->w;
    return true;
}

static inline void nrc_model_free(NrcModel *m) {
    if (!m) return;
    free(m->hash_tbl);
    memset(m, 0, sizeof(*m));
}

static inline size_t nrc_model_vram_bytes(void) {
    return sizeof(NrcWeights) * 4u + (size_t)NRC_HASH_LEVELS * NRC_HASH_SIZE * NRC_HASH_CH * sizeof(float);
}

static inline uint32_t nrc_hash_idx(int32_t x, int32_t y, int32_t z, uint32_t level) {
    uint32_t h = ((uint32_t)x * 19349663u) ^ ((uint32_t)y * 83492791u) ^ ((uint32_t)z * 2654435761u) ^ (level * 0x9e3779b9u);
    return h & (NRC_HASH_SIZE - 1u);
}

// Encodes (pos, normal, view_dir, albedo, roughness) into 32-element WMMA-aligned input vector.
static inline void nrc_encode_input(const NrcModel *m, GDemoVec3 pos, GDemoVec3 normal,
                                    GDemoVec3 view_dir, GDemoVec3 albedo, float roughness,
                                    float out_feat[NRC_IN_DIM], uint32_t out_hash_slots[NRC_HASH_LEVELS]) {
    // 16 features from 4-level spatial hash grid (nearest-cell fast lookup + scatter)
    for (uint32_t l = 0u; l < NRC_HASH_LEVELS; ++l) {
        float res = kNrcLevelRes[l];
        int32_t qx = (int32_t)floorf((pos.x * 0.5f + 0.5f) * res);
        int32_t qy = (int32_t)floorf((pos.y * 0.5f + 0.5f) * res);
        int32_t qz = (int32_t)floorf((pos.z * 0.5f + 0.5f) * res);
        uint32_t slot = nrc_hash_idx(qx, qy, qz, l);
        if (out_hash_slots) out_hash_slots[l] = slot;
        const float *e = &m->hash_tbl[(l * NRC_HASH_SIZE + slot) * NRC_HASH_CH];
        for (uint32_t c = 0u; c < NRC_HASH_CH; ++c) out_feat[l * NRC_HASH_CH + c] = e[c];
    }
    // 16 explicit surface/direction features (with constant bias slot 1.0 so MLP stays bias-free!)
    out_feat[16] = pos.x;        out_feat[17] = pos.y;        out_feat[18] = pos.z;
    out_feat[19] = normal.x;     out_feat[20] = normal.y;     out_feat[21] = normal.z;
    out_feat[22] = view_dir.x;   out_feat[23] = view_dir.y;   out_feat[24] = view_dir.z;
    out_feat[25] = albedo.x;     out_feat[26] = albedo.y;     out_feat[27] = albedo.z;
    out_feat[28] = roughness;
    out_feat[29] = sinf(3.14159f * pos.x);
    out_feat[30] = sinf(3.14159f * pos.y);
    out_feat[31] = 1.0f;
}

static inline GDemoVec3 nrc_infer_single(const NrcModel *m, const NrcWeights *w,
                                         GDemoVec3 pos, GDemoVec3 normal,
                                         GDemoVec3 view_dir, GDemoVec3 albedo, float roughness) {
    float feat[NRC_IN_DIM], h0[NRC_HID_DIM], h1[NRC_HID_DIM];
    nrc_encode_input(m, pos, normal, view_dir, albedo, roughness, feat, NULL);

    for (uint32_t j = 0u; j < NRC_HID_DIM; ++j) {
        float acc = 0.0f;
        for (uint32_t i = 0u; i < NRC_IN_DIM; ++i) acc += feat[i] * w->w0[i * NRC_HID_DIM + j];
        h0[j] = acc > 0.0f ? acc : 0.01f * acc; // LeakyReLU prevents dead neurons during online light jumps
    }
    for (uint32_t j = 0u; j < NRC_HID_DIM; ++j) {
        float acc = 0.0f;
        for (uint32_t i = 0u; i < NRC_HID_DIM; ++i) acc += h0[i] * w->w1[i * NRC_HID_DIM + j];
        h1[j] = acc > 0.0f ? acc : 0.01f * acc;
    }
    float out[3];
    for (uint32_t j = 0u; j < 3u; ++j) {
        float acc = 0.0f;
        for (uint32_t i = 0u; i < NRC_HID_DIM; ++i) acc += h1[i] * w->w2[i * NRC_OUT_DIM + j];
        out[j] = acc > 0.0f ? acc : 0.0f; // non-negative radiance
    }
    return gdemo_v3(out[0], out[1], out[2]);
}

// Batched online Adam training step (Müller 2021 relative L2 loss -> exact backprop -> Adam + EMA weights).
static inline double nrc_train_batch(NrcModel *m, const NrcTrainSample *samples, uint32_t count) {
    if (!m || !samples || count == 0u) return 0.0;
    NrcWeights *grad = (NrcWeights *)calloc(1, sizeof(NrcWeights));
    if (!grad) return 0.0;

    double loss_sum = 0.0;
    const float inv_n = 1.0f / (float)count;
    const float hash_lr = m->lr * (float)count * 0.25f;

    for (uint32_t s = 0u; s < count; ++s) {
        const NrcTrainSample *sp = &samples[s];
        float feat[NRC_IN_DIM], z0[NRC_HID_DIM], h0[NRC_HID_DIM], z1[NRC_HID_DIM], h1[NRC_HID_DIM];
        uint32_t hslots[NRC_HASH_LEVELS];
        nrc_encode_input(m, sp->pos, sp->normal, sp->view_dir, sp->albedo, sp->roughness, feat, hslots);

        for (uint32_t j = 0u; j < NRC_HID_DIM; ++j) {
            float acc = 0.0f;
            for (uint32_t i = 0u; i < NRC_IN_DIM; ++i) acc += feat[i] * m->w.w0[i * NRC_HID_DIM + j];
            z0[j] = acc; h0[j] = acc > 0.0f ? acc : 0.01f * acc;
        }
        for (uint32_t j = 0u; j < NRC_HID_DIM; ++j) {
            float acc = 0.0f;
            for (uint32_t i = 0u; i < NRC_HID_DIM; ++i) acc += h0[i] * m->w.w1[i * NRC_HID_DIM + j];
            z1[j] = acc; h1[j] = acc > 0.0f ? acc : 0.01f * acc;
        }
        float pred[3], d_out[3];
        const float tgt[3] = { sp->target_rad.x, sp->target_rad.y, sp->target_rad.z };
        for (uint32_t j = 0u; j < 3u; ++j) {
            float acc = 0.0f;
            for (uint32_t i = 0u; i < NRC_HID_DIM; ++i) acc += h1[i] * m->w.w2[i * NRC_OUT_DIM + j];
            pred[j] = acc;
            float diff = pred[j] - tgt[j];
            // Tonemapped-scale weighted L2 loss (stable across HDR dynamic range and exact gradient).
            float inv_w = 1.0f / (tgt[j] * tgt[j] + 0.1f);
            loss_sum += (double)(diff * diff * inv_w);
            d_out[j] = (2.0f * diff * inv_w) * inv_n;
            if (d_out[j] > 2.0f) d_out[j] = 2.0f;
            if (d_out[j] < -2.0f) d_out[j] = -2.0f;
        }

        float dz1[NRC_HID_DIM];
        for (uint32_t i = 0u; i < NRC_HID_DIM; ++i) {
            float acc = 0.0f;
            for (uint32_t j = 0u; j < 3u; ++j) {
                grad->w2[i * NRC_OUT_DIM + j] += h1[i] * d_out[j];
                acc += m->w.w2[i * NRC_OUT_DIM + j] * d_out[j];
            }
            dz1[i] = acc * (z1[i] > 0.0f ? 1.0f : 0.01f);
        }
        float dz0[NRC_HID_DIM];
        for (uint32_t i = 0u; i < NRC_HID_DIM; ++i) {
            float acc = 0.0f;
            for (uint32_t j = 0u; j < NRC_HID_DIM; ++j) {
                grad->w1[i * NRC_HID_DIM + j] += h0[i] * dz1[j];
                acc += m->w.w1[i * NRC_HID_DIM + j] * dz1[j];
            }
            dz0[i] = acc * (z0[i] > 0.0f ? 1.0f : 0.01f);
        }
        for (uint32_t i = 0u; i < NRC_IN_DIM; ++i) {
            float acc = 0.0f;
            for (uint32_t j = 0u; j < NRC_HID_DIM; ++j) {
                grad->w0[i * NRC_HID_DIM + j] += feat[i] * dz0[j];
                if (i < NRC_HASH_LEVELS * NRC_HASH_CH)
                    acc += m->w.w0[i * NRC_HID_DIM + j] * dz0[j];
            }
            if (i < NRC_HASH_LEVELS * NRC_HASH_CH) {
                uint32_t l = i / NRC_HASH_CH;
                uint32_t c = i % NRC_HASH_CH;
                float *entry = &m->hash_tbl[(l * NRC_HASH_SIZE + hslots[l]) * NRC_HASH_CH + c];
                *entry -= hash_lr * acc;
                if (*entry > 4.0f) *entry = 4.0f;
                if (*entry < -4.0f) *entry = -4.0f;
            }
        }
    }

    // Adam optimizer update (eps=1e-3 prevents step explosion while keeping fast online convergence).
    m->step++;
    const float b1 = 0.5f, b2 = 0.99f, eps = 1e-3f;
    const float bc1 = 1.0f - powf(b1, (float)m->step);
    const float bc2 = 1.0f - powf(b2, (float)m->step);
    float *wp = (float *)&m->w;
    float *ep = (float *)&m->ema;
    float *mp = (float *)&m->m;
    float *vp = (float *)&m->v;
    float *gp = (float *)grad;
    const size_t n_w = sizeof(NrcWeights) / sizeof(float);
    for (size_t i = 0u; i < n_w; ++i) {
        float g = gp[i];
        mp[i] = b1 * mp[i] + (1.0f - b1) * g;
        vp[i] = b2 * vp[i] + (1.0f - b2) * g * g;
        float mh = mp[i] / bc1;
        float vh = vp[i] / bc2;
        wp[i] -= m->lr * mh / (sqrtf(vh) + eps);
        ep[i] = m->ema_beta * ep[i] + (1.0f - m->ema_beta) * wp[i];
    }
    free(grad);
    return loss_sum / (double)(count * 3u);
}

// Runs 1 frame of Batched Online NRC: gathers suffix training batch, executes 2 online Adam steps,
// then evaluates batched MLP inference at 1st-bounce hits for the full frame.
static inline double nrc_render_frame(NrcModel *model, const GiNrcScene *sc,
                                      uint32_t w, uint32_t h, uint32_t frame,
                                      uint32_t train_samples, float *out_rgb) {
    // 1. Collect self-training suffix rays (bootstrapped from NRC EMA cache at bounce 2).
    NrcTrainSample *batch = (NrcTrainSample *)malloc((size_t)train_samples * sizeof(NrcTrainSample));
    double last_loss = 0.0;
    if (batch) {
        uint32_t collected = 0u;
        uint64_t rng = ((uint64_t)(frame + 1u) * UINT64_C(0x517cc1b727220a95)) ^ UINT64_C(0x94d049bb133111eb);
        for (uint32_t tries = 0u; tries < train_samples * 2u && collected < train_samples; ++tries) {
            uint32_t px = (uint32_t)(gdemo_xorshift64(&rng) % w);
            uint32_t py = (uint32_t)(gdemo_xorshift64(&rng) % h);
            GDemoVec3 ro;
            GDemoVec3 rd = ginrc_camera_ray(px, py, w, h, gdemo_rand01(&rng), gdemo_rand01(&rng), &ro);
            GiNrcHit h0 = ginrc_intersect_scene(sc, ro, rd);
            if (!h0.hit || h0.emission.x + h0.emission.y + h0.emission.z > 0.0f) continue;

            // Suffix bounce 1 -> training target for (h1)
            GDemoVec3 rd1 = ginrc_sample_brdf_dir(h0.normal, gdemo_v3_scale(rd, -1.0f), h0.roughness, &rng);
            GDemoVec3 ro1 = gdemo_v3_add(h0.pos, gdemo_v3_scale(h0.normal, 1e-3f));
            GiNrcHit h1 = ginrc_intersect_scene(sc, ro1, rd1);
            if (!h1.hit || h1.emission.x + h1.emission.y + h1.emission.z > 0.0f) continue;

            GDemoVec3 d1 = ginrc_direct_light(sc, &h1, &rng);
            GDemoVec3 rd2 = ginrc_sample_brdf_dir(h1.normal, gdemo_v3_scale(rd1, -1.0f), h1.roughness, &rng);
            GDemoVec3 ro2 = gdemo_v3_add(h1.pos, gdemo_v3_scale(h1.normal, 1e-3f));
            GiNrcHit h2 = ginrc_intersect_scene(sc, ro2, rd2);
            GDemoVec3 ind1 = gdemo_v3(0, 0, 0);
            if (h2.hit && h2.emission.x + h2.emission.y + h2.emission.z <= 0.0f) {
                GDemoVec3 tail = nrc_infer_single(model, &model->ema, h2.pos, h2.normal,
                                                  gdemo_v3_scale(rd2, -1.0f), h2.albedo, h2.roughness);
                ind1 = gdemo_v3(h1.albedo.x * tail.x, h1.albedo.y * tail.y, h1.albedo.z * tail.z);
            }
            NrcTrainSample *s = &batch[collected++];
            s->pos = h1.pos;
            s->normal = h1.normal;
            s->view_dir = gdemo_v3_scale(rd1, -1.0f);
            s->albedo = h1.albedo;
            s->roughness = h1.roughness;
            s->target_rad = gdemo_v3_add(d1, ind1);
        }
        if (collected > 0u) {
            // 4 online Adam steps per frame (matches Müller 2021 NRC online training schedule).
            const uint32_t kSteps = 4u;
            uint32_t chunk = (collected + kSteps - 1u) / kSteps;
            for (uint32_t k = 0u; k < kSteps && k * chunk < collected; ++k) {
                uint32_t off = k * chunk;
                uint32_t cnt = (off + chunk <= collected) ? chunk : (collected - off);
                last_loss = nrc_train_batch(model, batch + off, cnt);
            }
        }
        free(batch);
    }

    // 2. Render frame querying NRC EMA weights at bounce 1.
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint64_t rng = ((uint64_t)(frame * 100003u + y * w + x + 1u) * UINT64_C(0x9e3779b97f4a7c15));
            GDemoVec3 ro;
            GDemoVec3 rd = ginrc_camera_ray(x, y, w, h, 0.5f, 0.5f, &ro);
            GiNrcHit h0 = ginrc_intersect_scene(sc, ro, rd);
            GDemoVec3 rad = gdemo_v3(0, 0, 0);
            if (h0.hit) {
                rad = gdemo_v3_add(rad, h0.emission);
                if (h0.emission.x + h0.emission.y + h0.emission.z <= 0.0f) {
                    rad = gdemo_v3_add(rad, ginrc_direct_light(sc, &h0, &rng));
                    GDemoVec3 rd1 = ginrc_sample_brdf_dir(h0.normal, gdemo_v3_scale(rd, -1.0f), h0.roughness, &rng);
                    GDemoVec3 ro1 = gdemo_v3_add(h0.pos, gdemo_v3_scale(h0.normal, 1e-3f));
                    GiNrcHit h1 = ginrc_intersect_scene(sc, ro1, rd1);
                    if (h1.hit && h1.emission.x + h1.emission.y + h1.emission.z <= 0.0f) {
                        GDemoVec3 l1 = nrc_infer_single(model, &model->ema, h1.pos, h1.normal,
                                                        gdemo_v3_scale(rd1, -1.0f), h1.albedo, h1.roughness);
                        rad.x += h0.albedo.x * l1.x;
                        rad.y += h0.albedo.y * l1.y;
                        rad.z += h0.albedo.z * l1.z;
                    }
                }
            }
            size_t idx = ((size_t)y * w + x) * 3u;
            out_rgb[idx + 0] = rad.x;
            out_rgb[idx + 1] = rad.y;
            out_rgb[idx + 2] = rad.z;
        }
    }
    return last_loss;
}

static inline void ginrc_tonemap_reinhard_u8(const float *hdr, uint32_t w, uint32_t h, uint8_t *out_rgb8) {
    for (size_t i = 0u; i < (size_t)w * h * 3u; ++i) {
        float v = fmaxf(hdr[i], 0.0f);
        float tm = v / (1.0f + v);
        out_rgb8[i] = gdemo_f32_to_u8(powf(tm, 1.0f / 2.2f));
    }
}

#endif
