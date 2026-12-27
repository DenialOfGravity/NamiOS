; GPU-50 B43: a sum kept in a member of such a local around a loop: the load reads the store of the turn before,
; which is translated after it. Refused by name.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

%lc = type { float, ptr addrspace(1), float }

define void @gpu50_slot_loop_id(ptr addrspace(1) readonly %a, ptr addrspace(1) readonly %b, ptr addrspace(1) %out, i32 %tid) {
entry:
  %l = alloca %lc, align 8
  %v0 = insertvalue %lc undef, float 0.0, 0
  %v1 = insertvalue %lc %v0, ptr addrspace(1) %a, 1
  %v2 = insertvalue %lc %v1, float 1.0, 2
  store %lc %v2, ptr %l, align 8
  %f0 = getelementptr inbounds %lc, ptr %l, i64 0, i32 0
  %f1 = getelementptr inbounds %lc, ptr %l, i64 0, i32 1
  %f2 = getelementptr inbounds %lc, ptr %l, i64 0, i32 2
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i32 %tid
  %x = load float, ptr addrspace(1) %pb, align 4
  %c = fcmp ogt float %x, 0.0
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %in, %loop ]
  %s = load float, ptr %f0, align 8
  %t = fadd float %s, %x
  store float %t, ptr %f0, align 8
  %in = add i32 %i, 1
  %more = icmp ult i32 %in, %tid
  br i1 %more, label %loop, label %done

done:
  %r = load float, ptr %f0, align 8
  %dst = getelementptr inbounds float, ptr addrspace(1) %out, i32 %tid
  store float %r, ptr addrspace(1) %dst, align 4
  ret void
}

!air.kernel = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!0 = !{ptr @gpu50_slot_loop_id, !3, !4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 2, i32 4, i32 0}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
