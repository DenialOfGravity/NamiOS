; gpu50_const_id: AIR operations on constants, each compared with what Metal defines, so that the whole kernel folds to one
; stored number: 0x47500000 + how many were right (GPU-50 B37-B40, B43; compiler_test.cpp). MIT.
source_filename = "gpu50_const_id"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@tab = internal addrspace(2) constant [4 x i32] [i32 11, i32 22, i32 33, i32 44], align 4
; (one byte in memory, eight elements: write_constant wrote eight bytes)
@bits = internal addrspace(2) constant <8 x i1> <i1 true, i1 false, i1 true, i1 false, i1 true, i1 false, i1 true, i1 true>, align 1

declare i8 @air.abs_diff.s.i8(i8, i8)
declare i32 @air.abs_diff.s.i32(i32, i32)
declare i8 @air.reverse_bits.i8(i8)
declare i64 @air.reverse_bits.i64(i64)
declare i64 @air.clz.i64(i64, i1)
declare i64 @air.ctz.i64(i64, i1)
declare i16 @air.extract_bits.s.i16(i16, i32, i32)
declare i64 @air.extract_bits.u.i64(i64, i32, i32)
declare i16 @air.insert_bits.i16(i16, i16, i32, i32)
declare i64 @air.insert_bits.i64(i64, i64, i32, i32)
declare void @llvm.experimental.noalias.scope.decl(metadata)

define void @gpu50_const_id(ptr addrspace(1) %out, i32 %gid) local_unnamed_addr {
entry:
  call void @llvm.experimental.noalias.scope.decl(metadata !10)
  %a0 = call i8 @air.abs_diff.s.i8(i8 -128, i8 127)
  %k0 = icmp eq i8 %a0, -1
  %a1 = call i32 @air.abs_diff.s.i32(i32 -2147483648, i32 2147483647)
  %k1 = icmp eq i32 %a1, -1
  %a2 = call i8 @air.reverse_bits.i8(i8 1)
  %k2 = icmp eq i8 %a2, -128
  %a3 = call i64 @air.reverse_bits.i64(i64 2)
  %k3 = icmp eq i64 %a3, 4611686018427387904
  %a4 = call i64 @air.clz.i64(i64 1, i1 false)
  %k4 = icmp eq i64 %a4, 63
  %a5 = call i64 @air.ctz.i64(i64 1099511627776, i1 false)
  %k5 = icmp eq i64 %a5, 40
  %a6 = call i16 @air.extract_bits.s.i16(i16 3840, i32 8, i32 4)
  %k6 = icmp eq i16 %a6, -1
  %a7 = call i64 @air.extract_bits.u.i64(i64 81985529216486895, i32 28, i32 12)
  %k7 = icmp eq i64 %a7, 1656
  %a8 = call i16 @air.insert_bits.i16(i16 -1, i16 0, i32 4, i32 8)
  %k8 = icmp eq i16 %a8, -4081
  %a9 = call i64 @air.insert_bits.i64(i64 0, i64 -1, i32 32, i32 8)
  %k9 = icmp eq i64 %a9, 1095216660480
  %p3 = getelementptr inbounds [4 x i32], ptr addrspace(2) @tab, i64 0, i64 3
  %p2 = getelementptr inbounds i32, ptr addrspace(2) %p3, i8 -1
  %v2 = load i32, ptr addrspace(2) %p2, align 4
  %k10 = icmp eq i32 %v2, 33
  ; ordered and unordered comparisons differ on a NaN alone
  %k11 = fcmp ult float 0x7FF8000000000000, 1.0
  %one = fcmp one float 0x7FF8000000000000, 1.0
  %k12 = xor i1 %one, true
  br i1 true, label %then, label %else
then:
  br label %join
else:
  br label %join
join:
  %n = phi i32 [ 7, %then ], [ 9, %else ]
  %k13 = icmp eq i32 %n, 7
  %z0 = zext i1 %k0 to i32
  %z1 = zext i1 %k1 to i32
  %z2 = zext i1 %k2 to i32
  %z3 = zext i1 %k3 to i32
  %z4 = zext i1 %k4 to i32
  %z5 = zext i1 %k5 to i32
  %z6 = zext i1 %k6 to i32
  %z7 = zext i1 %k7 to i32
  %z8 = zext i1 %k8 to i32
  %z9 = zext i1 %k9 to i32
  %z10 = zext i1 %k10 to i32
  %z11 = zext i1 %k11 to i32
  %z12 = zext i1 %k12 to i32
  %z13 = zext i1 %k13 to i32
  %s1 = add i32 %z0, %z1
  %s2 = add i32 %s1, %z2
  %s3 = add i32 %s2, %z3
  %s4 = add i32 %s3, %z4
  %s5 = add i32 %s4, %z5
  %s6 = add i32 %s5, %z6
  %s7 = add i32 %s6, %z7
  %s8 = add i32 %s7, %z8
  %s9 = add i32 %s8, %z9
  %s10 = add i32 %s9, %z10
  %s11 = add i32 %s10, %z11
  %s12 = add i32 %s11, %z12
  %s13 = add i32 %s12, %z13
  %r = add i32 %s13, 1196425216
  %t = zext i32 %gid to i64
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %r, ptr addrspace(1) %po, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @gpu50_const_id, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!10 = !{!11}
!11 = distinct !{!11, !12}
!12 = distinct !{!12}
