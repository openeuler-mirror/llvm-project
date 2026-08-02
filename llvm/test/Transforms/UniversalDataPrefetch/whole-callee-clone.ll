; The index of b[f(i)] is computed by a call, and the whole of f is what
; computes it, so there is no slice of f to lift out that is smaller than f.
; The call already says it in one instruction: cloning it with the advanced
; induction variable gives the index iteration i+D reads.
;
; f reads memory, which is what used to disqualify it -- a callee that reads is
; one that can fault, and nothing outside it can bound where it reads. What
; bounds it is that its argument is the clamped induction variable, so the
; clone's call is a call some iteration of this loop makes anyway, with the
; arguments that iteration passes. What is refused instead is a callee whose
; argument came from a load read ahead of the loop: that value is not one the
; loop ever passes, and the callee could read anywhere on it.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=through_call:4:200:100:200:3 \
; RUN:     --function=through_call_on_speculative_index:5:200:100:200:3
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@table = external global [1024 x i32]

define i32 @lookup(i64 %k) #0 {
entry:
  %m = and i64 %k, 1023
  %g = getelementptr inbounds [1024 x i32], ptr @table, i64 0, i64 %m
  %v = load i32, ptr %g, align 4
  %s = shl i32 %v, 1
  ret i32 %s
}

define i32 @through_call(ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %loop ]
  %k = call i32 @lookup(i64 %i)
  %kz = zext i32 %k to i64
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %kz, !dbg !8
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
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %acc.next
}

; The call is cloned on the advanced index variable and the prefetched address
; is built from what it returns.
; CHECK-LABEL: define i32 @through_call
; CHECK: %[[K:.*]] = call i32 @lookup(i64 %{{.*}})
; CHECK-NEXT: %[[Z:.*]] = zext i32 %[[K]] to i64
; CHECK-NEXT: %[[BP:.*]] = getelementptr i32, ptr %b, i64 %[[Z]]
; CHECK-NEXT: call void @llvm.prefetch{{.*}}(ptr %[[BP]]

define i32 @through_call_on_speculative_index(ptr noundef %idx, ptr noundef %b,
                                              i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %loop ]
  %idx.gep = getelementptr inbounds i32, ptr %idx, i64 %i
  %raw = load i32, ptr %idx.gep, align 4
  %rawz = zext i32 %raw to i64
  %k = call i32 @lookup(i64 %rawz)
  %kz = zext i32 %k to i64
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %kz, !dbg !11
  %v = load i32, ptr %b.gep, align 4, !dbg !11
  %f1 = mul i32 %v, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %acc.next = add i32 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %acc.next
}

; idx[i+D] is read ahead of the loop and held in bounds only well enough not to
; fault, so it is not a value this loop ever hands to lookup, and lookup would
; read wherever it points. No prefetch.
; CHECK-LABEL: define i32 @through_call_on_speculative_index
; CHECK-NOT: call void @llvm.prefetch

attributes #0 = { nounwind willreturn memory(read) }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "call.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "through_call", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 5, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "through_call_on_speculative_index", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 45, column: 12, scope: !10)
