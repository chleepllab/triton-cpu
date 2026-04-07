#include "TypeConverter.h"

#include "cpu/include/TritonCPUToLLVM/Passes.h"

#include "mlir/Analysis/DataFlowFramework.h"
#include "mlir/Conversion/ControlFlowToLLVM/ControlFlowToLLVM.h"
#include "mlir/Conversion/LLVMCommon/VectorPattern.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Index/IR/IndexDialect.h"
#include "mlir/Dialect/Index/IR/IndexOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/Vector/IR/VectorOps.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Pass/Pass.h"

#include "triton/Analysis/Allocation.h"
#include "triton/Analysis/AxisInfo.h"
#include "triton/Analysis/Membar.h"
#include "triton/Conversion/TritonGPUToLLVM/PatternTritonGPUOpToLLVM.h"
#include "triton/Conversion/TritonGPUToLLVM/Utility.h"
#include "triton/Dialect/Triton/IR/Dialect.h"
#include "triton/Dialect/TritonCPU/IR/Dialect.h"

namespace mlir {
namespace triton {
#define GEN_PASS_DEF_MEMORYOPTOLLVM
#include "cpu/include/TritonCPUToLLVM/Passes.h.inc"
} // namespace triton
} // namespace mlir

using namespace mlir;
using namespace mlir::triton;
using namespace mlir::triton::cpu;

namespace {

class TritonLLVMConversionTarget : public ConversionTarget {
public:
  explicit TritonLLVMConversionTarget(MLIRContext &ctx)
      : ConversionTarget(ctx) {
    addLegalDialect<LLVM::LLVMDialect>();
    addLegalOp<mlir::UnrealizedConversionCastOp>();
  }
};

// TODO: use enums to access struct fields.
struct ExtractMemRefOpConversion : public OpConversionPattern<ExtractMemRefOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(ExtractMemRefOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    auto b = TritonLLVMOpBuilder(loc, rewriter);
    Value tensorPtrStruct = rewriter.getRemappedValue(op.getSrc());
    auto memRefTy = cast<MemRefType>(op.getType());
    auto rank = memRefTy.getRank();
    auto memRefStructTy = getTypeConverter()->convertType(op.getType());
    auto memRefStructFields =
        cast<LLVM::LLVMStructType>(memRefStructTy).getBody();
    auto i64Ty = IntegerType::get(getContext(), 64);

    auto copyValue = [&](Value to, int64_t idxFrom, int64_t idxTo) {
      auto valueTy = memRefStructFields[idxTo];
      Value val = rewriter.create<LLVM::ExtractValueOp>(
          loc, valueTy, tensorPtrStruct, idxFrom);
      return rewriter.create<LLVM::InsertValueOp>(loc, memRefStructTy, to, val,
                                                  idxTo);
    };

    Value res = b.undef(memRefStructTy);
    // Copy base.
    res = copyValue(res, 0, 1);
    // Use 0 offset.
    res = rewriter.create<LLVM::InsertValueOp>(loc, memRefStructTy, res,
                                               b.i64_val(0), 2);
    // Copy shape.
    res = copyValue(res, 2, 3);
    // Copy strides.
    res = copyValue(res, 3, 4);

    rewriter.replaceOp(op, res);

    return success();
  }
};

struct ExtractIndicesOpConversion
    : public OpConversionPattern<ExtractIndicesOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(ExtractIndicesOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {

    auto loc = op.getLoc();
    Value tensorPtrStruct = rewriter.getRemappedValue(op.getSrc());
    auto rank = op.getNumResults();
    auto i64Ty = IntegerType::get(getContext(), 64);
    SmallVector<Value> indices;

    for (int64_t i = 0; i < rank; i++) {
      indices.push_back(rewriter.create<LLVM::ExtractValueOp>(
          loc, i64Ty, tensorPtrStruct, SmallVector<int64_t, 2>{1, i}));
    }

    rewriter.replaceOp(op, indices);

    return success();
  }
};

