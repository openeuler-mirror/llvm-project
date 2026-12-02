; The struct-field cross-function batch: the delinquent load sits in a
; callee, and the pointer it dereferences comes from a field of a batch
; element of the caller's array -- the OVS manual patch 0002's shape, and
; the one neither the Layer-1 form (which wants the load and the array in
; the same function) nor the Layer-2 form (which wants the dereference to
; hang directly off the callee's argument) can ask for. The callee
; receives the element's address, loads the pointer from a fixed field in
; it, and reads through that pointer at a fixed offset; the caller's
; producing loop stored those pointers into the same field of the same
; array.
;
; The prefetch goes after the producing store, on the stored pointer plus
; the callee's dereference offset: the stored value is live right there,
; so the placement projects nothing and faults on nothing.
;
; ON  -- the prefetch appears right after the producing store, at +824
;        off the stored pointer, the callee's own read offset;
; OFF -- the batch direction adds nothing: the caller has no
;        same-function pointer load for the Layer-1 or indirect
;        directions to use, and the callee's dereference hangs off a
;        field load rather than the argument itself, which is not the
;        Layer-2 form.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=consume:10:120:100000:900:0/20000/0/80000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-min-latency=15 \
; RUN:     -prefetch-call-chain-honest-lead=false -prefetch-call-chain-min-insns=8 \
; RUN:     -prefetch-max-miss-density=0 -prefetch-batch-pipeline -S < %s | FileCheck %s

; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-min-latency=15 \
; RUN:     -prefetch-call-chain-honest-lead=false -prefetch-call-chain-min-insns=8 \
; RUN:     -prefetch-max-miss-density=0 -prefetch-batch-pipeline=false -S < %s \
; RUN:   | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; packet_count sits at +824 in %struct.flow; the flow pointer at +8 in
; %struct.batch -- the offsets the OVS execute path has.
%struct.flow = type { i64, i64, [808 x i8] }
%struct.batch = type { i64, ptr }

; void consume(struct batch *b) {
;   struct flow *f = b->flow;      /* +8, the field load */
;   f->packet_count++;             /* +824: the delinquent load, line 11; the
;                                      profile keys it at offset 10, the
;                                      load's line minus the subprogram's */
;   f->byte_count += 0;            /* +832: unprofiled, not a candidate */
; }
define void @consume(ptr noundef %b) !dbg !4 {
entry:
  %f = getelementptr i8, ptr %b, i64 8
  %flow = load ptr, ptr %f, align 8
  %pc = getelementptr i8, ptr %flow, i64 824
  %v = load i64, ptr %pc, align 8, !dbg !10
  %v.next = add i64 %v, 1
  store i64 %v.next, ptr %pc, align 8
  %bc = getelementptr i8, ptr %flow, i64 832
  %w = load i64, ptr %bc, align 8
  store i64 %w, ptr %bc, align 8
  ret void
}

; long sfwalk(struct flow *p, long n) {
;   struct batch batches[32];
;   for (i = 0; i < n; i++)        /* producer: batches[i].flow = p */
;     batches[i].flow = p;
;   for (i = 0; i < n; i++)        /* consumer: the call carries the
;                                      element address into the callee */
;     consume(&batches[i]);
;   return 0;
; }
define i64 @sfwalk(ptr noundef %p, i64 noundef %n) !dbg !5 {
entry:
  %batches = alloca [32 x %struct.batch], align 8
  br label %produce

produce:
  %i1 = phi i64 [ 0, %entry ], [ %i1.next, %produce ]
  %ep = getelementptr [32 x %struct.batch], ptr %batches, i64 0, i64 %i1
  %fp = getelementptr i8, ptr %ep, i64 8
  store ptr %p, ptr %fp, align 8
  %i1.next = add i64 %i1, 1
  %c1 = icmp slt i64 %i1.next, %n
  br i1 %c1, label %produce, label %consume.pre

consume.pre:
  br label %consume

consume:
  %i2 = phi i64 [ 0, %consume.pre ], [ %i2.next, %consume ]
  %cp = getelementptr [32 x %struct.batch], ptr %batches, i64 0, i64 %i2
  call void @consume(ptr noundef %cp), !dbg !11
  %i2.next = add i64 %i2, 1
  %c2 = icmp slt i64 %i2.next, %n
  br i1 %c2, label %consume, label %done

done:
  ret i64 0
}

; CHECK-LABEL: define void @consume
; CHECK-LABEL: define i64 @sfwalk
; The producing store gets the prefetch right after it: the address is the
; stored pointer plus the callee's own dereference offset.
; CHECK: store ptr %p, ptr %fp
; CHECK-NEXT: %[[A:.*]] = getelementptr i8, ptr %p, i64 824
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[A]], i32 0, i32 3, i32 1)

; ON-COUNT-1: call void @llvm.prefetch

; OFF-LABEL: define i64 @sfwalk
; With the flag off the slice path still finds the shape and places its
; own prefetch -- in the consuming loop, at an index distance, and with
; its own reload of the field the batch direction reads for free from
; the store's value. The batch signature -- a getelementptr on the
; stored pointer itself -- must not appear.
; OFF: store ptr %p, ptr %fp
; OFF-NOT: getelementptr i8, ptr %p, i64 824
; OFF: %{{.*}} = load ptr, ptr
; OFF: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "sf-batch.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "consume", scope: !1, file: !1, line: 1, unit: !0)
!5 = distinct !DISubprogram(name: "sfwalk", scope: !1, file: !1, line: 1, unit: !0)
!10 = !DILocation(line: 11, column: 8, scope: !4)
!11 = !DILocation(line: 20, column: 3, scope: !5)
