; A pointer chase is where reading ahead pays most and where there is least to
; make it safe: the step that has to be read early is a load of a pointer, at an
; index no iteration has validated, out of a table that arrives as an argument
; and so is no object to clamp inside of. SVE's non-faulting load is what stands
; in for such a read, and it has integer forms only -- so the load that most
; needed it was the one type it would not take.
;
; A pointer is read as the integer of its own width and cast back. What a fault
; answers is zero, which becomes null, and the only thing downstream is
; llvm.prefetch, which does not fault on it.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chase:5:400:10000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -prefetch-use-non-faulting-loads=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"

define i32 @chase(ptr noundef %a, ptr noundef %tbl, i64 noundef %n) #0 !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %iv, !dbg !8
  %i1 = load i64, ptr %a.gep, align 8, !dbg !8
  %t.gep = getelementptr inbounds ptr, ptr %tbl, i64 %i1, !dbg !9
  %p = load ptr, ptr %t.gep, align 8, !dbg !9
  %val = load i32, ptr %p, align 4, !dbg !10
  %add = add nsw i32 %sum, %val, !dbg !10
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @chase(
; CHECK: %[[TG:.*]] = getelementptr ptr, ptr %tbl, i64 %i1.pref
; CHECK-NEXT: call void @llvm.aarch64.sve.setffr()
; CHECK-NEXT: %[[PG:.*]] = call <vscale x 2 x i1> @llvm.aarch64.sve.ptrue.nxv2i1(i32 1)
; CHECK-NEXT: %[[V:.*]] = call <vscale x 2 x i64> @llvm.aarch64.sve.ldnf1.nxv2i64(<vscale x 2 x i1> %[[PG]], ptr %[[TG]])
; CHECK-NEXT: %p.pref = extractelement <vscale x 2 x i64> %[[V]], i64 0
; CHECK-NEXT: %p.pref.ptr = inttoptr i64 %p.pref to ptr
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %p.pref.ptr,

; Without the instruction there is nothing to make the read safe, and the
; candidate is given up as it was before.
; OFF-LABEL: define i32 @chase(
; OFF-NOT: call void @llvm.prefetch.p0(

attributes #0 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chase.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "chase", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
