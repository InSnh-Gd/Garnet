#!/usr/bin/env python3
"""Compile the Mesa fork's Darwin transport and exercise ABI 1.14 APP selectors."""
import argparse
import os
import pathlib
import subprocess
from tempfile import TemporaryDirectory


HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "ac_darwin_kext.h"

int acd_mock_open(struct acd_kext **out) { (void)out; return -ENOSYS; }
int acd_kext_open_iokit(struct acd_kext **out) { (void)out; return -ENOSYS; }

struct fake_tx {
   uint32_t minor;
   uint32_t info_flags;
   uint32_t last_sel;
   int call_count;
};

static int fake_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin,
                     const void *stin, size_t stinsz, uint64_t *sout, uint32_t *nsout,
                     void *stout, size_t *stoutsz) {
   struct fake_tx *f = ctx;
   (void)sin; (void)nsin; (void)stin; (void)stinsz;
   f->last_sel = sel;
   f->call_count++;
   if (sel == ACD_SEL_HELLO) {
      sout[0] = RDNA4N_ABI_VERSION | ((uint64_t)f->minor << 16);
      sout[1] = 700;
      sout[2] = RDNA4N_MAX_IBS;
      sout[3] = 9;
      *nsout = 4;
      return ACD_KR_SUCCESS;
   }
   if (sel == ACD_SEL_QUERY_INFO) {
      struct rdna4n_info info;
      memset(&info, 0, sizeof(info));
      info.abi_version = RDNA4N_ABI_VERSION;
      info.max_bos = 16384u;
      info.flags = f->info_flags;
      info.reserved[2] = f->minor;
      memcpy(stout, &info, sizeof(info));
      *stoutsz = sizeof(info);
      return ACD_KR_SUCCESS;
   }
   if (sel == ACD_SEL_BO_CREATE || sel == ACD_SEL_BO_CREATE_APP ||
       sel == ACD_SEL_BO_IMPORT_HOST || sel == ACD_SEL_BO_IMPORT_HOST_APP) {
      sout[0] = 7;
      sout[1] = 4096;
      sout[2] = RDNA4N_GEM_DOMAIN_VRAM;
      sout[3] = 0;
      *nsout = 4;
      return ACD_KR_SUCCESS;
   }
   if (sel == RDNA4N_SEL_BUFFER_COPY || sel == RDNA4N_SEL_BUFFER_COPY_APP ||
       sel == RDNA4N_SEL_BUFFER_FILL) {
      sout[0] = 42;
      *nsout = 1;
      return ACD_KR_SUCCESS;
   }
   return ACD_KR_BAD_ARGUMENT;
}

static void run_case(bool accel_route, uint32_t minor,
                     uint32_t want_bo, uint32_t want_imp, uint32_t want_copy) {
   struct fake_tx f = { .minor = minor, .info_flags = RDNA4N_INFO_BUFFER_OPS | RDNA4N_INFO_READY };
   struct acd_kext_ops ops = { .call = fake_call };
   struct acd_kext *k = acd_kext_create(&ops, &f);
   assert(k != NULL);
   acd_kext_set_accel_route(k, accel_route);

   struct acd_hello h;
   assert(acd_kext_hello(k, &h) == 0);
   assert(h.minor == minor);

   struct rdna4n_gem_create_in ci = { .bo_size = 4096, .alignment = 4096, .domains = RDNA4N_GEM_DOMAIN_VRAM };
   struct acd_bo_created bo;
   assert(acd_kext_bo_create(k, &ci, &bo) == 0);
   assert(f.last_sel == want_bo && bo.handle == 7);

   struct acd_bo_imported imp;
   assert(acd_kext_bo_import_host(k, (void *)(uintptr_t)0x100000, 4096, &imp) == 0);
   assert(f.last_sel == want_imp && imp.handle == 7);

   struct rdna4n_buffer_op copy_op = { .src_handle = 1, .dst_handle = 2, .length = 16 };
   uint64_t seq = 0;
   assert(acd_kext_buffer_op(k, &copy_op, false, &seq) == 0);
   assert(f.last_sel == want_copy && seq == 42);

   struct rdna4n_buffer_op fill_op = { .dst_handle = 2, .pattern = 0xdeadbeefu, .length = 16 };
   assert(acd_kext_buffer_op(k, &fill_op, true, &seq) == 0);
   assert(f.last_sel == RDNA4N_SEL_BUFFER_FILL && seq == 42);

   acd_kext_destroy(k);
}

