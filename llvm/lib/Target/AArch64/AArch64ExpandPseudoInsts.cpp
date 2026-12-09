//===- AArch64ExpandPseudoInsts.cpp - Expand pseudo instructions ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains a pass that expands pseudo instructions into target
// instructions to allow proper scheduling and other late optimizations.  This
// pass should be run after register allocation but before the post-regalloc
// scheduling pass.
//
//===----------------------------------------------------------------------===//

#include "AArch64ExpandImm.h"
#include "AArch64InstrInfo.h"
#include "AArch64MachineFunctionInfo.h"
#include "AArch64Subtarget.h"
#include "MCTargetDesc/AArch64AddressingModes.h"
#include "Utils/AArch64BaseInfo.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineConstantPool.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineOperand.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/DebugLoc.h"
#include "llvm/MC/MCInstrDesc.h"
#include "llvm/Pass.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/TargetParser/Triple.h"
#include <cassert>
#include <cstdint>
#include <iterator>

using namespace llvm;

#define AARCH64_EXPAND_PSEUDO_NAME "AArch64 pseudo instruction expansion pass"

static cl::opt<bool> TransformMovToMovprfx(
    "aarch64-sve-transform-mov-to-movprfx", cl::init(true), cl::Hidden,
    cl::desc("Enable the transform from mov to movprfx when the use of mov is "
             "destructive instruction."));

static cl::opt<unsigned>
    TraversalInstThreshold("aarch64-traversal-inst-threshold", cl::Hidden,
                           cl::init(26),
                           cl::desc("The maximum number of instructions "
                                    "traversed after the move instruction"));
static cl::opt<bool>
    GenMovprfxOrMovForUnary("aarch64-movprfx-or-mov-for-unary", cl::Hidden,
                            cl::init(true),
                            cl::desc("Generate movprfx or mov for unary inst"));

static cl::opt<bool> GenMovForLongLatencyInst(
    "aarch64-mov-for-long-latency-inst", cl::Hidden, cl::init(true),
    cl::desc("Generate mov for long latency instructions like fsqrt."));

// List of SVE destructive instructions that are considered to have a long
// latency on the target microarchitectures. For these instructions we prefer
// to emit a plain MOV (ORR_ZZZ) rather than a MOVPRFX so that the destructive
// instruction can be scheduled independently from the prefix move.
// The array MUST be kept sorted in ascending opcode order because
// isInSpecificInstOpcList performs a binary search via llvm::lower_bound.
static const unsigned LongLatencyInstOpcode[] = {
    AArch64::FSQRT_ZPmZ_D,
    AArch64::FSQRT_ZPmZ_H,
    AArch64::FSQRT_ZPmZ_S,
};

namespace {

class AArch64ExpandPseudo : public MachineFunctionPass {
public:
  const AArch64InstrInfo *TII;

  static char ID;

  AArch64ExpandPseudo() : MachineFunctionPass(ID) {}

  bool runOnMachineFunction(MachineFunction &Fn) override;

  StringRef getPassName() const override { return AARCH64_EXPAND_PSEUDO_NAME; }

private:
  bool expandMBB(MachineBasicBlock &MBB);
  bool expandMI(MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
                MachineBasicBlock::iterator &NextMBBI);
  bool expandMI(MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
                MachineBasicBlock::iterator &NextMBBI,
                SmallPtrSet<MachineInstr *, 16> &RemoveMIs);
  bool optimizeMI(MachineInstr &MI, MachineInstr &DefUseMI,
                  MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
                  MachineBasicBlock::iterator DefUseMBBI,
                  SmallPtrSet<MachineInstr *, 16> &RemoveMIs, bool IsMoveOrr);
  bool isInSpecificInstOpcList(const ArrayRef<unsigned> &SpecificInstOpcList,
                               unsigned UseOpcode);
  bool expandMultiVecPseudo(MachineBasicBlock &MBB,
                            MachineBasicBlock::iterator MBBI,
                            TargetRegisterClass ContiguousClass,
                            TargetRegisterClass StridedClass,
                            unsigned ContiguousOpc, unsigned StridedOpc);
  bool expandFormTuplePseudo(MachineBasicBlock &MBB,
                             MachineBasicBlock::iterator MBBI,
                             MachineBasicBlock::iterator &NextMBBI,
                             unsigned Size);
  bool expandMOVImm(MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
                    unsigned BitSize);

  bool expand_DestructiveOp(MachineInstr &MI, MachineBasicBlock &MBB,
                            MachineBasicBlock::iterator MBBI);
  bool expandCMP_SWAP(MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
                      unsigned LdarOp, unsigned StlrOp, unsigned CmpOp,
                      unsigned ExtendImm, unsigned ZeroReg,
                      MachineBasicBlock::iterator &NextMBBI);
  bool expandCMP_SWAP_128(MachineBasicBlock &MBB,
                          MachineBasicBlock::iterator MBBI,
                          MachineBasicBlock::iterator &NextMBBI);
  bool expandSetTagLoop(MachineBasicBlock &MBB,
                        MachineBasicBlock::iterator MBBI,
                        MachineBasicBlock::iterator &NextMBBI);
  bool expandSVESpillFill(MachineBasicBlock &MBB,
                          MachineBasicBlock::iterator MBBI, unsigned Opc,
                          unsigned N);
  bool expandCALL_RVMARKER(MachineBasicBlock &MBB,
                           MachineBasicBlock::iterator MBBI);
  bool expandCALL_BTI(MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI);
  bool expandStoreSwiftAsyncContext(MachineBasicBlock &MBB,
                                    MachineBasicBlock::iterator MBBI);
  MachineBasicBlock *expandRestoreZA(MachineBasicBlock &MBB,
                                     MachineBasicBlock::iterator MBBI);
  MachineBasicBlock *expandCondSMToggle(MachineBasicBlock &MBB,
                                        MachineBasicBlock::iterator MBBI);
};

} // end anonymous namespace

char AArch64ExpandPseudo::ID = 0;

INITIALIZE_PASS(AArch64ExpandPseudo, "aarch64-expand-pseudo",
                AARCH64_EXPAND_PSEUDO_NAME, false, false)

/// Transfer implicit operands on the pseudo instruction to the
/// instructions created from the expansion.
static void transferImpOps(MachineInstr &OldMI, MachineInstrBuilder &UseMI,
                           MachineInstrBuilder &DefMI) {
  const MCInstrDesc &Desc = OldMI.getDesc();
  for (const MachineOperand &MO :
       llvm::drop_begin(OldMI.operands(), Desc.getNumOperands())) {
    assert(MO.isReg() && MO.getReg());
    if (MO.isUse())
      UseMI.add(MO);
    else
      DefMI.add(MO);
  }
}

/// Expand a MOVi32imm or MOVi64imm pseudo instruction to one or more
/// real move-immediate instructions to synthesize the immediate.
bool AArch64ExpandPseudo::expandMOVImm(MachineBasicBlock &MBB,
                                       MachineBasicBlock::iterator MBBI,
                                       unsigned BitSize) {
  MachineInstr &MI = *MBBI;
  Register DstReg = MI.getOperand(0).getReg();
  uint64_t RenamableState =
      MI.getOperand(0).isRenamable() ? RegState::Renamable : 0;
  uint64_t Imm = MI.getOperand(1).getImm();

  if (DstReg == AArch64::XZR || DstReg == AArch64::WZR) {
    // Useless def, and we don't want to risk creating an invalid ORR (which
    // would really write to sp).
    MI.eraseFromParent();
    return true;
  }

  SmallVector<AArch64_IMM::ImmInsnModel, 4> Insn;
  AArch64_IMM::expandMOVImm(Imm, BitSize, Insn);
  assert(Insn.size() != 0);

  SmallVector<MachineInstrBuilder, 4> MIBS;
  for (auto I = Insn.begin(), E = Insn.end(); I != E; ++I) {
    bool LastItem = std::next(I) == E;
    switch (I->Opcode)
    {
    default: llvm_unreachable("unhandled!"); break;

    case AArch64::ORRWri:
    case AArch64::ORRXri:
      if (I->Op1 == 0) {
        MIBS.push_back(BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(I->Opcode))
                           .add(MI.getOperand(0))
                           .addReg(BitSize == 32 ? AArch64::WZR : AArch64::XZR)
                           .addImm(I->Op2));
      } else {
        Register DstReg = MI.getOperand(0).getReg();
        bool DstIsDead = MI.getOperand(0).isDead();
        MIBS.push_back(
            BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(I->Opcode))
                .addReg(DstReg, RegState::Define |
                                    getDeadRegState(DstIsDead && LastItem) |
                                    RenamableState)
                .addReg(DstReg)
                .addImm(I->Op2));
      }
      break;
    case AArch64::ORRWrs:
    case AArch64::ORRXrs: {
      Register DstReg = MI.getOperand(0).getReg();
      bool DstIsDead = MI.getOperand(0).isDead();
      MIBS.push_back(
          BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(I->Opcode))
              .addReg(DstReg, RegState::Define |
                                  getDeadRegState(DstIsDead && LastItem) |
                                  RenamableState)
              .addReg(DstReg)
              .addReg(DstReg)
              .addImm(I->Op2));
    } break;
    case AArch64::ANDXri:
    case AArch64::EORXri:
      if (I->Op1 == 0) {
        MIBS.push_back(BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(I->Opcode))
                           .add(MI.getOperand(0))
                           .addReg(BitSize == 32 ? AArch64::WZR : AArch64::XZR)
                           .addImm(I->Op2));
      } else {
        Register DstReg = MI.getOperand(0).getReg();
        bool DstIsDead = MI.getOperand(0).isDead();
        MIBS.push_back(
            BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(I->Opcode))
                .addReg(DstReg, RegState::Define |
                                    getDeadRegState(DstIsDead && LastItem) |
                                    RenamableState)
                .addReg(DstReg)
                .addImm(I->Op2));
      }
      break;
    case AArch64::MOVNWi:
    case AArch64::MOVNXi:
    case AArch64::MOVZWi:
    case AArch64::MOVZXi: {
      bool DstIsDead = MI.getOperand(0).isDead();
      MIBS.push_back(BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(I->Opcode))
        .addReg(DstReg, RegState::Define |
                getDeadRegState(DstIsDead && LastItem) |
                RenamableState)
        .addImm(I->Op1)
        .addImm(I->Op2));
      } break;
    case AArch64::MOVKWi:
    case AArch64::MOVKXi: {
      Register DstReg = MI.getOperand(0).getReg();
      bool DstIsDead = MI.getOperand(0).isDead();
      MIBS.push_back(BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(I->Opcode))
        .addReg(DstReg,
                RegState::Define |
                getDeadRegState(DstIsDead && LastItem) |
                RenamableState)
        .addReg(DstReg)
        .addImm(I->Op1)
        .addImm(I->Op2));
      } break;
    }
  }
  transferImpOps(MI, MIBS.front(), MIBS.back());
  MI.eraseFromParent();
  return true;
}

bool AArch64ExpandPseudo::expandCMP_SWAP(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI, unsigned LdarOp,
    unsigned StlrOp, unsigned CmpOp, unsigned ExtendImm, unsigned ZeroReg,
    MachineBasicBlock::iterator &NextMBBI) {
  MachineInstr &MI = *MBBI;
  MIMetadata MIMD(MI);
  const MachineOperand &Dest = MI.getOperand(0);
  Register StatusReg = MI.getOperand(1).getReg();
  bool StatusDead = MI.getOperand(1).isDead();
  // Duplicating undef operands into 2 instructions does not guarantee the same
  // value on both; However undef should be replaced by xzr anyway.
  assert(!MI.getOperand(2).isUndef() && "cannot handle undef");
  Register AddrReg = MI.getOperand(2).getReg();
  Register DesiredReg = MI.getOperand(3).getReg();
  Register NewReg = MI.getOperand(4).getReg();

  MachineFunction *MF = MBB.getParent();
  auto LoadCmpBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());
  auto StoreBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());
  auto DoneBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());

  MF->insert(++MBB.getIterator(), LoadCmpBB);
  MF->insert(++LoadCmpBB->getIterator(), StoreBB);
  MF->insert(++StoreBB->getIterator(), DoneBB);

  // .Lloadcmp:
  //     mov wStatus, 0
  //     ldaxr xDest, [xAddr]
  //     cmp xDest, xDesired
  //     b.ne .Ldone
  if (!StatusDead)
    BuildMI(LoadCmpBB, MIMD, TII->get(AArch64::MOVZWi), StatusReg)
      .addImm(0).addImm(0);
  BuildMI(LoadCmpBB, MIMD, TII->get(LdarOp), Dest.getReg())
      .addReg(AddrReg);
  BuildMI(LoadCmpBB, MIMD, TII->get(CmpOp), ZeroReg)
      .addReg(Dest.getReg(), getKillRegState(Dest.isDead()))
      .addReg(DesiredReg)
      .addImm(ExtendImm);
  BuildMI(LoadCmpBB, MIMD, TII->get(AArch64::Bcc))
      .addImm(AArch64CC::NE)
      .addMBB(DoneBB)
      .addReg(AArch64::NZCV, RegState::Implicit | RegState::Kill);
  LoadCmpBB->addSuccessor(DoneBB);
  LoadCmpBB->addSuccessor(StoreBB);

  // .Lstore:
  //     stlxr wStatus, xNew, [xAddr]
  //     cbnz wStatus, .Lloadcmp
  BuildMI(StoreBB, MIMD, TII->get(StlrOp), StatusReg)
      .addReg(NewReg)
      .addReg(AddrReg);
  BuildMI(StoreBB, MIMD, TII->get(AArch64::CBNZW))
      .addReg(StatusReg, getKillRegState(StatusDead))
      .addMBB(LoadCmpBB);
  StoreBB->addSuccessor(LoadCmpBB);
  StoreBB->addSuccessor(DoneBB);

  DoneBB->splice(DoneBB->end(), &MBB, MI, MBB.end());
  DoneBB->transferSuccessors(&MBB);

  MBB.addSuccessor(LoadCmpBB);

  NextMBBI = MBB.end();
  MI.eraseFromParent();

  // Recompute livein lists.
  LivePhysRegs LiveRegs;
  computeAndAddLiveIns(LiveRegs, *DoneBB);
  computeAndAddLiveIns(LiveRegs, *StoreBB);
  computeAndAddLiveIns(LiveRegs, *LoadCmpBB);
  // Do an extra pass around the loop to get loop carried registers right.
  StoreBB->clearLiveIns();
  computeAndAddLiveIns(LiveRegs, *StoreBB);
  LoadCmpBB->clearLiveIns();
  computeAndAddLiveIns(LiveRegs, *LoadCmpBB);

  return true;
}

bool AArch64ExpandPseudo::expandCMP_SWAP_128(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
    MachineBasicBlock::iterator &NextMBBI) {
  MachineInstr &MI = *MBBI;
  MIMetadata MIMD(MI);
  MachineOperand &DestLo = MI.getOperand(0);
  MachineOperand &DestHi = MI.getOperand(1);
  Register StatusReg = MI.getOperand(2).getReg();
  bool StatusDead = MI.getOperand(2).isDead();
  // Duplicating undef operands into 2 instructions does not guarantee the same
  // value on both; However undef should be replaced by xzr anyway.
  assert(!MI.getOperand(3).isUndef() && "cannot handle undef");
  Register AddrReg = MI.getOperand(3).getReg();
  Register DesiredLoReg = MI.getOperand(4).getReg();
  Register DesiredHiReg = MI.getOperand(5).getReg();
  Register NewLoReg = MI.getOperand(6).getReg();
  Register NewHiReg = MI.getOperand(7).getReg();

  unsigned LdxpOp, StxpOp;

  switch (MI.getOpcode()) {
  case AArch64::CMP_SWAP_128_MONOTONIC:
    LdxpOp = AArch64::LDXPX;
    StxpOp = AArch64::STXPX;
    break;
  case AArch64::CMP_SWAP_128_RELEASE:
    LdxpOp = AArch64::LDXPX;
    StxpOp = AArch64::STLXPX;
    break;
  case AArch64::CMP_SWAP_128_ACQUIRE:
    LdxpOp = AArch64::LDAXPX;
    StxpOp = AArch64::STXPX;
    break;
  case AArch64::CMP_SWAP_128:
    LdxpOp = AArch64::LDAXPX;
    StxpOp = AArch64::STLXPX;
    break;
  default:
    llvm_unreachable("Unexpected opcode");
  }

  MachineFunction *MF = MBB.getParent();
  auto LoadCmpBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());
  auto StoreBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());
  auto FailBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());
  auto DoneBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());

  MF->insert(++MBB.getIterator(), LoadCmpBB);
  MF->insert(++LoadCmpBB->getIterator(), StoreBB);
  MF->insert(++StoreBB->getIterator(), FailBB);
  MF->insert(++FailBB->getIterator(), DoneBB);

  // .Lloadcmp:
  //     ldaxp xDestLo, xDestHi, [xAddr]
  //     cmp xDestLo, xDesiredLo
  //     sbcs xDestHi, xDesiredHi
  //     b.ne .Ldone
  BuildMI(LoadCmpBB, MIMD, TII->get(LdxpOp))
      .addReg(DestLo.getReg(), RegState::Define)
      .addReg(DestHi.getReg(), RegState::Define)
      .addReg(AddrReg);
  BuildMI(LoadCmpBB, MIMD, TII->get(AArch64::SUBSXrs), AArch64::XZR)
      .addReg(DestLo.getReg(), getKillRegState(DestLo.isDead()))
      .addReg(DesiredLoReg)
      .addImm(0);
  BuildMI(LoadCmpBB, MIMD, TII->get(AArch64::CSINCWr), StatusReg)
    .addUse(AArch64::WZR)
    .addUse(AArch64::WZR)
    .addImm(AArch64CC::EQ);
  BuildMI(LoadCmpBB, MIMD, TII->get(AArch64::SUBSXrs), AArch64::XZR)
      .addReg(DestHi.getReg(), getKillRegState(DestHi.isDead()))
      .addReg(DesiredHiReg)
      .addImm(0);
  BuildMI(LoadCmpBB, MIMD, TII->get(AArch64::CSINCWr), StatusReg)
      .addUse(StatusReg, RegState::Kill)
      .addUse(StatusReg, RegState::Kill)
      .addImm(AArch64CC::EQ);
  BuildMI(LoadCmpBB, MIMD, TII->get(AArch64::CBNZW))
      .addUse(StatusReg, getKillRegState(StatusDead))
      .addMBB(FailBB);
  LoadCmpBB->addSuccessor(FailBB);
  LoadCmpBB->addSuccessor(StoreBB);

  // .Lstore:
  //     stlxp wStatus, xNewLo, xNewHi, [xAddr]
  //     cbnz wStatus, .Lloadcmp
  BuildMI(StoreBB, MIMD, TII->get(StxpOp), StatusReg)
      .addReg(NewLoReg)
      .addReg(NewHiReg)
      .addReg(AddrReg);
  BuildMI(StoreBB, MIMD, TII->get(AArch64::CBNZW))
      .addReg(StatusReg, getKillRegState(StatusDead))
      .addMBB(LoadCmpBB);
  BuildMI(StoreBB, MIMD, TII->get(AArch64::B)).addMBB(DoneBB);
  StoreBB->addSuccessor(LoadCmpBB);
  StoreBB->addSuccessor(DoneBB);

  // .Lfail:
  //     stlxp wStatus, xDestLo, xDestHi, [xAddr]
  //     cbnz wStatus, .Lloadcmp
  BuildMI(FailBB, MIMD, TII->get(StxpOp), StatusReg)
      .addReg(DestLo.getReg())
      .addReg(DestHi.getReg())
      .addReg(AddrReg);
  BuildMI(FailBB, MIMD, TII->get(AArch64::CBNZW))
      .addReg(StatusReg, getKillRegState(StatusDead))
      .addMBB(LoadCmpBB);
  FailBB->addSuccessor(LoadCmpBB);
  FailBB->addSuccessor(DoneBB);

  DoneBB->splice(DoneBB->end(), &MBB, MI, MBB.end());
  DoneBB->transferSuccessors(&MBB);

  MBB.addSuccessor(LoadCmpBB);

  NextMBBI = MBB.end();
  MI.eraseFromParent();

  // Recompute liveness bottom up.
  LivePhysRegs LiveRegs;
  computeAndAddLiveIns(LiveRegs, *DoneBB);
  computeAndAddLiveIns(LiveRegs, *FailBB);
  computeAndAddLiveIns(LiveRegs, *StoreBB);
  computeAndAddLiveIns(LiveRegs, *LoadCmpBB);

  // Do an extra pass in the loop to get the loop carried dependencies right.
  FailBB->clearLiveIns();
  computeAndAddLiveIns(LiveRegs, *FailBB);
  StoreBB->clearLiveIns();
  computeAndAddLiveIns(LiveRegs, *StoreBB);
  LoadCmpBB->clearLiveIns();
  computeAndAddLiveIns(LiveRegs, *LoadCmpBB);

  return true;
}

