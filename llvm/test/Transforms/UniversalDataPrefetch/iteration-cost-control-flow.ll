; What the iteration-time estimate leaves out must be only what the target
; cannot be asked about: a load, store, select or intrinsic touching an
; aggregate, whose type legalization aborts. A filter on the types of all
; operands took out far more. Every branch names its successors as operands of
; label type, so every block was charged nothing for its terminator; and a call
; returning a struct is costed from its argument count and never legalized, but
; was left out together with the body of the callee behind it.
;
; @pair is such a callee, and @walk's body branches on every iteration. The
; estimate charges both the branches and the call with its body; iter= is what
; it comes to.

; RUN: llvm-create-load-profile --output=%t.afdo --function=walk:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -prefetch-verbose-dump \
; RUN:     -disable-output < %s 2>&1 | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define { i64, i64 } @pair(i64 %x) noinline {
entry:
  %a = mul i64 %x, 3
  %b = xor i64 %a, 7
  %c = add i64 %b, %x
  %d = mul i64 %c, %a
  %e = xor i64 %d, %b
  %f = add i64 %e, 11
  %r0 = insertvalue { i64, i64 } poison, i64 %f, 0
  %r1 = insertvalue { i64, i64 } %r0, i64 %d, 1
  ret { i64, i64 } %r1
}

; Charged the call, its body and every branch, one iteration comes to 11; with
; the branches and the call left out it came to 6.
; CHECK: placed in walk for walk.c:5 {{.*}} iter=11{{ |$}}
define i64 @walk(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %latch ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %i
  %idx = load i64, ptr %a.gep, align 8, !dbg !8
  %bg = getelementptr inbounds i64, ptr %b, i64 %idx, !dbg !9
  %val = load i64, ptr %bg, align 8, !dbg !9
  %odd = and i64 %val, 1
  %is.odd = icmp ne i64 %odd, 0
  br i1 %is.odd, label %then, label %else

then:
  %p = call { i64, i64 } @pair(i64 %val)
  %p0 = extractvalue { i64, i64 } %p, 0
  br label %latch

else:
  %q = shl i64 %val, 2
  br label %latch

latch:
  %v = phi i64 [ %p0, %then ], [ %q, %else ]
  %sum.next = add i64 %sum, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %sum.next
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "walk.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "walk", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
