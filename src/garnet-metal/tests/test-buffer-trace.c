#include "garnet_buffer_trace.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_proc_filter(void) {
    assert(rdna4_bt_proc_matches(NULL, "mediaanalysisd") == 1);
    assert(rdna4_bt_proc_matches("", "mediaanalysisd") == 1);
    assert(rdna4_bt_proc_matches("  \n\t ", "mediaanalysisd") == 1);
    assert(rdna4_bt_proc_matches("*", "anything") == 1);
    assert(rdna4_bt_proc_matches("mediaanalysisd", "mediaanalysisd") == 1);
    assert(rdna4_bt_proc_matches("mediaanalysisd", "/System/Library/mediaanalysisd") == 1);
    assert(rdna4_bt_proc_matches("Contacts, mediaanalysisd\n", "mediaanalysisd") == 1);
    assert(rdna4_bt_proc_matches("Contacts, WindowServer", "mediaanalysisd") == 0);
    assert(rdna4_bt_proc_matches("mediaanalysisd", "mediaanalysisd2") == 0);
    assert(rdna4_bt_proc_matches("mediaanalysisd", NULL) == 0);
}

static void test_enable_policy(void) {
    assert(rdna4_bt_should_enable(NULL, NULL, "/nonexistent/garnet-trace-buffers-test", "demo") == 0);
    assert(rdna4_bt_should_enable("0", NULL, "/nonexistent/garnet-trace-buffers-test", "demo") == 0);
    assert(rdna4_bt_should_enable("1", NULL, NULL, "demo") == 1);
    assert(rdna4_bt_should_enable("1", "demo", NULL, "demo") == 1);
    assert(rdna4_bt_should_enable("1", "other", NULL, "demo") == 0);

    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char path[256];
    int n = snprintf(path, sizeof(path), "%s/garnet-bt-flag-%ld", tmp, (long)getpid());
    assert(n > 0 && (size_t)n < sizeof(path));

    /* Empty flag file enables all processes. */
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    fclose(f);
    assert(rdna4_bt_should_enable(NULL, NULL, path, "demo") == 1);

    /* Flag file with process filter enables only matching processes. */
    f = fopen(path, "w");
    assert(f != NULL);
    fputs("targetproc, otherproc\n", f);
    fclose(f);
    assert(rdna4_bt_should_enable(NULL, NULL, path, "targetproc") == 1);
    assert(rdna4_bt_should_enable(NULL, NULL, path, "unrelated") == 0);
    /* Explicit env proc filter overrides flag file contents. */
    assert(rdna4_bt_should_enable(NULL, "unrelated", path, "unrelated") == 1);

    unlink(path);
}

static void test_ring_wrap_and_generation_lookup(void) {
    rdna4_bt_ring_t ring;
    rdna4_bt_ring_init(&ring);

    const uintptr_t alloc_frames[8] = {0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108};
    const uintptr_t dealloc_frames[2] = {0x201, 0x202};

    /* Record gen 1 at addr 0x7000, then push > RDNA4_BT_RING_CAP noise events to evict gen 1. */
    assert(rdna4_bt_ring_record(&ring, RDNA4_BT_ALLOC_HEAP, 0x7000u, 1u, 0x9000u, 256u, 11u, alloc_frames, 8u) == 1u);
    for (uint64_t i = 0; i < RDNA4_BT_RING_CAP + 32u; ++i) {
        rdna4_bt_ring_record(&ring, RDNA4_BT_ALLOC, 0x8000u + i * 16u, i + 2u, 0u, 64u, 12u, NULL, 0u);
    }

    rdna4_bt_entry_t found[4];
    assert(rdna4_bt_ring_find_obj(&ring, 0x7000u, found, 4u) == 0u);

    /* Now reuse addr 0x7000 as gen 999: alloc -> aliasable -> dealloc. */
    uint64_t s1 = rdna4_bt_ring_record(&ring, RDNA4_BT_ALLOC_HEAP, 0x7000u, 999u, 0x9100u, 512u, 21u, alloc_frames, 8u);
    uint64_t s2 = rdna4_bt_ring_record(&ring, RDNA4_BT_ALIASABLE, 0x7000u, 999u, 0x9100u, 512u, 21u, NULL, 0u);
    uint64_t s3 = rdna4_bt_ring_record(&ring, RDNA4_BT_DEALLOC, 0x7000u, 999u, 0x9100u, 512u, 22u, dealloc_frames, 2u);
    assert(s1 < s2 && s2 < s3);

    uint32_t nfound = rdna4_bt_ring_find_obj(&ring, 0x7000u, found, 4u);
    assert(nfound == 3u);
    /* Newest first: DEALLOC -> ALIASABLE -> ALLOC_HEAP. */
    assert(found[0].seq == s3 && found[0].kind == RDNA4_BT_DEALLOC && found[0].gen == 999u && found[0].tid == 22u);
    assert(found[0].nframes == 2u && found[0].frames[0] == 0x201 && found[0].frames[1] == 0x202);
    assert(found[1].seq == s2 && found[1].kind == RDNA4_BT_ALIASABLE && found[1].gen == 999u);
    assert(found[2].seq == s1 && found[2].kind == RDNA4_BT_ALLOC_HEAP && found[2].gen == 999u && found[2].heap == 0x9100u);
    assert(found[2].nframes == RDNA4_BT_MAX_FRAMES && found[2].frames[5] == 0x106);

    char line[320];
    size_t len = rdna4_bt_format_entry(&found[0], line, sizeof(line));
    assert(len > 0);
    assert(strstr(line, "event=DEALLOC") != NULL);
    assert(strstr(line, "obj=0x7000") != NULL);
    assert(strstr(line, "gen=999") != NULL);
    assert(strstr(line, "heap=0x9100") != NULL);
    assert(strstr(line, "tid=0x16") != NULL);
    assert(strstr(line, "pc=0x201,0x202") != NULL);
}

int main(void) {
    test_proc_filter();
    test_enable_policy();
    test_ring_wrap_and_generation_lookup();
    puts("BUFFER_TRACE_PASS");
    return 0;
}
