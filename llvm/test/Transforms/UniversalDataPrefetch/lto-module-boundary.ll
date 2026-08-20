; Which functions of a module hold a delinquent load is asked once and kept for
; the rest of that module's functions, because this is a function pass and the
; answer is the same each time it is asked. What tells the pass the answer no
; longer applies is the address of the module it was taken from.
;
; An address is not an identity. A link compiles one module per backend, and
; frees each before it builds the next, so the next is free to be handed the
; address the last one had -- which it takes, reliably enough to reproduce
; here. The pass then reads a set of function pointers belonging to a module
; that no longer exists, finds this module's callee is not among them, and
; every cross-function candidate in every module after the first quietly goes
; away.
;
; The scan is given up at each module boundary now, and held per thread, since
; a link runs its backends in parallel.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=other:1:400:10000 --function=probe:1:400:10000
; RUN: opt --thinlto-bc %S/Inputs/lto-module-boundary-first.ll -o %t.first.bc
; RUN: opt --thinlto-bc %s -o %t.second.bc
; RUN: llvm-lto2 run %t.first.bc %t.second.bc -o %t.out \
; RUN:     -r %t.first.bc,other,px -r %t.second.bc,probe,px \
; RUN:     -r %t.second.bc,sum,px \
; RUN:     --thinlto-threads=1 --filetype=asm \
; RUN:     -enable-universal-prefetcher -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0
; RUN: FileCheck %s < %t.out.2

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @probe(ptr noundef %b, i64 noundef %pos) noinline !dbg !10 {
entry:
  %gep = getelementptr inbounds i32, ptr %b, i64 %pos, !dbg !12
  %v = load i32, ptr %gep, align 4, !dbg !12
  ret i32 %v
}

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
  br i1 %ec, label %loop, label %exit
exit:
  %res = phi i32 [ 0, %entry ], [ %add, %loop ]
  ret i32 %res
}

; The bucket a later iteration will ask @probe for, prefetched in the loop that
; makes the call.
; CHECK-LABEL: sum:
; CHECK: prfm
; CHECK: bl probe

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "second.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