struct PtrToMemRefOpConversion : public OpConversionPattern<PtrToMemRefOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(PtrToMemRefOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    auto b = TritonLLVMOpBuilder(loc, rewriter);
    Value ptr = rewriter.getRemappedValue(op.getSrc());
    auto memRefStructTy = getTypeConverter()->convertType(op.getType());

    Value res = b.undef(memRefStructTy);
    res =
        rewriter.create<LLVM::InsertValueOp>(loc, memRefStructTy, res, ptr, 1);
    rewriter.replaceOp(op, res);

    return success();
  }
};

struct MakeTensorPtrOpConversion : public OpConversionPattern<MakeTensorPtrOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(MakeTensorPtrOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    auto b = TritonLLVMOpBuilder(loc, rewriter);
    auto structTy = getTypeConverter()->convertType(op.getType());
    auto i64Ty = IntegerType::get(getContext(), 64);

    auto insertArray = [&](Value structVal, auto values, int64_t idx,
                           Type zextTo = nullptr) {
      for (int64_t i = 0; i < static_cast<int64_t>(values.size()); ++i) {
        Value val = values[i];
        if (zextTo)
          val = rewriter.create<LLVM::ZExtOp>(loc, zextTo, val);
        structVal = rewriter.create<LLVM::InsertValueOp>(
            loc, structTy, structVal, val, SmallVector<int64_t, 2>{idx, i});
      }
      return structVal;
    };

    Value res = b.undef(structTy);
    // 0 - base pointer.
    auto base = rewriter.getRemappedValue(op.getBase());
    res = rewriter.create<LLVM::InsertValueOp>(loc, structTy, res, base, 0);
    // 1 - array<rank> for offsets. Promote values to i64.
    res = insertArray(res, op.getOffsets(), 1, i64Ty);
    // 2 - array<rank> for shape.
    res = insertArray(res, op.getShape(), 2);
    // 3 - array<rank> for strides.
    res = insertArray(res, op.getStrides(), 3);

    rewriter.replaceOp(op, res);

    return success();
  }
};

struct AdvanceOpConversion : public OpConversionPattern<AdvanceOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(AdvanceOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    auto i64Ty = IntegerType::get(getContext(), 64);
    Value res = rewriter.getRemappedValue(op.getPtr());
    Type structTy = res.getType();
    auto offsets = op.getOffsets();

    for (int64_t i = 0; i < offsets.size(); ++i) {
      auto oldOffset = rewriter.create<LLVM::ExtractValueOp>(
          loc, i64Ty, res, SmallVector<int64_t, 2>{1, i});
      auto step = rewriter.create<LLVM::SExtOp>(loc, i64Ty, offsets[i]);
      auto newOffset = rewriter.create<LLVM::AddOp>(loc, oldOffset, step);
      res = rewriter.create<LLVM::InsertValueOp>(loc, structTy, res, newOffset,
                                                 SmallVector<int64_t, 2>{1, i});
    }

    rewriter.replaceOp(op, res);

    return success();
  }
};

struct LoadOpConversion : public OpConversionPattern<triton::LoadOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(triton::LoadOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    Type ptrTy = LLVM::LLVMPointerType::get(getContext());
    Value ptr = rewriter.getRemappedValue(op.getPtr());
    Type resTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<LLVM::LoadOp>(op, resTy, ptr, 0,
                                              op.getIsVolatile());
    return success();
  }
};

struct StoreOpConversion : public OpConversionPattern<triton::StoreOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(triton::StoreOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    Value ptr = rewriter.getRemappedValue(op.getPtr());
    Value val = rewriter.getRemappedValue(op.getValue());
    rewriter.replaceOpWithNewOp<LLVM::StoreOp>(op, val, ptr);
    return success();
  }
};


