/*
 * test-dumpacl.c - Clean-room C11 behavioral tests for gm_dumpacl_prepare_dir
 * (replaces legacy test-dumpacl.c + test-dumpdir.sh without shelling out):
 * verifies owner check, O_NOFOLLOW symlink refusal, permission clamping, and
 * non-root safety inside an isolated temp directory.
 */
#include "garnet_dumpacl.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    char tpl[] = "/tmp/gm_dumpacl_XXXXXX";
    char *base = mkdtemp(tpl);
    assert(base != NULL);

    char sub[256], linkp[256], regfile[256];
    snprintf(sub, sizeof(sub), "%s/dumps", base);
    snprintf(linkp, sizeof(linkp), "%s/symlink_dir", base);
    snprintf(regfile, sizeof(regfile), "%s/plain_file", base);

    /* Fresh directory created with 0700 owner-only permissions. */
    assert(gm_dumpacl_prepare_dir(sub, getuid(), 0700u) == 0);
    struct stat st;
    assert(lstat(sub, &st) == 0 && S_ISDIR(st.st_mode));
    assert((st.st_mode & 0777) == 0700);

    /* Symlink at target path MUST be refused (O_NOFOLLOW / lstat guard). */
    assert(symlink(sub, linkp) == 0);
    assert(gm_dumpacl_prepare_dir(linkp, getuid(), 0700u) < 0);

    /* Regular file at target path MUST be refused. */
    FILE *f = fopen(regfile, "w");
    assert(f != NULL);
    fclose(f);
    assert(gm_dumpacl_prepare_dir(regfile, getuid(), 0700u) < 0);

    /* Wrong expected UID MUST be refused. */
    assert(gm_dumpacl_prepare_dir(sub, getuid() + 1u, 0700u) < 0);

    /* World-writable directory is clamped back to 0700 safely. */
    assert(chmod(sub, 0777) == 0);
    assert(gm_dumpacl_prepare_dir(sub, getuid(), 0700u) == 0);
    assert(lstat(sub, &st) == 0 && (st.st_mode & 0077) == 0);

    unlink(linkp);
    unlink(regfile);
    rmdir(sub);
    rmdir(base);
    printf("PASS test-dumpacl\n");
    return 0;
}
