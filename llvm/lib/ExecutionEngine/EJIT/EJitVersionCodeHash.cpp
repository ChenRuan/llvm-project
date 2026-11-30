// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitVersionCodeHash.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/JITLink/aarch64.h"
#include "llvm/ExecutionEngine/JITLink/x86_64.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/SHA256.h"
#include <mutex>

using namespace llvm;
using namespace llvm::jitlink;
using namespace llvm::ejit;

namespace {
using Status = VersionHashStatus;
constexpr unsigned MaxNodes = 65536, MaxEdges = 8192, MaxName = 512;
constexpr uint64_t MaxEntry = 1 << 20, MaxExec = 16 << 20;

bool executable(const Section &S) {
  return (S.getMemProt() & orc::MemProt::Exec) != orc::MemProt::None;
}

void word(SHA256 &H, uint64_t N) {
  uint8_t Bytes[8];
  support::endian::write64le(Bytes, N);
  H.update(Bytes);
}

void field(SHA256 &H, StringRef S) {
  word(H, S.size());
  H.update(S);
}

// Mask only the bits written by the corresponding JITLink fixup.
// Unhandled fixups have no normalized digest.
struct Fixup {
  unsigned Width = 0;
  uint32_t ImmMask = 0;
};
Fixup fixup(Triple::ArchType Arch, Edge::Kind K) {
  if (Arch == Triple::x86_64) {
    switch (K) {
    case x86_64::Pointer64:
    case x86_64::Delta64:
      return {8, 0};
    case x86_64::Pointer32:
    case x86_64::Pointer32Signed:
    case x86_64::BranchPCRel32:
    case x86_64::BranchPCRel32ToPtrJumpStub:
    case x86_64::BranchPCRel32ToPtrJumpStubBypassable:
    case x86_64::PCRel32:
    case x86_64::Delta32:
      return {4, 0};
    default:
      return {};
    }
  }
  switch (K) {
  case aarch64::Pointer64:
  case aarch64::Delta64:
    return {8, 0};
  case aarch64::Pointer32:
  case aarch64::Delta32:
    return {4, 0};
  case aarch64::Branch26PCRel:
    return {4, 0x03ffffff};
  case aarch64::TestAndBranch14PCRel:
    return {4, 0x0007ffe0};
  case aarch64::CondBranch19PCRel:
    return {4, 0x00ffffe0};
  case aarch64::Page21:
    return {4, 0x60ffffe0};
  case aarch64::PageOffset12:
    return {4, 0x003ffc00};
  default:
    return {};
  }
}

Status targetEvidence(SHA256 &H, const Symbol &S, const Symbol &Root) {
  if (S.isDefined() && &S.getBlock() == &Root.getBlock() &&
      S.getOffset() >= Root.getOffset() &&
      S.getOffset() - Root.getOffset() < Root.getSize()) {
    field(H, "internal-entry-offset");
    word(H, S.getOffset() - Root.getOffset());
    return Status::Ok;
  }
  // In particular, do not collapse anonymous stubs or GOT cells to a
  // synthetic section name. Out-of-entry dependencies are not recursively
  // hashed; pin named targets to their actual address as well as their name.
  // Thus entry_norm describes placement-normalized entry bytes plus bindings,
  // not pure opcode shape: rebinding the same name can change the digest.
  if (!S.hasName())
    return Status::UnsupportedTarget;
  if ((*S.getName()).size() > MaxName)
    return Status::Budget;
  field(H, S.isDefined()    ? "defined"
           : S.isAbsolute() ? "absolute"
                            : "external");
  field(H, *S.getName());
  word(H, S.getAddress().getValue());
  return Status::Ok;
}

Status normalize(LinkGraph &G, const Symbol &Root, ArrayRef<char> Bytes,
                 VersionCodeHash &R) {
  const auto Arch = G.getTargetTriple().getArch();
  // Even an edge-free entry must not claim normalization on an unknown ISA.
  // On supported ISAs zero entry relocations is a valid Ok result: all bytes
  // remain literal and EntryRelocations reports zero.
  if (Arch != Triple::aarch64 && Arch != Triple::aarch64_be &&
      Arch != Triple::x86_64)
    return Status::UnsupportedArch;
  const Block &B = Root.getBlock();
  if (B.edges_size() > MaxEdges)
    return Status::Budget;
  const uint64_t Start = Root.getOffset(), End = Start + Bytes.size();
  SmallVector<const Edge *, 16> Edges;
  for (const Edge &E : B.edges()) {
    if (!E.isRelocation() || E.getOffset() >= End)
      continue;
    Fixup F = fixup(Arch, E.getKind());
    if (E.getOffset() < Start && F.Width && F.Width <= Start - E.getOffset())
      continue;
    Edges.push_back(&E);
  }
  llvm::sort(Edges,
             [](auto *A, auto *B) { return A->getOffset() < B->getOffset(); });
  SHA256 H;
  field(H, "EJIT-entry-fixups-v1");
  field(H, Triple::getArchTypeName(Arch));
  word(H, Bytes.size());
  word(H, Edges.size());
  R.EntryRelocations = Edges.size();
  uint64_t Cursor = 0;
  StringRef Content(Bytes.data(), Bytes.size());
  for (auto *E : Edges) {
    const uint64_t O = E->getOffset();
    R.EdgeKind = E->getKind();
    R.EdgeOffset = int64_t(O) - int64_t(Start);
    auto F = fixup(Arch, E->getKind());
    if (!F.Width)
      return Status::UnsupportedEdge;
    if (O < Start + Cursor || F.Width > End - O)
      return Status::InvalidFixup;
    const uint64_t Rel = O - Start;
    field(H, Content.slice(Cursor, Rel));
    word(H, Rel);
    word(H, E->getKind());
    word(H, E->getAddend());
    auto S = targetEvidence(H, E->getTarget(), Root);
    if (S != Status::Ok)
      return S;
    if (F.ImmMask) {
      // A64 instruction fetch is little endian on both LE and BE targets.
      uint32_t Insn = support::endian::read32le(Content.data() + Rel);
      word(H, Insn & ~F.ImmMask);
    }
    Cursor = Rel + F.Width;
  }
  field(H, Content.drop_front(Cursor));
  R.Normalized = H.final();
  R.EdgeKind = 0;
  R.EdgeOffset = 0;
  return Status::Ok;
}

VersionCodeHash unavailable(Status S) {
  VersionCodeHash R;
  R.RawStatus = R.ExecStatus = R.NormalizedStatus = S;
  return R;
}

// Matches the SRE dump-store lock. Unlike a static store the plugin lives on
// the heap, so its atomic lock word must be initialized explicitly.
class TicketMutex {
  EJitAtomicU32 Held{0u};

public:
  void lock() {
    uint32_t Expected = 0;
    while (!Held.compareExchange(Expected, 1u))
      Expected = 0;
  }
  void unlock() { Held.storeRelease(0u); }
};

class HashPlugin final : public orc::LinkGraphLinkingLayer::Plugin {
  using MR = orc::MaterializationResponsibility;
  std::function<std::optional<VersionCodeHashRequest>(StringRef)> Resolve;
  std::function<void(uint64_t, VersionCodeHash)> Sink;
  TicketMutex Mutex;
  DenseMap<MR *, uint64_t> Pending;

public:
  HashPlugin(decltype(Resolve) Resolve, decltype(Sink) Sink)
      : Resolve(std::move(Resolve)), Sink(std::move(Sink)) {}

