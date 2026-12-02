// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Minimal GFX12 HSA-ABI compute self-test shader: reads destination pointer
// and 32-bit magic value from the kernarg buffer pointed to by s[0:1].

.text
.globl store_magic_hsa
.p2align 8
.type store_magic_hsa,@function
store_magic_hsa:
    s_load_b64 s[2:3], s[0:1], 0x0
    s_load_b32 s4, s[0:1], 0x8
    s_wait_kmcnt 0
    v_mov_b32_e32 v0, s4
    v_mov_b32_e32 v1, 0
    global_store_b32 v1, v0, s[2:3] scope:SCOPE_SYS
    s_wait_storecnt 0
    s_endpgm
.Lfunc_end0:
.size store_magic_hsa, .Lfunc_end0 - store_magic_hsa

.rodata
.p2align 6
.amdhsa_kernel store_magic_hsa
    .amdhsa_user_sgpr_kernarg_segment_ptr 1
    .amdhsa_next_free_vgpr 4
    .amdhsa_next_free_sgpr 8
    .amdhsa_wavefront_size32 1
    .amdhsa_workgroup_processor_mode 1
.end_amdhsa_kernel
