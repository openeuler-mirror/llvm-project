; A prefetch issued D iterations ahead leaves the first D iterations uncovered,
; so a loop whose trip count is at or below D gets nothing out of it. Refusing
; to prefetch such a loop is one answer, but not the best one: the iterations
; covered (T - D) fall as the latency hidden on each of them rises, and the
; product peaks at D = T/2. Halving the trip count buys partial hiding on half
; the iterations instead of no hiding at all.
;
; @long and @short are the same loop over the same array with the same profile,
; differing only in the constant they count to. @long is the control: nothing
; constrains it, so it uses the full computed distance. @short cannot, and must
; come out at half its trip count rather than unprefetched.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=long:3:400:10000 --function=short:3:400:10000 \
; RUN:     --function=tiny:3:400:10000
; RUN: opt -passes=universal-data-prefetch -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-iterations-ahead=256 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; 4096 iterations is far more than the distance the latency asks for, so the
; trip count never enters into it.
define i64 @long(ptr noundef %a) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %a.gep, align 8, !dbg !8
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, 4096
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; 43 iterations ahead at a 512 byte stride.
; CHECK-LABEL: define i64 @long
; CHECK: add i64 %{{.*}}, 22016
; CHECK: call void @llvm.prefetch

; The identical loop stopping at 32. 43 iterations ahead would run off the end
; of the loop before a single prefetched line were touched.
define i64 @short(ptr noundef %a) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %a.gep, align 8, !dbg !11
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, 32
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; 16 iterations, half of 32, at 512 bytes each. The point of the check is as
; much that a prefetch appears at all as that the offset is this one.
; CHECK-LABEL: define i64 @short
; CHECK: add i64 %{{.*}}, 8192
; CHECK: call void @llvm.prefetch

; Halving does not rescue every loop. Two iterations is the least lead time
; worth an extra instruction in the body, and a trip count of 2 leaves one.
define i64 @tiny(ptr noundef %a) !dbg !12 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !13
  %v = load i64, ptr %a.gep, align 8, !dbg !13
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, 2
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @tiny
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "trip.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "long", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "short", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 33, column: 12, scope: !10)
!12 = distinct !DISubprogram(name: "tiny", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!13 = !DILocation(line: 63, column: 12, scope: !12)
