// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Minimal GFX12 compute self-test shader: stores a 32-bit magic constant to
// the 64-bit destination address in user SGPRs s[0:1].

.text
.globl store_magic
.p2align 8
.type store_magic,@function
store_magic:
    v_mov_b32_e32 v0, s2
    v_mov_b32_e32 v1, 0
    global_store_b32 v1, v0, s[0:1] scope:SCOPE_SYS
    s_wait_storecnt 0
    s_endpgm
.Lfunc_end0:
.size store_magic, .Lfunc_end0 - store_magic
