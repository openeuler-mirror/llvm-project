; A stage is what the address slice comes to at one distance. Two stages at the
; same distance compute the same values -- the induction variable is advanced by
; the same amount, so every instruction reached from it holds the same result --
; and so the second is built from what the first left rather than again from the
; induction variable.
;
; Here the address is dat[mid1[a[i]] + mid2[a[i]]]. Both of the deeper loads are
; read by the clone that reaches dat's address and are profiled at the same
; latency, so both are scheduled the same distance, and what they share is
; everything up to and including the read of a[]: one advance of the induction
; variable, one clamp of it, one read, one widening. Only the two array indexings
; differ.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two:3:30:100000 \
; RUN:     --function=two:4:60:100000 \
; RUN:     --function=two:5:300:100000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:     -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-top-n=1 -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -prefetch-distance-factor=1.0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@mid1 = global [1024 x i32] zeroinitializer
@mid2 = global [1024 x i32] zeroinitializer
@dat = global [65536 x i32] zeroinitializer

define i32 @two(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add2, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i, !dbg !8
  %v = load i32, ptr %a.gep, align 4, !dbg !8
  %vz = zext i32 %v to i64
  %m1.gep = getelementptr inbounds [1024 x i32], ptr @mid1, i64 0, i64 %vz, !dbg !9
  %x = load i32, ptr %m1.gep, align 4, !dbg !9
  %m2.gep = getelementptr inbounds [1024 x i32], ptr @mid2, i64 0, i64 %vz, !dbg !9
  %y = load i32, ptr %m2.gep, align 4, !dbg !9
  %s = add i32 %x, %y
  %sz = zext i32 %s to i64
  %d.gep = getelementptr inbounds [65536 x i32], ptr @dat, i64 0, i64 %sz, !dbg !10
  %w = load i32, ptr %d.gep, align 4, !dbg !10
  %add2 = add nsw i32 %sum, %w
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add2
}

; CHECK-LABEL: define i32 @two

; The data prefetch comes first, at a distance of its own.
; CHECK: call void @llvm.prefetch.p0(

; Then one stage for both of the deeper loads.
; CHECK: %[[IV:.*]] = select i1
; CHECK: %[[G:.*]] = getelementptr i32, ptr %a, i64 %[[IV]]
; CHECK: %[[V:.*]] = load i32, ptr %[[G]]
; CHECK: %[[Z:.*]] = zext i32 %[[V]] to i64
; CHECK-NEXT: %[[P1:.*]] = getelementptr {{.*}}@mid{{[12]}}{{.*}} i64 %[[Z]]
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[P1]],
; CHECK-NEXT: %[[P2:.*]] = getelementptr {{.*}}@mid{{[12]}}{{.*}} i64 %[[Z]]
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[P2]],

; The index array is not read a second time for the second of them.
; CHECK-NOT: load i32, ptr %{{.*}}.deep

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "two.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
