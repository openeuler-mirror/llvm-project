; The delinquent load is in a callee that was not inlined, and the callee's
; argument is not the induction variable -- the caller computes it, here as
; a[i] & mask. Advancing the argument therefore means rebuilding the caller's
; computation on top of an advanced IV, not just handing the callee an advanced
; IV: doing the latter prefetches &b[i+D] when the loop will read &b[a[i] & mask].
;
; The rebuilt computation runs a whole prefetch distance early, so it must not be
; able to change the program's state or fault. A load in it is fine because the
; IV driving it is clamped to the loop bound. A load addressed by another one of
; those loads is not -- that address is a speculatively read value that nothing
; bounds -- and neither is a call, which could do anything at all.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:1:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @probe(ptr noundef %b, i64 noundef %pos) noinline !dbg !10 {
entry:
  %gep = getelementptr inbounds i32, ptr %b, i64 %pos, !dbg !12
  %v = load i32, ptr %gep, align 4, !dbg !12
  ret i32 %v
}

; CHECK-LABEL: define i32 @probe
; CHECK-NOT: call void @llvm.prefetch

define i32 @sum(ptr noundef %a, ptr noundef %b, i64 noundef %n, i64 noundef %mask) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit
loop.ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %i
  %h = load i64, ptr %a.gep, align 8
  %pos = and i64 %h, %mask
  %v = call i32 @probe(ptr %b, i64 %pos), !dbg !8
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit
exit.loopexit:
  br label %exit
exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; Both the caller's a[i] & mask and the callee's &b[pos] are rebuilt, driven by
; a clamped IV rather than by the current one. Neither rebuilt GEP is
; `inbounds`: it is computed for an iteration the loop has not reached, so the
; original's promise that the address stays inside its object no longer holds.
; CHECK-LABEL: define i32 @sum
; CHECK: %iv_advanced = add i64 %i,
; CHECK: %[[SAFE:.*]] = select i1 %{{.*}}, i64 %iv_advanced, i64 %{{.*}}
; CHECK: %[[AGEP:.*]] = getelementptr i64, ptr %a, i64 %[[SAFE]]
; CHECK: %[[H:.*]] = load i64, ptr %[[AGEP]]
; CHECK: %[[POS:.*]] = and i64 %[[H]], %mask
; CHECK: %[[BGEP:.*]] = getelementptr i32, ptr %b, i64 %[[POS]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[BGEP]],
; CHECK: call i32 @probe(ptr %b, i64 %pos)

; The index of the second caller load comes out of the first one. Clamping the
; IV says nothing about that value, so the rebuilt copy could read anywhere.
define i32 @two_level(ptr noundef %a, ptr noundef %t, ptr noundef %b, i64 noundef %n) !dbg !14 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit
loop.ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %i
  %h = load i64, ptr %a.gep, align 8
  %t.gep = getelementptr inbounds i64, ptr %t, i64 %h
  %pos = load i64, ptr %t.gep, align 8
  %v = call i32 @probe(ptr %b, i64 %pos), !dbg !15
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit
exit.loopexit:
  br label %exit
exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @two_level
; CHECK-NOT: call void @llvm.prefetch

; The argument comes back from a call, which the rebuilt copy would have to run
; an extra time, a distance ahead of where the program runs it.
declare i64 @remap(i64)

define i32 @via_call(ptr noundef %b, i64 noundef %n) !dbg !16 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit
loop.ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %pos = call i64 @remap(i64 %i)
  %v = call i32 @probe(ptr %b, i64 %pos), !dbg !17
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit
exit.loopexit:
  br label %exit
exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @via_call
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "hash.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
!14 = distinct !DISubprogram(name: "two_level", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!15 = !DILocation(line: 33, column: 12, scope: !14)
!16 = distinct !DISubprogram(name: "via_call", scope: !1, file: !1, line: 50, type: !5, scopeLine: 50, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!17 = !DILocation(line: 53, column: 12, scope: !16)