static Value getClampElementsGeneric(Value mask, int64_t vecSize, ConversionPatternRewriter &rewriter, Location loc) {
  auto i64Ty = IntegerType::get(rewriter.getContext(), 64);
  auto constVecSizeExt = rewriter.create<LLVM::ConstantOp>(loc, i64Ty, rewriter.getI64IntegerAttr(vecSize));
  Value nElements = nullptr;
  Value blockStart = nullptr;
  if (auto cmpOp = mask.getDefiningOp<arith::CmpIOp>()) {
    if (cmpOp.getPredicate() == arith::CmpIPredicate::slt) {
      Value rhs = cmpOp.getRhs();
      if (auto b = rhs.getDefiningOp<vector::BroadcastOp>()) nElements = b.getSource();
      else if (auto s = rhs.getDefiningOp<vector::SplatOp>()) nElements = s.getInput();
      Value lhs = cmpOp.getLhs();
      if (auto add = lhs.getDefiningOp<arith::AddIOp>()) {
        auto extractSrc = [&](Value v) -> Value {
          if (auto b = v.getDefiningOp<vector::BroadcastOp>()) return b.getSource();
          if (auto s = v.getDefiningOp<vector::SplatOp>()) return s.getInput();
          return nullptr;
        };
        blockStart = extractSrc(add.getLhs());
        if (!blockStart) blockStart = extractSrc(add.getRhs());
      }
    }
  }
  if (nElements && blockStart) {
    auto ext = [&](Value v) -> Value {
      if (v.getType().isInteger(64)) return v;
      return rewriter.create<LLVM::SExtOp>(loc, i64Ty, v);
    };
    Value nExt = ext(nElements);
    Value bExt = ext(blockStart);
    Value remaining = rewriter.create<LLVM::SubOp>(loc, i64Ty, nExt, bExt);
    auto cmpVecSize = rewriter.create<LLVM::ICmpOp>(loc, LLVM::ICmpPredicate::slt, remaining, constVecSizeExt);
    Value clampElements = rewriter.create<LLVM::SelectOp>(loc, i64Ty, cmpVecSize, remaining, constVecSizeExt);
    return clampElements;
  }
  return constVecSizeExt;
}

