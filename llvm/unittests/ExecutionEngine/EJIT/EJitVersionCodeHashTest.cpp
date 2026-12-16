//===-- EJitVersionCodeHashTest.cpp - Linked-code hash tests --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitVersionCodeHash.h"
#include "llvm/ExecutionEngine/JITLink/aarch64.h"
#include "llvm/ExecutionEngine/JITLink/x86_64.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/SHA256.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::jitlink;
using namespace llvm::ejit;

namespace {
using S = VersionHashStatus;
struct Graph {
  LinkGraph G;
  Section &Text;
  Graph(const char *TT = "x86_64-linux-gnu")
      : G("hash-test", std::make_shared<orc::SymbolStringPool>(), Triple(TT),
          SubtargetFeatures(), getGenericEdgeKindName),
        Text(G.createSection(".text",
                             orc::MemProt::Read | orc::MemProt::Exec)) {}

  Block &bytes(Section &Sec, uint64_t VA, StringRef Data) {
    auto &B = G.createMutableContentBlock(Sec, Data.size(),
                                          orc::ExecutorAddr(VA), 1, 0);
    llvm::copy(Data, B.getAlreadyMutableContent().begin());
    return B;
  }
  void root(Block &B, unsigned Start = 0, unsigned Len = 0) {
    G.addDefinedSymbol(B, Start, "entry", Len ? Len : B.getSize(),
                       Linkage::Strong, Scope::Default, true, true);
  }
  Symbol &target(StringRef Name, uint64_t VA) {
    return G.addAbsoluteSymbol(Name, orc::ExecutorAddr(VA), 0, Linkage::Strong,
                               Scope::Default, true);
  }
  VersionCodeHash hash() { return computeVersionCodeHash(G, "entry"); }
};

auto digest(StringRef Bytes) {
  return SHA256::hash(
      {reinterpret_cast<const uint8_t *>(Bytes.data()), Bytes.size()});
}

TEST(EJitVersionCodeHash, EntryAndExecUseOnlyDefinedScopes) {
  Graph F;
  auto &Stub = F.G.createSection("$__STUBS", orc::MemProt::Exec);
  auto &Got = F.G.createSection("$__GOT", orc::MemProt::Read);
  auto &Data = F.G.createSection(".rodata", orc::MemProt::Read);
  F.bytes(Stub, 0x9000, "stub");
  F.bytes(Got, 0x5000, "pointer!");
  auto &D = F.bytes(Data, 0x2000, "rodata");
  auto &B = F.bytes(F.Text, 0x1000, "xentryy");
  F.root(B, 1, 5);
  auto R = F.hash();
  EXPECT_EQ(R.RawStatus, S::Ok);
  EXPECT_EQ(R.ExecStatus, S::Ok);
  EXPECT_EQ(R.Raw, digest("entry"));
  EXPECT_EQ(R.EntryAddress, 0x1001u);
  EXPECT_EQ(R.ExecRaw, digest("xentryystub"));
  EXPECT_EQ(R.EntryBytes, 5u);
  EXPECT_EQ(R.ExecBytes, 11u);
  EXPECT_EQ(R.GOTBlocks, 1u);
  EXPECT_EQ(R.GOTBytes, 8u);
  EXPECT_EQ(R.StubBlocks, 1u);
  EXPECT_EQ(R.StubBytes, 4u);
  D.getAlreadyMutableContent()[0] = 'X';
  EXPECT_EQ(F.hash().ExecRaw, R.ExecRaw);
}

VersionCodeHash call(uint64_t VA, StringRef Name, uint64_t Target,
                     char Opcode = char(0xe8)) {
  Graph F;
  char Bytes[5] = {Opcode};
  support::endian::write32le(Bytes + 1, uint32_t(Target - (VA + 5)));
  auto &B = F.bytes(F.Text, VA, StringRef(Bytes, 5));
  F.root(B);
  B.addEdge(x86_64::BranchPCRel32, 1, F.target(Name, Target), 0);
  auto R = F.hash();
  EXPECT_EQ(R.NormalizedStatus, S::Ok);
  EXPECT_EQ(R.Raw, digest(StringRef(Bytes, 5)));
  EXPECT_EQ(StringRef(B.getContent().data(), 5), StringRef(Bytes, 5));
  return R;
}

TEST(EJitVersionCodeHash, PlacementAndTargetEvidenceAreDistinct) {
  auto A = call(0x1000, "target", 0x4000);
  auto B = call(0x2000, "target", 0x4000);
  EXPECT_NE(A.Raw, B.Raw);
  EXPECT_EQ(A.Normalized, B.Normalized);
  auto C = call(0x1000, "other", 0x4000);
  EXPECT_EQ(C.Raw, A.Raw);
  EXPECT_NE(C.Normalized, A.Normalized);
  EXPECT_NE(A.Normalized, call(0x2000, "target", 0x5000).Normalized);
  EXPECT_NE(A.Normalized,
            call(0x1000, "target", 0x4000, char(0xe9)).Normalized);
}

TEST(EJitVersionCodeHash, A64InstructionsAreLittleEndianOnBothTargets) {
  for (auto TT : {"aarch64-linux-gnu", "aarch64_be-linux-gnu"}) {
    auto Branch = [&](uint64_t VA, uint32_t Opcode) {
      Graph F(TT);
      char Bytes[4];
      support::endian::write32le(Bytes, Opcode | ((0x4000 - VA) >> 2));
      auto &B = F.bytes(F.Text, VA, StringRef(Bytes, 4));
      F.root(B);
      B.addEdge(aarch64::Branch26PCRel, 0, F.target("target", 0x4000), 0);
      auto R = F.hash();
      EXPECT_EQ(R.NormalizedStatus, S::Ok);
      EXPECT_EQ(R.Raw, digest(StringRef(Bytes, 4)));
      return R;
    };
    auto BL = Branch(0x1000, 0x94000000);
    auto Relocated = Branch(0x2000, 0x94000000);
    EXPECT_NE(BL.Raw, Relocated.Raw);
    EXPECT_EQ(BL.Normalized, Relocated.Normalized);
    EXPECT_NE(BL.Normalized, Branch(0x1000, 0x14000000).Normalized);
  }
}

TEST(EJitVersionCodeHash, UnsupportedRelocationPreservesRawNotNormalized) {
  Graph F;
  auto &B = F.bytes(F.Text, 0x1000, "12345678");
  F.root(B);
  B.addEdge(x86_64::Size64, 0, F.target("target", 0x4000), 0);
  auto R = F.hash();
  EXPECT_EQ(R.RawStatus, S::Ok);
  EXPECT_EQ(R.ExecRaw, R.Raw);
  EXPECT_EQ(R.NormalizedStatus, S::UnsupportedEdge);
  EXPECT_EQ(R.EdgeKind, x86_64::Size64);
}

TEST(EJitVersionCodeHash, AnonymousOutOfEntryTargetIsNotGuessed) {
  Graph F;
  auto &B = F.bytes(F.Text, 0x1000, "12345678");
  auto &Other = F.bytes(F.Text, 0x2000, "other");
  auto &Target = F.G.addAnonymousSymbol(Other, 0, 5, true, true);
  F.root(B);
  B.addEdge(x86_64::BranchPCRel32, 1, Target, 0);
  EXPECT_EQ(F.hash().NormalizedStatus, S::UnsupportedTarget);
}

TEST(EJitVersionCodeHash, InvalidAndBoundedRangesNeverGuessEntryEnd) {
  Graph F;
  auto &B = F.bytes(F.Text, 0x1000, "12345678");
  EXPECT_EQ(F.hash().RawStatus, S::MissingRoot);
  F.root(B, 2, 4);
  auto &T = F.target("target", 0x4000);
  B.addEdge(x86_64::Delta32, 1, T, 0);
  EXPECT_EQ(F.hash().NormalizedStatus, S::InvalidFixup);
  for (unsigned I = 0; I < 8192; ++I)
    B.addEdge(Edge::KeepAlive, 0, T, 0);
  EXPECT_EQ(F.hash().RawStatus, S::Ok);
  EXPECT_EQ(F.hash().NormalizedStatus, S::Budget);
}
} // namespace
