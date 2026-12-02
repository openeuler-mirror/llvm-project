; The chain direction admits an atomic load where it refuses a volatile one.
; A volatile load is the program's refusal to have the access repeated, and
; the chain copy is exactly a repetition. An atomic load carries no such
; refusal: the copy only reads the slot early, and it keeps the original's
; ordering so that it reads what the original could have read -- which is
; also what lets GVN fold the two into one access.
;
;   @mustexec    -- the load runs on every iteration, so the copy is an
;                   ordinary load, made atomic with the original's ordering;
;   @earlyexit   -- an exit leaves before the load and nothing masks the
;                   index, so only SVE's non-faulting read can stand in for
;                   the copy, and the chain direction takes it for an atomic
;                   load (the default-on paths do not: see
;                   non-faulting-atomic-load.ll);
;   @volatileload -- @mustexec with a volatile load: no copy, no prefetch.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=mustexec:6:79:100000:200:90000/10000/0/0/0 \
; RUN:     --function=earlyexit:6:79:100000:200:90000/10000/0/0/0 \
; RUN:     --function=volatileload:6:79:100000:200:90000/10000/0/0/0
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline -prefetch-include-l2 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@table = global [65536 x i16] zeroinitializer, align 2

define i32 @mustexec(ptr noundef %initp, i64 noundef %n) #0 !dbg !4 {
entry:
  %first = load i32, ptr %initp, align 4
  br label %loop

loop:
  %cur = phi i32 [ %first, %entry ], [ %next32, %loop ]
  %idx = zext i32 %cur to i64
  %gep = getelementptr inbounds i16, ptr @table, i64 %idx, !dbg !8
  %v = load atomic i16, ptr %gep monotonic, align 2, !dbg !8
  %next32 = zext i16 %v to i32
  %f1 = mul i32 %next32, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %more = icmp sgt i32 %f8, 5
  br i1 %more, label %loop, label %exit

exit:
  ret i32 %f8
}

define i32 @earlyexit(ptr noundef %initp, ptr noundef %tbl, i64 noundef %n) #0 !dbg !5 {
entry:
  %first = load i32, ptr %initp, align 4
  br label %loop

loop:
  %cur = phi i32 [ %first, %entry ], [ %next32, %body ]
  %stop = icmp eq i32 %cur, 12345
  br i1 %stop, label %exit, label %body

body:
  %idx = zext i32 %cur to i64
  %gep = getelementptr inbounds i16, ptr %tbl, i64 %idx, !dbg !9
  %v = load atomic i16, ptr %gep monotonic, align 2, !dbg !9
  %next32 = zext i16 %v to i32
  %f1 = mul i32 %next32, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %more = icmp sgt i32 %f8, 5
  br i1 %more, label %loop, label %exit

exit:
  %r = phi i32 [ 0, %loop ], [ %f8, %body ]
  ret i32 %r
}

define i32 @volatileload(ptr noundef %initp, i64 noundef %n) #0 !dbg !11 {
entry:
  %first = load i32, ptr %initp, align 4
  br label %loop

loop:
  %cur = phi i32 [ %first, %entry ], [ %next32, %loop ]
  %idx = zext i32 %cur to i64
  %gep = getelementptr inbounds i16, ptr @table, i64 %idx, !dbg !12
  %v = load volatile i16, ptr %gep, align 2, !dbg !12
  %next32 = zext i16 %v to i32
  %f1 = mul i32 %next32, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %more = icmp sgt i32 %f8, 5
  br i1 %more, label %loop, label %exit

exit:
  ret i32 %f8
}

; CHECK-LABEL: define i32 @mustexec
; CHECK-NOT: llvm.aarch64.sve.setffr
; CHECK: %chain.copy = load atomic i16, ptr %{{.*}} monotonic, align 2
; CHECK: call void @llvm.prefetch.p0(
; CHECK: load atomic i16, ptr %gep monotonic

; CHECK-LABEL: define i32 @earlyexit
; CHECK: call void @llvm.aarch64.sve.setffr()
; CHECK-NEXT: %[[PG:.*]] = call <vscale x 8 x i1> @llvm.aarch64.sve.ptrue.nxv8i1(i32 1)
; CHECK-NEXT: call <vscale x 8 x i16> @llvm.aarch64.sve.ldnf1.nxv8i16(<vscale x 8 x i1> %[[PG]]
; CHECK: call void @llvm.prefetch.p0(
; CHECK: load atomic i16, ptr %gep monotonic

; CHECK-LABEL: define i32 @volatileload
; CHECK-NOT: call void @llvm.prefetch
; CHECK: ret i32

attributes #0 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chainatomic.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "mustexec", scope: !1, file: !1, line: 1, type: !6, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = distinct !DISubprogram(name: "earlyexit", scope: !1, file: !1, line: 20, type: !6, scopeLine: 20, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!6 = !DISubroutineType(types: !7)
!7 = !{!10}
!10 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 7, column: 12, scope: !4)
!9 = !DILocation(line: 26, column: 12, scope: !5)
!11 = distinct !DISubprogram(name: "volatileload", scope: !1, file: !1, line: 40, type: !6, scopeLine: 40, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 46, column: 12, scope: !11)