struct VectorMaskedLoadOpConversion : public OpConversionPattern<vector::MaskedLoadOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(vector::MaskedLoadOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    auto *typeConverter = getTypeConverter();
    Type ptrTy = LLVM::LLVMPointerType::get(getContext());
    Type resTy = getTypeConverter()->convertType(op.getType());
    Value memref = adaptor.getBase();
    Value ptr = rewriter.create<LLVM::ExtractValueOp>(loc, ptrTy, memref, ArrayRef<int64_t>{1});

    auto vecTy = mlir::dyn_cast<VectorType>(resTy);
    if (!vecTy) {
      return failure();
    }
    auto i64Ty = IntegerType::get(getContext(), 64);
    auto i32Ty = IntegerType::get(getContext(), 32);
    auto i1Ty = IntegerType::get(getContext(), 1);
    auto one = rewriter.create<LLVM::ConstantOp>(loc, i32Ty, rewriter.getI32IntegerAttr(1));
    Value alloca = rewriter.create<LLVM::AllocaOp>(loc, ptrTy, resTy, one, /*alignment=*/16);
    auto zero = rewriter.create<LLVM::ConstantOp>(loc, i64Ty, rewriter.getI64IntegerAttr(0));

    Block *currentBlock = rewriter.getBlock();
    Block *continueBlock = rewriter.splitBlock(currentBlock, rewriter.getInsertionPoint());
    Block *headerBlock = rewriter.createBlock(currentBlock->getParent(), continueBlock->getIterator());
    headerBlock->addArgument(i64Ty, loc);
    rewriter.setInsertionPointToEnd(currentBlock);
    rewriter.create<LLVM::BrOp>(loc, ValueRange{zero}, headerBlock);
    rewriter.setInsertionPointToStart(headerBlock);

    int64_t vecSize = vecTy.getNumElements();
    /*auto constVecSize = rewriter.create<LLVM::ConstantOp>(loc, i32Ty, rewriter.getI32IntegerAttr(vecSize));
    auto constVecSizeExt = rewriter.create<LLVM::ConstantOp>(loc, i64Ty, rewriter.getI64IntegerAttr(vecSize));
    auto funcOp = op->getParentOfType<LLVM::LLVMFuncOp>();
    Value nElements = funcOp.getArgument(3);
    Value pidX = funcOp.getArgument(4);
    Value blockStart = rewriter.create<LLVM::MulOp>(loc, i32Ty, pidX, constVecSize);
    auto blockStartExt = rewriter.create<LLVM::SExtOp>(loc, i64Ty, blockStart);
    auto nElementsExt = rewriter.create<LLVM::SExtOp>(loc, i64Ty, nElements);
    Value remaining = rewriter.create<LLVM::SubOp>(loc, i64Ty, nElementsExt, blockStartExt);
    auto cmpVecSize = rewriter.create<LLVM::ICmpOp>(loc, LLVM::ICmpPredicate::slt, remaining, constVecSizeExt);
    Value clampElements = rewriter.create<LLVM::SelectOp>(loc, i64Ty, cmpVecSize, remaining, constVecSizeExt);*/
    Value clampElements = getClampElementsGeneric(op.getMask(), vecSize, rewriter, loc);
    auto two = rewriter.create<LLVM::ConstantOp>(loc, i64Ty,
                     rewriter.getI32IntegerAttr(2));
    auto three = rewriter.create<LLVM::ConstantOp>(loc, i64Ty,
                     rewriter.getI64IntegerAttr(3));
    Value iv = headerBlock->getArgument(0);
    auto remain = rewriter.create<LLVM::SubOp>(loc, i64Ty, clampElements, iv);
    auto vl = rewriter.create<LLVM::CallIntrinsicOp>(loc, i64Ty,
                rewriter.getStringAttr("llvm.riscv.vsetvli.i64"),
                ValueRange{remain, two, three}).getResult(0);
    auto vlTrunc = rewriter.create<LLVM::TruncOp>(loc, i32Ty, vl);

    Type elemTy = vecTy.getElementType();
    auto loadPtr = rewriter.create<LLVM::GEPOp>(loc, ptrTy, elemTy, ptr, ArrayRef<LLVM::GEPArg>{iv});
    VectorType nxv16f32Ty = VectorType::get({16}, rewriter.getF32Type(), /*scalable=*/true);
    VectorType nxv16i1Ty = VectorType::get({16}, i1Ty, /*scalable=*/true);
    auto splatAttr = SplatElementsAttr::get(nxv16i1Ty, rewriter.getBoolAttr(true));
    auto allTrueMask = rewriter.create<LLVM::ConstantOp>(loc, nxv16i1Ty, splatAttr);
    auto emptyDict = rewriter.getDictionaryAttr({});
    auto alignAttr = rewriter.getNamedAttr("llvm.align", rewriter.getI64IntegerAttr(4));
    auto ptrAttrDict = DictionaryAttr::get(rewriter.getContext(), {alignAttr});
    auto vpLoadOp = rewriter.create<LLVM::CallIntrinsicOp>(loc, nxv16f32Ty,
                    rewriter.getStringAttr("llvm.vp.load.nxv16f32.p0"),
                    ArrayRef<Value>{loadPtr, allTrueMask, vlTrunc});
    Value vpLoad = vpLoadOp.getResult(0);

    Value destPtr = rewriter.create<LLVM::GEPOp>(loc, ptrTy, elemTy, alloca, ArrayRef<LLVM::GEPArg>{iv});
    rewriter.create<LLVM::CallIntrinsicOp>(loc,
                    rewriter.getStringAttr("llvm.vp.store.nxv16f32.p0"),
                    ValueRange{vpLoad, destPtr, allTrueMask, vlTrunc});

    //auto vlZext = rewriter.create<LLVM::ZExtOp>(loc, i64Ty, vl);
    auto iNext = rewriter.create<LLVM::AddOp>(loc, i64Ty, iv, vl);
    auto done = rewriter.create<LLVM::ICmpOp>(loc, LLVM::ICmpPredicate::uge, iNext, clampElements);
    rewriter.create<LLVM::CondBrOp>(loc, done,
                                    continueBlock, ValueRange{},
                                    headerBlock, ValueRange{iNext});

    rewriter.setInsertionPointToStart(continueBlock);
    auto finalLoad = rewriter.create<LLVM::LoadOp>(loc, resTy, alloca, /*alignment=*/16);

    rewriter.replaceOp(op, finalLoad);
    return success();
  }
};

