; A callee was refused whenever its address slice reached an alloca, on the
; grounds that a copy of the alloca in the caller is a different stack slot and
; holds nothing. That is true of the alloca, but the loads reading it are not
; the same thing: what they return is a value the callee itself stored there a
; few instructions earlier, and where the store can be found the load stands
; for that value exactly. Forwarding it keeps the slot and the addressing over
; it out of the slice, and what is left is the address the callee would have
; computed had SROA reached it.
;
; The allocas that survive to the backend are the ones SROA could not promote,
; which in C++ means aggregate temporaries -- an iterator, a small string --
; whose address escapes somewhere. probe is that shape: a two-field iterator
; built on the stack, read back, and only then handed to a function that keeps
; it. In a build of one service this was the largest single reason a callee was
; refused, 1700 of them.
;
; probe_clobbered is the case that has to stay refused: the escaping call comes
; between the store and the load, so the callee's own value is no longer what
; the slot is known to hold.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe:6:400:10000 \
; RUN:     --function=probe_clobbered:6:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.iter = type { ptr, i64 }
%struct.item = type { i64, i64 }

declare void @observe(ptr)

define i64 @probe(ptr noundef %table, i64 noundef %hv) noinline !dbg !10 {
entry:
  %it = alloca %struct.iter, align 8
  %base.f = getelementptr inbounds %struct.iter, ptr %it, i64 0, i32 0, !dbg !11
  store ptr %table, ptr %base.f, align 8, !dbg !11
  %idx.f = getelementptr inbounds %struct.iter, ptr %it, i64 0, i32 1, !dbg !11
  store i64 %hv, ptr %idx.f, align 8, !dbg !11
  %base = load ptr, ptr %base.f, align 8, !dbg !12
  %idx = load i64, ptr %idx.f, align 8, !dbg !12
  %addr = getelementptr inbounds %struct.item, ptr %base, i64 %idx, !dbg !13
  %result = load i64, ptr %addr, align 8, !dbg !13
  call void @observe(ptr %it), !dbg !13
  ret i64 %result
}

define i64 @probe_clobbered(ptr noundef %table, i64 noundef %hv) noinline !dbg !20 {
entry:
  %it = alloca %struct.iter, align 8
  %base.f = getelementptr inbounds %struct.iter, ptr %it, i64 0, i32 0, !dbg !21
  store ptr %table, ptr %base.f, align 8, !dbg !21
  %idx.f = getelementptr inbounds %struct.iter, ptr %it, i64 0, i32 1, !dbg !21
  store i64 %hv, ptr %idx.f, align 8, !dbg !21
  call void @observe(ptr %it), !dbg !22
  %base = load ptr, ptr %base.f, align 8, !dbg !22
  %idx = load i64, ptr %idx.f, align 8, !dbg !22
  %addr = getelementptr inbounds %struct.item, ptr %base, i64 %idx, !dbg !23
  %result = load i64, ptr %addr, align 8, !dbg !23
  ret i64 %result
}

define i64 @query(ptr noundef %table, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i64 @probe(ptr %table, i64 %i), !dbg !8
  %add = add nsw i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

define i64 @query_clobbered(ptr noundef %table, i64 noundef %n) !dbg !30 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i64 @probe_clobbered(ptr %table, i64 %i), !dbg !31
  %add = add nsw i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; The slot and everything addressing it are gone; what is cloned is the one
; getelementptr, on the clamped advance of the caller's index.
; CHECK-LABEL: define i64 @query
; CHECK-NOT: alloca
; CHECK: %safe_iv = select i1 %bound_check
; CHECK: %[[GEP:.*]] = getelementptr %struct.item, ptr %table, i64 %safe_iv
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]]

; CHECK-LABEL: define i64 @query_clobbered
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "iter.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 43, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 3, column: 12, scope: !10)
!12 = !DILocation(line: 5, column: 12, scope: !10)
!13 = !DILocation(line: 7, column: 12, scope: !10)
!20 = distinct !DISubprogram(name: "probe_clobbered", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DILocation(line: 22, column: 12, scope: !20)
!22 = !DILocation(line: 24, column: 12, scope: !20)
!23 = !DILocation(line: 26, column: 12, scope: !20)
!30 = distinct !DISubprogram(name: "query_clobbered", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!31 = !DILocation(line: 63, column: 12, scope: !30)
