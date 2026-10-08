; The batch pipeline meets the OpenVSwitch cmap shape in full: the consuming
; loop is a seqlock retry whose first read is an ordered atomic (the bucket
; counter, load atomic acquire) followed by a fence, and the delinquent load
; the profile names reads a slot the retry picked -- its byte offset into
; the bucket carries a multi-way constant-merge phi, the unrolled compare
; arms, which the indirect path cannot treat as an induction variable. LLVM
; answers mayWriteToMemory() with true for both the ordered atomic load and
; the fence -- acquire/release ordering is modeled as a may-write, and
; AliasAnalysis cannot clear anything against a fence -- so a writer scan
; that trusts that answer turns the shape away on instructions that only
; read. Neither a load nor a fence rewrites the array the producer filled,
; so the shape stands, and with the indirect path unable to shape the
; arm-merged offset at all, the batch form is the one that places.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=atomicbatch:7:120:100000:900:0/20000/0/80000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-batch-pipeline -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; counter at +0, node pointer slots at +24 and up -- one 64-byte bucket.
%struct.bucket = type { i32, [16 x i8], i64 }

; void atomicbatch(%struct.bucket *a, i32 n) {
;   %struct.bucket *out[32];
;   for (i = 0; i < n; i++)               // producer
;     out[i] = a;
;   s = 0;
;   for (i = 0; i < n; i++) {             // consumer: seqlock retry
;     c = counter_of(out[i]);             // load atomic acquire, +0
;     fence acquire;
;     arm = arm_of(i);                    // 0 or 16 by entry path
;     s += node_of(out[i], arm);          // the delinquent load, +24+arm
;   }
;   return s;
; }
define i64 @atomicbatch(ptr noundef %a, i32 noundef %n) !dbg !4 {
entry:
  %out = alloca [32 x ptr], align 8
  %odd = and i32 %n, 1
  %isodd = icmp ne i32 %odd, 0
  br i1 %isodd, label %consume.pre, label %consume.even.pre

produce:
  %i1 = phi i32 [ 0, %consume.pre ], [ %i1.next, %produce.latch ]
  %i1.64 = zext i32 %i1 to i64
  %p1 = getelementptr ptr, ptr %out, i64 %i1.64
  store ptr %a, ptr %p1, align 8
  %i1.next = add i32 %i1, 1
  %c1 = icmp slt i32 %i1.next, %n
  br i1 %c1, label %produce.latch, label %consume.odd.pre

produce.latch:
  br label %produce

consume.odd.pre:
  br label %consume

consume.even.pre:
  br label %consume

consume.pre:
  br label %produce

consume:
  %i2 = phi i32 [ 0, %consume.odd.pre ], [ 0, %consume.even.pre ], [ %i2.next, %consume.latch ]
  %arm = phi i64 [ 0, %consume.odd.pre ], [ 16, %consume.even.pre ], [ %arm.next, %consume.latch ]
  %s.next = phi i64 [ 0, %consume.odd.pre ], [ 0, %consume.even.pre ], [ %s, %consume.latch ]
  %i2.64 = zext i32 %i2 to i64
  %q = getelementptr ptr, ptr %out, i64 %i2.64
  %p = load ptr, ptr %q, align 8
  %cnt = load atomic i32, ptr %p acquire, align 4
  fence acquire
  %f24 = getelementptr i8, ptr %p, i64 24
  %f = getelementptr i8, ptr %f24, i64 %arm
  %v = load atomic i64, ptr %f acquire, align 8, !dbg !8
  %s = add i64 %v, %s.next
  %arm.next = mul i64 %arm, 0
  %i2.next = add i32 %i2, 1
  %c2 = icmp slt i32 %i2.next, %n
  br i1 %c2, label %consume.latch, label %exit

consume.latch:
  br label %consume

exit:
  ret i64 0
}

; CHECK-LABEL: @atomicbatch
; The producing store gets its prefetch: the stored pointer plus byte 24,
; the constant part of the offset the delinquent slot load reads. The
; ordered atomic counter read and the acquire fence in the consuming loop
; are what must not refuse the shape, and the arm-merged variable step is
; what keeps the placement on the store side rather than in the loop.
; CHECK: store ptr %a, ptr %p1
; CHECK-NEXT: %[[A1:.*]] = getelementptr i8, ptr %a, i64 24
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[A1]], i32 0, i32 3, i32 1)

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "atomicbatch.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "atomicbatch", scope: !1, file: !1, line: 1, unit: !0)
!8 = !DILocation(line: 8, column: 52, scope: !4)
