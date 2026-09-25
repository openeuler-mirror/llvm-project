; The batch-pipeline shape the OpenVSwitch manual patches have: a producing
; loop stores pointers into an array, a consuming loop that runs after it
; dereferences them at a fixed offset, and the load in the consuming loop is
; the delinquent one. The prefetch goes after each producing store -- the
; stored value is itself the pointer the consumer will read through, so the
; placement projects nothing, clamps nothing and faults on nothing.
;
; The RUN lines pin the matrix from the spec:
;   ON   -- the two prefetches appear, one per producing store, at the
;          store's offset (8 = the field the consumer reads);
;   OFF  -- byte-identical body, no prefetch, the flag-off identity.
; The producer's second store and the consumer's GEP offset are what the
; recognition is meant to find; a shape that fails to match (the OFF line)
; must not leave a dead load or any other trace behind.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=batchwalk:7:120:100000:900:0/20000/0/80000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-batch-pipeline -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s | FileCheck %s

; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-batch-pipeline=false -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s \
; RUN:   | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.node = type { %struct.node*, i64, i64 }

; The array is a local of known size -- the shape the motivating workload
; has (`nodes[NETDEV_MAX_BURST]` in lookup_impl), and what the batch lead
; estimate reads for its floor: the program's own statement of the batch's
; extent.
;
; void batchwalk(%struct.node *a, %struct.node *b, i32 n) {
;   %struct.node *out[32];    // NETDEV_MAX_BURST
;   for (i = 0; i < n; i++) {           // producer: fills out[] with a and b
;     out[2*i] = a; out[2*i+1] = b;
;   }
;   s = 0;
;   for (i = 0; i < n; i++) {           // consumer: reads the field at +8
;     p = out[i];
;     s += p->value;                    // the delinquent load, offset 8
;   }
;   return s;
; }
define i64 @batchwalk(ptr noundef %a, ptr noundef %b, i32 noundef %n) !dbg !4 {
entry:
  %out = alloca [32 x ptr], align 8
  br label %produce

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
  br i1 %c1, label %produce.latch, label %consume.pre

produce.latch:
  br label %produce

consume.pre:
  br label %consume

consume:
  %i2 = phi i32 [ 0, %consume.pre ], [ %i2.next, %consume.latch ]
  %s.next = phi i64 [ 0, %consume.pre ], [ %s, %consume.latch ]
  %i2.64 = zext i32 %i2 to i64
  %q = getelementptr ptr, ptr %out, i64 %i2.64
  %p = load ptr, ptr %q, align 8, !dbg !8
  %f = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1
  %v = load i64, ptr %f, align 8, !dbg !8
  %s = add i64 %v, %s.next
  %i2.next = add i32 %i2, 1
  %c2 = icmp slt i32 %i2.next, %n
  br i1 %c2, label %consume.latch, label %exit

consume.latch:
  br label %consume

exit:
  ret i64 0
}

; CHECK-LABEL: @batchwalk
; The two producing stores each get a prefetch right after them: the address
; is the stored pointer plus the field offset the consumer reads (byte 8 of
; %struct.node), so nothing is projected and nothing can fault. The locality
; is the profile's own call; with a line the consuming loop reads shortly
; after, that is 3.
; CHECK: store ptr %a, ptr %p1
; CHECK-NEXT: %[[A1:.*]] = getelementptr i8, ptr %a, i64 8
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[A1]], i32 0, i32 3, i32 1)
; CHECK: store ptr %b, ptr %p2
; CHECK-NEXT: %[[B1:.*]] = getelementptr i8, ptr %b, i64 8
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[B1]], i32 0, i32 3, i32 1)
; OFF-LABEL: @batchwalk
; With the flag off the pass is what it always was on this shape: the
; indirect path still places its own same-loop prefetch for the pointer
; load (that placement predates the batch direction entirely), and the
; batch placement must add nothing -- one prefetch in the whole function,
; in the consuming loop, none after any store.
; OFF-COUNT-1: call void @llvm.prefetch
; OFF-NOT: getelementptr i8, ptr {{.*}}, i64 8

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "batch.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "batchwalk", scope: !1, file: !1, line: 1, unit: !0)
!8 = !DILocation(line: 8, column: 52, scope: !4)
