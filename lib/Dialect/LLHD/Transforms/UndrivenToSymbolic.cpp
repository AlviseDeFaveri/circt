//===- UndrivenToSymbolic.cpp - Replace undriven signals with symbols -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "circt/Dialect/Comb/CombOps.h"
#include "circt/Dialect/HW/HWOps.h"
#include "circt/Dialect/HW/HWTypes.h"
#include "circt/Dialect/LLHD/LLHDOps.h"
#include "circt/Dialect/LLHD/LLHDPasses.h"
#include "circt/Dialect/Verif/VerifOps.h"
#include "llvm/ADT/TypeSwitch.h"
#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "llhd-undriven-to-symbolic"

namespace circt {
namespace llhd {
#define GEN_PASS_DEF_UNDRIVENTOSYMBOLICPASS
#include "circt/Dialect/LLHD/LLHDPasses.h.inc"
} // namespace llhd
} // namespace circt

using namespace mlir;
using namespace circt;
using namespace llhd;

/// Check if an undriven net of this kind has no defined value. Other kinds
/// either resolve to a known value (e.g. `tri0`, `supply1`), or have semantics
/// that a free variable does not capture (e.g. `trireg`).
static bool isFreeWhenUndriven(NetKind kind) {
  switch (kind) {
  case NetKind::Tri:
  case NetKind::TriAnd:
  case NetKind::TriOr:
  case NetKind::UWire:
  case NetKind::Wire:
  case NetKind::WAnd:
  case NetKind::WOr:
    return true;
  default:
    return false;
  }
}

/// Check if a signal or net is only ever probed or projected into, but not
/// driven.
static bool
isOnlyProbedOrProjected(Value signal,
                        SmallVectorImpl<ProbeLikeOp> &collectedProbes,
                        SmallVectorImpl<Operation *> &collectedProjections) {
  SmallVector<Value> worklist = {signal};
  while (!worklist.empty()) {
    auto value = worklist.pop_back_val();
    for (auto *user : value.getUsers()) {
      if (auto probeOp = dyn_cast<ProbeLikeOp>(user)) {
        collectedProbes.push_back(probeOp);
      } else if (isa<SigExtractOp, SigArrayGetOp, SigArraySliceOp,
                     SigStructExtractOp, NetExtractOp, NetArrayGetOp,
                     NetArraySliceOp, NetStructExtractOp>(user)) {
        collectedProjections.push_back(user);
        worklist.push_back(user->getResult(0));
      } else {
        return false;
      }
    }
  }

  return true;
}

/// Create the equivalent `hw` op for a projection, with `newOperand` as its
/// input.
static Value buildHWProjection(OpBuilder &builder, Operation *op,
                               Value newOperand) {
  return TypeSwitch<Operation *, Value>(op)
      .Case<SigArrayGetOp, NetArrayGetOp>([&](auto op) {
        return builder.createOrFold<hw::ArrayGetOp>(op.getLoc(), newOperand,
                                                    op.getIndex());
      })
      .Case<SigArraySliceOp, NetArraySliceOp>([&](auto op) {
        return builder.createOrFold<hw::ArraySliceOp>(
            op.getLoc(), op.getType().getNestedType(), newOperand,
            op.getLowIndex());
      })
      .Case<SigStructExtractOp, NetStructExtractOp>([&](auto op) {
        // Struct extracts are used for both struct and union member access.
        if (isa<hw::UnionType>(newOperand.getType()))
          return builder.createOrFold<hw::UnionExtractOp>(
              op.getLoc(), newOperand, op.getFieldAttr());
        return builder.createOrFold<hw::StructExtractOp>(
            op.getLoc(), newOperand, op.getFieldAttr());
      })
      .Case<SigExtractOp, NetExtractOp>([&](auto op) {
        auto type = op.getType().getNestedType();
        return comb::createDynamicExtract(builder, op.getLoc(), newOperand,
                                          op.getLowBit(),
                                          type.getIntOrFloatBitWidth());
      })
      .Default([](Operation *) -> Value {
        llvm_unreachable("expected a projection op");
      });
}

/// Create a symbolic value of the given type. Aggregates are created as a flat
/// integer and bitcast to the requested type, such that the symbolic value
/// itself is always a plain bit vector if the type has a known bit width.
static Value createSymbolicValue(OpBuilder &builder, Location loc, Type type,
                                 StringAttr name) {
  Type symbolType = type;
  if (hw::type_isa<hw::StructType, hw::UnionType, hw::ArrayType,
                   hw::UnpackedArrayType>(type))
    if (auto width = hw::getBitWidth(type); width > 0)
      symbolType = builder.getIntegerType(width);

  Value symbol = verif::SymbolicValueOp::create(builder, loc, symbolType, name);
  if (symbolType != type)
    symbol = hw::BitcastOp::create(builder, loc, type, symbol);
  return symbol;
}

namespace {
struct UndrivenToSymbolicPass
    : public llhd::impl::UndrivenToSymbolicPassBase<UndrivenToSymbolicPass> {
protected:
  void runOnOperation() override;
};
} // namespace

void UndrivenToSymbolicPass::runOnOperation() {
  SmallVector<Operation *> candidates;
  getOperation().walk([&](Operation *op) {
    // NOTE: verif.symbolic_value can only live in a hw.module, so for now
    // we only promote signals that live directly in the hw.module.
    if (!isa<hw::HWModuleOp>(op->getParentOp()))
      return;
    // Ignore signals with an initial value, and nets with a defined value.
    if (auto sigOp = dyn_cast<SignalOp>(op)) {
      if (!sigOp.getInit())
        candidates.push_back(op);
    } else if (auto netOp = dyn_cast<NetOp>(op)) {
      if (isFreeWhenUndriven(netOp.getKind()))
        candidates.push_back(op);
    }
  });

  for (auto *candidate : candidates) {
    Value signal = candidate->getResult(0);
    SmallVector<ProbeLikeOp> probes;
    SmallVector<Operation *> projections;
    // Get only signals that are only probed (through projections).
    if (!isOnlyProbedOrProjected(signal, probes, projections))
      continue;
    LLVM_DEBUG(llvm::dbgs() << "Replacing undriven " << *candidate << "\n");

    Type valueType;
    StringAttr name;
    if (auto sigOp = dyn_cast<SignalOp>(candidate)) {
      valueType = sigOp.getType().getNestedType();
      name = sigOp.getNameAttr();
    } else {
      auto netOp = cast<NetOp>(candidate);
      valueType = netOp.getType().getNestedType();
      name = netOp.getNameAttr();
    }

    OpBuilder builder(candidate);
    Value symbol =
        createSymbolicValue(builder, candidate->getLoc(), valueType, name);
    DenseMap<Value, Value> substitutions;
    substitutions[signal] = symbol;
    for (auto *op : projections) {
      builder.setInsertionPoint(op);
      auto newOperand = substitutions.lookup(op->getOperand(0));
      auto newVal = buildHWProjection(builder, op, newOperand);
      substitutions[op->getResult(0)] = newVal;
    }
    for (auto probeOp : probes) {
      probeOp->getResult(0).replaceAllUsesWith(
          substitutions.lookup(probeOp.getProbed()));
      probeOp.erase();
    }
    for (auto *op : llvm::reverse(projections))
      op->erase();
    candidate->erase();
  }
}