  void modifyPassConfig(MR &Resp, LinkGraph &,
                        PassConfiguration &Cfg) override {
    auto Req = Resolve(Resp.getTargetJITDylib().getName());
    if (!Req)
      return;
    bool Inserted = false;
    {
      std::lock_guard<TicketMutex> Lock(Mutex);
      if (Pending.size() < 16384 && Req->Root.size() <= MaxName)
        Inserted = Pending.try_emplace(&Resp, Req->Sequence).second;
    }
    if (!Inserted) {
      Sink(Req->Sequence, unavailable(Status::Budget));
      return;
    }
    Cfg.PostFixupPasses.push_back(
        [Ticket = std::move(*Req), Deliver = Sink](LinkGraph &G) {
          Deliver(Ticket.Sequence, computeVersionCodeHash(G, Ticket.Root));
          return Error::success();
        });
  }

  Error notifyEmitted(MR &Resp) override {
    std::lock_guard<TicketMutex> Lock(Mutex);
    Pending.erase(&Resp);
    return Error::success();
  }

  Error notifyFailed(MR &Resp) override {
    uint64_t Seq;
    {
      std::lock_guard<TicketMutex> Lock(Mutex);
      auto I = Pending.find(&Resp);
      if (I == Pending.end())
        return Error::success();
      Seq = I->second;
      Pending.erase(I);
    }
    auto R = unavailable(Status::LinkFailed);
    R.Stage = VersionCodeHashStage::LinkFailed;
    Sink(Seq, R);
    return Error::success();
  }

  Error notifyRemovingResources(orc::JITDylib &, orc::ResourceKey) override {
    return Error::success();
  }
  void notifyTransferringResources(orc::JITDylib &, orc::ResourceKey,
                                   orc::ResourceKey) override {}
};
} // namespace

