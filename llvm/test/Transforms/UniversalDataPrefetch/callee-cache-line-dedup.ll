; Two loads that share a cache line are worth one prefetch, and the pass drops
; the second. It used to do that only for a load in the loop it was running on,
; on the grounds that a callee's address cannot be phrased in the caller yet --
; the slice that rebuilds it is not built until much later.
;
; It does not have to be. What a slice computes is a function of the callee's
; arguments, so two callee addresses a fixed distance apart on one base stay
; that distance apart in whatever the clones produce. One line holds both there
; too, and cloning the slice twice to prefetch the same line is paid for in the
; caller's loop on every iteration.
;
; The surviving prefetch is issued at the slower access's distance, not at
; both. That is what the pair asked for between them: each iteration's two
; accesses land on one line, so the line wants covering once, early enough for
; whichever waits longest.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe:1:400:10000 --function=probe:2:200:10000 \
; RUN:     --function=apart:1:400:10000 --function=apart:2:200:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Both loads read the record at &t[pos]: the first its head, the second sixteen
; bytes in.
define i64 @probe(ptr noundef %t, i64 noundef %pos) noinline !dbg !10 {
entry:
  %slot = getelementptr inbounds i64, ptr %t, i64 %pos, !dbg !12
  %a = load i64, ptr %slot, align 8, !dbg !12
  %bp = getelementptr inbounds i8, ptr %slot, i64 16, !dbg !13
  %b = load i64, ptr %bp, align 8, !dbg !13
  %sum = add i64 %a, %b
  ret i64 %sum
}

define i64 @query(ptr noundef %t, ptr noundef %idx, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit
loop.ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %i.gep = getelementptr inbounds i64, ptr %idx, i64 %i
  %pos = load i64, ptr %i.gep, align 8
  %v = call i64 @probe(ptr %t, i64 %pos), !dbg !8
  %add = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit
exit.loopexit:
  br label %exit
exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; One slice, one prefetch, at the distance the slower of the two wanted.
; CHECK-LABEL: define i64 @query
; CHECK-COUNT-1: call void @llvm.prefetch.p0(
; CHECK-NOT: call void @llvm.prefetch.p0(

; The same shape with the second load a whole line and more past the first.
; Nothing covers both, so both are prefetched.
define i64 @apart(ptr noundef %t, i64 noundef %pos) noinline !dbg !14 {
entry:
  %slot = getelementptr inbounds i64, ptr %t, i64 %pos, !dbg !15
  %a = load i64, ptr %slot, align 8, !dbg !15
  %bp = getelementptr inbounds i8, ptr %slot, i64 256, !dbg !16
  %b = load i64, ptr %bp, align 8, !dbg !16
  %sum = add i64 %a, %b
  ret i64 %sum
}

define i64 @query_apart(ptr noundef %t, ptr noundef %idx, i64 noundef %n) !dbg !17 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit
loop.ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %i.gep = getelementptr inbounds i64, ptr %idx, i64 %i
  %pos = load i64, ptr %i.gep, align 8
  %v = call i64 @apart(ptr %t, i64 %pos), !dbg !18
  %add = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit
exit.loopexit:
  br label %exit
exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; CHECK-LABEL: define i64 @query_apart
; CHECK-COUNT-2: call void @llvm.prefetch.p0(
; CHECK-NOT: call void @llvm.prefetch.p0(

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "ht.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
!13 = !DILocation(line: 3, column: 12, scope: !10)
!14 = distinct !DISubprogram(name: "apart", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!15 = !DILocation(line: 21, column: 12, scope: !14)
!16 = !DILocation(line: 22, column: 12, scope: !14)
!17 = distinct !DISubprogram(name: "query_apart", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 33, column: 12, scope: !17)
