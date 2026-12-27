; xr_rb_enc_fs (GPU-57): RB-accelerated RGBA16Float -> extended-range ('w30r' / '&w4a') encode fragment shader.
; Reads the RGBA16Float companion texture (linear or UBWC) through the TP L1 cache (txf / isam) and writes packed
; 10-bit XR words directly through the RB CCU at THREAD128 (R32Uint for 4 B/px BGR10_XR[_sRGB], RG32Uint for
; 8 B/px BGRA10_XR[_sRGB]), eliminating the ~5.9 ms/frame Adreno 620 stib SSBO store bottleneck of compute xr_encode.
; Hand-written, MIT.

source_filename = "xr_rb_enc_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare float @air.fast_log2.f32(float) nounwind readnone
declare float @air.fast_exp2.f32(float) nounwind readnone

define <4 x i32> @xr_rb_enc_fs(<4 x float> %pos, ptr addrspace(2) readonly %p, ptr addrspace(1) %src) local_unnamed_addr {
entry:
  %fx = extractelement <4 x float> %pos, i32 0
  %fy = extractelement <4 x float> %pos, i32 1
  %px = fptoui float %fx to i32
  %py = fptoui float %fy to i32
  %c0 = insertelement <2 x i32> poison, i32 %px, i32 0
  %coord = insertelement <2 x i32> %c0, i32 %py, i32 1

  %wide = load i32, ptr addrspace(2) %p, align 4
  %psrgb = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %srgb_i = load i32, ptr addrspace(2) %psrgb, align 4
  %srgb = icmp ne i32 %srgb_i, 0

  %sr = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %src, <2 x i32> %coord, i32 0, i32 0)
  %sv = extractvalue { <4 x float>, i8 } %sr, 0
  %r_raw = extractelement <4 x float> %sv, i32 0
  %g_raw = extractelement <4 x float> %sv, i32 1
  %b_raw = extractelement <4 x float> %sv, i32 2
  %a_raw = extractelement <4 x float> %sv, i32 3

  %r_ok = fcmp oeq float %r_raw, %r_raw
  %r0 = select i1 %r_ok, float %r_raw, float 0.0
  %g_ok = fcmp oeq float %g_raw, %g_raw
  %g0 = select i1 %g_ok, float %g_raw, float 0.0
  %b_ok = fcmp oeq float %b_raw, %b_raw
  %b0 = select i1 %b_ok, float %b_raw, float 0.0

  br i1 %srgb, label %do_srgb, label %quant

do_srgb:
  %r_neg = fcmp olt float %r0, 0.0
  %r_nv = fneg float %r0
  %r_a = select i1 %r_neg, float %r_nv, float %r0
  %r_sm = fcmp ole float %r_a, 0x3F69A5C380000000
  %r_lin = fmul float %r_a, 0x4029D70A40000000
  %r_safe = select i1 %r_sm, float 1.0, float %r_a
  %r_lg = call float @air.fast_log2.f32(float %r_safe)
  %r_lgp = fmul float %r_lg, 0x3FDAAAAAA0000000
  %r_pw = call float @air.fast_exp2.f32(float %r_lgp)
  %r_sc = fmul float %r_pw, 0x3FF0E147A0000000
  %r_hi = fsub float %r_sc, 0x3FAC28F5C0000000
  %r_e = select i1 %r_sm, float %r_lin, float %r_hi
  %r_ne = fneg float %r_e
  %rs = select i1 %r_neg, float %r_ne, float %r_e

  %g_neg = fcmp olt float %g0, 0.0
  %g_nv = fneg float %g0
  %g_a = select i1 %g_neg, float %g_nv, float %g0
  %g_sm = fcmp ole float %g_a, 0x3F69A5C380000000
  %g_lin = fmul float %g_a, 0x4029D70A40000000
  %g_safe = select i1 %g_sm, float 1.0, float %g_a
  %g_lg = call float @air.fast_log2.f32(float %g_safe)
  %g_lgp = fmul float %g_lg, 0x3FDAAAAAA0000000
  %g_pw = call float @air.fast_exp2.f32(float %g_lgp)
  %g_sc = fmul float %g_pw, 0x3FF0E147A0000000
  %g_hi = fsub float %g_sc, 0x3FAC28F5C0000000
  %g_e = select i1 %g_sm, float %g_lin, float %g_hi
  %g_ne = fneg float %g_e
  %gs = select i1 %g_neg, float %g_ne, float %g_e

  %b_neg = fcmp olt float %b0, 0.0
  %b_nv = fneg float %b0
  %b_a = select i1 %b_neg, float %b_nv, float %b0
  %b_sm = fcmp ole float %b_a, 0x3F69A5C380000000
  %b_lin = fmul float %b_a, 0x4029D70A40000000
  %b_safe = select i1 %b_sm, float 1.0, float %b_a
  %b_lg = call float @air.fast_log2.f32(float %b_safe)
  %b_lgp = fmul float %b_lg, 0x3FDAAAAAA0000000
  %b_pw = call float @air.fast_exp2.f32(float %b_lgp)
  %b_sc = fmul float %b_pw, 0x3FF0E147A0000000
  %b_hi = fsub float %b_sc, 0x3FAC28F5C0000000
  %b_e = select i1 %b_sm, float %b_lin, float %b_hi
  %b_ne = fneg float %b_e
  %bs = select i1 %b_neg, float %b_ne, float %b_e
  br label %quant

