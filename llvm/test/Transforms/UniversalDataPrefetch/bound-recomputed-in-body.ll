; Clamping an index load's address needs the loop's last induction value, and
; that value was only ever looked for in the preheader. A loop bounded by a
; container's size does not have it there: the body reloads the container's
; begin and end pointers every iteration, because a call in the body might have
; reallocated, so the bound is computed in the latch out of values the previous
; iteration handed over. It cannot be hoisted, and the whole candidate was
; dropped for want of something to clamp against.
;
; What is available at the header is the same expression one iteration back:
; the values the latch computes it from are exactly the ones the header PHIs
; receive, so substituting each for its PHI rebuilds the bound there. That is
; the bound as of this iteration, which is what the loop's own accesses are
; checked against, so it is the right thing to clamp a read of the same array
; to.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=recompute:2:12:100000 \
; RUN:     --function=recompute:3:200:100000:250:4
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define void @recompute(ptr noalias noundef %v, ptr noalias noundef %a,
                       ptr noalias noundef %b, ptr noalias noundef %r) !dbg !4 {
entry:
  %beg0 = load ptr, ptr %v, align 8
  %end0.p = getelementptr inbounds i8, ptr %v, i64 8
  %end0 = load ptr, ptr %end0.p, align 8
  br label %loop

loop:
  %beg = phi ptr [ %beg0, %entry ], [ %beg2, %loop ]
  %end = phi ptr [ %end0, %entry ], [ %end2, %loop ]
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i, !dbg !8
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

  ; The bound as the loop itself sees it: reread every iteration, because the
  ; store above is to memory the container could have been reallocated out of.
  %beg2 = load ptr, ptr %v, align 8
  %end2.p = getelementptr inbounds i8, ptr %v, i64 8
  %end2 = load ptr, ptr %end2.p, align 8
  %inc = add nuw nsw i64 %i, 1
  %endi = ptrtoint ptr %end2 to i64
  %begi = ptrtoint ptr %beg2 to i64
  %span = sub i64 %endi, %begi
  %n = ashr exact i64 %span, 2
  %ec = icmp ult i64 %inc, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret void
}

; The bound is rebuilt at the header out of the header PHIs -- %beg and %end,
; not the latch's reloads -- and the clamp is against that.
; CHECK-LABEL: define void @recompute
; CHECK:       [[E:%.*]] = ptrtoint ptr %end to i64
; CHECK-NEXT:  [[B:%.*]] = ptrtoint ptr %beg to i64
; CHECK-NEXT:  [[SPAN:%.*]] = sub i64 [[E]], [[B]]
; CHECK-NEXT:  [[N:%.*]] = ashr i64 [[SPAN]], 2
; CHECK-NEXT:  [[BOUND:%.*]] = sub i64 [[N]], 1
; CHECK:       [[SAFE:%.*]] = select i1 %{{.*}}, i64 %{{.*}}, i64 [[BOUND]]
; CHECK:       getelementptr i32, ptr %a, i64 [[SAFE]]
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "recompute.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "recompute", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