struct VectorMaskedStoreOpConversion : public OpConversionPattern<vector::MaskedStoreOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(vector::MaskedStoreOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    auto loc = op.getLoc();
    auto *typeConverter = getTypeConverter();
    Type ptrTy = LLVM::LLVMPointerType::get(getContext());
    Type valTy = typeConverter->convertType(op.getValueToStore().getType());
    Value memref = adaptor.getBase();
    Value valueToStore = adaptor.getValueToStore();
    Value ptr = rewriter.create<LLVM::ExtractValueOp>(loc, ptrTy, memref, ArrayRef<int64_t>{1});

    auto vecTy = mlir::dyn_cast<VectorType>(valTy);
    if (!vecTy) {
      return failure();
    }
    auto i64Ty = IntegerType::get(getContext(), 64);
    auto i32Ty = IntegerType::get(getContext(), 32);
    auto i1Ty = IntegerType::get(getContext(), 1);
    auto one = rewriter.create<LLVM::ConstantOp>(loc, i32Ty, rewriter.getI32IntegerAttr(1));
    Value alloca = rewriter.create<LLVM::AllocaOp>(loc, ptrTy, valTy, one, /*alignment=*/16);
    auto zero = rewriter.create<LLVM::ConstantOp>(loc, i64Ty, rewriter.getI64IntegerAttr(0));
    rewriter.create<LLVM::StoreOp>(loc, valueToStore, alloca, /*alignment=*/16);

    Block *currentBlock = rewriter.getBlock();
    Block *continueBlock = rewriter.splitBlock(currentBlock, rewriter.getInsertionPoint());
    Block *headerBlock = rewriter.createBlock(currentBlock->getParent(), continueBlock->getIterator());
    headerBlock->addArgument(i64Ty, loc);
    rewriter.setInsertionPointToEnd(currentBlock);
    rewriter.create<LLVM::BrOp>(loc, ValueRange{zero}, headerBlock);
    rewriter.setInsertionPointToStart(headerBlock);

    int64_t vecSize = vecTy.getNumElements();
    /*auto constVecSize = rewriter.create<LLVM::ConstantOp>(loc, i32Ty, rewriter.getI32IntegerAttr(vecSize));
    auto constVecSizeExt = rewriter.create<LLVM::ConstantOp>(loc, i64Ty, rewriter.getI64IntegerAttr(vecSize));
    auto funcOp = op->getParentOfType<LLVM::LLVMFuncOp>();
    Value nElements = funcOp.getArgument(3);
    Value pidX = funcOp.getArgument(4);
    Value blockStart = rewriter.create<LLVM::MulOp>(loc, i32Ty, pidX, constVecSize);
    auto blockStartExt = rewriter.create<LLVM::SExtOp>(loc, i64Ty, blockStart);
    auto nElementsExt = rewriter.create<LLVM::SExtOp>(loc, i64Ty, nElements);
    Value remaining = rewriter.create<LLVM::SubOp>(loc, i64Ty, nElementsExt, blockStartExt);
    auto cmpVecSize = rewriter.create<LLVM::ICmpOp>(loc, LLVM::ICmpPredicate::slt, remaining, constVecSizeExt);
    Value clampElements = rewriter.create<LLVM::SelectOp>(loc, i64Ty, cmpVecSize, remaining, constVecSizeExt);*/
    Value clampElements = getClampElementsGeneric(op.getMask(), vecSize, rewriter, loc);
    auto two = rewriter.create<LLVM::ConstantOp>(loc, i64Ty,
                     rewriter.getI32IntegerAttr(2));
    auto three = rewriter.create<LLVM::ConstantOp>(loc, i64Ty,
                     rewriter.getI64IntegerAttr(3));
    Value iv = headerBlock->getArgument(0);
    auto remain = rewriter.create<LLVM::SubOp>(loc, i64Ty, clampElements, iv);
    auto vl = rewriter.create<LLVM::CallIntrinsicOp>(loc, i64Ty,
                rewriter.getStringAttr("llvm.riscv.vsetvli.i64"),
                ValueRange{remain, two, three}).getResult(0);
    auto vlTrunc = rewriter.create<LLVM::TruncOp>(loc, i32Ty, vl);

    Type elemTy = vecTy.getElementType();
    auto loadPtr = rewriter.create<LLVM::GEPOp>(loc, ptrTy, elemTy, alloca, ArrayRef<LLVM::GEPArg>{iv});
    VectorType nxv16f32Ty = VectorType::get({16}, rewriter.getF32Type(), /*scalable=*/true);
    VectorType nxv16i1Ty = VectorType::get({16}, i1Ty, /*scalable=*/true);
    auto splatAttr = SplatElementsAttr::get(nxv16i1Ty, rewriter.getBoolAttr(true));
    auto allTrueMask = rewriter.create<LLVM::ConstantOp>(loc, nxv16i1Ty, splatAttr);
    //auto allTrueMask = rewriter.create<LLVM::ConstantOp>(loc, nxv16i1Ty, rewriter.getZeroAttr(nxv16i1Ty));
    auto emptyDict = rewriter.getDictionaryAttr({});
    auto alignAttr = rewriter.getNamedAttr("llvm.align", rewriter.getI64IntegerAttr(4));
    auto ptrAttrDict = DictionaryAttr::get(rewriter.getContext(), {alignAttr});
    auto vpLoadOp = rewriter.create<LLVM::CallIntrinsicOp>(loc, nxv16f32Ty,
                    rewriter.getStringAttr("llvm.vp.load.nxv16f32.p0"),
                    ValueRange{loadPtr, allTrueMask, vlTrunc});
    Value vpLoad = vpLoadOp.getResult(0);

    auto destPtr = rewriter.create<LLVM::GEPOp>(loc, ptrTy, elemTy, ptr, ArrayRef<LLVM::GEPArg>{iv});
    auto vpStoreOp = rewriter.create<LLVM::CallIntrinsicOp>(loc,
                    rewriter.getStringAttr("llvm.vp.store.nxv16f32.p0"),
                    ValueRange{vpLoad, destPtr, allTrueMask, vlTrunc});

    //auto vlZext = rewriter.create<LLVM::ZExtOp>(loc, i64Ty, vl);
    auto iNext = rewriter.create<LLVM::AddOp>(loc, i64Ty, iv, vl);
    auto done = rewriter.create<LLVM::ICmpOp>(loc, LLVM::ICmpPredicate::uge, iNext, clampElements);
    rewriter.create<LLVM::CondBrOp>(loc, done,
                                    continueBlock, ValueRange{},
                                    headerBlock, ValueRange{iNext});

    rewriter.setInsertionPointToStart(continueBlock);
    rewriter.eraseOp(op);

    return success();
  }
};


