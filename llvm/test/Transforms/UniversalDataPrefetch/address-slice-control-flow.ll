; The address computation is cloned into a single block ahead of the loop, so a
; PHI in it has nowhere to put its incoming edges and the load used to be
; dropped. But a PHI merging the two arms of a diamond is a value the arms'
; condition selects between, and a select computes it in one block. SimplifyCFG
; only folds a diamond whose arms cost an instruction or two, so an index
; computed under an `if` reaches this pass as a PHI rather than as the select it
; is equivalent to.
;
; Flattening runs both arms, though, and the branch is often there precisely
; because one side is not always valid. @branchy's arms are arithmetic and
; cannot fault; @guarded_load's dereferences a pointer that the branch exists to
; qualify, and reading it unconditionally would fault on a loop that never did.
; A clamp bounds an induction variable, not a pointer another value decides.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=branchy:8:400:10000 --function=guarded_load:8:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @branchy(ptr noundef %k, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %latch ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %latch ]
  %k.gep = getelementptr inbounds i32, ptr %k, i64 %iv, !dbg !8
  %kv = load i32, ptr %k.gep, align 4, !dbg !8
  %pos = icmp sgt i32 %kv, 0
  br i1 %pos, label %hi, label %lo

hi:
  %h1 = mul i32 %kv, 7
  %h2 = add i32 %h1, 3
  %h3 = mul i32 %h2, 5
  br label %join

lo:
  %l1 = mul i32 %kv, 11
  %l2 = sub i32 %l1, 9
  %l3 = mul i32 %l2, 2
  br label %join

join:
  %idx = phi i32 [ %h3, %hi ], [ %l3, %lo ]
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  br label %latch

latch:
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; Both arms and the condition are rebuilt on the index read ahead of the loop,
; and the prefetch goes to &b[select], not to either arm's value.
; CHECK-LABEL: define i32 @branchy
; CHECK: %kv.pref = load i32, ptr %k.gep.pref, align 4
; CHECK-DAG: %l3.pref = mul i32 %l2.pref, 2
; CHECK-DAG: %h3.pref = mul i32 %h2.pref, 5
; CHECK: %pos.pref = icmp sgt i32 %kv.pref, 0
; CHECK: %idx.pref = select i1 %pos.pref, i32 %h3.pref, i32 %l3.pref
; CHECK: %idx.ext.pref = sext i32 %idx.pref to i64
; CHECK: %b.gep.pref = getelementptr i32, ptr %b, i64 %idx.ext.pref
; CHECK: call void @llvm.prefetch.p0(ptr %b.gep.pref,

; The same loop with an arm the branch is protecting.
define i32 @guarded_load(ptr noundef %k, ptr noundef %b, ptr noundef %t,
                         i64 noundef %n) !dbg !10 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %latch ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %latch ]
  %k.gep = getelementptr inbounds i32, ptr %k, i64 %iv, !dbg !11
  %kv = load i32, ptr %k.gep, align 4, !dbg !11
  %pos = icmp ne ptr %t, null
  br i1 %pos, label %hi, label %lo

hi:
  %tv = load i32, ptr %t, align 4
  %h3 = add i32 %kv, %tv
  br label %join

lo:
  %l1 = mul i32 %kv, 11
  %l2 = sub i32 %l1, 9
  %l3 = mul i32 %l2, 2
  br label %join

join:
  %idx = phi i32 [ %h3, %hi ], [ %l3, %lo ]
  %idx.ext = sext i32 %idx to i64, !dbg !12
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !12
  %val = load i32, ptr %b.gep, align 4, !dbg !12
  %add = add nsw i32 %sum, %val, !dbg !12
  br label %latch

latch:
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @guarded_load
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "branchy.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "branchy", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 9, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "guarded_load", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 43, column: 12, scope: !10)
!12 = !DILocation(line: 48, column: 12, scope: !10)