/// \brief Expand Pseudos to Instructions with destructive operands.
///
/// This mechanism uses MOVPRFX instructions for zeroing the false lanes
/// or for fixing relaxed register allocation conditions to comply with
/// the instructions register constraints. The latter case may be cheaper
/// than setting the register constraints in the register allocator,
/// since that will insert regular MOV instructions rather than MOVPRFX.
///
/// Example (after register allocation):
///
///   FSUB_ZPZZ_ZERO_B Z0, Pg, Z1, Z0
///
/// * The Pseudo FSUB_ZPZZ_ZERO_B maps to FSUB_ZPmZ_B.
/// * We cannot map directly to FSUB_ZPmZ_B because the register
///   constraints of the instruction are not met.
/// * Also the _ZERO specifies the false lanes need to be zeroed.
///
/// We first try to see if the destructive operand == result operand,
/// if not, we try to swap the operands, e.g.
///
///   FSUB_ZPmZ_B  Z0, Pg/m, Z0, Z1
///
/// But because FSUB_ZPmZ is not commutative, this is semantically
/// different, so we need a reverse instruction:
///
///   FSUBR_ZPmZ_B  Z0, Pg/m, Z0, Z1
///
/// Then we implement the zeroing of the false lanes of Z0 by adding
/// a zeroing MOVPRFX instruction:
///
///   MOVPRFX_ZPzZ_B Z0, Pg/z, Z0
///   FSUBR_ZPmZ_B   Z0, Pg/m, Z0, Z1
///
/// Note that this can only be done for _ZERO or _UNDEF variants where
/// we can guarantee the false lanes to be zeroed (by implementing this)
/// or that they are undef (don't care / not used), otherwise the
/// swapping of operands is illegal because the operation is not
/// (or cannot be emulated to be) fully commutative.
bool AArch64ExpandPseudo::expand_DestructiveOp(
                            MachineInstr &MI,
                            MachineBasicBlock &MBB,
                            MachineBasicBlock::iterator MBBI) {
  unsigned Opcode = AArch64::getSVEPseudoMap(MI.getOpcode());
  uint64_t DType = TII->get(Opcode).TSFlags & AArch64::DestructiveInstTypeMask;
  uint64_t FalseLanes = MI.getDesc().TSFlags & AArch64::FalseLanesMask;
  bool FalseZero = FalseLanes == AArch64::FalseLanesZero;
  Register DstReg = MI.getOperand(0).getReg();
  bool DstIsDead = MI.getOperand(0).isDead();
  bool UseRev = false;
  // Whether the destructive instruction's tied pass-through operand (op1)
  // should be marked undef. Only set when no movprfx/mov is emitted and the
  // original pass-through value is undef/don't-care (see the suppressed-prefix
  // branch below), so that the MachineVerifier does not flag op1=DstReg as an
  // undefined physical register.
  bool DOPUndef = false;
  unsigned PredIdx, DOPIdx, SrcIdx, Src2Idx;

  switch (DType) {
  case AArch64::DestructiveBinaryComm:
  case AArch64::DestructiveBinaryCommWithRev:
    if (DstReg == MI.getOperand(3).getReg()) {
      // FSUB Zd, Pg, Zs1, Zd  ==> FSUBR   Zd, Pg/m, Zd, Zs1
      std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(1, 3, 2);
      UseRev = true;
      break;
    }
    [[fallthrough]];
  case AArch64::DestructiveBinary:
  case AArch64::DestructiveBinaryImm:
    std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(1, 2, 3);
    break;
  case AArch64::DestructiveUnaryPassthru:
    std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(2, 3, 3);
    break;
  case AArch64::DestructiveTernaryCommWithRev:
    std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 2, 3, 4);
    if (DstReg == MI.getOperand(3).getReg()) {
      // FMLA Zd, Pg, Za, Zd, Zm ==> FMAD Zdn, Pg, Zm, Za
      std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 3, 4, 2);
      UseRev = true;
    } else if (DstReg == MI.getOperand(4).getReg()) {
      // FMLA Zd, Pg, Za, Zm, Zd ==> FMAD Zdn, Pg, Zm, Za
      std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 4, 3, 2);
      UseRev = true;
    }
    break;
  default:
    llvm_unreachable("Unsupported Destructive Operand type");
  }

  // MOVPRFX can only be used if the destination operand
  // is the destructive operand, not as any other operand,
  // so the Destructive Operand must be unique.
  bool DOPRegIsUnique = false;
  // Whether to emit a movprfx (or mov) before the destructive instruction.
  // For DestructiveUnaryPassthru this is controlled by the
  // -aarch64-movprfx-or-mov-for-unary flag.
  bool ShouldGenMovprfxOrMov = true;
  // Long-latency instructions (e.g. fsqrt) benefit from a plain MOV (which
  // can be scheduled independently) instead of a MOVPRFX (which is bundled
  // with the destructive instruction and forces a dependency).
  bool IsLongLatencyInst =
      isInSpecificInstOpcList(LongLatencyInstOpcode, Opcode);
  // The long-latency MOV (instead of MOVPRFX) optimisation is a
  // microarchitectural trade-off that only benefits hip12-style cores where
  // an independent MOV lets the destructive instruction schedule away from
  // the prefix. On every other CPU the default MOVPRFX form is at least as
  // good, and switching FSQRT-like instructions to a plain MOV changes
  // codegen for all CPUs. Gate the branch on hip12 so non-hip12 CPUs keep
  // their original MOVPRFX codegen.
  bool IsHip12 = MBB.getParent()->getSubtarget().getCPU() == "hip12";
  switch (DType) {
  case AArch64::DestructiveBinary:
    DOPRegIsUnique = DstReg != MI.getOperand(SrcIdx).getReg();
    break;
  case AArch64::DestructiveBinaryComm:
  case AArch64::DestructiveBinaryCommWithRev:
    DOPRegIsUnique =
      DstReg != MI.getOperand(DOPIdx).getReg() ||
      MI.getOperand(DOPIdx).getReg() != MI.getOperand(SrcIdx).getReg();
    break;
  case AArch64::DestructiveUnaryPassthru:
    ShouldGenMovprfxOrMov = GenMovprfxOrMovForUnary;
    [[fallthrough]];
  case AArch64::DestructiveBinaryImm:
    DOPRegIsUnique = true;
    break;
  case AArch64::DestructiveTernaryCommWithRev:
    DOPRegIsUnique =
        DstReg != MI.getOperand(DOPIdx).getReg() ||
        (MI.getOperand(DOPIdx).getReg() != MI.getOperand(SrcIdx).getReg() &&
         MI.getOperand(DOPIdx).getReg() != MI.getOperand(Src2Idx).getReg());
    break;
  }

  // Resolve the reverse opcode
  if (UseRev) {
    int NewOpcode;
    // e.g. DIV -> DIVR
    if ((NewOpcode = AArch64::getSVERevInstr(Opcode)) != -1)
      Opcode = NewOpcode;
    // e.g. DIVR -> DIV
    else if ((NewOpcode = AArch64::getSVENonRevInstr(Opcode)) != -1)
      Opcode = NewOpcode;
  }

  // Get the right MOVPRFX
  uint64_t ElementSize = TII->getElementSizeForOpcode(Opcode);
  unsigned MovPrfx, LSLZero, MovPrfxZero;
  switch (ElementSize) {
  case AArch64::ElementSizeNone:
  case AArch64::ElementSizeB:
    MovPrfx = AArch64::MOVPRFX_ZZ;
    LSLZero = AArch64::LSL_ZPmI_B;
    MovPrfxZero = AArch64::MOVPRFX_ZPzZ_B;
    break;
  case AArch64::ElementSizeH:
    MovPrfx = AArch64::MOVPRFX_ZZ;
    LSLZero = AArch64::LSL_ZPmI_H;
    MovPrfxZero = AArch64::MOVPRFX_ZPzZ_H;
    break;
  case AArch64::ElementSizeS:
    MovPrfx = AArch64::MOVPRFX_ZZ;
    LSLZero = AArch64::LSL_ZPmI_S;
    MovPrfxZero = AArch64::MOVPRFX_ZPzZ_S;
    break;
  case AArch64::ElementSizeD:
    MovPrfx = AArch64::MOVPRFX_ZZ;
    LSLZero = AArch64::LSL_ZPmI_D;
    MovPrfxZero = AArch64::MOVPRFX_ZPzZ_D;
    break;
  default:
    llvm_unreachable("Unsupported ElementSize");
  }

  //
  // Create the destructive operation (if required)
  //
  MachineInstrBuilder PRFX, DOP;
  if (FalseZero) {
    // If we cannot prefix the requested instruction we'll instead emit a
    // prefixed_zeroing_mov for DestructiveBinary.
    assert((DOPRegIsUnique || DType == AArch64::DestructiveBinary ||
            DType == AArch64::DestructiveBinaryComm ||
            DType == AArch64::DestructiveBinaryCommWithRev) &&
           "The destructive operand should be unique");
    assert(ElementSize != AArch64::ElementSizeNone &&
           "This instruction is unpredicated");

    // Merge source operand into destination register
    PRFX = BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(MovPrfxZero))
               .addReg(DstReg, RegState::Define)
               .addReg(MI.getOperand(PredIdx).getReg())
               .addReg(MI.getOperand(DOPIdx).getReg());

    // After the movprfx, the destructive operand is same as Dst
    DOPIdx = 0;

    // Create the additional LSL to zero the lanes when the DstReg is not
    // unique. Zeros the lanes in z0 that aren't active in p0 with sequence
    // movprfx z0.b, p0/z, z0.b; lsl z0.b, p0/m, z0.b, #0;
    if ((DType == AArch64::DestructiveBinary ||
         DType == AArch64::DestructiveBinaryComm ||
         DType == AArch64::DestructiveBinaryCommWithRev) &&
        !DOPRegIsUnique) {
      BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(LSLZero))
          .addReg(DstReg, RegState::Define)
          .add(MI.getOperand(PredIdx))
          .addReg(DstReg)
          .addImm(0);
    }
  } else if (ShouldGenMovprfxOrMov && GenMovForLongLatencyInst &&
             IsLongLatencyInst && IsHip12 &&
             DstReg != MI.getOperand(DOPIdx).getReg()) {
    // For long-latency instructions, emit a plain MOV (ORR_ZZZ) instead of a
    // MOVPRFX. The MOV is intentionally NOT bundled with the destructive
    // instruction (the PRFX.getInstr()->getOpcode() != ORR_ZZZ check below
    // skips the finalizeBundle/transferImpOps step) so that the scheduler is
    // free to move the destructive instruction independently of the move.
    PRFX = BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ORR_ZZZ))
               .addReg(DstReg, RegState::Define)
               .addReg(MI.getOperand(DOPIdx).getReg())
               .addReg(MI.getOperand(DOPIdx).getReg());
    DOPIdx = 0;
  } else if (DstReg != MI.getOperand(DOPIdx).getReg() &&
             ShouldGenMovprfxOrMov) {
    assert(DOPRegIsUnique && "The destructive operand should be unique");
    PRFX = BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(MovPrfx))
               .addReg(DstReg, RegState::Define)
               .addReg(MI.getOperand(DOPIdx).getReg());
    DOPIdx = 0;
  } else if (!ShouldGenMovprfxOrMov &&
             DstReg != MI.getOperand(DOPIdx).getReg()) {
    // No movprfx/mov is emitted (e.g. -aarch64-movprfx-or-mov-for-unary=false),
    // so the destructive instruction must use DstReg itself as the tied
    // pass-through operand to honour the real instruction's `$Zd = $_Zd`
    // constraint; otherwise op1 would be the original pass-through register
    // (DOPIdx != 0) and differ from op0=DstReg, which the MachineVerifier
    // rejects as "Tied physical registers must match". This branch is only
    // reached for DestructiveUnaryPassthru (the only DType that clears
    // ShouldGenMovprfxOrMov); its pseudo is the _UNDEF variant whose
    // pass-through operand (operand 1) is undef, so reusing DstReg (whose old
    // value is a don't-care for the inactive lanes) leaves the assembly output
    // unchanged. Propagate that undef-ness onto op1 so -verify-machineinstrs
    // does not flag DstReg as an undefined physical register.
    DOPIdx = 0;
    DOPUndef = MI.getNumOperands() > 1 && MI.getOperand(1).isUndef();
  }

  //
  // Create the destructive operation
  //
  DOP = BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(Opcode))
    .addReg(DstReg, RegState::Define | getDeadRegState(DstIsDead));

  switch (DType) {
  case AArch64::DestructiveUnaryPassthru:
    DOP.addReg(MI.getOperand(DOPIdx).getReg(),
               RegState::Kill | getUndefRegState(DOPUndef))
        .add(MI.getOperand(PredIdx))
        .add(MI.getOperand(SrcIdx));
    break;
  case AArch64::DestructiveBinary:
  case AArch64::DestructiveBinaryImm:
  case AArch64::DestructiveBinaryComm:
  case AArch64::DestructiveBinaryCommWithRev:
    DOP.add(MI.getOperand(PredIdx))
       .addReg(MI.getOperand(DOPIdx).getReg(), RegState::Kill)
       .add(MI.getOperand(SrcIdx));
    break;
  case AArch64::DestructiveTernaryCommWithRev:
    DOP.add(MI.getOperand(PredIdx))
        .addReg(MI.getOperand(DOPIdx).getReg(), RegState::Kill)
        .add(MI.getOperand(SrcIdx))
        .add(MI.getOperand(Src2Idx));
    break;
  }

  // Bundle the MOVPRFX with the destructive instruction so that the
  // scheduler treats them as a unit. The long-latency MOV (ORR_ZZZ) path
  // above is deliberately excluded from the bundle to keep it schedulable.
  if (PRFX && PRFX.getInstr()->getOpcode() != AArch64::ORR_ZZZ) {
    transferImpOps(MI, PRFX, DOP);
    finalizeBundle(MBB, PRFX->getIterator(), MBBI->getIterator());
  } else
    transferImpOps(MI, DOP, DOP);

  MI.eraseFromParent();
  return true;
}

bool AArch64ExpandPseudo::expandSetTagLoop(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
    MachineBasicBlock::iterator &NextMBBI) {
  MachineInstr &MI = *MBBI;
  DebugLoc DL = MI.getDebugLoc();
  Register SizeReg = MI.getOperand(0).getReg();
  Register AddressReg = MI.getOperand(1).getReg();

  MachineFunction *MF = MBB.getParent();

  bool ZeroData = MI.getOpcode() == AArch64::STZGloop_wback;
  const unsigned OpCode1 =
      ZeroData ? AArch64::STZGPostIndex : AArch64::STGPostIndex;
  const unsigned OpCode2 =
      ZeroData ? AArch64::STZ2GPostIndex : AArch64::ST2GPostIndex;

  unsigned Size = MI.getOperand(2).getImm();
  assert(Size > 0 && Size % 16 == 0);
  if (Size % (16 * 2) != 0) {
    BuildMI(MBB, MBBI, DL, TII->get(OpCode1), AddressReg)
        .addReg(AddressReg)
        .addReg(AddressReg)
        .addImm(1);
    Size -= 16;
  }
  MachineBasicBlock::iterator I =
      BuildMI(MBB, MBBI, DL, TII->get(AArch64::MOVi64imm), SizeReg)
          .addImm(Size);
  expandMOVImm(MBB, I, 64);

  auto LoopBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());
  auto DoneBB = MF->CreateMachineBasicBlock(MBB.getBasicBlock());

  MF->insert(++MBB.getIterator(), LoopBB);
  MF->insert(++LoopBB->getIterator(), DoneBB);

  BuildMI(LoopBB, DL, TII->get(OpCode2))
      .addDef(AddressReg)
      .addReg(AddressReg)
      .addReg(AddressReg)
      .addImm(2)
      .cloneMemRefs(MI)
      .setMIFlags(MI.getFlags());
  BuildMI(LoopBB, DL, TII->get(AArch64::SUBSXri))
      .addDef(SizeReg)
      .addReg(SizeReg)
      .addImm(16 * 2)
      .addImm(0);
  BuildMI(LoopBB, DL, TII->get(AArch64::Bcc))
      .addImm(AArch64CC::NE)
      .addMBB(LoopBB)
      .addReg(AArch64::NZCV, RegState::Implicit | RegState::Kill);

  LoopBB->addSuccessor(LoopBB);
  LoopBB->addSuccessor(DoneBB);

  DoneBB->splice(DoneBB->end(), &MBB, MI, MBB.end());
  DoneBB->transferSuccessors(&MBB);

  MBB.addSuccessor(LoopBB);

  NextMBBI = MBB.end();
  MI.eraseFromParent();
  // Recompute liveness bottom up.
  LivePhysRegs LiveRegs;
  computeAndAddLiveIns(LiveRegs, *DoneBB);
  computeAndAddLiveIns(LiveRegs, *LoopBB);
  // Do an extra pass in the loop to get the loop carried dependencies right.
  // FIXME: is this necessary?
  LoopBB->clearLiveIns();
  computeAndAddLiveIns(LiveRegs, *LoopBB);
  DoneBB->clearLiveIns();
  computeAndAddLiveIns(LiveRegs, *DoneBB);

  return true;
}

bool AArch64ExpandPseudo::expandSVESpillFill(MachineBasicBlock &MBB,
                                             MachineBasicBlock::iterator MBBI,
                                             unsigned Opc, unsigned N) {
  assert((Opc == AArch64::LDR_ZXI || Opc == AArch64::STR_ZXI ||
          Opc == AArch64::LDR_PXI || Opc == AArch64::STR_PXI) &&
         "Unexpected opcode");
  unsigned RState = (Opc == AArch64::LDR_ZXI || Opc == AArch64::LDR_PXI)
                        ? RegState::Define
                        : 0;
  unsigned sub0 = (Opc == AArch64::LDR_ZXI || Opc == AArch64::STR_ZXI)
                      ? AArch64::zsub0
                      : AArch64::psub0;
  const TargetRegisterInfo *TRI =
      MBB.getParent()->getSubtarget().getRegisterInfo();
  MachineInstr &MI = *MBBI;
  for (unsigned Offset = 0; Offset < N; ++Offset) {
    int ImmOffset = MI.getOperand(2).getImm() + Offset;
    bool Kill = (Offset + 1 == N) ? MI.getOperand(1).isKill() : false;
    assert(ImmOffset >= -256 && ImmOffset < 256 &&
           "Immediate spill offset out of range");
    BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(Opc))
        .addReg(TRI->getSubReg(MI.getOperand(0).getReg(), sub0 + Offset),
                RState)
        .addReg(MI.getOperand(1).getReg(), getKillRegState(Kill))
        .addImm(ImmOffset);
  }
  MI.eraseFromParent();
  return true;
}