struct PtrToIntOpConversion : public OpConversionPattern<triton::PtrToIntOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(triton::PtrToIntOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Value src = rewriter.getRemappedValue(op.getSrc());
    Type resTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<LLVM::PtrToIntOp>(op, resTy, src);
    return success();
  }
};

struct IntToPtrOpConversion : public OpConversionPattern<triton::IntToPtrOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(triton::IntToPtrOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    Value src = rewriter.getRemappedValue(op.getSrc());
    Type resTy = getTypeConverter()->convertType(op.getType());
    rewriter.replaceOpWithNewOp<LLVM::IntToPtrOp>(op, resTy, src);
    return success();
  }
};

struct AddPtrOpConversion : public OpConversionPattern<triton::AddPtrOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(triton::AddPtrOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    // Expect only scalar pointers here.
    assert(isa<PointerType>(op.getType()));
    auto ptrTy = cast<PointerType>(op.getPtr().getType());
    Type elemTy = getTypeConverter()->convertType(ptrTy.getPointeeType());
    Type resTy = getTypeConverter()->convertType(ptrTy);
    Value ptr = rewriter.getRemappedValue(op.getPtr());
    Value offset = rewriter.getRemappedValue(op.getOffset());
    rewriter.replaceOpWithNewOp<LLVM::GEPOp>(op, resTy, elemTy, ptr, offset);
    return success();
  }
};

