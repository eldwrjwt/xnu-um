; xnu-um h12 synthetic test shaders (written by hand, not derived from any metallib):
; int_rt_vertex: a full-target triangle from the vertex id; int_rt_frag_u / int_rt_frag_i: constant integer colours.
; SPDX-License-Identifier: BSD-2-Clause-Patent
source_filename = "xnu_um_int_rt.metal"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

define <{ <4 x float> }> @int_rt_vertex(i32 noundef %vid) {
  %a = shl i32 %vid, 1
  %xi = and i32 %a, 2
  %yi = and i32 %vid, 2
  %xf = uitofp i32 %xi to float
  %yf = uitofp i32 %yi to float
  %x2 = fmul float %xf, 2.000000e+00
  %y2 = fmul float %yf, 2.000000e+00
  %x = fadd float %x2, -1.000000e+00
  %y = fadd float %y2, -1.000000e+00
  %p0 = insertelement <4 x float> <float poison, float poison, float 0.000000e+00, float 1.000000e+00>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %p1, 0
  ret <{ <4 x float> }> %r
}

define <4 x i32> @int_rt_frag_u() {
  ret <4 x i32> <i32 7, i32 200, i32 3, i32 1>
}

define <4 x i32> @int_rt_frag_i() {
  ret <4 x i32> <i32 -1234, i32 77, i32 -5, i32 1>
}

!air.vertex = !{!0}
!air.fragment = !{!5, !8}
!air.version = !{!11}
!air.language_version = !{!12}

!0 = !{ptr @int_rt_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!5 = !{ptr @int_rt_frag_u, !6, !13}
!6 = !{!7}
!7 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"uint4", !"air.arg_name", !"color"}
!8 = !{ptr @int_rt_frag_i, !9, !13}
!9 = !{!10}
!10 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"int4", !"air.arg_name", !"color"}
!11 = !{i32 2, i32 8, i32 0}
!12 = !{!"Metal", i32 4, i32 0, i32 0}
!13 = !{}