// Create a call with the passed opcode and explicit operands, copying over all
// the implicit operands from *MBBI, starting at the regmask.
static MachineInstr *createCallWithOps(MachineBasicBlock &MBB,
                                       MachineBasicBlock::iterator MBBI,
                                       const AArch64InstrInfo *TII,
                                       unsigned Opcode,
                                       ArrayRef<MachineOperand> ExplicitOps,
                                       unsigned RegMaskStartIdx) {
  // Build the MI, with explicit operands first (including the call target).
  MachineInstr *Call = BuildMI(MBB, MBBI, MBBI->getDebugLoc(), TII->get(Opcode))
                           .add(ExplicitOps)
                           .getInstr();

  // Register arguments are added during ISel, but cannot be added as explicit
  // operands of the branch as it expects to be B <target> which is only one
  // operand. Instead they are implicit operands used by the branch.
  while (!MBBI->getOperand(RegMaskStartIdx).isRegMask()) {
    const MachineOperand &MOP = MBBI->getOperand(RegMaskStartIdx);
    assert(MOP.isReg() && "can only add register operands");
    Call->addOperand(MachineOperand::CreateReg(
        MOP.getReg(), /*Def=*/false, /*Implicit=*/true, /*isKill=*/false,
        /*isDead=*/false, /*isUndef=*/MOP.isUndef()));
    RegMaskStartIdx++;
  }
  for (const MachineOperand &MO :
       llvm::drop_begin(MBBI->operands(), RegMaskStartIdx))
    Call->addOperand(MO);

  return Call;
}

// Create a call to CallTarget, copying over all the operands from *MBBI,
// starting at the regmask.
static MachineInstr *createCall(MachineBasicBlock &MBB,
                                MachineBasicBlock::iterator MBBI,
                                const AArch64InstrInfo *TII,
                                MachineOperand &CallTarget,
                                unsigned RegMaskStartIdx) {
  unsigned Opc = CallTarget.isGlobal() ? AArch64::BL : AArch64::BLR;

  assert((CallTarget.isGlobal() || CallTarget.isReg()) &&
         "invalid operand for regular call");
  return createCallWithOps(MBB, MBBI, TII, Opc, CallTarget, RegMaskStartIdx);
}

bool AArch64ExpandPseudo::expandCALL_RVMARKER(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI) {
  // Expand CALL_RVMARKER pseudo to:
  // - a branch to the call target, followed by
  // - the special `mov x29, x29` marker, if necessary, and
  // - another branch, to the runtime function
  // Mark the sequence as bundle, to avoid passes moving other code in between.
  MachineInstr &MI = *MBBI;
  MachineOperand &RVTarget = MI.getOperand(0);
  bool DoEmitMarker = MI.getOperand(1).getImm();
  assert(RVTarget.isGlobal() && "invalid operand for attached call");

  MachineInstr *OriginalCall = nullptr;

  if (MI.getOpcode() == AArch64::BLRA_RVMARKER) {
    // ptrauth call.
    const MachineOperand &CallTarget = MI.getOperand(2);
    const MachineOperand &Key = MI.getOperand(3);
    const MachineOperand &IntDisc = MI.getOperand(4);
    const MachineOperand &AddrDisc = MI.getOperand(5);

    assert((Key.getImm() == AArch64PACKey::IA ||
            Key.getImm() == AArch64PACKey::IB) &&
           "Invalid auth call key");

    MachineOperand Ops[] = {CallTarget, Key, IntDisc, AddrDisc};

    OriginalCall = createCallWithOps(MBB, MBBI, TII, AArch64::BLRA, Ops,
                                     /*RegMaskStartIdx=*/6);
  } else {
    assert(MI.getOpcode() == AArch64::BLR_RVMARKER && "unknown rvmarker MI");
    OriginalCall = createCall(MBB, MBBI, TII, MI.getOperand(2),
                              // Regmask starts after the RV and call targets.
                              /*RegMaskStartIdx=*/3);
  }

  if (DoEmitMarker)
    BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ORRXrs))
        .addReg(AArch64::FP, RegState::Define)
        .addReg(AArch64::XZR)
        .addReg(AArch64::FP)
        .addImm(0);

  auto *RVCall = BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::BL))
                     .add(RVTarget)
                     .getInstr();

  if (MI.shouldUpdateAdditionalCallInfo())
    MBB.getParent()->moveAdditionalCallInfo(&MI, OriginalCall);

  MI.eraseFromParent();
  finalizeBundle(MBB, OriginalCall->getIterator(),
                 std::next(RVCall->getIterator()));
  return true;
}

bool AArch64ExpandPseudo::expandCALL_BTI(MachineBasicBlock &MBB,
                                         MachineBasicBlock::iterator MBBI) {
  // Expand CALL_BTI pseudo to:
  // - a branch to the call target
  // - a BTI instruction
  // Mark the sequence as a bundle, to avoid passes moving other code in
  // between.
  MachineInstr &MI = *MBBI;
  MachineInstr *Call = createCall(MBB, MBBI, TII, MI.getOperand(0),
                                  // Regmask starts after the call target.
                                  /*RegMaskStartIdx=*/1);

  Call->setCFIType(*MBB.getParent(), MI.getCFIType());

  MachineInstr *BTI =
      BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::HINT))
          // BTI J so that setjmp can to BR to this.
          .addImm(36)
          .getInstr();

  if (MI.shouldUpdateAdditionalCallInfo())
    MBB.getParent()->moveAdditionalCallInfo(&MI, Call);

  MI.eraseFromParent();
  finalizeBundle(MBB, Call->getIterator(), std::next(BTI->getIterator()));
  return true;
}

bool AArch64ExpandPseudo::expandStoreSwiftAsyncContext(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI) {
  Register CtxReg = MBBI->getOperand(0).getReg();
  Register BaseReg = MBBI->getOperand(1).getReg();
  int Offset = MBBI->getOperand(2).getImm();
  DebugLoc DL(MBBI->getDebugLoc());
  auto &STI = MBB.getParent()->getSubtarget<AArch64Subtarget>();

  if (STI.getTargetTriple().getArchName() != "arm64e") {
    BuildMI(MBB, MBBI, DL, TII->get(AArch64::STRXui))
        .addUse(CtxReg)
        .addUse(BaseReg)
        .addImm(Offset / 8)
        .setMIFlag(MachineInstr::FrameSetup);
    MBBI->eraseFromParent();
    return true;
  }

  // We need to sign the context in an address-discriminated way. 0xc31a is a
  // fixed random value, chosen as part of the ABI.
  //     add x16, xBase, #Offset
  //     movk x16, #0xc31a, lsl #48
  //     mov x17, x22/xzr
  //     pacdb x17, x16
  //     str x17, [xBase, #Offset]
  unsigned Opc = Offset >= 0 ? AArch64::ADDXri : AArch64::SUBXri;
  BuildMI(MBB, MBBI, DL, TII->get(Opc), AArch64::X16)
      .addUse(BaseReg)
      .addImm(abs(Offset))
      .addImm(0)
      .setMIFlag(MachineInstr::FrameSetup);
  BuildMI(MBB, MBBI, DL, TII->get(AArch64::MOVKXi), AArch64::X16)
      .addUse(AArch64::X16)
      .addImm(0xc31a)
      .addImm(48)
      .setMIFlag(MachineInstr::FrameSetup);
  // We're not allowed to clobber X22 (and couldn't clobber XZR if we tried), so
  // move it somewhere before signing.
  BuildMI(MBB, MBBI, DL, TII->get(AArch64::ORRXrs), AArch64::X17)
      .addUse(AArch64::XZR)
      .addUse(CtxReg)
      .addImm(0)
      .setMIFlag(MachineInstr::FrameSetup);
  BuildMI(MBB, MBBI, DL, TII->get(AArch64::PACDB), AArch64::X17)
      .addUse(AArch64::X17)
      .addUse(AArch64::X16)
      .setMIFlag(MachineInstr::FrameSetup);
  BuildMI(MBB, MBBI, DL, TII->get(AArch64::STRXui))
      .addUse(AArch64::X17)
      .addUse(BaseReg)
      .addImm(Offset / 8)
      .setMIFlag(MachineInstr::FrameSetup);

  MBBI->eraseFromParent();
  return true;
}

MachineBasicBlock *
AArch64ExpandPseudo::expandRestoreZA(MachineBasicBlock &MBB,
                                     MachineBasicBlock::iterator MBBI) {
  MachineInstr &MI = *MBBI;
  assert((std::next(MBBI) != MBB.end() ||
          MI.getParent()->successors().begin() !=
              MI.getParent()->successors().end()) &&
         "Unexpected unreachable in block that restores ZA");

  // Compare TPIDR2_EL0 value against 0.
  DebugLoc DL = MI.getDebugLoc();
  MachineInstrBuilder Cbz = BuildMI(MBB, MBBI, DL, TII->get(AArch64::CBZX))
                                .add(MI.getOperand(0));

  // Split MBB and create two new blocks:
  //  - MBB now contains all instructions before RestoreZAPseudo.
  //  - SMBB contains the RestoreZAPseudo instruction only.
  //  - EndBB contains all instructions after RestoreZAPseudo.
  MachineInstr &PrevMI = *std::prev(MBBI);
  MachineBasicBlock *SMBB = MBB.splitAt(PrevMI, /*UpdateLiveIns*/ true);
  MachineBasicBlock *EndBB = std::next(MI.getIterator()) == SMBB->end()
                                 ? *SMBB->successors().begin()
                                 : SMBB->splitAt(MI, /*UpdateLiveIns*/ true);

  // Add the SMBB label to the TB[N]Z instruction & create a branch to EndBB.
  Cbz.addMBB(SMBB);
  BuildMI(&MBB, DL, TII->get(AArch64::B))
      .addMBB(EndBB);
  MBB.addSuccessor(EndBB);

  // Replace the pseudo with a call (BL).
  MachineInstrBuilder MIB =
      BuildMI(*SMBB, SMBB->end(), DL, TII->get(AArch64::BL));
  MIB.addReg(MI.getOperand(1).getReg(), RegState::Implicit);
  for (unsigned I = 2; I < MI.getNumOperands(); ++I)
    MIB.add(MI.getOperand(I));
  BuildMI(SMBB, DL, TII->get(AArch64::B)).addMBB(EndBB);

  MI.eraseFromParent();
  return EndBB;
}

MachineBasicBlock *
AArch64ExpandPseudo::expandCondSMToggle(MachineBasicBlock &MBB,
                                        MachineBasicBlock::iterator MBBI) {
  MachineInstr &MI = *MBBI;
  // In the case of a smstart/smstop before a unreachable, just remove the pseudo.
  // Exception handling code generated by Clang may introduce unreachables and it
  // seems unnecessary to restore pstate.sm when that happens. Note that it is
  // not just an optimisation, the code below expects a successor instruction/block
  // in order to split the block at MBBI.
  if (std::next(MBBI) == MBB.end() &&
      MI.getParent()->successors().begin() ==
          MI.getParent()->successors().end()) {
    MI.eraseFromParent();
    return &MBB;
  }

  // Expand the pseudo into smstart or smstop instruction. The pseudo has the
  // following operands:
  //
  //   MSRpstatePseudo <za|sm|both>, <0|1>, condition[, pstate.sm], <regmask>
  //
  // The pseudo is expanded into a conditional smstart/smstop, with a
  // check if pstate.sm (register) equals the expected value, and if not,
  // invokes the smstart/smstop.
  //
  // As an example, the following block contains a normal call from a
  // streaming-compatible function:
  //
  // OrigBB:
  //   MSRpstatePseudo 3, 0, IfCallerIsStreaming, %0, <regmask>  <- Cond SMSTOP
  //   bl @normal_callee
  //   MSRpstatePseudo 3, 1, IfCallerIsStreaming, %0, <regmask>  <- Cond SMSTART
  //
  // ...which will be transformed into:
  //
  // OrigBB:
  //   TBNZx %0:gpr64, 0, SMBB
  //   b EndBB
  //
  // SMBB:
  //   MSRpstatesvcrImm1 3, 0, <regmask>                  <- SMSTOP
  //
  // EndBB:
  //   bl @normal_callee
  //   MSRcond_pstatesvcrImm1 3, 1, <regmask>             <- SMSTART
  //
  DebugLoc DL = MI.getDebugLoc();

  // Create the conditional branch based on the third operand of the
  // instruction, which tells us if we are wrapping a normal or streaming
  // function.
  // We test the live value of pstate.sm and toggle pstate.sm if this is not the
  // expected value for the callee (0 for a normal callee and 1 for a streaming
  // callee).
  unsigned Opc;
  switch (MI.getOperand(2).getImm()) {
  case AArch64SME::Always:
    llvm_unreachable("Should have matched to instruction directly");
  case AArch64SME::IfCallerIsStreaming:
    Opc = AArch64::TBNZW;
    break;
  case AArch64SME::IfCallerIsNonStreaming:
    Opc = AArch64::TBZW;
    break;
  }
  auto PStateSM = MI.getOperand(3).getReg();
  auto TRI = MBB.getParent()->getSubtarget().getRegisterInfo();
  unsigned SMReg32 = TRI->getSubReg(PStateSM, AArch64::sub_32);
  MachineInstrBuilder Tbx =
      BuildMI(MBB, MBBI, DL, TII->get(Opc)).addReg(SMReg32).addImm(0);

  // Split MBB and create two new blocks:
  //  - MBB now contains all instructions before MSRcond_pstatesvcrImm1.
  //  - SMBB contains the MSRcond_pstatesvcrImm1 instruction only.
  //  - EndBB contains all instructions after MSRcond_pstatesvcrImm1.
  MachineInstr &PrevMI = *std::prev(MBBI);
  MachineBasicBlock *SMBB = MBB.splitAt(PrevMI, /*UpdateLiveIns*/ true);
  MachineBasicBlock *EndBB = std::next(MI.getIterator()) == SMBB->end()
                                 ? *SMBB->successors().begin()
                                 : SMBB->splitAt(MI, /*UpdateLiveIns*/ true);

  // Add the SMBB label to the TB[N]Z instruction & create a branch to EndBB.
  Tbx.addMBB(SMBB);
  BuildMI(&MBB, DL, TII->get(AArch64::B))
      .addMBB(EndBB);
  MBB.addSuccessor(EndBB);

  // Create the SMSTART/SMSTOP (MSRpstatesvcrImm1) instruction in SMBB.
  MachineInstrBuilder MIB = BuildMI(*SMBB, SMBB->begin(), MI.getDebugLoc(),
                                    TII->get(AArch64::MSRpstatesvcrImm1));
  // Copy all but the second and third operands of MSRcond_pstatesvcrImm1 (as
  // these contain the CopyFromReg for the first argument and the flag to
  // indicate whether the callee is streaming or normal).
  MIB.add(MI.getOperand(0));
  MIB.add(MI.getOperand(1));
  for (unsigned i = 4; i < MI.getNumOperands(); ++i)
    MIB.add(MI.getOperand(i));

  BuildMI(SMBB, DL, TII->get(AArch64::B)).addMBB(EndBB);

  MI.eraseFromParent();
  return EndBB;
}

bool AArch64ExpandPseudo::expandMultiVecPseudo(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
    TargetRegisterClass ContiguousClass, TargetRegisterClass StridedClass,
    unsigned ContiguousOp, unsigned StridedOpc) {
  MachineInstr &MI = *MBBI;
  Register Tuple = MI.getOperand(0).getReg();

  auto ContiguousRange = ContiguousClass.getRegisters();
  auto StridedRange = StridedClass.getRegisters();
  unsigned Opc;
  if (llvm::is_contained(ContiguousRange, Tuple.asMCReg())) {
    Opc = ContiguousOp;
  } else if (llvm::is_contained(StridedRange, Tuple.asMCReg())) {
    Opc = StridedOpc;
  } else
    llvm_unreachable("Cannot expand Multi-Vector pseudo");

  MachineInstrBuilder MIB = BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(Opc))
                                .add(MI.getOperand(0))
                                .add(MI.getOperand(1))
                                .add(MI.getOperand(2))
                                .add(MI.getOperand(3));
  transferImpOps(MI, MIB, MIB);
  MI.eraseFromParent();
  return true;
}

bool AArch64ExpandPseudo::expandFormTuplePseudo(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
    MachineBasicBlock::iterator &NextMBBI, unsigned Size) {
  assert((Size == 2 || Size == 4) && "Invalid Tuple Size");
  MachineInstr &MI = *MBBI;
  Register ReturnTuple = MI.getOperand(0).getReg();

  const TargetRegisterInfo *TRI =
      MBB.getParent()->getSubtarget().getRegisterInfo();
  for (unsigned I = 0; I < Size; ++I) {
    Register FormTupleOpReg = MI.getOperand(I + 1).getReg();
    Register ReturnTupleSubReg =
        TRI->getSubReg(ReturnTuple, AArch64::zsub0 + I);
    // Add copies to ensure the subregisters remain in the correct order
    // for any contigious operation they are used by.
    if (FormTupleOpReg != ReturnTupleSubReg)
      BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ORR_ZZZ))
          .addReg(ReturnTupleSubReg, RegState::Define)
          .addReg(FormTupleOpReg)
          .addReg(FormTupleOpReg);
  }

  MI.eraseFromParent();
  return true;
}