struct PtrBitcastConversion : public OpConversionPattern<triton::BitcastOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(triton::BitcastOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    // By this moment we expect tt.bitcast used only for scalar pointer casts.
    // This cast becomes NOP for LLVM dialect, so simply return the source arg.
    assert(isa<PointerType>(op.getType()));
    assert(isa<PointerType>(op.getSrc().getType()));
    Value src = rewriter.getRemappedValue(op.getSrc());
    rewriter.replaceOp(op, src);
    return success();
  }
};

struct PtrSelectConversion : public OpConversionPattern<arith::SelectOp> {
  using OpConversionPattern::OpConversionPattern;

  LogicalResult
  matchAndRewrite(arith::SelectOp op, OpAdaptor adaptor,
                  ConversionPatternRewriter &rewriter) const override {
    // By this moment we expect tt.bitcast used only for scalar pointer casts.
    // This cast becomes NOP for LLVM dialect, so simply return the source arg.
    if (!isa<PointerType>(op.getType()))
      return failure();

    Value trueVal = rewriter.getRemappedValue(op.getTrueValue());
    Value falseVal = rewriter.getRemappedValue(op.getFalseValue());
    Value cond = rewriter.getRemappedValue(op.getCondition());
    rewriter.replaceOpWithNewOp<LLVM::SelectOp>(op, cond, trueVal, falseVal);
    return success();
  }
};

struct MemoryOpToLLVM
    : public triton::impl::MemoryOpToLLVMBase<MemoryOpToLLVM> {
  using MemoryOpToLLVMBase::MemoryOpToLLVMBase;

  MemoryOpToLLVM() : MemoryOpToLLVMBase() {}

  void runOnOperation() override {
    MLIRContext *context = &getContext();
    ModuleOp mod = getOperation();

    mlir::LowerToLLVMOptions option(context);
    TritonCPUToLLVMTypeConverter typeConverter(context, option);
    TritonLLVMConversionTarget convTarget(*context);

    RewritePatternSet patterns(context);
    patterns.add<ExtractMemRefOpConversion>(typeConverter, context);
    patterns.add<MakeTensorPtrOpConversion>(typeConverter, context);
    patterns.add<AdvanceOpConversion>(typeConverter, context);
    patterns.add<ExtractIndicesOpConversion>(typeConverter, context);
    patterns.add<LoadOpConversion>(typeConverter, context);
    patterns.add<StoreOpConversion>(typeConverter, context);

    char* vsetvl_env = getenv("TRITON_VSETVL_MINE");
    if (vsetvl_env) {
      llvm::outs()<<"!TRITON_VSETVL_MINE is set\n";
      patterns.add<VectorMaskedLoadOpConversion>(typeConverter, context);
      patterns.add<VectorMaskedStoreOpConversion>(typeConverter, context);
    }

    patterns.add<PtrToIntOpConversion>(typeConverter, context);
    patterns.add<IntToPtrOpConversion>(typeConverter, context);
    patterns.add<PtrToMemRefOpConversion>(typeConverter, context);
    patterns.add<AddPtrOpConversion>(typeConverter, context);
    patterns.add<PtrBitcastConversion>(typeConverter, context);
    patterns.add<PtrSelectConversion>(typeConverter, context);

    if (failed(applyPartialConversion(mod, convTarget, std::move(patterns))))
      return signalPassFailure();
  }
};

} // anonymous namespace

namespace mlir {
namespace triton {
namespace cpu {

std::unique_ptr<OperationPass<ModuleOp>> createMemoryOpToLLVMPass() {
  return std::make_unique<MemoryOpToLLVM>();
}

} // namespace cpu
} // namespace triton
} // namespace mlir
