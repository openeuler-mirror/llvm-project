; An index read on one iteration and used on the next is still an index the
; loop reads, but it does not arrive through the induction variable, so nothing
; is gained by advancing that variable alone: the address wanted is the one the
; body is about to compute, not one iteration's worth further along a closed
; form. The PHI holding it is therefore not rebuilt at all -- the clone takes
; the value the body carries into it, which is that same slice advanced by the
; same amount. What comes out is the address of iteration i+D+1, one further
; than asked for and an address the loop does read, which is the direction to
; err in.
;
; Before this was recognised the pass gave up on the whole candidate: a header
; PHI that is not the induction variable had no way to be cloned.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=carried:4:200:100:200:3
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @carried(ptr noundef %idx, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %first = load i32, ptr %idx, align 4
  br label %loop

loop:
  %i = phi i64 [ 1, %entry ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %loop ]
  %prev = phi i32 [ %first, %entry ], [ %cur, %loop ]
  %pz = zext i32 %prev to i64
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %pz, !dbg !8
  %v = load i32, ptr %b.gep, align 4, !dbg !8
  %f1 = mul i32 %v, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %acc.next = add i32 %acc, %f8
  %idx.gep = getelementptr inbounds i32, ptr %idx, i64 %i
  %cur = load i32, ptr %idx.gep, align 4
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %acc.next
}

; The prefetched address is built from the advanced copy of the index load the
; PHI is fed by, so the index it uses is idx[i+30] and the address is the one
; iteration 31 ahead reads. Nothing stands for %prev itself: a PHI taken from
; the value carried into it is replaced, not rebuilt, and costs no instruction.
; CHECK-LABEL: define i32 @carried
; CHECK: %[[IDXP:.*]] = getelementptr i32, ptr %idx, i64 %{{.*}}
; CHECK-NEXT: %[[IDXV:.*]] = load i32, ptr %[[IDXP]]
; CHECK-NEXT: %[[Z:.*]] = zext i32 %[[IDXV]] to i64
; CHECK-NEXT: %[[BP:.*]] = getelementptr i32, ptr %b, i64 %[[Z]]
; CHECK-NEXT: call void @llvm.prefetch{{.*}}(ptr %[[BP]]
; CHECK-NOT: %prev.pref

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "carried.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "carried", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 5, column: 12, scope: !4)