/// If MBBI references a pseudo instruction that should be expanded here,
/// do the expansion and return true.  Otherwise return false.
bool AArch64ExpandPseudo::expandMI(MachineBasicBlock &MBB,
                                   MachineBasicBlock::iterator MBBI,
                                   MachineBasicBlock::iterator &NextMBBI) {
  MachineInstr &MI = *MBBI;
  unsigned Opcode = MI.getOpcode();

  // Check if we can expand the destructive op
  int OrigInstr = AArch64::getSVEPseudoMap(MI.getOpcode());
  if (OrigInstr != -1) {
    auto &Orig = TII->get(OrigInstr);
    if ((Orig.TSFlags & AArch64::DestructiveInstTypeMask) !=
        AArch64::NotDestructive) {
      return expand_DestructiveOp(MI, MBB, MBBI);
    }
  }

  switch (Opcode) {
  default:
    break;

  case AArch64::BSPv8i8:
  case AArch64::BSPv16i8: {
    Register DstReg = MI.getOperand(0).getReg();
    if (DstReg == MI.getOperand(3).getReg()) {
      // Expand to BIT
      BuildMI(MBB, MBBI, MI.getDebugLoc(),
              TII->get(Opcode == AArch64::BSPv8i8 ? AArch64::BITv8i8
                                                  : AArch64::BITv16i8))
          .add(MI.getOperand(0))
          .add(MI.getOperand(3))
          .add(MI.getOperand(2))
          .add(MI.getOperand(1));
    } else if (DstReg == MI.getOperand(2).getReg()) {
      // Expand to BIF
      BuildMI(MBB, MBBI, MI.getDebugLoc(),
              TII->get(Opcode == AArch64::BSPv8i8 ? AArch64::BIFv8i8
                                                  : AArch64::BIFv16i8))
          .add(MI.getOperand(0))
          .add(MI.getOperand(2))
          .add(MI.getOperand(3))
          .add(MI.getOperand(1));
    } else {
      // Expand to BSL, use additional move if required
      if (DstReg == MI.getOperand(1).getReg()) {
        BuildMI(MBB, MBBI, MI.getDebugLoc(),
                TII->get(Opcode == AArch64::BSPv8i8 ? AArch64::BSLv8i8
                                                    : AArch64::BSLv16i8))
            .add(MI.getOperand(0))
            .add(MI.getOperand(1))
            .add(MI.getOperand(2))
            .add(MI.getOperand(3));
      } else {
        BuildMI(MBB, MBBI, MI.getDebugLoc(),
                TII->get(Opcode == AArch64::BSPv8i8 ? AArch64::ORRv8i8
                                                    : AArch64::ORRv16i8))
            .addReg(DstReg,
                    RegState::Define |
                        getRenamableRegState(MI.getOperand(0).isRenamable()))
            .add(MI.getOperand(1))
            .add(MI.getOperand(1));
        BuildMI(MBB, MBBI, MI.getDebugLoc(),
                TII->get(Opcode == AArch64::BSPv8i8 ? AArch64::BSLv8i8
                                                    : AArch64::BSLv16i8))
            .add(MI.getOperand(0))
            .addReg(DstReg,
                    RegState::Kill |
                        getRenamableRegState(MI.getOperand(0).isRenamable()))
            .add(MI.getOperand(2))
            .add(MI.getOperand(3));
      }
    }
    MI.eraseFromParent();
    return true;
  }

  case AArch64::ADDWrr:
  case AArch64::SUBWrr:
  case AArch64::ADDXrr:
  case AArch64::SUBXrr:
  case AArch64::ADDSWrr:
  case AArch64::SUBSWrr:
  case AArch64::ADDSXrr:
  case AArch64::SUBSXrr:
  case AArch64::ANDWrr:
  case AArch64::ANDXrr:
  case AArch64::BICWrr:
  case AArch64::BICXrr:
  case AArch64::ANDSWrr:
  case AArch64::ANDSXrr:
  case AArch64::BICSWrr:
  case AArch64::BICSXrr:
  case AArch64::EONWrr:
  case AArch64::EONXrr:
  case AArch64::EORWrr:
  case AArch64::EORXrr:
  case AArch64::ORNWrr:
  case AArch64::ORNXrr:
  case AArch64::ORRWrr:
  case AArch64::ORRXrr: {
    unsigned Opcode;
    switch (MI.getOpcode()) {
    default:
      return false;
    case AArch64::ADDWrr:      Opcode = AArch64::ADDWrs; break;
    case AArch64::SUBWrr:      Opcode = AArch64::SUBWrs; break;
    case AArch64::ADDXrr:      Opcode = AArch64::ADDXrs; break;
    case AArch64::SUBXrr:      Opcode = AArch64::SUBXrs; break;
    case AArch64::ADDSWrr:     Opcode = AArch64::ADDSWrs; break;
    case AArch64::SUBSWrr:     Opcode = AArch64::SUBSWrs; break;
    case AArch64::ADDSXrr:     Opcode = AArch64::ADDSXrs; break;
    case AArch64::SUBSXrr:     Opcode = AArch64::SUBSXrs; break;
    case AArch64::ANDWrr:      Opcode = AArch64::ANDWrs; break;
    case AArch64::ANDXrr:      Opcode = AArch64::ANDXrs; break;
    case AArch64::BICWrr:      Opcode = AArch64::BICWrs; break;
    case AArch64::BICXrr:      Opcode = AArch64::BICXrs; break;
    case AArch64::ANDSWrr:     Opcode = AArch64::ANDSWrs; break;
    case AArch64::ANDSXrr:     Opcode = AArch64::ANDSXrs; break;
    case AArch64::BICSWrr:     Opcode = AArch64::BICSWrs; break;
    case AArch64::BICSXrr:     Opcode = AArch64::BICSXrs; break;
    case AArch64::EONWrr:      Opcode = AArch64::EONWrs; break;
    case AArch64::EONXrr:      Opcode = AArch64::EONXrs; break;
    case AArch64::EORWrr:      Opcode = AArch64::EORWrs; break;
    case AArch64::EORXrr:      Opcode = AArch64::EORXrs; break;
    case AArch64::ORNWrr:      Opcode = AArch64::ORNWrs; break;
    case AArch64::ORNXrr:      Opcode = AArch64::ORNXrs; break;
    case AArch64::ORRWrr:      Opcode = AArch64::ORRWrs; break;
    case AArch64::ORRXrr:      Opcode = AArch64::ORRXrs; break;
    }
    MachineFunction &MF = *MBB.getParent();
    // Try to create new inst without implicit operands added.
    MachineInstr *NewMI = MF.CreateMachineInstr(
        TII->get(Opcode), MI.getDebugLoc(), /*NoImplicit=*/true);
    MBB.insert(MBBI, NewMI);
    MachineInstrBuilder MIB1(MF, NewMI);
    MIB1->setPCSections(MF, MI.getPCSections());
    MIB1.addReg(MI.getOperand(0).getReg(), RegState::Define)
        .add(MI.getOperand(1))
        .add(MI.getOperand(2))
        .addImm(AArch64_AM::getShifterImm(AArch64_AM::LSL, 0));
    transferImpOps(MI, MIB1, MIB1);
    if (auto DebugNumber = MI.peekDebugInstrNum())
      NewMI->setDebugInstrNum(DebugNumber);
    MI.eraseFromParent();
    return true;
  }

  case AArch64::LOADgot: {
    MachineFunction *MF = MBB.getParent();
    Register DstReg = MI.getOperand(0).getReg();
    const MachineOperand &MO1 = MI.getOperand(1);
    unsigned Flags = MO1.getTargetFlags();

    if (MF->getTarget().getCodeModel() == CodeModel::Tiny) {
      // Tiny codemodel expand to LDR
      MachineInstrBuilder MIB = BuildMI(MBB, MBBI, MI.getDebugLoc(),
                                        TII->get(AArch64::LDRXl), DstReg);

      if (MO1.isGlobal()) {
        MIB.addGlobalAddress(MO1.getGlobal(), 0, Flags);
      } else if (MO1.isSymbol()) {
        MIB.addExternalSymbol(MO1.getSymbolName(), Flags);
      } else {
        assert(MO1.isCPI() &&
               "Only expect globals, externalsymbols, or constant pools");
        MIB.addConstantPoolIndex(MO1.getIndex(), MO1.getOffset(), Flags);
      }
    } else {
      // Small codemodel expand into ADRP + LDR.
      MachineFunction &MF = *MI.getParent()->getParent();
      DebugLoc DL = MI.getDebugLoc();
      MachineInstrBuilder MIB1 =
          BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ADRP), DstReg);

      MachineInstrBuilder MIB2;
      if (MF.getSubtarget<AArch64Subtarget>().isTargetILP32()) {
        auto TRI = MBB.getParent()->getSubtarget().getRegisterInfo();
        unsigned Reg32 = TRI->getSubReg(DstReg, AArch64::sub_32);
        unsigned DstFlags = MI.getOperand(0).getTargetFlags();
        MIB2 = BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::LDRWui))
                   .addDef(Reg32)
                   .addReg(DstReg, RegState::Kill)
                   .addReg(DstReg, DstFlags | RegState::Implicit);
      } else {
        Register DstReg = MI.getOperand(0).getReg();
        MIB2 = BuildMI(MBB, MBBI, DL, TII->get(AArch64::LDRXui))
                   .add(MI.getOperand(0))
                   .addUse(DstReg, RegState::Kill);
      }

      if (MO1.isGlobal()) {
        MIB1.addGlobalAddress(MO1.getGlobal(), 0, Flags | AArch64II::MO_PAGE);
        MIB2.addGlobalAddress(MO1.getGlobal(), 0,
                              Flags | AArch64II::MO_PAGEOFF | AArch64II::MO_NC);
      } else if (MO1.isSymbol()) {
        MIB1.addExternalSymbol(MO1.getSymbolName(), Flags | AArch64II::MO_PAGE);
        MIB2.addExternalSymbol(MO1.getSymbolName(), Flags |
                                                        AArch64II::MO_PAGEOFF |
                                                        AArch64II::MO_NC);
      } else {
        assert(MO1.isCPI() &&
               "Only expect globals, externalsymbols, or constant pools");
        MIB1.addConstantPoolIndex(MO1.getIndex(), MO1.getOffset(),
                                  Flags | AArch64II::MO_PAGE);
        MIB2.addConstantPoolIndex(MO1.getIndex(), MO1.getOffset(),
                                  Flags | AArch64II::MO_PAGEOFF |
                                      AArch64II::MO_NC);
      }

      // If the LOADgot instruction has a debug-instr-number, annotate the
      // LDRWui instruction that it is expanded to with the same
      // debug-instr-number to preserve debug information.
      if (MI.peekDebugInstrNum() != 0)
        MIB2->setDebugInstrNum(MI.peekDebugInstrNum());
      transferImpOps(MI, MIB1, MIB2);
    }
    MI.eraseFromParent();
    return true;
  }
  case AArch64::MOVaddrBA: {
    MachineFunction &MF = *MI.getParent()->getParent();
    if (MF.getSubtarget<AArch64Subtarget>().isTargetMachO()) {
      // blockaddress expressions have to come from a constant pool because the
      // largest addend (and hence offset within a function) allowed for ADRP is
      // only 8MB.
      const BlockAddress *BA = MI.getOperand(1).getBlockAddress();
      assert(MI.getOperand(1).getOffset() == 0 && "unexpected offset");

      MachineConstantPool *MCP = MF.getConstantPool();
      unsigned CPIdx = MCP->getConstantPoolIndex(BA, Align(8));

      Register DstReg = MI.getOperand(0).getReg();
      auto MIB1 =
          BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ADRP), DstReg)
              .addConstantPoolIndex(CPIdx, 0, AArch64II::MO_PAGE);
      auto MIB2 = BuildMI(MBB, MBBI, MI.getDebugLoc(),
                          TII->get(AArch64::LDRXui), DstReg)
                      .addUse(DstReg)
                      .addConstantPoolIndex(
                          CPIdx, 0, AArch64II::MO_PAGEOFF | AArch64II::MO_NC);
      transferImpOps(MI, MIB1, MIB2);
      MI.eraseFromParent();
      return true;
    }
  }
    [[fallthrough]];
  case AArch64::MOVaddr:
  case AArch64::MOVaddrJT:
  case AArch64::MOVaddrCP:
  case AArch64::MOVaddrTLS:
  case AArch64::MOVaddrEXT: {
    // Expand into ADRP + ADD.
    Register DstReg = MI.getOperand(0).getReg();
    assert(DstReg != AArch64::XZR);
    MachineInstrBuilder MIB1 =
        BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ADRP), DstReg)
            .add(MI.getOperand(1));

    if (MI.getOperand(1).getTargetFlags() & AArch64II::MO_TAGGED) {
      // MO_TAGGED on the page indicates a tagged address. Set the tag now.
      // We do so by creating a MOVK that sets bits 48-63 of the register to
      // (global address + 0x100000000 - PC) >> 48. This assumes that we're in
      // the small code model so we can assume a binary size of <= 4GB, which
      // makes the untagged PC relative offset positive. The binary must also be
      // loaded into address range [0, 2^48). Both of these properties need to
      // be ensured at runtime when using tagged addresses.
      auto Tag = MI.getOperand(1);
      Tag.setTargetFlags(AArch64II::MO_PREL | AArch64II::MO_G3);
      Tag.setOffset(0x100000000);
      BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::MOVKXi), DstReg)
          .addReg(DstReg)
          .add(Tag)
          .addImm(48);
    }

    MachineInstrBuilder MIB2 =
        BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ADDXri))
            .add(MI.getOperand(0))
            .addReg(DstReg)
            .add(MI.getOperand(2))
            .addImm(0);

    transferImpOps(MI, MIB1, MIB2);
    MI.eraseFromParent();
    return true;
  }
  case AArch64::ADDlowTLS:
    // Produce a plain ADD
    BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::ADDXri))
        .add(MI.getOperand(0))
        .add(MI.getOperand(1))
        .add(MI.getOperand(2))
        .addImm(0);
    MI.eraseFromParent();
    return true;

  case AArch64::MOVbaseTLS: {
    Register DstReg = MI.getOperand(0).getReg();
    auto SysReg = AArch64SysReg::TPIDR_EL0;
    MachineFunction *MF = MBB.getParent();
    if (MF->getSubtarget<AArch64Subtarget>().useEL3ForTP())
      SysReg = AArch64SysReg::TPIDR_EL3;
    else if (MF->getSubtarget<AArch64Subtarget>().useEL2ForTP())
      SysReg = AArch64SysReg::TPIDR_EL2;
    else if (MF->getSubtarget<AArch64Subtarget>().useEL1ForTP())
      SysReg = AArch64SysReg::TPIDR_EL1;
    else if (MF->getSubtarget<AArch64Subtarget>().useROEL0ForTP())
      SysReg = AArch64SysReg::TPIDRRO_EL0;
    BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::MRS), DstReg)
        .addImm(SysReg);
    MI.eraseFromParent();
    return true;
  }

  case AArch64::MOVi32imm:
    return expandMOVImm(MBB, MBBI, 32);
  case AArch64::MOVi64imm:
    return expandMOVImm(MBB, MBBI, 64);
  case AArch64::RET_ReallyLR: {
    // Hiding the LR use with RET_ReallyLR may lead to extra kills in the
    // function and missing live-ins. We are fine in practice because callee
    // saved register handling ensures the register value is restored before
    // RET, but we need the undef flag here to appease the MachineVerifier
    // liveness checks.
    MachineInstrBuilder MIB =
        BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::RET))
          .addReg(AArch64::LR, RegState::Undef);
    transferImpOps(MI, MIB, MIB);
    MI.eraseFromParent();
    return true;
  }
  case AArch64::CMP_SWAP_8:
    return expandCMP_SWAP(MBB, MBBI, AArch64::LDAXRB, AArch64::STLXRB,
                          AArch64::SUBSWrx,
                          AArch64_AM::getArithExtendImm(AArch64_AM::UXTB, 0),
                          AArch64::WZR, NextMBBI);
  case AArch64::CMP_SWAP_16:
    return expandCMP_SWAP(MBB, MBBI, AArch64::LDAXRH, AArch64::STLXRH,
                          AArch64::SUBSWrx,
                          AArch64_AM::getArithExtendImm(AArch64_AM::UXTH, 0),
                          AArch64::WZR, NextMBBI);
  case AArch64::CMP_SWAP_32:
    return expandCMP_SWAP(MBB, MBBI, AArch64::LDAXRW, AArch64::STLXRW,
                          AArch64::SUBSWrs,
                          AArch64_AM::getShifterImm(AArch64_AM::LSL, 0),
                          AArch64::WZR, NextMBBI);
  case AArch64::CMP_SWAP_64:
    return expandCMP_SWAP(MBB, MBBI,
                          AArch64::LDAXRX, AArch64::STLXRX, AArch64::SUBSXrs,
                          AArch64_AM::getShifterImm(AArch64_AM::LSL, 0),
                          AArch64::XZR, NextMBBI);
  case AArch64::CMP_SWAP_128:
  case AArch64::CMP_SWAP_128_RELEASE:
  case AArch64::CMP_SWAP_128_ACQUIRE:
  case AArch64::CMP_SWAP_128_MONOTONIC:
    return expandCMP_SWAP_128(MBB, MBBI, NextMBBI);

  case AArch64::AESMCrrTied:
  case AArch64::AESIMCrrTied: {
    MachineInstrBuilder MIB =
    BuildMI(MBB, MBBI, MI.getDebugLoc(),
            TII->get(Opcode == AArch64::AESMCrrTied ? AArch64::AESMCrr :
                                                      AArch64::AESIMCrr))
      .add(MI.getOperand(0))
      .add(MI.getOperand(1));
    transferImpOps(MI, MIB, MIB);
    MI.eraseFromParent();
    return true;
   }
   case AArch64::IRGstack: {
     MachineFunction &MF = *MBB.getParent();
     const AArch64FunctionInfo *AFI = MF.getInfo<AArch64FunctionInfo>();
     const AArch64FrameLowering *TFI =
         MF.getSubtarget<AArch64Subtarget>().getFrameLowering();

     // IRG does not allow immediate offset. getTaggedBasePointerOffset should
     // almost always point to SP-after-prologue; if not, emit a longer
     // instruction sequence.
     int BaseOffset = -AFI->getTaggedBasePointerOffset();
     Register FrameReg;
     StackOffset FrameRegOffset = TFI->resolveFrameOffsetReference(
         MF, BaseOffset, false /*isFixed*/, false /*isSVE*/, FrameReg,
         /*PreferFP=*/false,
         /*ForSimm=*/true);
     Register SrcReg = FrameReg;
     if (FrameRegOffset) {
       // Use output register as temporary.
       SrcReg = MI.getOperand(0).getReg();
       emitFrameOffset(MBB, &MI, MI.getDebugLoc(), SrcReg, FrameReg,
                       FrameRegOffset, TII);
     }
     BuildMI(MBB, MBBI, MI.getDebugLoc(), TII->get(AArch64::IRG))
         .add(MI.getOperand(0))
         .addUse(SrcReg)
         .add(MI.getOperand(2));
     MI.eraseFromParent();
     return true;
   }
   case AArch64::TAGPstack: {
     int64_t Offset = MI.getOperand(2).getImm();
     BuildMI(MBB, MBBI, MI.getDebugLoc(),
             TII->get(Offset >= 0 ? AArch64::ADDG : AArch64::SUBG))
         .add(MI.getOperand(0))
         .add(MI.getOperand(1))
         .addImm(std::abs(Offset))
         .add(MI.getOperand(4));
     MI.eraseFromParent();
     return true;
   }
   case AArch64::STGloop_wback:
   case AArch64::STZGloop_wback:
     return expandSetTagLoop(MBB, MBBI, NextMBBI);
   case AArch64::STGloop:
   case AArch64::STZGloop:
     report_fatal_error(
         "Non-writeback variants of STGloop / STZGloop should not "
         "survive past PrologEpilogInserter.");
   case AArch64::STR_ZZZZXI:
   case AArch64::STR_ZZZZXI_STRIDED_CONTIGUOUS:
     return expandSVESpillFill(MBB, MBBI, AArch64::STR_ZXI, 4);
   case AArch64::STR_ZZZXI:
     return expandSVESpillFill(MBB, MBBI, AArch64::STR_ZXI, 3);
   case AArch64::STR_ZZXI:
   case AArch64::STR_ZZXI_STRIDED_CONTIGUOUS:
     return expandSVESpillFill(MBB, MBBI, AArch64::STR_ZXI, 2);
   case AArch64::STR_PPXI:
     return expandSVESpillFill(MBB, MBBI, AArch64::STR_PXI, 2);
   case AArch64::LDR_ZZZZXI:
   case AArch64::LDR_ZZZZXI_STRIDED_CONTIGUOUS:
     return expandSVESpillFill(MBB, MBBI, AArch64::LDR_ZXI, 4);
   case AArch64::LDR_ZZZXI:
     return expandSVESpillFill(MBB, MBBI, AArch64::LDR_ZXI, 3);
   case AArch64::LDR_ZZXI:
   case AArch64::LDR_ZZXI_STRIDED_CONTIGUOUS:
     return expandSVESpillFill(MBB, MBBI, AArch64::LDR_ZXI, 2);
   case AArch64::LDR_PPXI:
     return expandSVESpillFill(MBB, MBBI, AArch64::LDR_PXI, 2);
   case AArch64::BLR_RVMARKER:
   case AArch64::BLRA_RVMARKER:
     return expandCALL_RVMARKER(MBB, MBBI);
   case AArch64::BLR_BTI:
     return expandCALL_BTI(MBB, MBBI);
   case AArch64::StoreSwiftAsyncContext:
     return expandStoreSwiftAsyncContext(MBB, MBBI);
   case AArch64::RestoreZAPseudo: {
     auto *NewMBB = expandRestoreZA(MBB, MBBI);
     if (NewMBB != &MBB)
       NextMBBI = MBB.end(); // The NextMBBI iterator is invalidated.
     return true;
   }
   case AArch64::MSRpstatePseudo: {
     auto *NewMBB = expandCondSMToggle(MBB, MBBI);
     if (NewMBB != &MBB)
       NextMBBI = MBB.end(); // The NextMBBI iterator is invalidated.
     return true;
   }
   case AArch64::COALESCER_BARRIER_FPR16:
   case AArch64::COALESCER_BARRIER_FPR32:
   case AArch64::COALESCER_BARRIER_FPR64:
   case AArch64::COALESCER_BARRIER_FPR128:
     MI.eraseFromParent();
     return true;
   case AArch64::LD1B_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LD1B_2Z_IMM, AArch64::LD1B_2Z_STRIDED_IMM);
   case AArch64::LD1H_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LD1H_2Z_IMM, AArch64::LD1H_2Z_STRIDED_IMM);
   case AArch64::LD1W_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LD1W_2Z_IMM, AArch64::LD1W_2Z_STRIDED_IMM);
   case AArch64::LD1D_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LD1D_2Z_IMM, AArch64::LD1D_2Z_STRIDED_IMM);
   case AArch64::LDNT1B_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1B_2Z_IMM, AArch64::LDNT1B_2Z_STRIDED_IMM);
   case AArch64::LDNT1H_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1H_2Z_IMM, AArch64::LDNT1H_2Z_STRIDED_IMM);
   case AArch64::LDNT1W_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1W_2Z_IMM, AArch64::LDNT1W_2Z_STRIDED_IMM);
   case AArch64::LDNT1D_2Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1D_2Z_IMM, AArch64::LDNT1D_2Z_STRIDED_IMM);
   case AArch64::LD1B_2Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR2RegClass,
                                 AArch64::ZPR2StridedRegClass, AArch64::LD1B_2Z,
                                 AArch64::LD1B_2Z_STRIDED);
   case AArch64::LD1H_2Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR2RegClass,
                                 AArch64::ZPR2StridedRegClass, AArch64::LD1H_2Z,
                                 AArch64::LD1H_2Z_STRIDED);
   case AArch64::LD1W_2Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR2RegClass,
                                 AArch64::ZPR2StridedRegClass, AArch64::LD1W_2Z,
                                 AArch64::LD1W_2Z_STRIDED);
   case AArch64::LD1D_2Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR2RegClass,
                                 AArch64::ZPR2StridedRegClass, AArch64::LD1D_2Z,
                                 AArch64::LD1D_2Z_STRIDED);
   case AArch64::LDNT1B_2Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1B_2Z, AArch64::LDNT1B_2Z_STRIDED);
   case AArch64::LDNT1H_2Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1H_2Z, AArch64::LDNT1H_2Z_STRIDED);
   case AArch64::LDNT1W_2Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1W_2Z, AArch64::LDNT1W_2Z_STRIDED);
   case AArch64::LDNT1D_2Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR2RegClass, AArch64::ZPR2StridedRegClass,
         AArch64::LDNT1D_2Z, AArch64::LDNT1D_2Z_STRIDED);
   case AArch64::LD1B_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LD1B_4Z_IMM, AArch64::LD1B_4Z_STRIDED_IMM);
   case AArch64::LD1H_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LD1H_4Z_IMM, AArch64::LD1H_4Z_STRIDED_IMM);
   case AArch64::LD1W_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LD1W_4Z_IMM, AArch64::LD1W_4Z_STRIDED_IMM);
   case AArch64::LD1D_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LD1D_4Z_IMM, AArch64::LD1D_4Z_STRIDED_IMM);
   case AArch64::LDNT1B_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1B_4Z_IMM, AArch64::LDNT1B_4Z_STRIDED_IMM);
   case AArch64::LDNT1H_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1H_4Z_IMM, AArch64::LDNT1H_4Z_STRIDED_IMM);
   case AArch64::LDNT1W_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1W_4Z_IMM, AArch64::LDNT1W_4Z_STRIDED_IMM);
   case AArch64::LDNT1D_4Z_IMM_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1D_4Z_IMM, AArch64::LDNT1D_4Z_STRIDED_IMM);
   case AArch64::LD1B_4Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR4RegClass,
                                 AArch64::ZPR4StridedRegClass, AArch64::LD1B_4Z,
                                 AArch64::LD1B_4Z_STRIDED);
   case AArch64::LD1H_4Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR4RegClass,
                                 AArch64::ZPR4StridedRegClass, AArch64::LD1H_4Z,
                                 AArch64::LD1H_4Z_STRIDED);
   case AArch64::LD1W_4Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR4RegClass,
                                 AArch64::ZPR4StridedRegClass, AArch64::LD1W_4Z,
                                 AArch64::LD1W_4Z_STRIDED);
   case AArch64::LD1D_4Z_PSEUDO:
     return expandMultiVecPseudo(MBB, MBBI, AArch64::ZPR4RegClass,
                                 AArch64::ZPR4StridedRegClass, AArch64::LD1D_4Z,
                                 AArch64::LD1D_4Z_STRIDED);
   case AArch64::LDNT1B_4Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1B_4Z, AArch64::LDNT1B_4Z_STRIDED);
   case AArch64::LDNT1H_4Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1H_4Z, AArch64::LDNT1H_4Z_STRIDED);
   case AArch64::LDNT1W_4Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1W_4Z, AArch64::LDNT1W_4Z_STRIDED);
   case AArch64::LDNT1D_4Z_PSEUDO:
     return expandMultiVecPseudo(
         MBB, MBBI, AArch64::ZPR4RegClass, AArch64::ZPR4StridedRegClass,
         AArch64::LDNT1D_4Z, AArch64::LDNT1D_4Z_STRIDED);
   case AArch64::FORM_TRANSPOSED_REG_TUPLE_X2_PSEUDO:
     return expandFormTuplePseudo(MBB, MBBI, NextMBBI, 2);
   case AArch64::FORM_TRANSPOSED_REG_TUPLE_X4_PSEUDO:
     return expandFormTuplePseudo(MBB, MBBI, NextMBBI, 4);
  }
  return false;
}

