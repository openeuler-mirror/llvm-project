; The index array's base can itself be a load. A loop over a container reads
; the container's data pointer from the container every iteration, because a
; call in the body might have reallocated, and the index load's address is that
; pointer plus the induction variable.
;
; Cloning the slice at an advanced induction variable is checked by requiring
; each cloned load's address to differ from the original's -- a load the
; advanced induction variable failed to reach reads what the loop is reading
; now, and the prefetch built on it would be for the address the loop is
; already at. But a base pointer read from the same place every iteration has
; no address to advance: the clone reads it exactly as the loop does, and that
; is the value the advanced address needs. Requiring it to differ dropped the
; candidate.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=via_ptr:2:12:100000 \
; RUN:     --function=via_ptr:3:200:100000:250:4
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define void @via_ptr(ptr noalias noundef %vec, ptr noalias noundef %b,
                     ptr noalias noundef %r, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  ; Reread every iteration; the address it is read from does not move.
  %base = load ptr, ptr %vec, align 8
  %a.gep = getelementptr inbounds i32, ptr %base, i64 %i, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idxz = sext i32 %idx to i64
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idxz, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %f1 = mul i32 %val, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %r.gep = getelementptr inbounds i32, ptr %r, i64 %i
  store i32 %f8, ptr %r.gep, align 4
  %inc = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %inc, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret void
}

; The base is reread for the clone, and the advanced index is applied to it.
; CHECK-LABEL: define void @via_ptr
; CHECK:       [[SAFE:%.*]] = select i1 %{{.*}}, i64 %{{.*}}, i64 %{{.*}}
; CHECK:       [[BASE:%.*]] = load ptr, ptr %vec
; CHECK:       [[GEP:%.*]] = getelementptr i32, ptr [[BASE]], i64 [[SAFE]]
; CHECK:       [[IDX:%.*]] = load i32, ptr [[GEP]]
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "via_ptr.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "via_ptr", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
