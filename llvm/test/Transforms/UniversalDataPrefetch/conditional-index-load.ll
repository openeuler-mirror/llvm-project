; The clone of an index load runs at the header, ahead of every branch in the
; body. That reads the load where the loop does only if the loop runs it on
; every iteration, or on every iteration that reaches the target.
;
; @index_unconditional: b[i] is read on every iteration, so it is an ordinary
; index load and v[b[i]] is prefetched.
;
; @index_conditional: b[i] is read only where flag[i] is set, and reaches the
; target through a merge with 0. Nothing bounds b[], there is no null test to
; copy and x86 has no non-faulting load, so the candidate is given up rather
; than reading b[i] on iterations the source never does.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=index_unconditional:3:400:10000 \
; RUN:     --function=index_conditional:6:400:10000
; RUN: opt -mtriple=x86_64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"

define i32 @index_unconditional(ptr noundef %b, ptr noundef %v, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %iv, !dbg !8
  %idx = load i32, ptr %b.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %v.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @index_unconditional(
; CHECK:       call void @llvm.prefetch.p0(
; CHECK:       ret i32

define i32 @index_conditional(ptr noundef %flag, ptr noundef %b, ptr noundef %v, i64 noundef %n) !dbg !14 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %join ]
  %sum = phi i32 [ 0, %entry ], [ %add, %join ]
  %f.gep = getelementptr inbounds i8, ptr %flag, i64 %iv
  %f = load i8, ptr %f.gep, align 1
  %set = icmp ne i8 %f, 0
  br i1 %set, label %then, label %join

then:
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %iv, !dbg !18
  %idx = load i32, ptr %b.gep, align 4, !dbg !18
  br label %join

join:
  %k = phi i32 [ %idx, %then ], [ 0, %loop ]
  %k.ext = sext i32 %k to i64, !dbg !19
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %k.ext, !dbg !19
  %val = load i32, ptr %v.gep, align 4, !dbg !19
  %add = add nsw i32 %sum, %val, !dbg !19
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @index_conditional(
; CHECK-NOT:   call void @llvm.prefetch.p0(
; CHECK:       ret i32

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "conditional.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "index_unconditional", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "index_conditional", scope: !1, file: !1, line: 11, type: !5, scopeLine: 11, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 15, column: 12, scope: !14)
!19 = !DILocation(line: 17, column: 12, scope: !14)