/// This function transforms "mov + destructive instruction" to
/// "movprfx + destructive instruction". That is, delete the "mov" instruction
/// and insert "movprfx" just at the front of the destructive instruction.
/// Eg:
/// Transform:
///   mov z0.d, z3.d
///   ...
///   other inst (no use z3/z0 and no def z3/z0)
///   ...
///   fmul z0.d, p0/m, z0.d, z3.d
/// To:
///   ...
///   other inst (no use z3/z0 and no def z3/z0)
///   ...
///   movprfx z0, z3
///   fmul z0.d, p0/m, z0.d, z3.d
///   ...
///   other inst (no use z3/z0 and no def z3/z0)
///   ...
///
/// \param MI       The ORR_ZZZ mov instruction that is being removed.
/// \param DefUseMI The destructive instruction that consumes CopyDstReg.
/// \param MBB      The basic block containing both instructions.
/// \param MovMBBI  Iterator pointing at the mov instruction (MI).
/// \param DefUseMBBI Iterator pointing at the destructive instruction.
/// \param RemoveMIs Set into which DefUseMI is inserted for deferred erasure.
/// \param IsMoveOrr If true, the mov's source register is unchanged between
///                  the mov and DefUseMI, so the movprfx can be emitted
///                  immediately before DefUseMI; otherwise it is emitted at
///                  the original mov position.
bool AArch64ExpandPseudo::optimizeMI(MachineInstr &MI, MachineInstr &DefUseMI,
                                     MachineBasicBlock &MBB,
                                     MachineBasicBlock::iterator MovMBBI,
                                     MachineBasicBlock::iterator DefUseMBBI,
                                     SmallPtrSet<MachineInstr *, 16> &RemoveMIs,
                                     bool IsMoveOrr) {
  MCPhysReg CopyDstReg = MI.getOperand(0).getReg();
  MCPhysReg CopySrcReg = MI.getOperand(1).getReg();
  unsigned Opcode = DefUseMI.getOpcode();
  uint64_t DType = TII->get(Opcode).TSFlags & AArch64::DestructiveInstTypeMask;
  Register DefUseDstReg = DefUseMI.getOperand(0).getReg();
  bool DstIsDead = DefUseMI.getOperand(0).isDead();
  bool UseRev = false;
  // Operand indices for the destructive instruction. Initialised to 0 so that
  // any path that fails to assign one of the indices used later is caught by
  // an out-of-bounds access in debug builds rather than reading garbage.
  unsigned PredIdx = 0, DOPIdx = 0, SrcIdx = 0, Src2Idx = 0, Src3Idx = 0;
  switch (DType) {
  case AArch64::DestructiveBinaryComm:
  case AArch64::DestructiveBinaryCommWithRev:
    if (DefUseDstReg == DefUseMI.getOperand(3).getReg()) {
      std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(1, 3, 2);
      UseRev = true;
      break;
    }
    [[fallthrough]];
  case AArch64::DestructiveBinary:
  case AArch64::DestructiveBinaryImm:
    std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(1, 2, 3);
    break;
  case AArch64::DestructiveUnaryPassthru:
    std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(2, 1, 3);
    break;
  case AArch64::DestructiveTernaryCommWithRev:
    std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 2, 3, 4);
    if (DefUseDstReg == DefUseMI.getOperand(3).getReg()) {
      std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 3, 4, 2);
      UseRev = true;
    } else if (DefUseDstReg == DefUseMI.getOperand(4).getReg()) {
      std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 4, 3, 2);
      UseRev = true;
    }
    break;
  case AArch64::DestructiveOther:
    switch (Opcode) {
    case AArch64::FMAD_ZPmZZ_D:
    case AArch64::FMAD_ZPmZZ_H:
    case AArch64::FMAD_ZPmZZ_S:
    case AArch64::FMSB_ZPmZZ_D:
    case AArch64::FMSB_ZPmZZ_H:
    case AArch64::FMSB_ZPmZZ_S:
    case AArch64::MAD_ZPmZZ_B:
    case AArch64::MAD_ZPmZZ_D:
    case AArch64::MAD_ZPmZZ_H:
    case AArch64::MAD_ZPmZZ_S:
    case AArch64::MLA_ZPmZZ_B:
    case AArch64::MLA_ZPmZZ_D:
    case AArch64::MLA_ZPmZZ_H:
    case AArch64::MLA_ZPmZZ_S:
    case AArch64::MLS_ZPmZZ_B:
    case AArch64::MLS_ZPmZZ_D:
    case AArch64::MLS_ZPmZZ_H:
    case AArch64::MLS_ZPmZZ_S:
    case AArch64::MSB_ZPmZZ_B:
    case AArch64::MSB_ZPmZZ_D:
    case AArch64::MSB_ZPmZZ_H:
    case AArch64::MSB_ZPmZZ_S:
    case AArch64::FNMAD_ZPmZZ_H:
    case AArch64::FNMAD_ZPmZZ_S:
    case AArch64::FNMAD_ZPmZZ_D:
    case AArch64::FNMSB_ZPmZZ_H:
    case AArch64::FNMSB_ZPmZZ_S:
    case AArch64::FNMSB_ZPmZZ_D:
      std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 2, 3, 4);
      break;
    case AArch64::FCMLA_ZPmZZ_H:
    case AArch64::FCMLA_ZPmZZ_S:
    case AArch64::FCMLA_ZPmZZ_D:
      std::tie(PredIdx, DOPIdx, SrcIdx, Src2Idx, Src3Idx) =
          std::make_tuple(1, 2, 3, 4, 5);
      break;
    case AArch64::SHADD_ZPmZ_B:
    case AArch64::SHADD_ZPmZ_H:
    case AArch64::SHADD_ZPmZ_S:
    case AArch64::SHADD_ZPmZ_D:
    case AArch64::UHADD_ZPmZ_B:
    case AArch64::UHADD_ZPmZ_H:
    case AArch64::UHADD_ZPmZ_S:
    case AArch64::UHADD_ZPmZ_D:
    case AArch64::SHSUB_ZPmZ_B:
    case AArch64::SHSUB_ZPmZ_H:
    case AArch64::SHSUB_ZPmZ_S:
    case AArch64::SHSUB_ZPmZ_D:
    case AArch64::UHSUB_ZPmZ_B:
    case AArch64::UHSUB_ZPmZ_H:
    case AArch64::UHSUB_ZPmZ_S:
    case AArch64::UHSUB_ZPmZ_D:
    case AArch64::SHSUBR_ZPmZ_B:
    case AArch64::SHSUBR_ZPmZ_H:
    case AArch64::SHSUBR_ZPmZ_S:
    case AArch64::SHSUBR_ZPmZ_D:
    case AArch64::UHSUBR_ZPmZ_B:
    case AArch64::UHSUBR_ZPmZ_H:
    case AArch64::UHSUBR_ZPmZ_S:
    case AArch64::UHSUBR_ZPmZ_D:
    case AArch64::SRHADD_ZPmZ_B:
    case AArch64::SRHADD_ZPmZ_H:
    case AArch64::SRHADD_ZPmZ_S:
    case AArch64::SRHADD_ZPmZ_D:
    case AArch64::URHADD_ZPmZ_B:
    case AArch64::URHADD_ZPmZ_H:
    case AArch64::URHADD_ZPmZ_S:
    case AArch64::URHADD_ZPmZ_D:
    case AArch64::SQADD_ZPmZ_B:
    case AArch64::SQADD_ZPmZ_H:
    case AArch64::SQADD_ZPmZ_S:
    case AArch64::SQADD_ZPmZ_D:
    case AArch64::UQADD_ZPmZ_B:
    case AArch64::UQADD_ZPmZ_H:
    case AArch64::UQADD_ZPmZ_S:
    case AArch64::UQADD_ZPmZ_D:
    case AArch64::SQSUB_ZPmZ_B:
    case AArch64::SQSUB_ZPmZ_H:
    case AArch64::SQSUB_ZPmZ_S:
    case AArch64::SQSUB_ZPmZ_D:
    case AArch64::UQSUB_ZPmZ_B:
    case AArch64::UQSUB_ZPmZ_H:
    case AArch64::UQSUB_ZPmZ_S:
    case AArch64::UQSUB_ZPmZ_D:
    case AArch64::SUQADD_ZPmZ_B:
    case AArch64::SUQADD_ZPmZ_H:
    case AArch64::SUQADD_ZPmZ_S:
    case AArch64::SUQADD_ZPmZ_D:
    case AArch64::USQADD_ZPmZ_B:
    case AArch64::USQADD_ZPmZ_H:
    case AArch64::USQADD_ZPmZ_S:
    case AArch64::USQADD_ZPmZ_D:
    case AArch64::SQSUBR_ZPmZ_B:
    case AArch64::SQSUBR_ZPmZ_H:
    case AArch64::SQSUBR_ZPmZ_S:
    case AArch64::SQSUBR_ZPmZ_D:
    case AArch64::UQSUBR_ZPmZ_B:
    case AArch64::UQSUBR_ZPmZ_H:
    case AArch64::UQSUBR_ZPmZ_S:
    case AArch64::UQSUBR_ZPmZ_D:
    case AArch64::ADDP_ZPmZ_B:
    case AArch64::ADDP_ZPmZ_H:
    case AArch64::ADDP_ZPmZ_S:
    case AArch64::ADDP_ZPmZ_D:
    case AArch64::SADALP_ZPmZ_H:
    case AArch64::SADALP_ZPmZ_S:
    case AArch64::SADALP_ZPmZ_D:
    case AArch64::UADALP_ZPmZ_H:
    case AArch64::UADALP_ZPmZ_S:
    case AArch64::UADALP_ZPmZ_D:
    case AArch64::SMAXP_ZPmZ_B:
    case AArch64::SMAXP_ZPmZ_H:
    case AArch64::SMAXP_ZPmZ_S:
    case AArch64::SMAXP_ZPmZ_D:
    case AArch64::UMAXP_ZPmZ_B:
    case AArch64::UMAXP_ZPmZ_H:
    case AArch64::UMAXP_ZPmZ_S:
    case AArch64::UMAXP_ZPmZ_D:
    case AArch64::SMINP_ZPmZ_B:
    case AArch64::SMINP_ZPmZ_H:
    case AArch64::SMINP_ZPmZ_S:
    case AArch64::SMINP_ZPmZ_D:
    case AArch64::UMINP_ZPmZ_B:
    case AArch64::UMINP_ZPmZ_H:
    case AArch64::UMINP_ZPmZ_S:
    case AArch64::UMINP_ZPmZ_D:
    case AArch64::FABD_ZPmZ_H:
    case AArch64::FABD_ZPmZ_S:
    case AArch64::FABD_ZPmZ_D:
    case AArch64::FADDP_ZPmZZ_H:
    case AArch64::FADDP_ZPmZZ_S:
    case AArch64::FADDP_ZPmZZ_D:
    case AArch64::FCADD_ZPmZ_H:
    case AArch64::FCADD_ZPmZ_S:
    case AArch64::FCADD_ZPmZ_D:
    case AArch64::FMAXNMP_ZPmZZ_H:
    case AArch64::FMAXNMP_ZPmZZ_S:
    case AArch64::FMAXNMP_ZPmZZ_D:
    case AArch64::FMINNMP_ZPmZZ_H:
    case AArch64::FMINNMP_ZPmZZ_S:
    case AArch64::FMINNMP_ZPmZZ_D:
    case AArch64::FMAXP_ZPmZZ_H:
    case AArch64::FMAXP_ZPmZZ_S:
    case AArch64::FMAXP_ZPmZZ_D:
    case AArch64::FMINP_ZPmZZ_H:
    case AArch64::FMINP_ZPmZZ_S:
    case AArch64::FMINP_ZPmZZ_D:
    case AArch64::FSCALE_ZPmZ_H:
    case AArch64::FSCALE_ZPmZ_S:
    case AArch64::FSCALE_ZPmZ_D:
    case AArch64::FMULX_ZPmZ_H:
    case AArch64::FMULX_ZPmZ_S:
    case AArch64::FMULX_ZPmZ_D:
    // Additional DestructiveOther instructions with the same operand layout
    // (Zda, Pg, Zn, Zm) -> (PredIdx=1, DOPIdx=2, SrcIdx=3).
    case AArch64::CLASTA_ZPZ_B:
    case AArch64::CLASTA_ZPZ_H:
    case AArch64::CLASTA_ZPZ_S:
    case AArch64::CLASTA_ZPZ_D:
    case AArch64::CLASTB_ZPZ_B:
    case AArch64::CLASTB_ZPZ_H:
    case AArch64::CLASTB_ZPZ_S:
    case AArch64::CLASTB_ZPZ_D:
    case AArch64::SPLICE_ZPZ_B:
    case AArch64::SPLICE_ZPZ_H:
    case AArch64::SPLICE_ZPZ_S:
    case AArch64::SPLICE_ZPZ_D:
      std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(1, 2, 3);
      break;
    case AArch64::SQABS_ZPmZ_B:
    case AArch64::SQABS_ZPmZ_H:
    case AArch64::SQABS_ZPmZ_S:
    case AArch64::SQABS_ZPmZ_D:
    case AArch64::SQNEG_ZPmZ_B:
    case AArch64::SQNEG_ZPmZ_H:
    case AArch64::SQNEG_ZPmZ_S:
    case AArch64::SQNEG_ZPmZ_D:
    // DestructiveOther with operands (Zd, $_Zd, Pg, Zn/imm) where the tied
    // def is operand 1 and the predicate is operand 2 -> (PredIdx=2,
    // DOPIdx=1, SrcIdx=3).
    case AArch64::CPY_ZPmI_B:
    case AArch64::CPY_ZPmI_H:
    case AArch64::CPY_ZPmI_S:
    case AArch64::CPY_ZPmI_D:
    case AArch64::FCPY_ZPmI_H:
    case AArch64::FCPY_ZPmI_S:
    case AArch64::FCPY_ZPmI_D:
    case AArch64::REVB_ZPmZ_H:
    case AArch64::REVB_ZPmZ_S:
    case AArch64::REVB_ZPmZ_D:
    case AArch64::REVH_ZPmZ_S:
    case AArch64::REVH_ZPmZ_D:
    case AArch64::REVW_ZPmZ_D:
    case AArch64::RBIT_ZPmZ_B:
    case AArch64::RBIT_ZPmZ_H:
    case AArch64::RBIT_ZPmZ_S:
    case AArch64::RBIT_ZPmZ_D:
      std::tie(PredIdx, DOPIdx, SrcIdx) = std::make_tuple(2, 1, 3);
      break;
    case AArch64::SABALB_ZZZ_D:
    case AArch64::SABALB_ZZZ_H:
    case AArch64::SABALB_ZZZ_S:
    case AArch64::SABALT_ZZZ_D:
    case AArch64::SABALT_ZZZ_H:
    case AArch64::SABALT_ZZZ_S:
    case AArch64::UABALB_ZZZ_D:
    case AArch64::UABALB_ZZZ_H:
    case AArch64::UABALB_ZZZ_S:
    case AArch64::UABALT_ZZZ_D:
    case AArch64::UABALT_ZZZ_H:
    case AArch64::UABALT_ZZZ_S:
    case AArch64::SABA_ZZZ_D:
    case AArch64::SABA_ZZZ_H:
    case AArch64::SABA_ZZZ_S:
    case AArch64::SABA_ZZZ_B:
    case AArch64::ADCLB_ZZZ_S:
    case AArch64::ADCLB_ZZZ_D:
    case AArch64::ADCLT_ZZZ_S:
    case AArch64::ADCLT_ZZZ_D:
    case AArch64::SBCLB_ZZZ_S:
    case AArch64::SBCLB_ZZZ_D:
    case AArch64::SBCLT_ZZZ_S:
    case AArch64::SBCLT_ZZZ_D:
    case AArch64::BSL_ZZZZ:
    case AArch64::BSL1N_ZZZZ:
    case AArch64::BSL2N_ZZZZ:
    case AArch64::NBSL_ZZZZ:
    case AArch64::SSRA_ZZI_B:
    case AArch64::SSRA_ZZI_H:
    case AArch64::SSRA_ZZI_S:
    case AArch64::SSRA_ZZI_D:
    case AArch64::USRA_ZZI_B:
    case AArch64::USRA_ZZI_H:
    case AArch64::USRA_ZZI_S:
    case AArch64::USRA_ZZI_D:
    case AArch64::SRSRA_ZZI_B:
    case AArch64::SRSRA_ZZI_H:
    case AArch64::SRSRA_ZZI_S:
    case AArch64::SRSRA_ZZI_D:
    case AArch64::URSRA_ZZI_B:
    case AArch64::URSRA_ZZI_H:
    case AArch64::URSRA_ZZI_S:
    case AArch64::URSRA_ZZI_D:
    case AArch64::EXT_ZZI:
    case AArch64::CADD_ZZI_B:
    case AArch64::CADD_ZZI_H:
    case AArch64::CADD_ZZI_S:
    case AArch64::CADD_ZZI_D:
    case AArch64::SQCADD_ZZI_B:
    case AArch64::SQCADD_ZZI_H:
    case AArch64::SQCADD_ZZI_S:
    case AArch64::SQCADD_ZZI_D:
    case AArch64::CMLA_ZZZ_B:
    case AArch64::CMLA_ZZZ_H:
    case AArch64::CMLA_ZZZ_S:
    case AArch64::CMLA_ZZZ_D:
    case AArch64::SMLALB_ZZZ_H:
    case AArch64::SMLALB_ZZZ_S:
    case AArch64::SMLALB_ZZZ_D:
    case AArch64::SMLALT_ZZZ_H:
    case AArch64::SMLALT_ZZZ_S:
    case AArch64::SMLALT_ZZZ_D:
    case AArch64::SMLSLB_ZZZ_H:
    case AArch64::SMLSLB_ZZZ_S:
    case AArch64::SMLSLB_ZZZ_D:
    case AArch64::SMLSLT_ZZZ_H:
    case AArch64::SMLSLT_ZZZ_S:
    case AArch64::SMLSLT_ZZZ_D:
    case AArch64::UMLSLB_ZZZ_H:
    case AArch64::UMLSLB_ZZZ_S:
    case AArch64::UMLSLB_ZZZ_D:
    case AArch64::UMLSLT_ZZZ_H:
    case AArch64::UMLSLT_ZZZ_S:
    case AArch64::UMLSLT_ZZZ_D:
    case AArch64::SQDMLALBT_ZZZ_H:
    case AArch64::SQDMLALBT_ZZZ_S:
    case AArch64::SQDMLALBT_ZZZ_D:
    case AArch64::SQDMLSLBT_ZZZ_H:
    case AArch64::SQDMLSLBT_ZZZ_S:
    case AArch64::SQDMLSLBT_ZZZ_D:
    case AArch64::SQRDCMLAH_ZZZ_B:
    case AArch64::SQRDCMLAH_ZZZ_H:
    case AArch64::SQRDCMLAH_ZZZ_S:
    case AArch64::SQRDCMLAH_ZZZ_D:
    case AArch64::SQDMLALB_ZZZ_H:
    case AArch64::SQDMLALB_ZZZ_S:
    case AArch64::SQDMLALB_ZZZ_D:
    case AArch64::SQDMLALT_ZZZ_H:
    case AArch64::SQDMLALT_ZZZ_S:
    case AArch64::SQDMLALT_ZZZ_D:
    case AArch64::SQDMLSLB_ZZZ_H:
    case AArch64::SQDMLSLB_ZZZ_S:
    case AArch64::SQDMLSLB_ZZZ_D:
    case AArch64::SQDMLSLT_ZZZ_H:
    case AArch64::SQDMLSLT_ZZZ_S:
    case AArch64::SQDMLSLT_ZZZ_D:
    case AArch64::SQRDMLAH_ZZZ_B:
    case AArch64::SQRDMLAH_ZZZ_H:
    case AArch64::SQRDMLAH_ZZZ_S:
    case AArch64::SQRDMLAH_ZZZ_D:
    case AArch64::SQRDMLSH_ZZZ_B:
    case AArch64::SQRDMLSH_ZZZ_H:
    case AArch64::SQRDMLSH_ZZZ_S:
    case AArch64::SQRDMLSH_ZZZ_D:
    case AArch64::XAR_ZZZI_B:
    case AArch64::XAR_ZZZI_H:
    case AArch64::XAR_ZZZI_S:
    case AArch64::XAR_ZZZI_D:
    case AArch64::EOR3_ZZZZ:
    case AArch64::BCAX_ZZZZ:
    case AArch64::FTMAD_ZZI_H:
    case AArch64::FTMAD_ZZI_S:
    case AArch64::FTMAD_ZZI_D:
    case AArch64::ADD_ZI_D:
    case AArch64::ADD_ZI_H:
    case AArch64::ADD_ZI_S:
    case AArch64::ADD_ZI_B:
    case AArch64::SUB_ZI_D:
    case AArch64::SUB_ZI_H:
    case AArch64::SUB_ZI_S:
    case AArch64::SUB_ZI_B:
    case AArch64::SUBR_ZI_D:
    case AArch64::SUBR_ZI_H:
    case AArch64::SUBR_ZI_S:
    case AArch64::SUBR_ZI_B:
    case AArch64::SQADD_ZI_B:
    case AArch64::SQADD_ZI_H:
    case AArch64::SQADD_ZI_S:
    case AArch64::SQADD_ZI_D:
    case AArch64::UQADD_ZI_B:
    case AArch64::UQADD_ZI_H:
    case AArch64::UQADD_ZI_S:
    case AArch64::UQADD_ZI_D:
    case AArch64::SQSUB_ZI_B:
    case AArch64::SQSUB_ZI_H:
    case AArch64::SQSUB_ZI_S:
    case AArch64::SQSUB_ZI_D:
    case AArch64::UQSUB_ZI_B:
    case AArch64::UQSUB_ZI_H:
    case AArch64::UQSUB_ZI_S:
    case AArch64::UQSUB_ZI_D:
    // DestructiveOther 3-register no-predicate instructions with operands
    // (Zda, $_Zda, Zn, Zm) -> (DOPIdx=1, SrcIdx=2, Src2Idx=3).
    case AArch64::UABA_ZZZ_B:
    case AArch64::UABA_ZZZ_H:
    case AArch64::UABA_ZZZ_S:
    case AArch64::UABA_ZZZ_D:
    case AArch64::SDOT_ZZZ_S:
    case AArch64::SDOT_ZZZ_D:
    case AArch64::UDOT_ZZZ_S:
    case AArch64::UDOT_ZZZ_D:
    case AArch64::USDOT_ZZZ:
    case AArch64::SMMLA_ZZZ:
    case AArch64::UMMLA_ZZZ:
    case AArch64::USMMLA_ZZZ:
    case AArch64::SDOT_ZZZ_HtoS:
    case AArch64::UDOT_ZZZ_HtoS:
    case AArch64::EORBT_ZZZ_B:
    case AArch64::EORBT_ZZZ_H:
    case AArch64::EORBT_ZZZ_S:
    case AArch64::EORBT_ZZZ_D:
    case AArch64::EORTB_ZZZ_B:
    case AArch64::EORTB_ZZZ_H:
    case AArch64::EORTB_ZZZ_S:
    case AArch64::EORTB_ZZZ_D:
    case AArch64::UMLALB_ZZZ_H:
    case AArch64::UMLALB_ZZZ_S:
    case AArch64::UMLALB_ZZZ_D:
    case AArch64::UMLALT_ZZZ_H:
    case AArch64::UMLALT_ZZZ_S:
    case AArch64::UMLALT_ZZZ_D:
    case AArch64::FDOT_ZZZ_S:
    case AArch64::FDOT_ZZZ_BtoH:
    case AArch64::FDOT_ZZZ_BtoS:
    case AArch64::FMLALB_ZZZ_SHH:
    case AArch64::FMLALT_ZZZ_SHH:
    case AArch64::FMLALB_ZZZ:
    case AArch64::FMLALT_ZZZ:
    case AArch64::FMLALLBB_ZZZ:
    case AArch64::FMLALLBT_ZZZ:
    case AArch64::FMLALLTB_ZZZ:
    case AArch64::FMLALLTT_ZZZ:
    case AArch64::MAD_CPA:
    case AArch64::MLA_CPA:
    case AArch64::EXTQ_ZZI:
    case AArch64::SQINCH_ZPiI:
    case AArch64::UQINCH_ZPiI:
    case AArch64::SQDECH_ZPiI:
    case AArch64::UQDECH_ZPiI:
    case AArch64::SQINCW_ZPiI:
    case AArch64::UQINCW_ZPiI:
    case AArch64::SQDECW_ZPiI:
    case AArch64::UQDECW_ZPiI:
      std::tie(DOPIdx, SrcIdx, Src2Idx) = std::make_tuple(1, 2, 3);
      break;
    // DestructiveOther 4-source no-predicate instructions with operands
    // (Zda, $_Zda, Zn, Zm, imm) -> (DOPIdx=1, SrcIdx=2, Src2Idx=3, Src3Idx=4).
    case AArch64::CDOT_ZZZ_S:
    case AArch64::CDOT_ZZZ_D:
    case AArch64::SDOT_ZZZI_S:
    case AArch64::SDOT_ZZZI_D:
    case AArch64::UDOT_ZZZI_S:
    case AArch64::UDOT_ZZZI_D:
    case AArch64::USDOT_ZZZI:
    case AArch64::SDOT_ZZZI_HtoS:
    case AArch64::UDOT_ZZZI_HtoS:
    case AArch64::MLA_ZZZI_H:
    case AArch64::MLA_ZZZI_S:
    case AArch64::MLA_ZZZI_D:
    case AArch64::MLS_ZZZI_H:
    case AArch64::MLS_ZZZI_S:
    case AArch64::MLS_ZZZI_D:
    case AArch64::SMLALB_ZZZI_S:
    case AArch64::SMLALB_ZZZI_D:
    case AArch64::SMLALT_ZZZI_S:
    case AArch64::SMLALT_ZZZI_D:
    case AArch64::SMLSLB_ZZZI_S:
    case AArch64::SMLSLB_ZZZI_D:
    case AArch64::SMLSLT_ZZZI_S:
    case AArch64::SMLSLT_ZZZI_D:
    case AArch64::UMLALB_ZZZI_S:
    case AArch64::UMLALB_ZZZI_D:
    case AArch64::UMLALT_ZZZI_S:
    case AArch64::UMLALT_ZZZI_D:
    case AArch64::UMLSLB_ZZZI_S:
    case AArch64::UMLSLB_ZZZI_D:
    case AArch64::UMLSLT_ZZZI_S:
    case AArch64::UMLSLT_ZZZI_D:
    case AArch64::SQDMLALB_ZZZI_S:
    case AArch64::SQDMLALB_ZZZI_D:
    case AArch64::SQDMLALT_ZZZI_S:
    case AArch64::SQDMLALT_ZZZI_D:
    case AArch64::SQDMLSLB_ZZZI_S:
    case AArch64::SQDMLSLB_ZZZI_D:
    case AArch64::SQDMLSLT_ZZZI_S:
    case AArch64::SQDMLSLT_ZZZI_D:
    case AArch64::SQRDMLAH_ZZZI_H:
    case AArch64::SQRDMLAH_ZZZI_S:
    case AArch64::SQRDMLAH_ZZZI_D:
    case AArch64::SQRDMLSH_ZZZI_H:
    case AArch64::SQRDMLSH_ZZZI_S:
    case AArch64::SQRDMLSH_ZZZI_D:
    case AArch64::FMLA_ZZZI_H:
    case AArch64::FMLA_ZZZI_S:
    case AArch64::FMLA_ZZZI_D:
    case AArch64::FMLS_ZZZI_H:
    case AArch64::FMLS_ZZZI_S:
    case AArch64::FMLS_ZZZI_D:
    case AArch64::FMLALB_ZZZI_SHH:
    case AArch64::FMLALT_ZZZI_SHH:
    case AArch64::FMLALB_ZZZI:
    case AArch64::FMLALT_ZZZI:
    case AArch64::FMLALLBB_ZZZI:
    case AArch64::FMLALLBT_ZZZI:
    case AArch64::FMLALLTB_ZZZI:
    case AArch64::FMLALLTT_ZZZI:
    case AArch64::FDOT_ZZZI_S:
    case AArch64::FDOT_ZZZI_BtoH:
    case AArch64::FDOT_ZZZI_BtoS:
      std::tie(DOPIdx, SrcIdx, Src2Idx, Src3Idx) = std::make_tuple(1, 2, 3, 4);
      break;
    // DestructiveOther 5-source no-predicate instructions with operands
    // (Zda, $_Zda, Zn, Zm, iop, imm) -> (DOPIdx=1, SrcIdx=2, Src2Idx=3,
    // Src3Idx=4); the 6th operand (rotation/imm) is copied explicitly in the
    // operand-building switch.
    case AArch64::CDOT_ZZZI_S:
    case AArch64::CDOT_ZZZI_D:
    case AArch64::FCMLA_ZZZI_H:
    case AArch64::FCMLA_ZZZI_S:
      std::tie(DOPIdx, SrcIdx, Src2Idx, Src3Idx) = std::make_tuple(1, 2, 3, 4);
      break;
    case AArch64::SMAX_ZI_B:
    case AArch64::SMAX_ZI_H:
    case AArch64::SMAX_ZI_S:
    case AArch64::SMAX_ZI_D:
    case AArch64::UMAX_ZI_B:
    case AArch64::UMAX_ZI_H:
    case AArch64::UMAX_ZI_S:
    case AArch64::UMAX_ZI_D:
    case AArch64::SMIN_ZI_B:
    case AArch64::SMIN_ZI_H:
    case AArch64::SMIN_ZI_S:
    case AArch64::SMIN_ZI_D:
    case AArch64::UMIN_ZI_B:
    case AArch64::UMIN_ZI_H:
    case AArch64::UMIN_ZI_S:
    case AArch64::UMIN_ZI_D:
    case AArch64::MUL_ZI_B:
    case AArch64::MUL_ZI_H:
    case AArch64::MUL_ZI_S:
    case AArch64::MUL_ZI_D:
    case AArch64::AND_ZI:
    case AArch64::EOR_ZI:
    case AArch64::ORR_ZI:
    case AArch64::INSR_ZR_B:
    case AArch64::INSR_ZR_H:
    case AArch64::INSR_ZR_S:
    case AArch64::INSR_ZR_D:
    case AArch64::INSR_ZV_B:
    case AArch64::INSR_ZV_H:
    case AArch64::INSR_ZV_S:
    case AArch64::INSR_ZV_D:
      std::tie(DOPIdx, SrcIdx) = std::make_tuple(1, 2);
      break;
    default:
      return false;
    }
    break;
  default:
    llvm_unreachable("Unsupported Destructive Operand type.");
  }
  // Resolve the reverse opcode (e.g. DIV -> DIVR) when the destructive
  // operand ended up being operand 3 (SrcIdx) of a commutative-with-rev
  // destructive instruction; this lets the resulting instruction use the
  // mov's destination as the destructive operand.
  if (UseRev) {
    int NewOpcode = AArch64::getSVERevInstr(Opcode);
    if (NewOpcode != -1)
      Opcode = NewOpcode;
    else if ((NewOpcode = AArch64::getSVENonRevInstr(Opcode)) != -1)
      // The candidate is already the reverse form (e.g. FSUBR), so map it
      // back to the forward form since we have swapped the source operands
      // into the forward order. Without this fallback we would emit the
      // reverse opcode with swapped sources, inverting the operation.
      Opcode = NewOpcode;
  }

  // Insert the movprfx + new destructive instruction either:
  //  - immediately before the original destructive instruction (when the
  //    mov's source register is still live and unchanged at that point), or
  //  - at the original mov position (when the source register may have been
  //    redefined between the mov and the destructive instruction).
  MachineInstrBuilder PRFX, DOP;
  MachineBasicBlock::iterator InsertPos = IsMoveOrr ? DefUseMBBI : MovMBBI;
  // The original mov is `ORR_ZZZ zD, zS, zS`; the source register appears in
  // operands 1 and 2. Preserve its kill/undef state on the MOVPRFX source so
  // that liveness is not lost (no false live-out of zS) and undef sources
  // stay undef. The movprfx takes over the mov's role as the consumer of zS,
  // so the kill flag is valid at the movprfx's position in both InsertPos
  // modes (when placed at the destructive instruction the scan has already
  // guaranteed zS is not redefined between the mov and the destructive).
  const MachineOperand &MovSrc1 = MI.getOperand(1);
  const MachineOperand &MovSrc2 = MI.getOperand(2);
  bool MovSrcKilled = MovSrc1.isKill() || MovSrc2.isKill();
  bool MovSrcUndef = MovSrc1.isUndef() || MovSrc2.isUndef();
  PRFX =
      BuildMI(MBB, InsertPos, MI.getDebugLoc(), TII->get(AArch64::MOVPRFX_ZZ))
          .addReg(CopyDstReg, RegState::Define)
          .addReg(CopySrcReg,
                  getKillRegState(MovSrcKilled) | getUndefRegState(MovSrcUndef),
                  MovSrc1.getSubReg());
  // After movprfx, the destructive operand of the new instruction is the
  // destination register itself (operand 0).
  DOPIdx = 0;

  DOP = BuildMI(MBB, InsertPos, DefUseMI.getDebugLoc(), TII->get(Opcode))
            .addReg(
                DefUseDstReg,
                RegState::Define | getDeadRegState(DstIsDead) |
                    getRenamableRegState(DefUseMI.getOperand(0).isRenamable()));
  DOP.setMIFlags(DefUseMI.getFlags());

  switch (DType) {
  case AArch64::DestructiveUnaryPassthru:
    DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
        .add(DefUseMI.getOperand(PredIdx))
        .add(DefUseMI.getOperand(SrcIdx));
    break;
  case AArch64::DestructiveBinary:
  case AArch64::DestructiveBinaryImm:
  case AArch64::DestructiveBinaryComm:
  case AArch64::DestructiveBinaryCommWithRev:
    DOP.add(DefUseMI.getOperand(PredIdx))
        .addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
        .add(DefUseMI.getOperand(SrcIdx));
    break;
  case AArch64::DestructiveTernaryCommWithRev:
    DOP.add(DefUseMI.getOperand(PredIdx))
        .addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
        .add(DefUseMI.getOperand(SrcIdx))
        .add(DefUseMI.getOperand(Src2Idx));
    break;
  case AArch64::DestructiveOther:
    switch (Opcode) {
    default:
      // Should not happen: the operand-index switch above already rejected
      // unsupported DestructiveOther opcodes before any BuildMI. But the two
      // switch tables are maintained independently, so defensively remove the
      // already-inserted PRFX/DOP and bail rather than leaving dangling
      // instructions in the MBB (which would later be mis-bundled).
      DOP->eraseFromParent();
      PRFX->eraseFromParent();
      return false;
    case AArch64::FMAD_ZPmZZ_D:
    case AArch64::FMAD_ZPmZZ_H:
    case AArch64::FMAD_ZPmZZ_S:
    case AArch64::FMSB_ZPmZZ_D:
    case AArch64::FMSB_ZPmZZ_H:
    case AArch64::FMSB_ZPmZZ_S:
    case AArch64::MAD_ZPmZZ_B:
    case AArch64::MAD_ZPmZZ_D:
    case AArch64::MAD_ZPmZZ_H:
    case AArch64::MAD_ZPmZZ_S:
    case AArch64::MLA_ZPmZZ_B:
    case AArch64::MLA_ZPmZZ_D:
    case AArch64::MLA_ZPmZZ_H:
    case AArch64::MLA_ZPmZZ_S:
    case AArch64::MLS_ZPmZZ_B:
    case AArch64::MLS_ZPmZZ_D:
    case AArch64::MLS_ZPmZZ_H:
    case AArch64::MLS_ZPmZZ_S:
    case AArch64::MSB_ZPmZZ_B:
    case AArch64::MSB_ZPmZZ_D:
    case AArch64::MSB_ZPmZZ_H:
    case AArch64::MSB_ZPmZZ_S:
    case AArch64::FNMAD_ZPmZZ_H:
    case AArch64::FNMAD_ZPmZZ_S:
    case AArch64::FNMAD_ZPmZZ_D:
    case AArch64::FNMSB_ZPmZZ_H:
    case AArch64::FNMSB_ZPmZZ_S:
    case AArch64::FNMSB_ZPmZZ_D:
      DOP.add(DefUseMI.getOperand(PredIdx))
          .addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(Src2Idx));
      break;
    case AArch64::FCMLA_ZPmZZ_H:
    case AArch64::FCMLA_ZPmZZ_S:
    case AArch64::FCMLA_ZPmZZ_D:
      DOP.add(DefUseMI.getOperand(PredIdx))
          .addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(Src2Idx))
          .add(DefUseMI.getOperand(Src3Idx));
      break;
    case AArch64::SHADD_ZPmZ_B:
    case AArch64::SHADD_ZPmZ_H:
    case AArch64::SHADD_ZPmZ_S:
    case AArch64::SHADD_ZPmZ_D:
    case AArch64::UHADD_ZPmZ_B:
    case AArch64::UHADD_ZPmZ_H:
    case AArch64::UHADD_ZPmZ_S:
    case AArch64::UHADD_ZPmZ_D:
    case AArch64::SHSUB_ZPmZ_B:
    case AArch64::SHSUB_ZPmZ_H:
    case AArch64::SHSUB_ZPmZ_S:
    case AArch64::SHSUB_ZPmZ_D:
    case AArch64::UHSUB_ZPmZ_B:
    case AArch64::UHSUB_ZPmZ_H:
    case AArch64::UHSUB_ZPmZ_S:
    case AArch64::UHSUB_ZPmZ_D:
    case AArch64::SHSUBR_ZPmZ_B:
    case AArch64::SHSUBR_ZPmZ_H:
    case AArch64::SHSUBR_ZPmZ_S:
    case AArch64::SHSUBR_ZPmZ_D:
    case AArch64::UHSUBR_ZPmZ_B:
    case AArch64::UHSUBR_ZPmZ_H:
    case AArch64::UHSUBR_ZPmZ_S:
    case AArch64::UHSUBR_ZPmZ_D:
    case AArch64::SRHADD_ZPmZ_B:
    case AArch64::SRHADD_ZPmZ_H:
    case AArch64::SRHADD_ZPmZ_S:
    case AArch64::SRHADD_ZPmZ_D:
    case AArch64::URHADD_ZPmZ_B:
    case AArch64::URHADD_ZPmZ_H:
    case AArch64::URHADD_ZPmZ_S:
    case AArch64::URHADD_ZPmZ_D:
    case AArch64::SQADD_ZPmZ_B:
    case AArch64::SQADD_ZPmZ_H:
    case AArch64::SQADD_ZPmZ_S:
    case AArch64::SQADD_ZPmZ_D:
    case AArch64::UQADD_ZPmZ_B:
    case AArch64::UQADD_ZPmZ_H:
    case AArch64::UQADD_ZPmZ_S:
    case AArch64::UQADD_ZPmZ_D:
    case AArch64::SQSUB_ZPmZ_B:
    case AArch64::SQSUB_ZPmZ_H:
    case AArch64::SQSUB_ZPmZ_S:
    case AArch64::SQSUB_ZPmZ_D:
    case AArch64::UQSUB_ZPmZ_B:
    case AArch64::UQSUB_ZPmZ_H:
    case AArch64::UQSUB_ZPmZ_S:
    case AArch64::UQSUB_ZPmZ_D:
    case AArch64::SUQADD_ZPmZ_B:
    case AArch64::SUQADD_ZPmZ_H:
    case AArch64::SUQADD_ZPmZ_S:
    case AArch64::SUQADD_ZPmZ_D:
    case AArch64::USQADD_ZPmZ_B:
    case AArch64::USQADD_ZPmZ_H:
    case AArch64::USQADD_ZPmZ_S:
    case AArch64::USQADD_ZPmZ_D:
    case AArch64::SQSUBR_ZPmZ_B:
    case AArch64::SQSUBR_ZPmZ_H:
    case AArch64::SQSUBR_ZPmZ_S:
    case AArch64::SQSUBR_ZPmZ_D:
    case AArch64::UQSUBR_ZPmZ_B:
    case AArch64::UQSUBR_ZPmZ_H:
    case AArch64::UQSUBR_ZPmZ_S:
    case AArch64::UQSUBR_ZPmZ_D:
    case AArch64::ADDP_ZPmZ_B:
    case AArch64::ADDP_ZPmZ_H:
    case AArch64::ADDP_ZPmZ_S:
    case AArch64::ADDP_ZPmZ_D:
    case AArch64::SADALP_ZPmZ_H:
    case AArch64::SADALP_ZPmZ_S:
    case AArch64::SADALP_ZPmZ_D:
    case AArch64::UADALP_ZPmZ_H:
    case AArch64::UADALP_ZPmZ_S:
    case AArch64::UADALP_ZPmZ_D:
    case AArch64::SMAXP_ZPmZ_B:
    case AArch64::SMAXP_ZPmZ_H:
    case AArch64::SMAXP_ZPmZ_S:
    case AArch64::SMAXP_ZPmZ_D:
    case AArch64::UMAXP_ZPmZ_B:
    case AArch64::UMAXP_ZPmZ_H:
    case AArch64::UMAXP_ZPmZ_S:
    case AArch64::UMAXP_ZPmZ_D:
    case AArch64::SMINP_ZPmZ_B:
    case AArch64::SMINP_ZPmZ_H:
    case AArch64::SMINP_ZPmZ_S:
    case AArch64::SMINP_ZPmZ_D:
    case AArch64::UMINP_ZPmZ_B:
    case AArch64::UMINP_ZPmZ_H:
    case AArch64::UMINP_ZPmZ_S:
    case AArch64::UMINP_ZPmZ_D:
    case AArch64::FABD_ZPmZ_H:
    case AArch64::FABD_ZPmZ_S:
    case AArch64::FABD_ZPmZ_D:
    case AArch64::FADDP_ZPmZZ_H:
    case AArch64::FADDP_ZPmZZ_S:
    case AArch64::FADDP_ZPmZZ_D:
    case AArch64::FMAXNMP_ZPmZZ_H:
    case AArch64::FMAXNMP_ZPmZZ_S:
    case AArch64::FMAXNMP_ZPmZZ_D:
    case AArch64::FMINNMP_ZPmZZ_H:
    case AArch64::FMINNMP_ZPmZZ_S:
    case AArch64::FMINNMP_ZPmZZ_D:
    case AArch64::FMAXP_ZPmZZ_H:
    case AArch64::FMAXP_ZPmZZ_S:
    case AArch64::FMAXP_ZPmZZ_D:
    case AArch64::FMINP_ZPmZZ_H:
    case AArch64::FMINP_ZPmZZ_S:
    case AArch64::FMINP_ZPmZZ_D:
    case AArch64::FSCALE_ZPmZ_H:
    case AArch64::FSCALE_ZPmZ_S:
    case AArch64::FSCALE_ZPmZ_D:
    case AArch64::FMULX_ZPmZ_H:
    case AArch64::FMULX_ZPmZ_S:
    case AArch64::FMULX_ZPmZ_D:
    case AArch64::CLASTA_ZPZ_B:
    case AArch64::CLASTA_ZPZ_H:
    case AArch64::CLASTA_ZPZ_S:
    case AArch64::CLASTA_ZPZ_D:
    case AArch64::CLASTB_ZPZ_B:
    case AArch64::CLASTB_ZPZ_H:
    case AArch64::CLASTB_ZPZ_S:
    case AArch64::CLASTB_ZPZ_D:
    case AArch64::SPLICE_ZPZ_B:
    case AArch64::SPLICE_ZPZ_H:
    case AArch64::SPLICE_ZPZ_S:
    case AArch64::SPLICE_ZPZ_D:
      DOP.add(DefUseMI.getOperand(PredIdx))
          .addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx));
      break;
    case AArch64::FCADD_ZPmZ_H:
    case AArch64::FCADD_ZPmZ_S:
    case AArch64::FCADD_ZPmZ_D:
      DOP.add(DefUseMI.getOperand(PredIdx))
          .addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(SrcIdx + 1));
      break;
    case AArch64::SQABS_ZPmZ_B:
    case AArch64::SQABS_ZPmZ_H:
    case AArch64::SQABS_ZPmZ_S:
    case AArch64::SQABS_ZPmZ_D:
    case AArch64::SQNEG_ZPmZ_B:
    case AArch64::SQNEG_ZPmZ_H:
    case AArch64::SQNEG_ZPmZ_S:
    case AArch64::SQNEG_ZPmZ_D:
    case AArch64::FCPY_ZPmI_H:
    case AArch64::FCPY_ZPmI_S:
    case AArch64::FCPY_ZPmI_D:
    case AArch64::REVB_ZPmZ_H:
    case AArch64::REVB_ZPmZ_S:
    case AArch64::REVB_ZPmZ_D:
    case AArch64::REVH_ZPmZ_S:
    case AArch64::REVH_ZPmZ_D:
    case AArch64::REVW_ZPmZ_D:
    case AArch64::RBIT_ZPmZ_B:
    case AArch64::RBIT_ZPmZ_H:
    case AArch64::RBIT_ZPmZ_S:
    case AArch64::RBIT_ZPmZ_D:
      DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(PredIdx))
          .add(DefUseMI.getOperand(SrcIdx));
      break;
    case AArch64::CPY_ZPmI_B:
    case AArch64::CPY_ZPmI_H:
    case AArch64::CPY_ZPmI_S:
    case AArch64::CPY_ZPmI_D:
      DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(PredIdx))
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(SrcIdx + 1));
      break;
    case AArch64::SABALB_ZZZ_D:
    case AArch64::SABALB_ZZZ_H:
    case AArch64::SABALB_ZZZ_S:
    case AArch64::SABALT_ZZZ_D:
    case AArch64::SABALT_ZZZ_H:
    case AArch64::SABALT_ZZZ_S:
    case AArch64::UABALB_ZZZ_D:
    case AArch64::UABALB_ZZZ_H:
    case AArch64::UABALB_ZZZ_S:
    case AArch64::UABALT_ZZZ_D:
    case AArch64::UABALT_ZZZ_H:
    case AArch64::UABALT_ZZZ_S:
    case AArch64::SABA_ZZZ_D:
    case AArch64::SABA_ZZZ_H:
    case AArch64::SABA_ZZZ_S:
    case AArch64::SABA_ZZZ_B:
    case AArch64::ADCLB_ZZZ_S:
    case AArch64::ADCLB_ZZZ_D:
    case AArch64::ADCLT_ZZZ_S:
    case AArch64::ADCLT_ZZZ_D:
    case AArch64::SBCLB_ZZZ_S:
    case AArch64::SBCLB_ZZZ_D:
    case AArch64::SBCLT_ZZZ_S:
    case AArch64::SBCLT_ZZZ_D:
    case AArch64::BSL_ZZZZ:
    case AArch64::BSL1N_ZZZZ:
    case AArch64::BSL2N_ZZZZ:
    case AArch64::NBSL_ZZZZ:
    case AArch64::SSRA_ZZI_B:
    case AArch64::SSRA_ZZI_H:
    case AArch64::SSRA_ZZI_S:
    case AArch64::SSRA_ZZI_D:
    case AArch64::USRA_ZZI_B:
    case AArch64::USRA_ZZI_H:
    case AArch64::USRA_ZZI_S:
    case AArch64::USRA_ZZI_D:
    case AArch64::SRSRA_ZZI_B:
    case AArch64::SRSRA_ZZI_H:
    case AArch64::SRSRA_ZZI_S:
    case AArch64::SRSRA_ZZI_D:
    case AArch64::URSRA_ZZI_B:
    case AArch64::URSRA_ZZI_H:
    case AArch64::URSRA_ZZI_S:
    case AArch64::URSRA_ZZI_D:
    case AArch64::EXT_ZZI:
    case AArch64::CADD_ZZI_B:
    case AArch64::CADD_ZZI_H:
    case AArch64::CADD_ZZI_S:
    case AArch64::CADD_ZZI_D:
    case AArch64::SQCADD_ZZI_B:
    case AArch64::SQCADD_ZZI_H:
    case AArch64::SQCADD_ZZI_S:
    case AArch64::SQCADD_ZZI_D:
    case AArch64::SMLALB_ZZZ_H:
    case AArch64::SMLALB_ZZZ_S:
    case AArch64::SMLALB_ZZZ_D:
    case AArch64::SMLALT_ZZZ_H:
    case AArch64::SMLALT_ZZZ_S:
    case AArch64::SMLALT_ZZZ_D:
    case AArch64::SMLSLB_ZZZ_H:
    case AArch64::SMLSLB_ZZZ_S:
    case AArch64::SMLSLB_ZZZ_D:
    case AArch64::SMLSLT_ZZZ_H:
    case AArch64::SMLSLT_ZZZ_S:
    case AArch64::SMLSLT_ZZZ_D:
    case AArch64::UMLSLB_ZZZ_H:
    case AArch64::UMLSLB_ZZZ_S:
    case AArch64::UMLSLB_ZZZ_D:
    case AArch64::UMLSLT_ZZZ_H:
    case AArch64::UMLSLT_ZZZ_S:
    case AArch64::UMLSLT_ZZZ_D:
    case AArch64::SQDMLALBT_ZZZ_H:
    case AArch64::SQDMLALBT_ZZZ_S:
    case AArch64::SQDMLALBT_ZZZ_D:
    case AArch64::SQDMLSLBT_ZZZ_H:
    case AArch64::SQDMLSLBT_ZZZ_S:
    case AArch64::SQDMLSLBT_ZZZ_D:
    case AArch64::SQDMLALB_ZZZ_H:
    case AArch64::SQDMLALB_ZZZ_S:
    case AArch64::SQDMLALB_ZZZ_D:
    case AArch64::SQDMLALT_ZZZ_H:
    case AArch64::SQDMLALT_ZZZ_S:
    case AArch64::SQDMLALT_ZZZ_D:
    case AArch64::SQDMLSLB_ZZZ_H:
    case AArch64::SQDMLSLB_ZZZ_S:
    case AArch64::SQDMLSLB_ZZZ_D:
    case AArch64::SQDMLSLT_ZZZ_H:
    case AArch64::SQDMLSLT_ZZZ_S:
    case AArch64::SQDMLSLT_ZZZ_D:
    case AArch64::SQRDMLAH_ZZZ_B:
    case AArch64::SQRDMLAH_ZZZ_H:
    case AArch64::SQRDMLAH_ZZZ_S:
    case AArch64::SQRDMLAH_ZZZ_D:
    case AArch64::SQRDMLSH_ZZZ_B:
    case AArch64::SQRDMLSH_ZZZ_H:
    case AArch64::SQRDMLSH_ZZZ_S:
    case AArch64::SQRDMLSH_ZZZ_D:
    case AArch64::XAR_ZZZI_B:
    case AArch64::XAR_ZZZI_H:
    case AArch64::XAR_ZZZI_S:
    case AArch64::XAR_ZZZI_D:
    case AArch64::EOR3_ZZZZ:
    case AArch64::BCAX_ZZZZ:
    case AArch64::FTMAD_ZZI_H:
    case AArch64::FTMAD_ZZI_S:
    case AArch64::FTMAD_ZZI_D:
    case AArch64::ADD_ZI_B:
    case AArch64::ADD_ZI_D:
    case AArch64::ADD_ZI_H:
    case AArch64::ADD_ZI_S:
    case AArch64::SUB_ZI_B:
    case AArch64::SUB_ZI_D:
    case AArch64::SUB_ZI_H:
    case AArch64::SUB_ZI_S:
    case AArch64::SUBR_ZI_B:
    case AArch64::SUBR_ZI_H:
    case AArch64::SUBR_ZI_S:
    case AArch64::SUBR_ZI_D:
    case AArch64::SQADD_ZI_B:
    case AArch64::SQADD_ZI_H:
    case AArch64::SQADD_ZI_S:
    case AArch64::SQADD_ZI_D:
    case AArch64::UQADD_ZI_B:
    case AArch64::UQADD_ZI_H:
    case AArch64::UQADD_ZI_S:
    case AArch64::UQADD_ZI_D:
    case AArch64::SQSUB_ZI_B:
    case AArch64::SQSUB_ZI_H:
    case AArch64::SQSUB_ZI_S:
    case AArch64::SQSUB_ZI_D:
    case AArch64::UQSUB_ZI_B:
    case AArch64::UQSUB_ZI_H:
    case AArch64::UQSUB_ZI_S:
    case AArch64::UQSUB_ZI_D:
    case AArch64::UABA_ZZZ_B:
    case AArch64::UABA_ZZZ_H:
    case AArch64::UABA_ZZZ_S:
    case AArch64::UABA_ZZZ_D:
    case AArch64::SDOT_ZZZ_S:
    case AArch64::SDOT_ZZZ_D:
    case AArch64::UDOT_ZZZ_S:
    case AArch64::UDOT_ZZZ_D:
    case AArch64::USDOT_ZZZ:
    case AArch64::SMMLA_ZZZ:
    case AArch64::UMMLA_ZZZ:
    case AArch64::USMMLA_ZZZ:
    case AArch64::SDOT_ZZZ_HtoS:
    case AArch64::UDOT_ZZZ_HtoS:
    case AArch64::EORBT_ZZZ_B:
    case AArch64::EORBT_ZZZ_H:
    case AArch64::EORBT_ZZZ_S:
    case AArch64::EORBT_ZZZ_D:
    case AArch64::EORTB_ZZZ_B:
    case AArch64::EORTB_ZZZ_H:
    case AArch64::EORTB_ZZZ_S:
    case AArch64::EORTB_ZZZ_D:
    case AArch64::UMLALB_ZZZ_H:
    case AArch64::UMLALB_ZZZ_S:
    case AArch64::UMLALB_ZZZ_D:
    case AArch64::UMLALT_ZZZ_H:
    case AArch64::UMLALT_ZZZ_S:
    case AArch64::UMLALT_ZZZ_D:
    case AArch64::FDOT_ZZZ_S:
    case AArch64::FDOT_ZZZ_BtoH:
    case AArch64::FDOT_ZZZ_BtoS:
    case AArch64::FMLALB_ZZZ_SHH:
    case AArch64::FMLALT_ZZZ_SHH:
    case AArch64::FMLALB_ZZZ:
    case AArch64::FMLALT_ZZZ:
    case AArch64::FMLALLBB_ZZZ:
    case AArch64::FMLALLBT_ZZZ:
    case AArch64::FMLALLTB_ZZZ:
    case AArch64::FMLALLTT_ZZZ:
    case AArch64::MAD_CPA:
    case AArch64::MLA_CPA:
    case AArch64::EXTQ_ZZI:
    case AArch64::SQINCH_ZPiI:
    case AArch64::UQINCH_ZPiI:
    case AArch64::SQDECH_ZPiI:
    case AArch64::UQDECH_ZPiI:
    case AArch64::SQINCW_ZPiI:
    case AArch64::UQINCW_ZPiI:
    case AArch64::SQDECW_ZPiI:
    case AArch64::UQDECW_ZPiI:
      DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(Src2Idx));
      break;
    case AArch64::CMLA_ZZZ_B:
    case AArch64::CMLA_ZZZ_H:
    case AArch64::CMLA_ZZZ_S:
    case AArch64::CMLA_ZZZ_D:
    case AArch64::SQRDCMLAH_ZZZ_B:
    case AArch64::SQRDCMLAH_ZZZ_H:
    case AArch64::SQRDCMLAH_ZZZ_S:
    case AArch64::SQRDCMLAH_ZZZ_D:
      DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(Src2Idx))
          .add(DefUseMI.getOperand(Src2Idx + 1));
      break;
    // 4-source no-predicate: (Zda, $_Zda, Zn, Zm, imm/iop).
    case AArch64::CDOT_ZZZ_S:
    case AArch64::CDOT_ZZZ_D:
    case AArch64::SDOT_ZZZI_S:
    case AArch64::SDOT_ZZZI_D:
    case AArch64::UDOT_ZZZI_S:
    case AArch64::UDOT_ZZZI_D:
    case AArch64::USDOT_ZZZI:
    case AArch64::SDOT_ZZZI_HtoS:
    case AArch64::UDOT_ZZZI_HtoS:
    case AArch64::MLA_ZZZI_H:
    case AArch64::MLA_ZZZI_S:
    case AArch64::MLA_ZZZI_D:
    case AArch64::MLS_ZZZI_H:
    case AArch64::MLS_ZZZI_S:
    case AArch64::MLS_ZZZI_D:
    case AArch64::SMLALB_ZZZI_S:
    case AArch64::SMLALB_ZZZI_D:
    case AArch64::SMLALT_ZZZI_S:
    case AArch64::SMLALT_ZZZI_D:
    case AArch64::SMLSLB_ZZZI_S:
    case AArch64::SMLSLB_ZZZI_D:
    case AArch64::SMLSLT_ZZZI_S:
    case AArch64::SMLSLT_ZZZI_D:
    case AArch64::UMLALB_ZZZI_S:
    case AArch64::UMLALB_ZZZI_D:
    case AArch64::UMLALT_ZZZI_S:
    case AArch64::UMLALT_ZZZI_D:
    case AArch64::UMLSLB_ZZZI_S:
    case AArch64::UMLSLB_ZZZI_D:
    case AArch64::UMLSLT_ZZZI_S:
    case AArch64::UMLSLT_ZZZI_D:
    case AArch64::SQDMLALB_ZZZI_S:
    case AArch64::SQDMLALB_ZZZI_D:
    case AArch64::SQDMLALT_ZZZI_S:
    case AArch64::SQDMLALT_ZZZI_D:
    case AArch64::SQDMLSLB_ZZZI_S:
    case AArch64::SQDMLSLB_ZZZI_D:
    case AArch64::SQDMLSLT_ZZZI_S:
    case AArch64::SQDMLSLT_ZZZI_D:
    case AArch64::SQRDMLAH_ZZZI_H:
    case AArch64::SQRDMLAH_ZZZI_S:
    case AArch64::SQRDMLAH_ZZZI_D:
    case AArch64::SQRDMLSH_ZZZI_H:
    case AArch64::SQRDMLSH_ZZZI_S:
    case AArch64::SQRDMLSH_ZZZI_D:
    case AArch64::FMLA_ZZZI_H:
    case AArch64::FMLA_ZZZI_S:
    case AArch64::FMLA_ZZZI_D:
    case AArch64::FMLS_ZZZI_H:
    case AArch64::FMLS_ZZZI_S:
    case AArch64::FMLS_ZZZI_D:
    case AArch64::FMLALB_ZZZI_SHH:
    case AArch64::FMLALT_ZZZI_SHH:
    case AArch64::FMLALB_ZZZI:
    case AArch64::FMLALT_ZZZI:
    case AArch64::FMLALLBB_ZZZI:
    case AArch64::FMLALLBT_ZZZI:
    case AArch64::FMLALLTB_ZZZI:
    case AArch64::FMLALLTT_ZZZI:
    case AArch64::FDOT_ZZZI_S:
    case AArch64::FDOT_ZZZI_BtoH:
    case AArch64::FDOT_ZZZI_BtoS:
      DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(Src2Idx))
          .add(DefUseMI.getOperand(Src3Idx));
      break;
    // 5-source no-predicate: (Zda, $_Zda, Zn, Zm, iop, imm) — the 6th
    // operand (rotation/index) is copied explicitly.
    case AArch64::CDOT_ZZZI_S:
    case AArch64::CDOT_ZZZI_D:
    case AArch64::FCMLA_ZZZI_H:
    case AArch64::FCMLA_ZZZI_S:
      DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx))
          .add(DefUseMI.getOperand(Src2Idx))
          .add(DefUseMI.getOperand(Src3Idx))
          .add(DefUseMI.getOperand(Src3Idx + 1));
      break;
    case AArch64::SMAX_ZI_B:
    case AArch64::SMAX_ZI_H:
    case AArch64::SMAX_ZI_S:
    case AArch64::SMAX_ZI_D:
    case AArch64::UMAX_ZI_B:
    case AArch64::UMAX_ZI_H:
    case AArch64::UMAX_ZI_S:
    case AArch64::UMAX_ZI_D:
    case AArch64::SMIN_ZI_B:
    case AArch64::SMIN_ZI_H:
    case AArch64::SMIN_ZI_S:
    case AArch64::SMIN_ZI_D:
    case AArch64::UMIN_ZI_B:
    case AArch64::UMIN_ZI_H:
    case AArch64::UMIN_ZI_S:
    case AArch64::UMIN_ZI_D:
    case AArch64::MUL_ZI_B:
    case AArch64::MUL_ZI_S:
    case AArch64::MUL_ZI_D:
    case AArch64::MUL_ZI_H:
    case AArch64::AND_ZI:
    case AArch64::EOR_ZI:
    case AArch64::ORR_ZI:
    case AArch64::INSR_ZR_B:
    case AArch64::INSR_ZR_H:
    case AArch64::INSR_ZR_S:
    case AArch64::INSR_ZR_D:
    case AArch64::INSR_ZV_B:
    case AArch64::INSR_ZV_H:
    case AArch64::INSR_ZV_S:
    case AArch64::INSR_ZV_D:
      DOP.addReg(DefUseMI.getOperand(DOPIdx).getReg(), RegState::Kill)
          .add(DefUseMI.getOperand(SrcIdx));
      break;
    }
    break;
  }

  // Bundle the movprfx and the newly created destructive instruction together
  // so the scheduler treats them as one unit, and transfer the implicit
  // operands of whichever original instruction is being removed:
  //  - When IsMoveOrr is true, the movprfx is placed at the destructive
  //    instruction's position, so the original mov (MI) is the instruction
  //    being replaced and its implicit operands are transferred.
  //  - When IsMoveOrr is false, the movprfx is placed at the original mov
  //    position, so the destructive instruction (DefUseMI) farther down is
  //    being replaced and its implicit operands are transferred.
  // DefUseMI is always removed (deferred via RemoveMIs) because it has been
  // replaced by the new DOP; the original mov MI is erased immediately.
  // Transfer implicit operands BEFORE finalizing the bundle: finalizeBundle
  // derives the BUNDLE instruction's external defs/uses from the bundled
  // instructions' operands, so any implicit operand added afterwards would be
  // missing from the BUNDLE and cause liveness/metadata inconsistency. This
  // mirrors the ordering in expand_DestructiveOp above.
  if (IsMoveOrr) {
    transferImpOps(MI, PRFX, DOP);
    finalizeBundle(MBB, PRFX->getIterator(), DefUseMBBI->getIterator());
  } else {
    transferImpOps(DefUseMI, PRFX, DOP);
    finalizeBundle(MBB, PRFX->getIterator(), MovMBBI->getIterator());
  }
  RemoveMIs.insert(&DefUseMI);
  MI.eraseFromParent();
  return true;
}

