; A prefetch issued from the body D iterations ahead first covers iteration D.
; Iterations 0 through D-1 are left to the hardware, which on a first pass over
; an array has nothing to go on until its stride predictor has locked on, so
; they miss one after another and each waits out the whole latency before the
; next one starts. Issued from the preheader instead they are outstanding
; together and the loop waits out one latency rather than D.
;
; The gain is in that overlap, so it is only there if the whole head is covered:
; prefetching half of it leaves the other half to be missed one at a time and
; the prefetches spent on the first half have bought nothing. Either the head
; fits in the number of misses the machine will hold open at once, or nothing is
; issued.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=short_head:3:200:10000 \
; RUN:     --function=long_head:3:200:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Sixteen iterations, so the distance is cut to eight and the head is eight
; iterations of a 512 byte stride: eight lines, which fit.
define i64 @short_head(ptr noundef %a) !dbg !4 {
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
  %ec = icmp slt i64 %i.next, 16
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @short_head
; CHECK: entry:
; CHECK: call void @llvm.prefetch.p0(ptr %a,
; CHECK: %[[H1:.*]] = getelementptr i8, ptr %a, i64 512
; CHECK: call void @llvm.prefetch.p0(ptr %[[H1]],
; CHECK: %[[H2:.*]] = getelementptr i8, ptr %a, i64 1024
; CHECK: call void @llvm.prefetch.p0(ptr %[[H2]],
; CHECK: %[[H3:.*]] = getelementptr i8, ptr %a, i64 1536
; CHECK: call void @llvm.prefetch.p0(ptr %[[H3]],
; CHECK: %[[H4:.*]] = getelementptr i8, ptr %a, i64 2048
; CHECK: call void @llvm.prefetch.p0(ptr %[[H4]],
; CHECK: %[[H5:.*]] = getelementptr i8, ptr %a, i64 2560
; CHECK: call void @llvm.prefetch.p0(ptr %[[H5]],
; CHECK: %[[H6:.*]] = getelementptr i8, ptr %a, i64 3072
; CHECK: call void @llvm.prefetch.p0(ptr %[[H6]],
; CHECK: %[[H7:.*]] = getelementptr i8, ptr %a, i64 3584
; CHECK: call void @llvm.prefetch.p0(ptr %[[H7]],
; The in-loop prefetch picks up at iteration eight, where the head stops.
; CHECK: loop:
; CHECK: add i64 %{{.*}}, 4096
; CHECK: call void @llvm.prefetch

; The same loop counting to a value it is handed, so the distance is the thirty
; iterations the latency asks for. Thirty lines is far more than stay
; outstanding together, so the head is left alone rather than partly covered.
define i64 @long_head(ptr noundef %a, i64 noundef %n) !dbg !10 {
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
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @long_head
; CHECK: entry:
; CHECK-NOT: call void @llvm.prefetch
; CHECK: loop:
; CHECK: add i64 %{{.*}}, 15360
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "head.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "short_head", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "long_head", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 33, column: 12, scope: !10)
