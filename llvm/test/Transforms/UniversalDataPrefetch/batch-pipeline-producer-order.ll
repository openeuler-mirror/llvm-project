; The same-function batch form asks that the producing loop can run before
; the consuming one: some exit of the producer must reach the consumer's
; entry. Without that, the prefetches after the producing stores can never
; serve the consumer -- they are issued after the consumer has already run,
; or on a path where the consumer does not run at all -- and they are pure
; cost on the producing loop. Both functions below are batch-pipeline.ll's
; shape with that order broken:
;
;   @after    -- the consuming loop runs first, the producing loop after it;
;   @disjoint -- the two loops are the arms of one branch.
;
; Neither may receive a prefetch after a producing store. The consuming
; loop's own indirect placement is not this test's business and is not
; checked either way.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=after:7:120:100000:900:0/20000/0/80000/0 \
; RUN:     --function=disjoint:7:120:100000:900:0/20000/0/80000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-batch-pipeline -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.node = type { ptr, i64, i64 }

define i64 @after(ptr noundef %a, ptr noundef %b, i32 noundef %n) !dbg !4 {
entry:
  %out = alloca [32 x ptr], align 8
  br label %consume

consume:
  %i2 = phi i32 [ 0, %entry ], [ %i2.next, %consume.latch ]
  %s.next = phi i64 [ 0, %entry ], [ %s, %consume.latch ]
  %i2.64 = zext i32 %i2 to i64
  %q = getelementptr ptr, ptr %out, i64 %i2.64
  %p = load ptr, ptr %q, align 8, !dbg !8
  %f = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1
  %v = load i64, ptr %f, align 8, !dbg !8
  %s = add i64 %v, %s.next
  %i2.next = add i32 %i2, 1
  %c2 = icmp slt i32 %i2.next, %n
  br i1 %c2, label %consume.latch, label %produce.pre

consume.latch:
  br label %consume

produce.pre:
  br label %produce

produce:
  %i1 = phi i32 [ 0, %produce.pre ], [ %i1.next, %produce.latch ]
  %i1.64 = zext i32 %i1 to i64
  %p1 = getelementptr ptr, ptr %out, i64 %i1.64
  %i1b = add i32 %i1, 1
  %i1b.64 = zext i32 %i1b to i64
  %p2 = getelementptr ptr, ptr %out, i64 %i1b.64
  store ptr %a, ptr %p1, align 8
  store ptr %b, ptr %p2, align 8
  %i1.next = add i32 %i1, 2
  %c1 = icmp slt i32 %i1.next, %n
  br i1 %c1, label %produce.latch, label %exit

produce.latch:
  br label %produce

exit:
  ret i64 %s
}

define i64 @disjoint(ptr noundef %a, ptr noundef %b, i32 noundef %n,
                     i1 %sel) !dbg !5 {
entry:
  %out = alloca [32 x ptr], align 8
  br i1 %sel, label %produce, label %consume

produce:
  %i1 = phi i32 [ 0, %entry ], [ %i1.next, %produce.latch ]
  %i1.64 = zext i32 %i1 to i64
  %p1 = getelementptr ptr, ptr %out, i64 %i1.64
  %i1b = add i32 %i1, 1
  %i1b.64 = zext i32 %i1b to i64
  %p2 = getelementptr ptr, ptr %out, i64 %i1b.64
  store ptr %a, ptr %p1, align 8
  store ptr %b, ptr %p2, align 8
  %i1.next = add i32 %i1, 2
  %c1 = icmp slt i32 %i1.next, %n
  br i1 %c1, label %produce.latch, label %exit

produce.latch:
  br label %produce

consume:
  %i2 = phi i32 [ 0, %entry ], [ %i2.next, %consume.latch ]
  %s.next = phi i64 [ 0, %entry ], [ %s, %consume.latch ]
  %i2.64 = zext i32 %i2 to i64
  %q = getelementptr ptr, ptr %out, i64 %i2.64
  %p = load ptr, ptr %q, align 8, !dbg !9
  %f = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1
  %v = load i64, ptr %f, align 8, !dbg !9
  %s = add i64 %v, %s.next
  %i2.next = add i32 %i2, 1
  %c2 = icmp slt i32 %i2.next, %n
  br i1 %c2, label %consume.latch, label %exit

consume.latch:
  br label %consume

exit:
  %r = phi i64 [ 0, %produce ], [ %s, %consume ]
  ret i64 %r
}

; CHECK-LABEL: define i64 @after
; CHECK: store ptr %a, ptr %p1
; CHECK-NEXT: store ptr %b, ptr %p2
; CHECK-NEXT: %i1.next = add i32 %i1, 2
; CHECK-LABEL: define i64 @disjoint
; CHECK: store ptr %a, ptr %p1
; CHECK-NEXT: store ptr %b, ptr %p2
; CHECK-NEXT: %i1.next = add i32 %i1, 2

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "order.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "after", scope: !1, file: !1, line: 1, unit: !0)
!5 = distinct !DISubprogram(name: "disjoint", scope: !1, file: !1, line: 20, unit: !0)
!8 = !DILocation(line: 8, column: 52, scope: !4)
!9 = !DILocation(line: 27, column: 52, scope: !5)