bool AArch64ExpandPseudo::isInSpecificInstOpcList(
    const ArrayRef<unsigned> &SpecificInstOpcList, unsigned UseOpcode) {
  assert(llvm::is_sorted(SpecificInstOpcList) &&
         "SpecificInstOpcList must be sorted for binary search");
  const unsigned *Opc = llvm::lower_bound(SpecificInstOpcList, UseOpcode);
  return Opc != SpecificInstOpcList.end() && *Opc == UseOpcode;
}

/// Driver for the mov-to-movprfx transformation. After delegating to the
/// regular pseudo-expansion `expandMI` overload, this overload looks for a
/// `mov zD, zS` (encoded as ORR_ZZZ with both source operands equal) followed
/// within `TraversalInstThreshold` instructions by a destructive instruction
/// that uses zD, and rewrites the pair into `movprfx zD, zS; <destructive>`.
///
/// The transformation is currently gated on the target CPU being "hip12",
/// where the movprfx + destructive form is performance-beneficial. The
/// `RemoveMIs` set collects destructive instructions that have been replaced
/// by the rewrite so that they can be erased after the MBB traversal has
/// completed (erasing them in-place would invalidate the traversal iterator).
bool AArch64ExpandPseudo::expandMI(MachineBasicBlock &MBB,
                                   MachineBasicBlock::iterator MBBI,
                                   MachineBasicBlock::iterator &NextMBBI,
                                   SmallPtrSet<MachineInstr *, 16> &RemoveMIs) {
  if (expandMI(MBB, MBBI, NextMBBI))
    return true;

  MachineInstr &MI = *MBBI;
  const TargetRegisterInfo *TRI =
      MBB.getParent()->getSubtarget().getRegisterInfo();
  unsigned Opcode = MI.getOpcode();
  // Only consider plain register moves encoded as `ORR_ZZZ zD, zS, zS`.
  if (TransformMovToMovprfx &&
      MBB.getParent()->getSubtarget().getCPU() == "hip12" &&
      Opcode == AArch64::ORR_ZZZ && !MI.getOperand(0).isDead() &&
      MI.getOperand(1).getReg() == MI.getOperand(2).getReg()) {
    MCPhysReg CopyDstReg = MI.getOperand(0).getReg();
    MCPhysReg CopySrcReg = MI.getOperand(1).getReg();

    MachineBasicBlock::iterator NMBBI = std::next(MBBI), E = MBB.end();
    unsigned TraversalCount = 0;
    // MovOrrInst starts true and is set to false if any instruction between
    // the mov and the candidate destructive instruction redefines CopySrcReg.
    // When it remains true the movprfx can be emitted directly at the
    // destructive instruction's position; otherwise it must stay where the
    // original mov was.
    bool MovOrrInst = true;
    while (NMBBI != E) {
      if (TraversalCount >= TraversalInstThreshold)
        return false;
      if (RemoveMIs.count(&*NMBBI)) {
        ++NMBBI;
        continue;
      }

      ++TraversalCount;
      MachineInstr &NMI = *NMBBI;

      // Scan the candidate instruction's operands:
      //  - If any operand defines CopySrcReg, the mov's source value has been
      //    clobbered before this point, so MovOrrInst becomes false.
      //  - Track whether the candidate references CopyDstReg at all and how
      //    many times; the destructive instruction must use CopyDstReg
      //    exactly twice (once as the tied def, once as the destructive src).
      bool FindSameCopyDstReg = false;
      unsigned SameCopyDstRegNum = 0;
      for (unsigned OpIdx = 0; OpIdx < NMI.getNumOperands(); ++OpIdx) {
        if (!NMI.getOperand(OpIdx).isReg())
          continue;
        // Use regsOverlap for CopyDstReg: an instruction writing a V-register
        // that aliases a Z-register CopyDstReg must be treated as touching the
        // mov's destination, otherwise the scan could skip a partial clobber
        // of the mov'd value and miscompile.
        if (TRI->regsOverlap(NMI.getOperand(OpIdx).getReg(), CopyDstReg)) {
          ++SameCopyDstRegNum;
          FindSameCopyDstReg = true;
        }
      }
      // A call or inline-asm clobbers registers through a regmask operand,
      // which isReg() returns false for, so the operand loop above skips it.
      // Use modifiesRegister (which accounts for regmask clobbers as well as
      // overlapping explicit defs) to detect when the mov's source value has
      // been clobbered before this point; otherwise a call between the mov
      // and the destructive candidate would let the rewrite emit a movprfx
      // that reads the now-destroyed CopySrcReg and miscompile.
      if (NMI.modifiesRegister(CopySrcReg, TRI))
        MovOrrInst = false;

      // Not a use of the mov's destination; keep scanning forward.
      if (!FindSameCopyDstReg) {
        ++NMBBI;
        continue;
      }

      // If the mov's source has been redefined, additionally verify that none
      // of the candidate instruction's operand registers is redefined by an
      // instruction between the mov and the candidate. If any are, the
      // transformation would change semantics and we bail out.
      if (!MovOrrInst) {
        for (unsigned OpIdx = 0; OpIdx < NMI.getNumOperands(); ++OpIdx) {
          if (!NMI.getOperand(OpIdx).isReg())
            continue;
          MCPhysReg OperandReg = NMI.getOperand(OpIdx).getReg();
          // Bail if any instruction between the mov and the candidate
          // redefines an operand register of the candidate. Use
          // modifiesRegister so that regmask clobbers from calls/inline-asm
          // are also caught, mirroring the CopySrcReg check above.
          for (MachineBasicBlock::iterator I = std::next(MBBI); I != NMBBI;
               ++I) {
            if (I->modifiesRegister(OperandReg, TRI))
              return false;
          }
        }
      }

      unsigned UseOpcode = NMI.getOpcode();
      uint64_t DType =
          TII->get(UseOpcode).TSFlags & AArch64::DestructiveInstTypeMask;
      if (DType == AArch64::NotDestructive)
        return false;
      // Long-latency destructive instructions (e.g. fsqrt) deliberately use a
      // plain unbundled MOV (see expand_DestructiveOp's long-latency branch) so
      // the destructive instruction can schedule independently of the move.
      // Don't undo that by folding such a mov+<long-latency> pair back into a
      // bundled movprfx+<long-latency>; leave the plain MOV in place.
      if (isInSpecificInstOpcList(LongLatencyInstOpcode, UseOpcode))
        return false;
      // The mov-to-movprfx rewrite can only place CopyDstReg in the
      // destructive operand slot (it becomes the destination via movprfx).
      // If CopyDstReg already appears as a *non-destructive* source operand
      // of the candidate, the rewrite would either be a no-op or, worse,
      // corrupt the result (e.g. `mov z0, z3; bic z0, p0/m, z2, z0` would
      // turn into `movprfx z0, z3; bic z0, p0/m, z0, z0`, losing z2). Bail
      // out in that case instead of relying on an assert: the assert is a
      // no-op in release builds and would silently miscompile.
      auto IsCopyDstReg = [&](const MachineOperand &MO) {
        return MO.isReg() && TRI->regsOverlap(MO.getReg(), CopyDstReg);
      };
      if (DType == AArch64::DestructiveBinary) {
        // DestructiveBinary: PredIdx=1, DOPIdx=2, SrcIdx=3. CopyDstReg must
        // not be operand 3 (the second, non-destructive source).
        if (NMI.getNumOperands() > 3 && IsCopyDstReg(NMI.getOperand(3)))
          return false;
      }
      if (DType == AArch64::DestructiveOther) {
        // For DestructiveOther instructions, refuse to transform if
        // CopyDstReg appears in operand 3 or 4 (the additional source
        // operands); doing so would require a more involved rewrite.
        if (NMI.getNumOperands() > 4 &&
            ((NMI.getOperand(3).isReg() &&
              TRI->regsOverlap(NMI.getOperand(3).getReg(), CopyDstReg)) ||
             (NMI.getOperand(4).isReg() &&
              TRI->regsOverlap(NMI.getOperand(4).getReg(), CopyDstReg))))
          return false;
      }

      // The candidate must reference CopyDstReg exactly twice (def + use),
      // operand 0 must be a tied register definition, and it must be tied to
      // an operand with index >= 1 (i.e. the destructive operand).
      if (SameCopyDstRegNum != 2 || !NMI.getOperand(0).isReg() ||
          !NMI.getOperand(0).isTied() || NMI.findTiedOperandIdx(0) < 1 ||
          NMI.getOperand(0).getReg() != CopyDstReg)
        return false;
      return optimizeMI(MI, NMI, MBB, MBBI, NMBBI, RemoveMIs, MovOrrInst);
    }
    return false;
  }
  return false;
}

