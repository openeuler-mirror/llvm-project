; A loop counting up to a value it was handed has no constant trip count, and
; the pass is meant to fall back on the profile for it. Whether it does turned
; on the width of the counter rather than on anything about the loop: SCEV
; bounds such a loop by the range of its induction variable, and at 32 bits that
; bound -- 2147483647 -- fits in an unsigned and comes back as though it were a
; count SCEV had worked out, while at 64 bits it does not fit and zero comes
; back instead. A count that large is no bound in practice, but it reads as one:
; the loop looks long enough for any distance, and the profile is never asked.
;
; The two functions here are the same loop with the same profile, counting the
; same number of iterations, and differ only in the type of the counter. Both
; are omnetpp's gate-name search: eleven hundred samples in the body against a
; thousand ahead of it, so the loop runs about once per entry and fetching an
; iteration ahead of it buys nothing.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=short_i64:3:400:1100:600:0/0/0/1100/0 \
; RUN:     --function=short_i64:1:400:1000:600:0/0/0/1000/0 \
; RUN:     --function=short_i32:3:400:1100:600:0/0/0/1100/0 \
; RUN:     --function=short_i32:1:400:1000:600:0/0/0/1000/0

; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-profile-trip-count=true \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The counter is 64 bits wide, so SCEV's bound does not fit in an unsigned and
; the profile is consulted. It says the loop runs once per entry.
define i64 @short_i64(ptr noundef %a, ptr noundef %g, i64 noundef %n) !dbg !4 {
entry:
  %guard = load i64, ptr %g, align 8, !dbg !9
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ %guard, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %p, align 8, !dbg !8
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @short_i64
; CHECK-NOT: call void @llvm.prefetch

; The same loop counting an int. Nothing more is known about how far it runs,
; and the profile has the same thing to say about it.
define i64 @short_i32(ptr noundef %a, ptr noundef %g, i32 noundef %n) !dbg !10 {
entry:
  %guard = load i64, ptr %g, align 8, !dbg !12
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ %guard, %entry ], [ %acc.next, %loop ]
  %iw = zext nneg i32 %i to i64
  %off = shl nsw i64 %iw, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %p, align 8, !dbg !11
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i32 %i, 1
  %ec = icmp slt i32 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @short_i32
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "trip.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "short_i64", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 2, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "short_i32", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 23, column: 12, scope: !10)
!12 = !DILocation(line: 21, column: 12, scope: !10)
