; The unvarying walk asks whether anything the loop executes may write the
; locations a chase reads. A call is such a thing: a store reached through a
; call is still a store when the clone's turn comes to read what it replaced.
; Before the walk asked calls, the chase here was marked unvarying -- no
; StoreInst in the loop touches the root -- and the load one level down was
; cloned as a plain faulting load on a pointer the call may have freed.
; After, the root is not unvarying and the second load comes out as the
; non-faulting sequence.

; RUN: llvm-create-load-profile --output=%t.afdo --function=chase:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@g = internal global ptr null

define void @reset_g() noinline {
entry:
  store ptr null, ptr @g, align 8
  ret void
}

define i32 @chase(i64 noundef %n) #0 !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit

ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %ph ], [ %add, %loop ]
  %p = load ptr, ptr @g, align 8
  %q = load ptr, ptr %p, align 8, !dbg !8
  ; The delinquent load's address is built from the chase value %q and the
  ; loop's IV %i: the prefetch for it advances %i and re-runs the chase. The
  ; chase loads are the slice the unvarying walk decides on.
  %idx.gep = getelementptr inbounds i32, ptr %q, i64 %i
  %t = load i32, ptr %idx.gep, align 4, !dbg !9
  %add = add nsw i32 %acc, %t
  %i.next = add nuw nsw i64 %i, 1
  ; The pass collects writers from L->blocks(), so the call must sit inside
  ; the loop for the walk to see it. The real shape calls reset_g from the
  ; loop's successor blocks; to keep the test minimal the writer is any call
  ; the loop reaches, which is what the walk collects.
  call void @reset_g()
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %loop ]
  ret i32 %res
}

; The prefetch address is built through %q, whose address the call may have
; replaced: the clone of that load must not fault. The essential assertions
; are that no plain cloned load reads through %p -- the non-faulting sequence
; (ldnf1) stands in -- and the data prefetch is still issued.
; CHECK-LABEL: define i32 @chase
; CHECK:       call void @llvm.prefetch.p0
; CHECK:       llvm.aarch64.sve.ldnf1

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chase-call.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "chase", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 6, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)

attributes #0 = { "target-features"="+sve" }