/// Iterate over the instructions in basic block MBB and expand any
/// pseudo instructions.  Return true if anything was modified.
bool AArch64ExpandPseudo::expandMBB(MachineBasicBlock &MBB) {
  bool Modified = false;

  // RemoveMIs collects destructive instructions that have been replaced by
  // the mov-to-movprfx rewrite; they are erased after the traversal so that
  // iterator invalidation does not disturb the in-progress MBB scan.
  SmallPtrSet<MachineInstr *, 16> RemoveMIs;
  MachineBasicBlock::iterator MBBI = MBB.begin(), E = MBB.end();
  while (MBBI != E) {
    MachineBasicBlock::iterator NMBBI = std::next(MBBI);
    // In addition to real pseudo instructions, also feed `ORR_ZZZ` movs to
    // the new expandMI overload so it can attempt the mov -> movprfx rewrite.
    // Skip instructions that are already queued for removal.
    if ((MBBI->isPseudo() || MBBI->getOpcode() == AArch64::ORR_ZZZ) &&
        !RemoveMIs.count(&*MBBI))
      Modified |= expandMI(MBB, MBBI, NMBBI, RemoveMIs);
    MBBI = NMBBI;
  }

  for (MachineInstr *MI : RemoveMIs)
    MI->eraseFromParent();

  return Modified;
}

bool AArch64ExpandPseudo::runOnMachineFunction(MachineFunction &MF) {
  TII = static_cast<const AArch64InstrInfo *>(MF.getSubtarget().getInstrInfo());

  bool Modified = false;
  for (auto &MBB : MF)
    Modified |= expandMBB(MBB);
  return Modified;
}

/// Returns an instance of the pseudo instruction expansion pass.
FunctionPass *llvm::createAArch64ExpandPseudoPass() {
  return new AArch64ExpandPseudo();
}
