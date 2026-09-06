; A callee that pushes onto a stack and then pops it reads a count its own
; push has incremented; the pop's read of the last element is in bounds only
; because of that push. The clone runs at the caller's loop header, before
; the push, and reads the count as it was, so the element address it computes
; is one the callee never computes: with an empty stack it is vec[-1],
; zero-extended into a wild offset, and a plain faulting load there is the
; 502.gcc_r segfault. Post-dominance cannot see this -- the pop runs on every
; call. The write window can: the push's store to the count sits between the
; clone's position and the pop's read, the slot's address is computed from
; the value it replaces, and the candidate is refused.

; RUN: llvm-create-load-profile --output=%t.afdo --function=pop_and_read:0:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@stk = internal global ptr null

define internal ptr @pop_and_read() noinline !dbg !10 {
entry:
  ; push: v->num = v->num + 1
  %v = load ptr, ptr @stk, align 8
  %num2 = load i32, ptr %v, align 8
  %inc = add i32 %num2, 1
  store i32 %inc, ptr %v, align 8
  ; pop: read vec[num-1] on the post-push count, then a field of that element
  %num3 = load i32, ptr %v, align 8
  %dec = sub i32 %num3, 1, !dbg !12
  %ix = zext i32 %dec to i64, !dbg !12
  %vec = getelementptr i8, ptr %v, i64 8
  %slot = getelementptr [1 x ptr], ptr %vec, i64 0, i64 %ix, !dbg !12
  %fn = load ptr, ptr %slot, align 8, !dbg !12
  %declp = getelementptr i8, ptr %fn, i64 48, !dbg !12
  %decl = load ptr, ptr %declp, align 8, !dbg !13
  ret ptr %decl
}

define ptr @walk(i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = call ptr @pop_and_read(), !dbg !8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret ptr %p
}

; CHECK-LABEL: define ptr @walk
; CHECK-NOT:   call void @llvm.prefetch
; CHECK-NOT:   llvm.aarch64.sve.ldnf1

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "push-pop.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "walk", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "pop_and_read", scope: !1, file: !1, line: 5, type: !11, scopeLine: 5, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DISubroutineType(types: !6)
!12 = !DILocation(line: 6, column: 12, scope: !10)
!13 = !DILocation(line: 5, column: 12, scope: !10)