quant:
  %rv = phi float [ %r0, %entry ], [ %rs, %do_srgb ]
  %gv = phi float [ %g0, %entry ], [ %gs, %do_srgb ]
  %bv = phi float [ %b0, %entry ], [ %bs, %do_srgb ]

  %r_sc0 = fmul float %rv, 0x407FE00000000000
  %r_sc1 = fadd float %r_sc0, 0x4078080000000000
  %r_le0 = fcmp ole float %r_sc1, 0.0
  %r_c0 = select i1 %r_le0, float 0.0, float %r_sc1
  %r_ge = fcmp oge float %r_c0, 0x408FF80000000000
  %r_c1 = select i1 %r_ge, float 0x408FF80000000000, float %r_c0
  %r = fptoui float %r_c1 to i32

  %g_sc0 = fmul float %gv, 0x407FE00000000000
  %g_sc1 = fadd float %g_sc0, 0x4078080000000000
  %g_le0 = fcmp ole float %g_sc1, 0.0
  %g_c0 = select i1 %g_le0, float 0.0, float %g_sc1
  %g_ge = fcmp oge float %g_c0, 0x408FF80000000000
  %g_c1 = select i1 %g_ge, float 0x408FF80000000000, float %g_c0
  %g = fptoui float %g_c1 to i32

  %b_sc0 = fmul float %bv, 0x407FE00000000000
  %b_sc1 = fadd float %b_sc0, 0x4078080000000000
  %b_le0 = fcmp ole float %b_sc1, 0.0
  %b_c0 = select i1 %b_le0, float 0.0, float %b_sc1
  %b_ge = fcmp oge float %b_c0, 0x408FF80000000000
  %b_c1 = select i1 %b_ge, float 0x408FF80000000000, float %b_c0
  %b = fptoui float %b_c1 to i32

  %is_wide = icmp ne i32 %wide, 0
  br i1 %is_wide, label %wd, label %nar

nar:
  %g10 = shl i32 %g, 10
  %r20 = shl i32 %r, 20
  %bg = or i32 %b, %g10
  %bgr = or i32 %bg, %r20
  %no0 = insertelement <4 x i32> <i32 0, i32 0, i32 0, i32 0>, i32 %bgr, i32 0
  ret <4 x i32> %no0

wd:
  %a_ok = fcmp oeq float %a_raw, %a_raw
  %a0 = select i1 %a_ok, float %a_raw, float 0.0
  %a_sc0 = fmul float %a0, 0x407FE00000000000
  %a_sc1 = fadd float %a_sc0, 0x4078080000000000
  %a_le0 = fcmp ole float %a_sc1, 0.0
  %a_c0 = select i1 %a_le0, float 0.0, float %a_sc1
  %a_ge = fcmp oge float %a_c0, 0x408FF80000000000
  %a_c1 = select i1 %a_ge, float 0x408FF80000000000, float %a_c0
  %a = fptoui float %a_c1 to i32

  %b6 = shl i32 %b, 6
  %g22 = shl i32 %g, 22
  %w0 = or i32 %b6, %g22
  %r6 = shl i32 %r, 6
  %a22 = shl i32 %a, 22
  %w1 = or i32 %r6, %a22
  %wo0 = insertelement <4 x i32> <i32 0, i32 0, i32 0, i32 0>, i32 %w0, i32 0
  %wo1 = insertelement <4 x i32> %wo0, i32 %w1, i32 1
  ret <4 x i32> %wo1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @xr_rb_enc_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"uint4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"XrRbEncP", !"air.arg_name", !"p"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"src"}