VersionCodeHash llvm::ejit::computeVersionCodeHash(LinkGraph &G,
                                                   StringRef Name) {
  VersionCodeHash R;
  auto Limited = [] {
    auto R = unavailable(Status::Budget);
    R.Stage = VersionCodeHashStage::LinkedImage;
    return R;
  };
  R.Stage = VersionCodeHashStage::LinkedImage;
  if (Name.size() > MaxName)
    return Limited();
  SmallVector<const Block *, 16> Exec;
  const Symbol *Root = nullptr;
  bool Ambiguous = false;
  unsigned Nodes = 0;
  for (auto &Sec : G.sections()) {
    if (++Nodes > MaxNodes)
      return Limited();
    auto N = Sec.getName();
    const bool Stub = N == "$__STUBS" || N == ".plt" || N == "__TEXT,__stubs";
    const bool GOT = N == "$__GOT" || N == ".got" || N == ".got.plt" ||
                     N == "__DATA_CONST,__got" || N == "__DATA,__got";
    for (const Block *B : Sec.blocks()) {
      if (++Nodes > MaxNodes)
        return Limited();
      uint64_t Len = B->getSize();
      if (Stub) {
        ++R.StubBlocks;
        if (Len > UINT64_MAX - R.StubBytes)
          return Limited();
        R.StubBytes += Len;
      }
      if (GOT) {
        ++R.GOTBlocks;
        if (Len > UINT64_MAX - R.GOTBytes)
          return Limited();
        R.GOTBytes += Len;
      }
      if (executable(Sec) && Len) {
        if (Len > UINT64_MAX - R.ExecBytes)
          return Limited();
        R.ExecBytes += Len;
        Exec.push_back(B);
      }
    }
    for (const Symbol *S : Sec.symbols()) {
      if (++Nodes > MaxNodes)
        return Limited();
      if (S->hasName() && *S->getName() == Name) {
        Ambiguous |= Root != nullptr;
        Root = S;
      }
    }
  }
  R.ExecStatus = R.ExecBytes > MaxExec ? Status::Budget
                 : Exec.empty()        ? Status::InvalidEntry
                                       : Status::Ok;
  if (R.ExecStatus == Status::Ok) {
    llvm::sort(Exec, [](auto *A, auto *B) {
      return A->getAddress() < B->getAddress();
    });
    SHA256 H;
    uint64_t PrevEnd = 0;
    for (auto *B : Exec) {
      uint64_t VA = B->getAddress().getValue();
      if (B->isZeroFill() || VA < PrevEnd || B->getSize() > UINT64_MAX - VA) {
        R.ExecStatus = Status::InvalidEntry;
        break;
      }
      PrevEnd = VA + B->getSize();
      H.update(StringRef(B->getContent().data(), B->getSize()));
    }
    if (R.ExecStatus == Status::Ok)
      R.ExecRaw = H.final();
  }
  if (Ambiguous)
    R.RawStatus = Status::AmbiguousRoot;
  else if (!Root)
    R.RawStatus = Status::MissingRoot;
  else if (!Root->isCallable() || !executable(Root->getBlock().getSection()) ||
           Root->getBlock().isZeroFill() || !Root->getSize() ||
           Root->getOffset() > Root->getBlock().getSize() ||
           Root->getSize() > Root->getBlock().getSize() - Root->getOffset())
    R.RawStatus = Status::InvalidEntry;
  else {
    R.EntryAddress = Root->getAddress().getValue();
    R.EntryBytes = Root->getSize();
    R.RawStatus = R.EntryBytes > MaxEntry ? Status::Budget : Status::Ok;
  }
  R.NormalizedStatus = R.RawStatus;
  if (R.RawStatus == Status::Ok) {
    auto Bytes =
        Root->getBlock().getContent().slice(Root->getOffset(), Root->getSize());
    R.Raw = SHA256::hash(
        {reinterpret_cast<const uint8_t *>(Bytes.data()), Bytes.size()});
    R.NormalizedStatus = normalize(G, *Root, Bytes, R);
  }
  return R;
}

std::shared_ptr<orc::LinkGraphLinkingLayer::Plugin>
llvm::ejit::createVersionCodeHashPlugin(
    std::function<std::optional<VersionCodeHashRequest>(StringRef)> Resolve,
    std::function<void(uint64_t, VersionCodeHash)> Sink) {
  return std::make_shared<HashPlugin>(std::move(Resolve), std::move(Sink));
}

const char *llvm::ejit::versionHashStatusName(VersionHashStatus S) {
  switch (S) {
  case Status::NotCaptured:
    return "not-captured";
  case Status::Ok:
    return "ok";
  case Status::MissingRoot:
    return "missing-root";
  case Status::AmbiguousRoot:
    return "ambiguous-root";
  case Status::InvalidEntry:
    return "invalid-range";
  case Status::Budget:
    return "budget";
  case Status::UnsupportedArch:
    return "unsupported-arch";
  case Status::UnsupportedEdge:
    return "unsupported-edge";
  case Status::UnsupportedTarget:
    return "unsupported-target";
  case Status::InvalidFixup:
    return "invalid-fixup";
  case Status::LinkFailed:
    return "link-failed";
  }
  return "unknown";
}
