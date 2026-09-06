; The hint belongs to the load a prefetch covers, not to the loop it sits in.
; In b[a[i]] the two loads want opposite answers: one line of a[] serves many
; iterations, so it is read again while it is still there, while b[] is indexed
; by a value with no locality and is read from memory each time. Deciding per
; loop would have to be wrong about one of them.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=gather:3:400:10000:600:0/0/10000/0/0 \
; RUN:     --function=gather:4:400:10000:600:0/0/0/10000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target triple = "aarch64-unknown-linux-gnu"

define i64 @gather(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %ag = getelementptr inbounds i64, ptr %a, i64 %i, !dbg !8
  %idx = load i64, ptr %ag, align 8, !dbg !8
  %bg = getelementptr inbounds i64, ptr %b, i64 %idx, !dbg !9
  %v = load i64, ptr %bg, align 8, !dbg !9
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; The data prefetch reaches b[] through the ring buffer and is told to drop the
; line; the index prefetch walks a[] affinely and is told to keep it.
; CHECK-LABEL: define i64 @gather
; CHECK: call void @llvm.prefetch.p0(ptr %bg.rb, i32 0, i32 0, i32 1)
; CHECK: call void @llvm.prefetch.p0(ptr %scevgep, i32 0, i32 3, i32 1)

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "gather.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "gather", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
