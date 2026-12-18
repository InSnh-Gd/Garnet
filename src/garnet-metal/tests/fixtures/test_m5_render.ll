; SPDX-License-Identifier: MIT
; Minimal Apple AIR vertex + fragment fixture for GarnetMetal M5 live render E2E test.
; Fullscreen-covering triangle emitted from vertex_id (0, 1, 2) outputting solid red.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64-apple-macosx15.0.0"

%struct.vs_out = type { <4 x float>, <4 x float> }

define %struct.vs_out @tri_vs(i32 %vid) local_unnamed_addr {
entry:
  ; x = (vid == 1) ? 3.0 : -1.0
  ; y = (vid == 2) ? 3.0 : -1.0
  %is1 = icmp eq i32 %vid, 1
  %is2 = icmp eq i32 %vid, 2
  %x = select i1 %is1, float 3.0, float -1.0
  %y = select i1 %is2, float 3.0, float -1.0
  %p0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %pos = insertelement <4 x float> %p0, float %y, i32 1
  %s0 = insertvalue %struct.vs_out undef, <4 x float> %pos, 0
  %s1 = insertvalue %struct.vs_out %s0, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, 1
  ret %struct.vs_out %s1
}

define <4 x float> @tri_fs(<4 x float> %in_col) local_unnamed_addr {
entry:
  ret <4 x float> %in_col
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!10}
!air.fragment = !{!20}

!0 = !{i32 2, i32 7, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}

!10 = !{ptr @tri_vs, !11, !14}
!11 = !{!12, !13}
!12 = !{!"air.position", !"air.arg_type_name", !"float4"}
!13 = !{!"air.vertex_output", !"user(locn0)", !"air.arg_type_name", !"float4"}
!14 = !{!15}
!15 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint"}

!20 = !{ptr @tri_fs, !21, !23}
!21 = !{!22}
!22 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!23 = !{!24}
!24 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.perspective", !"air.arg_type_name", !"float4"}