int main(void) {
   assert(RDNA4N_ABI_MINOR >= 14u);
   assert(ACD_SEL_BO_CREATE_APP == 30 && ACD_SEL_BO_IMPORT_HOST_APP == 31 && ACD_SEL_BUFFER_COPY_APP == 39);
   assert(RDNA4N_INFO_READY == (1u << 8) && RDNA4N_INFO_DISPLAY_ACTIVE == (1u << 9) && RDNA4N_INFO_KILL_SWITCH == (1u << 10));

   /* Pure selector mapping checks */
   assert(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, true, 14) == 30);
   assert(acd_kext_select_app_selector(ACD_SEL_BO_IMPORT_HOST, true, 14) == 31);
   assert(acd_kext_select_app_selector(RDNA4N_SEL_BUFFER_COPY, true, 14) == 39);
   assert(acd_kext_select_app_selector(RDNA4N_SEL_BUFFER_FILL, true, 14) == 28);
   assert(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, true, 13) == 3);
   assert(acd_kext_select_app_selector(ACD_SEL_BO_IMPORT_HOST, true, 13) == 21);
   assert(acd_kext_select_app_selector(RDNA4N_SEL_BUFFER_COPY, true, 13) == 27);
   assert(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, false, 14) == 3);
   assert(acd_kext_select_app_selector(ACD_SEL_BO_IMPORT_HOST, false, 14) == 21);
   assert(acd_kext_select_app_selector(RDNA4N_SEL_BUFFER_COPY, false, 14) == 27);

   /* Error mapping checks for alias 39 */
   assert(acd_kr_to_errno(RDNA4N_SEL_BUFFER_COPY_APP, (int)ACD_KR_UNSUPPORTED) == -ENOSYS);
   assert(acd_kr_to_errno(RDNA4N_SEL_BUFFER_COPY_APP, (int)ACD_KR_NOT_PRIVILEGED) == -ENOSYS);

   /* Transport end-to-end checks */
   run_case(true,  14, 30, 31, 39);
   run_case(true,  15, 30, 31, 39);
   run_case(true,  13,  3, 21, 27);
   run_case(false, 14,  3, 21, 27);
   printf("test-webkit-safe-selectors: ALL CHECKS PASSED\n");
   return 0;
}
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mesa-dir", type=pathlib.Path, default=os.getenv("GARNET_MESA_SRC") or None)
    args = parser.parse_args()
    if "RDNA4_" + "MESA_SRC" in os.environ:
        parser.error("the retired Mesa source variable is set; use GARNET_MESA_SRC")
    if args.mesa_dir is None:
        parser.error("set GARNET_MESA_SRC or pass --mesa-dir")
    mesa = args.mesa_dir.resolve()
    darwin = mesa / "src/amd/common/darwin"
    with TemporaryDirectory(prefix="webkit-selectors.") as temp:
        harness = pathlib.Path(temp) / "harness.c"
        harness.write_text(HARNESS_C)
        exe = pathlib.Path(temp) / "webkit_sel_test"
        subprocess.run([
            os.environ.get("CC", "clang"), "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DHAVE_LIBDRM=1",
            f"-I{mesa / 'include'}", f"-I{mesa / 'include/darwin'}", f"-I{darwin}",
            str(darwin / "ac_darwin_kext.c"), str(harness), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
