/*!
 * \file p_relu_grad_update.h
 * \brief PReluGradUpdate 算子 kernel 类定义（R12: 4路独立轻量类 + 单TBuf零TQue + Mins/Mul去zeroBuf + 1-ahead Ping-Pong）
 */

#ifndef PRELUGRADUPDATE_H
#define PRELUGRADUPDATE_H

#include <type_traits>

#include "kernel_operator.h"
#include "kernel_tiling/kernel_tiling.h"
#include "p_relu_grad_update_tiling_data.h"
#include "p_relu_grad_update_tiling_key.h"

namespace NsPReluGradUpdate {

using namespace AscendC;

constexpr uint64_t MAX_DATACOPY_BLOCKS = 65535ULL;
constexpr uint64_t VECTOR_ALIGN_ELEMS = 64ULL;

template <uint32_t dtypeMode>
struct DtypeTraits;

template <>
struct DtypeTraits<PRELUGRADUPDATE_DTYPE_FP16> {
    using Type = half;
};

template <>
struct DtypeTraits<PRELUGRADUPDATE_DTYPE_FP32> {
    using Type = float;
};

template <>
struct DtypeTraits<PRELUGRADUPDATE_DTYPE_BF16> {
    using Type = bfloat16_t;
};

__aicore__ inline uint64_t AlignUp32(uint64_t val)
{
    return (val + 31ULL) & ~static_cast<uint64_t>(31ULL);
}

__aicore__ inline uint64_t AlignUp64(uint64_t val)
{
    return (val + 63ULL) & ~static_cast<uint64_t>(63ULL);
}

__aicore__ inline uint64_t AlignUp256(uint64_t val)
{
    return (val + 255ULL) & ~static_cast<uint64_t>(255ULL);
}

__aicore__ inline uint64_t AlignUpElems(uint64_t val, uint64_t align)
{
    return ((val + align - 1ULL) / align) * align;
}

template <typename U>
__aicore__ inline LocalTensor<U> SliceUb(const LocalTensor<uint8_t>& baseU8, uint32_t byteOff)
{
    if constexpr (std::is_same_v<U, uint8_t>) {
        return baseU8[byteOff];
    } else {
        return baseU8[byteOff].template ReinterpretCast<U>();
    }
}

template <typename T>
__aicore__ inline void CopyGmToUb1D(
    const LocalTensor<T>& dstLocal,
    __gm__ T* srcPtr,
    uint64_t count)
{
    if (count == 0ULL || srcPtr == nullptr) {
        return;
    }
    const uint64_t bytes = count * sizeof(T);
    const bool aligned =
        ((reinterpret_cast<uint64_t>(srcPtr) & 31ULL) == 0ULL) &&
        ((bytes & 31ULL) == 0ULL) &&
        ((bytes >> 5) <= MAX_DATACOPY_BLOCKS);
    if (aligned) {
        GlobalTensor<T> srcGm;
        srcGm.SetGlobalBuffer(srcPtr, static_cast<uint32_t>(count));
        DataCopy(dstLocal, srcGm, static_cast<uint32_t>(count));
    } else {
        const uint64_t alignedBytes = AlignUp32(bytes);
        const uint8_t rightPadBytes = static_cast<uint8_t>(alignedBytes - bytes);
        GlobalTensor<int8_t> srcBytes;
        srcBytes.SetGlobalBuffer(reinterpret_cast<__gm__ int8_t*>(srcPtr), static_cast<uint32_t>(bytes));
        LocalTensor<int8_t> dstBytes = dstLocal.template ReinterpretCast<int8_t>();
        DataCopyExtParams extParams;
        extParams.blockCount = 1U;
        extParams.blockLen = static_cast<uint32_t>(bytes);
        extParams.srcStride = 0U;
        extParams.dstStride = 0U;
        extParams.rsv = 0U;
        DataCopyPadExtParams<int8_t> padParams{
            rightPadBytes > 0U, 0U, rightPadBytes, static_cast<int8_t>(0)};
        DataCopyPad(dstBytes, srcBytes, extParams, padParams);
    }
}

template <typename T>
__aicore__ inline void CopyUbToGm1D(
    __gm__ T* dstPtr,
    const LocalTensor<T>& srcLocal,
    uint64_t count)
{
    if (count == 0ULL || dstPtr == nullptr) {
        return;
    }
    const uint64_t bytes = count * sizeof(T);
    const bool aligned =
        ((reinterpret_cast<uint64_t>(dstPtr) & 31ULL) == 0ULL) &&
        ((bytes & 31ULL) == 0ULL) &&
        ((bytes >> 5) <= MAX_DATACOPY_BLOCKS);
    if (aligned) {
        GlobalTensor<T> dstGm;
        dstGm.SetGlobalBuffer(dstPtr, static_cast<uint32_t>(count));
        DataCopy(dstGm, srcLocal, static_cast<uint32_t>(count));
    } else {
        GlobalTensor<int8_t> dstBytes;
        dstBytes.SetGlobalBuffer(reinterpret_cast<__gm__ int8_t*>(dstPtr), static_cast<uint32_t>(bytes));
        LocalTensor<int8_t> srcBytes = srcLocal.template ReinterpretCast<int8_t>();
        DataCopyExtParams extParams;
        extParams.blockCount = 1U;
        extParams.blockLen = static_cast<uint32_t>(bytes);
        extParams.srcStride = 0U;
        extParams.dstStride = 0U;
        extParams.rsv = 0U;
        DataCopyPad(dstBytes, srcBytes, extParams);
    }
}

template <typename T>
__aicore__ inline void CopyGmToUb2D(
    const LocalTensor<T>& dstLocal,
    __gm__ T* srcPtr,
    uint32_t rows,
    uint64_t cols,
    uint64_t gmRowStrideElems,
    uint64_t ubRowPitchElems)
{
    if (rows == 0U || cols == 0ULL || srcPtr == nullptr) {
        return;
    }
    const uint64_t rowBytes = cols * sizeof(T);
    const uint64_t totalElems = static_cast<uint64_t>(rows) * cols;
    const uint64_t totalBytes = totalElems * sizeof(T);
    const bool canFastCopy =
        (gmRowStrideElems == cols) &&
        (ubRowPitchElems == cols) &&
        ((reinterpret_cast<uint64_t>(srcPtr) & 31ULL) == 0ULL) &&
        ((rowBytes & 31ULL) == 0ULL) &&
        ((totalBytes >> 5) <= MAX_DATACOPY_BLOCKS);
    if (canFastCopy) {
        GlobalTensor<T> srcGm;
        srcGm.SetGlobalBuffer(srcPtr, static_cast<uint32_t>(totalElems));
        DataCopy(dstLocal, srcGm, static_cast<uint32_t>(totalElems));
    } else {
        const uint64_t ubRowBytes = ubRowPitchElems * sizeof(T);
        const uint64_t alignedRowBytes = AlignUp32(rowBytes);
        const uint8_t rightPadBytes = static_cast<uint8_t>(alignedRowBytes - rowBytes);
        const uint64_t spanBytes =
            (static_cast<uint64_t>(rows - 1U) * gmRowStrideElems + cols) * sizeof(T);
        GlobalTensor<int8_t> srcBytes;
        srcBytes.SetGlobalBuffer(reinterpret_cast<__gm__ int8_t*>(srcPtr), static_cast<uint32_t>(spanBytes));
        LocalTensor<int8_t> dstBytes = dstLocal.template ReinterpretCast<int8_t>();
        DataCopyExtParams extParams;
        extParams.blockCount = static_cast<uint16_t>(rows);
        extParams.blockLen = static_cast<uint32_t>(rowBytes);
        extParams.srcStride = static_cast<uint32_t>((gmRowStrideElems - cols) * sizeof(T));
        extParams.dstStride = static_cast<uint32_t>((ubRowBytes - alignedRowBytes) >> 5);
        extParams.rsv = 0U;
        DataCopyPadExtParams<int8_t> padParams{
            rightPadBytes > 0U, 0U, rightPadBytes, static_cast<int8_t>(0)};
        DataCopyPad(dstBytes, srcBytes, extParams, padParams);
    }
}

template <typename T>
__aicore__ inline void CopyUbToGm2D(
    __gm__ T* dstPtr,
    const LocalTensor<T>& srcLocal,
    uint32_t rows,
    uint64_t cols,
    uint64_t gmRowStrideElems,
    uint64_t ubRowPitchElems)
{
    if (rows == 0U || cols == 0ULL || dstPtr == nullptr) {
        return;
    }
    const uint64_t rowBytes = cols * sizeof(T);
    const uint64_t totalElems = static_cast<uint64_t>(rows) * cols;
    const uint64_t totalBytes = totalElems * sizeof(T);
    const bool canFastCopy =
        (gmRowStrideElems == cols) &&
        (ubRowPitchElems == cols) &&
        ((reinterpret_cast<uint64_t>(dstPtr) & 31ULL) == 0ULL) &&
        ((rowBytes & 31ULL) == 0ULL) &&
        ((totalBytes >> 5) <= MAX_DATACOPY_BLOCKS);
    if (canFastCopy) {
        GlobalTensor<T> dstGm;
        dstGm.SetGlobalBuffer(dstPtr, static_cast<uint32_t>(totalElems));
        DataCopy(dstGm, srcLocal, static_cast<uint32_t>(totalElems));
    } else {
        const uint64_t ubRowBytes = ubRowPitchElems * sizeof(T);
        const uint64_t alignedRowBytes = AlignUp32(rowBytes);
        const uint64_t spanBytes =
            (static_cast<uint64_t>(rows - 1U) * gmRowStrideElems + cols) * sizeof(T);
        GlobalTensor<int8_t> dstBytes;
        dstBytes.SetGlobalBuffer(reinterpret_cast<__gm__ int8_t*>(dstPtr), static_cast<uint32_t>(spanBytes));
        LocalTensor<int8_t> srcBytes = srcLocal.template ReinterpretCast<int8_t>();
        DataCopyExtParams extParams;
        extParams.blockCount = static_cast<uint16_t>(rows);
        extParams.blockLen = static_cast<uint32_t>(rowBytes);
        extParams.srcStride = static_cast<uint32_t>((ubRowBytes - alignedRowBytes) >> 5);
        extParams.dstStride = static_cast<uint32_t>((gmRowStrideElems - cols) * sizeof(T));
        extParams.rsv = 0U;
        DataCopyPad(dstBytes, srcBytes, extParams);
    }
}

template <typename T>
__aicore__ inline float ReadGmScalarAsFp32(
    __gm__ T* ptr,
    uint64_t idx,
    const LocalTensor<T>& tmpRaw,
    const LocalTensor<float>& tmpFp32)
{
    if constexpr (std::is_same_v<T, float>) {
        (void)tmpRaw;
        (void)tmpFp32;
        GlobalTensor<float> gm;
        gm.SetGlobalBuffer(ptr + idx, 1U);
        return gm.GetValue(0U);
    } else {
        CopyGmToUb1D(tmpRaw, ptr + idx, 1ULL);
        SetFlag<HardEvent::MTE2_V>(EVENT_ID2);
        WaitFlag<HardEvent::MTE2_V>(EVENT_ID2);
        Cast(tmpFp32, tmpRaw, RoundMode::CAST_NONE, 1U);
        SetFlag<HardEvent::V_S>(EVENT_ID2);
        WaitFlag<HardEvent::V_S>(EVENT_ID2);
        const float val = tmpFp32.GetValue(0U);
        SetFlag<HardEvent::S_V>(EVENT_ID2);
        WaitFlag<HardEvent::S_V>(EVENT_ID2);
        SetFlag<HardEvent::V_MTE2>(EVENT_ID2);
        WaitFlag<HardEvent::V_MTE2>(EVENT_ID2);
        return val;
    }
}

template <typename T>
struct UbLayout {
    uint32_t gInOff[2] = {0U, 0U};
    uint32_t fInOff[2] = {0U, 0U};
    uint32_t dxOutOff[2] = {0U, 0U};
    uint32_t updOutOff[2] = {0U, 0U};

    uint32_t wMulGradOff = 0U;
    uint32_t fMulGradOff = 0U;
    uint32_t gtMaskOff = 0U;
    uint32_t zero64Off = 0U;
    uint32_t gradsFp32Off = 0U;
    uint32_t featuresFp32Off = 0U;
    uint32_t wVecOff = 0U;
    uint32_t scalarRawOff = 0U;
    uint32_t scalarFp32Off = 0U;
    uint32_t wCacheFp32Off = 0U;
    uint32_t wCacheRawOff = 0U;
    uint32_t totalBytes = 0U;

    __aicore__ inline void Init(
        uint64_t sliceElems,
        uint32_t slots,
        bool needWeightVec,
        bool needFp32Inputs,
        bool needScalarTmp,
        uint64_t cacheDimC)
    {
        uint32_t off = 0U;
        const uint32_t ioSliceBytes = static_cast<uint32_t>(AlignUp256(sliceElems * sizeof(T)));
        const uint32_t fp32SliceBytes = static_cast<uint32_t>(AlignUp256(sliceElems * sizeof(float)));
        const uint32_t maskBytes = static_cast<uint32_t>(AlignUp256(sliceElems / 8ULL));

        for (uint32_t s = 0U; s < slots; ++s) {
            gInOff[s] = off;
            off += ioSliceBytes;
            fInOff[s] = off;
            off += ioSliceBytes;
            dxOutOff[s] = off;
            off += ioSliceBytes;
            updOutOff[s] = off;
            off += ioSliceBytes;
        }

        wMulGradOff = off;
        off += fp32SliceBytes;
        fMulGradOff = off;
        off += fp32SliceBytes;
        gtMaskOff = off;
        off += maskBytes;
        zero64Off = off;
        off += 256U;

        if constexpr (!std::is_same_v<T, float>) {
            gradsFp32Off = off;
            off += fp32SliceBytes;
            featuresFp32Off = off;
            off += fp32SliceBytes;
        } else if (needFp32Inputs) {
            gradsFp32Off = off;
            off += fp32SliceBytes;
            featuresFp32Off = off;
            off += fp32SliceBytes;
        }

        if (needWeightVec) {
            wVecOff = off;
            off += fp32SliceBytes;
        }

        if constexpr (!std::is_same_v<T, float>) {
            if (needScalarTmp) {
                scalarRawOff = off;
                off += 256U;
                scalarFp32Off = off;
                off += 256U;
            }
        } else {
            (void)needScalarTmp;
        }

        if (cacheDimC > 0ULL) {
            const uint64_t alignElems = 32ULL / sizeof(T);
            const uint64_t alignedC = AlignUpElems(cacheDimC, alignElems);
            wCacheFp32Off = off;
            off += static_cast<uint32_t>(AlignUp256(alignedC * sizeof(float)));
            if constexpr (!std::is_same_v<T, float>) {
                wCacheRawOff = off;
                off += static_cast<uint32_t>(AlignUp256(alignedC * sizeof(T)));
            }
        }

        totalBytes = off;
    }
};

__aicore__ inline void SelectZeroOrTensor(
    const LocalTensor<float>& dst,
    const LocalTensor<uint8_t>& gtMask,
    const LocalTensor<float>& zero64,
    const LocalTensor<float>& src1,
    uint32_t calcCount)
{
    const BinaryRepeatParams repParams(1U, 1U, 1U, 8U, 0U, 8U);
    uint32_t offset = 0U;
    while (offset < calcCount) {
        const uint32_t remElems = calcCount - offset;
        const uint32_t chunkElems = (remElems > (252U * 64U)) ? (252U * 64U) : remElems;
        const uint8_t repeatTime = static_cast<uint8_t>(chunkElems >> 6);
        Select(dst[offset], gtMask[offset >> 3], zero64, src1[offset],
               SELMODE::VSEL_TENSOR_TENSOR_MODE, 64ULL, repeatTime, repParams);
        offset += chunkElems;
    }
}

// Unified FP32 compute (256B zero64 + Select Mode-2 eliminating zeroBuf_, zero Select src/dst aliasing)
template <typename T, bool isVectorWeight>
__aicore__ inline void ComputeTile(
    const LocalTensor<uint8_t>& baseU8,
    const UbLayout<T>& ub,
    uint32_t slot,
    uint32_t validAligned32,
    uint32_t calcCount,
    float wScalar)
{
    LocalTensor<T> gIn = SliceUb<T>(baseU8, ub.gInOff[slot]);
    LocalTensor<T> fIn = SliceUb<T>(baseU8, ub.fInOff[slot]);
    LocalTensor<T> dxOut = SliceUb<T>(baseU8, ub.dxOutOff[slot]);
    LocalTensor<T> updOut = SliceUb<T>(baseU8, ub.updOutOff[slot]);

    LocalTensor<float> wMulGrad = SliceUb<float>(baseU8, ub.wMulGradOff);
    LocalTensor<float> fMulGrad = SliceUb<float>(baseU8, ub.fMulGradOff);
    LocalTensor<float> zero64 = SliceUb<float>(baseU8, ub.zero64Off);
    LocalTensor<uint8_t> gtMask = SliceUb<uint8_t>(baseU8, ub.gtMaskOff);

    if constexpr (std::is_same_v<T, float>) {
        if (calcCount > validAligned32) {
            Duplicate(gIn[validAligned32], 0.0f, calcCount - validAligned32);
            Duplicate(fIn[validAligned32], 0.0f, calcCount - validAligned32);
            if constexpr (isVectorWeight) {
                LocalTensor<float> wVec = SliceUb<float>(baseU8, ub.wVecOff);
                Duplicate(wVec[validAligned32], 0.0f, calcCount - validAligned32);
            }
            PipeBarrier<PIPE_V>();
        }
        if constexpr (isVectorWeight) {
            LocalTensor<float> wVec = SliceUb<float>(baseU8, ub.wVecOff);
            Mul(wMulGrad, gIn, wVec, calcCount);
        } else {
            Muls(wMulGrad, gIn, wScalar, calcCount);
        }
        Mul(fMulGrad, fIn, gIn, calcCount);
        Compares(gtMask, fIn, 0.0f, CMPMODE::GT, calcCount);
        PipeBarrier<PIPE_V>();
        Select(dxOut, gtMask, gIn, wMulGrad, SELMODE::VSEL_TENSOR_TENSOR_MODE, calcCount);
        SelectZeroOrTensor(updOut, gtMask, zero64, fMulGrad, calcCount);
    } else {
        LocalTensor<float> gradsFp32 = SliceUb<float>(baseU8, ub.gradsFp32Off);
        LocalTensor<float> featuresFp32 = SliceUb<float>(baseU8, ub.featuresFp32Off);
        Cast(gradsFp32, gIn, RoundMode::CAST_NONE, validAligned32);
        Cast(featuresFp32, fIn, RoundMode::CAST_NONE, validAligned32);
        if (calcCount > validAligned32) {
            Duplicate(gradsFp32[validAligned32], 0.0f, calcCount - validAligned32);
            Duplicate(featuresFp32[validAligned32], 0.0f, calcCount - validAligned32);
            if constexpr (isVectorWeight) {
                LocalTensor<float> wVec = SliceUb<float>(baseU8, ub.wVecOff);
                Duplicate(wVec[validAligned32], 0.0f, calcCount - validAligned32);
            }
        }
        PipeBarrier<PIPE_V>();
        if constexpr (isVectorWeight) {
            LocalTensor<float> wVec = SliceUb<float>(baseU8, ub.wVecOff);
            Mul(wMulGrad, gradsFp32, wVec, calcCount);
        } else {
            Muls(wMulGrad, gradsFp32, wScalar, calcCount);
        }
        Mul(fMulGrad, featuresFp32, gradsFp32, calcCount);
        Compares(gtMask, featuresFp32, 0.0f, CMPMODE::GT, calcCount);
        PipeBarrier<PIPE_V>();
        // featuresFp32 is now dead -> reuse as dxFp32 (zero aliasing)
        Select(featuresFp32, gtMask, gradsFp32, wMulGrad, SELMODE::VSEL_TENSOR_TENSOR_MODE, calcCount);
        PipeBarrier<PIPE_V>();
        Cast(dxOut, featuresFp32, RoundMode::CAST_RINT, validAligned32);
        // gradsFp32 is now dead -> reuse as updateFp32 (zero aliasing)
        SelectZeroOrTensor(gradsFp32, gtMask, zero64, fMulGrad, calcCount);
        PipeBarrier<PIPE_V>();
        Cast(updOut, gradsFp32, RoundMode::CAST_RINT, validAligned32);
    }
}

template <typename T>
__aicore__ inline void LoadWeightCache(
    const LocalTensor<uint8_t>& baseU8,
    const UbLayout<T>& ub,
    __gm__ T* weightsPtr,
    uint64_t dimC)
{
    const uint64_t alignElems = 32ULL / sizeof(T);
    const uint32_t alignedC = static_cast<uint32_t>(AlignUpElems(dimC, alignElems));
    LocalTensor<float> wFp32 = SliceUb<float>(baseU8, ub.wCacheFp32Off);
    if constexpr (std::is_same_v<T, float>) {
        CopyGmToUb1D(wFp32, weightsPtr, dimC);
        SetFlag<HardEvent::MTE2_S>(EVENT_ID0);
        WaitFlag<HardEvent::MTE2_S>(EVENT_ID0);
        SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
        WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
    } else {
        LocalTensor<T> wRaw = SliceUb<T>(baseU8, ub.wCacheRawOff);
        CopyGmToUb1D(wRaw, weightsPtr, dimC);
        SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
        WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
        Cast(wFp32, wRaw, RoundMode::CAST_NONE, alignedC);
        SetFlag<HardEvent::V_S>(EVENT_ID0);
        WaitFlag<HardEvent::V_S>(EVENT_ID0);
    }
}

// ============================================================================
// Route 0: KernelScalar1D<T>
// ============================================================================
template <typename T>
class KernelScalar1D {
public:
    __aicore__ inline KernelScalar1D() {}

    __aicore__ inline void Init(
        GM_ADDR grads, GM_ADDR features, GM_ADDR weights,
        GM_ADDR dx, GM_ADDR update,
        const PReluGradUpdateTilingData* tilingData)
    {
        const uint64_t blockIdx = static_cast<uint64_t>(GetBlockIdx());
        if (tilingData->totalOut == 0ULL || blockIdx >= static_cast<uint64_t>(tilingData->usedCores)) {
            return;
        }
        const uint64_t blockFormer = tilingData->blockFormer;
        start_ = blockIdx * blockFormer;
        if (start_ >= tilingData->totalOut) {
            return;
        }
        const uint64_t remaining = tilingData->totalOut - start_;
        length_ = (remaining < blockFormer) ? remaining : blockFormer;

        gradsPtr_ = reinterpret_cast<__gm__ T*>(grads);
        featuresPtr_ = reinterpret_cast<__gm__ T*>(features);
        weightsPtr_ = reinterpret_cast<__gm__ T*>(weights);
        dxPtr_ = reinterpret_cast<__gm__ T*>(dx);
        updatePtr_ = reinterpret_cast<__gm__ T*>(update);

        const uint64_t ubTile = tilingData->ubTileElems;
        if (length_ <= ubTile) {
            slots_ = 1U;
            sliceElems_ = AlignUp64(length_);
        } else {
            slots_ = 2U;
            sliceElems_ = ubTile;
        }

        ub_.Init(sliceElems_, slots_, false, false, true, 0ULL);
        pipe_.InitBuffer(ubBuf_, ub_.totalBytes);
        active_ = true;
    }

    __aicore__ inline void Process()
    {
        if (!active_) {
            return;
        }
        LocalTensor<uint8_t> baseU8 = ubBuf_.Get<uint8_t>();
        Duplicate(SliceUb<float>(baseU8, ub_.zero64Off), 0.0f, 64U);
        PipeBarrier<PIPE_V>();
        LocalTensor<T> tmpRaw = SliceUb<T>(baseU8, ub_.scalarRawOff);
        LocalTensor<float> tmpFp32 = SliceUb<float>(baseU8, ub_.scalarFp32Off);
        const float wScalar = ReadGmScalarAsFp32(weightsPtr_, 0ULL, tmpRaw, tmpFp32);

        const uint64_t alignElems = 32ULL / sizeof(T);
        if (slots_ == 1U) {
            const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(length_, alignElems));
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
            LocalTensor<T> gIn = SliceUb<T>(baseU8, ub_.gInOff[0]);
            LocalTensor<T> fIn = SliceUb<T>(baseU8, ub_.fInOff[0]);
            CopyGmToUb1D(gIn, gradsPtr_ + start_, length_);
            CopyGmToUb1D(fIn, featuresPtr_ + start_, length_);
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
            WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);

            ComputeTile<T, false>(baseU8, ub_, 0U, validAligned32, calcCount, wScalar);

            SetFlag<HardEvent::V_MTE3>(EVENT_ID0);
            WaitFlag<HardEvent::V_MTE3>(EVENT_ID0);
            LocalTensor<T> dxOut = SliceUb<T>(baseU8, ub_.dxOutOff[0]);
            LocalTensor<T> updOut = SliceUb<T>(baseU8, ub_.updOutOff[0]);
            CopyUbToGm1D(dxPtr_ + start_, dxOut, length_);
            CopyUbToGm1D(updatePtr_ + start_, updOut, length_);
            return;
        }

        const uint64_t totalTiles = (length_ + sliceElems_ - 1ULL) / sliceElems_;
        // Prologue: issue MTE2 for tile 0 on slot 0
        {
            const uint64_t cur0 = (length_ < sliceElems_) ? length_ : sliceElems_;
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + start_, cur0);
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + start_, cur0);
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
        }

        for (uint64_t t = 0ULL; t < totalTiles; ++t) {
            const uint32_t curSlot = static_cast<uint32_t>(t & 1ULL);
            const uint32_t nextSlot = curSlot ^ 1U;
            const event_t curEv = (curSlot == 0U) ? EVENT_ID0 : EVENT_ID1;
            const event_t nextEv = (nextSlot == 0U) ? EVENT_ID0 : EVENT_ID1;

            if (t >= 2ULL) {
                WaitFlag<HardEvent::MTE3_V>(curEv);
            }
            if (t + 1ULL < totalTiles) {
                if (t >= 1ULL) {
                    WaitFlag<HardEvent::V_MTE2>(nextEv);
                }
                const uint64_t nextOff = (t + 1ULL) * sliceElems_;
                const uint64_t nextCur = ((length_ - nextOff) < sliceElems_) ? (length_ - nextOff) : sliceElems_;
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[nextSlot]), gradsPtr_ + start_ + nextOff, nextCur);
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[nextSlot]), featuresPtr_ + start_ + nextOff, nextCur);
                SetFlag<HardEvent::MTE2_V>(nextEv);
            }

            WaitFlag<HardEvent::MTE2_V>(curEv);

            const uint64_t curOff = t * sliceElems_;
            const uint64_t cur = ((length_ - curOff) < sliceElems_) ? (length_ - curOff) : sliceElems_;
            const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(cur, alignElems));
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
            ComputeTile<T, false>(baseU8, ub_, curSlot, validAligned32, calcCount, wScalar);

            if (t + 2ULL < totalTiles) {
                SetFlag<HardEvent::V_MTE2>(curEv);
            }
            SetFlag<HardEvent::V_MTE3>(curEv);
            WaitFlag<HardEvent::V_MTE3>(curEv);
            CopyUbToGm1D(dxPtr_ + start_ + curOff, SliceUb<T>(baseU8, ub_.dxOutOff[curSlot]), cur);
            CopyUbToGm1D(updatePtr_ + start_ + curOff, SliceUb<T>(baseU8, ub_.updOutOff[curSlot]), cur);
            if (t + 2ULL < totalTiles) {
                SetFlag<HardEvent::MTE3_V>(curEv);
            }
        }
        SetFlag<HardEvent::MTE3_V>(EVENT_ID2);
        WaitFlag<HardEvent::MTE3_V>(EVENT_ID2);
    }

private:
    TPipe pipe_;
    TBuf<TPosition::VECCALC> ubBuf_;
    UbLayout<T> ub_;

    __gm__ T* gradsPtr_ = nullptr;
    __gm__ T* featuresPtr_ = nullptr;
    __gm__ T* weightsPtr_ = nullptr;
    __gm__ T* dxPtr_ = nullptr;
    __gm__ T* updatePtr_ = nullptr;

    uint64_t start_ = 0ULL;
    uint64_t length_ = 0ULL;
    uint64_t sliceElems_ = 64ULL;
    uint32_t slots_ = 1U;
    bool active_ = false;
};

// ============================================================================
// Route 1: KernelChannelSlice<T>
// ============================================================================
template <typename T>
class KernelChannelSlice {
public:
    __aicore__ inline KernelChannelSlice() {}

    __aicore__ inline void Init(
        GM_ADDR grads, GM_ADDR features, GM_ADDR weights,
        GM_ADDR dx, GM_ADDR update,
        const PReluGradUpdateTilingData* tilingData)
    {
        const uint64_t blockIdx = static_cast<uint64_t>(GetBlockIdx());
        if (tilingData->totalOut == 0ULL || blockIdx >= static_cast<uint64_t>(tilingData->usedCores)) {
            return;
        }
        const uint64_t blockFormer = tilingData->blockFormer;
        taskStart_ = blockIdx * blockFormer;
        if (taskStart_ >= tilingData->taskCount) {
            return;
        }
        taskEnd_ = ((taskStart_ + blockFormer) < tilingData->taskCount)
                       ? (taskStart_ + blockFormer)
                       : tilingData->taskCount;

        gradsPtr_ = reinterpret_cast<__gm__ T*>(grads);
        featuresPtr_ = reinterpret_cast<__gm__ T*>(features);
        weightsPtr_ = reinterpret_cast<__gm__ T*>(weights);
        dxPtr_ = reinterpret_cast<__gm__ T*>(dx);
        updatePtr_ = reinterpret_cast<__gm__ T*>(update);

        dimN_ = tilingData->dimN;
        dimC_ = tilingData->dimC;
        dimS_ = tilingData->dimS;
        sChunks_ = tilingData->sChunks;
        splitGroupSize_ = tilingData->splitGroupSize;
        ubTileElems_ = tilingData->ubTileElems;
        cacheWeightsInUb_ = tilingData->cacheWeightsInUb;

        const uint64_t totalTasks = taskEnd_ - taskStart_;
        if (sChunks_ > 0ULL && totalTasks == 1ULL) {
            const uint64_t sc = taskStart_ % sChunks_;
            const uint64_t sOff = sc * ubTileElems_;
            const uint64_t cur = ((dimS_ - sOff) < ubTileElems_) ? (dimS_ - sOff) : ubTileElems_;
            slots_ = 1U;
            sliceElems_ = AlignUp64(cur);
        } else if (sChunks_ == 0ULL && totalTasks == 1ULL && splitGroupSize_ == 1U && dimS_ <= ubTileElems_) {
            slots_ = 1U;
            sliceElems_ = AlignUp64(dimS_);
        } else {
            slots_ = 2U;
            sliceElems_ = ubTileElems_;
        }

        const uint64_t cacheC = (cacheWeightsInUb_ != 0U) ? dimC_ : 0ULL;
        ub_.Init(sliceElems_, slots_, false, false, (cacheC == 0ULL), cacheC);
        pipe_.InitBuffer(ubBuf_, ub_.totalBytes);
        active_ = true;
    }

    __aicore__ inline void Process()
    {
        if (!active_) {
            return;
        }
        LocalTensor<uint8_t> baseU8 = ubBuf_.Get<uint8_t>();
        Duplicate(SliceUb<float>(baseU8, ub_.zero64Off), 0.0f, 64U);
        PipeBarrier<PIPE_V>();
        if (cacheWeightsInUb_ != 0U) {
            LoadWeightCache(baseU8, ub_, weightsPtr_, dimC_);
        }

        const uint64_t alignElems = 32ULL / sizeof(T);
        if (sChunks_ > 0ULL) {
            const uint64_t totalTasks = taskEnd_ - taskStart_;
            if (totalTasks == 1ULL) {
                const uint64_t sc = taskStart_ % sChunks_;
                const uint64_t sliceIdx = taskStart_ / sChunks_;
                const uint64_t c = sliceIdx % dimC_;
                const uint64_t sOff = sc * ubTileElems_;
                const uint64_t cur = ((dimS_ - sOff) < ubTileElems_) ? (dimS_ - sOff) : ubTileElems_;
                const uint64_t gmOff = sliceIdx * dimS_ + sOff;
                const float wScalar = ReadWeight(baseU8, c);

                const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(cur, alignElems));
                const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + gmOff, cur);
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + gmOff, cur);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
                ComputeTile<T, false>(baseU8, ub_, 0U, validAligned32, calcCount, wScalar);
                SetFlag<HardEvent::V_MTE3>(EVENT_ID0);
                WaitFlag<HardEvent::V_MTE3>(EVENT_ID0);
                CopyUbToGm1D(dxPtr_ + gmOff, SliceUb<T>(baseU8, ub_.dxOutOff[0]), cur);
                CopyUbToGm1D(updatePtr_ + gmOff, SliceUb<T>(baseU8, ub_.updOutOff[0]), cur);
                return;
            }

            // 1-ahead Ping-Pong across all assigned (n, c, sChunk) tasks
            {
                const uint64_t sc0 = taskStart_ % sChunks_;
                const uint64_t sliceIdx0 = taskStart_ / sChunks_;
                const uint64_t sOff0 = sc0 * ubTileElems_;
                const uint64_t cur0 = ((dimS_ - sOff0) < ubTileElems_) ? (dimS_ - sOff0) : ubTileElems_;
                const uint64_t gmOff0 = sliceIdx0 * dimS_ + sOff0;
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + gmOff0, cur0);
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + gmOff0, cur0);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
            }

            for (uint64_t t = 0ULL; t < totalTasks; ++t) {
                const uint32_t curSlot = static_cast<uint32_t>(t & 1ULL);
                const uint32_t nextSlot = curSlot ^ 1U;
                const event_t curEv = (curSlot == 0U) ? EVENT_ID0 : EVENT_ID1;
                const event_t nextEv = (nextSlot == 0U) ? EVENT_ID0 : EVENT_ID1;

                if (t >= 2ULL) {
                    WaitFlag<HardEvent::MTE3_V>(curEv);
                }
                if (t + 1ULL < totalTasks) {
                    if (t >= 1ULL) {
                        WaitFlag<HardEvent::V_MTE2>(nextEv);
                    }
                    const uint64_t nextTask = taskStart_ + t + 1ULL;
                    const uint64_t nSc = nextTask % sChunks_;
                    const uint64_t nSlice = nextTask / sChunks_;
                    const uint64_t nSOff = nSc * ubTileElems_;
                    const uint64_t nCur = ((dimS_ - nSOff) < ubTileElems_) ? (dimS_ - nSOff) : ubTileElems_;
                    const uint64_t nGmOff = nSlice * dimS_ + nSOff;
                    CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[nextSlot]), gradsPtr_ + nGmOff, nCur);
                    CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[nextSlot]), featuresPtr_ + nGmOff, nCur);
                    SetFlag<HardEvent::MTE2_V>(nextEv);
                }

                WaitFlag<HardEvent::MTE2_V>(curEv);

                const uint64_t task = taskStart_ + t;
                const uint64_t sc = task % sChunks_;
                const uint64_t sliceIdx = task / sChunks_;
                const uint64_t c = sliceIdx % dimC_;
                const uint64_t sOff = sc * ubTileElems_;
                const uint64_t cur = ((dimS_ - sOff) < ubTileElems_) ? (dimS_ - sOff) : ubTileElems_;
                const uint64_t gmOff = sliceIdx * dimS_ + sOff;
                const float wScalar = ReadWeight(baseU8, c);
                const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(cur, alignElems));
                const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
                ComputeTile<T, false>(baseU8, ub_, curSlot, validAligned32, calcCount, wScalar);

                if (t + 2ULL < totalTasks) {
                    SetFlag<HardEvent::V_MTE2>(curEv);
                }
                SetFlag<HardEvent::V_MTE3>(curEv);
                WaitFlag<HardEvent::V_MTE3>(curEv);
                CopyUbToGm1D(dxPtr_ + gmOff, SliceUb<T>(baseU8, ub_.dxOutOff[curSlot]), cur);
                CopyUbToGm1D(updatePtr_ + gmOff, SliceUb<T>(baseU8, ub_.updOutOff[curSlot]), cur);
                if (t + 2ULL < totalTasks) {
                    SetFlag<HardEvent::MTE3_V>(curEv);
                }
            }
        } else {
            const uint64_t totalSlices = dimN_ * dimC_;
            const uint64_t groupSize = static_cast<uint64_t>(splitGroupSize_);
            for (uint64_t grp = taskStart_; grp < taskEnd_; ++grp) {
                const uint64_t sliceStart = grp * groupSize;
                const uint64_t sliceEnd =
                    ((sliceStart + groupSize) < totalSlices) ? (sliceStart + groupSize) : totalSlices;
                for (uint64_t sliceIdx = sliceStart; sliceIdx < sliceEnd; ++sliceIdx) {
                    const uint64_t c = sliceIdx % dimC_;
                    const float wScalar = ReadWeight(baseU8, c);
                    RunSliceRange(baseU8, sliceIdx * dimS_, dimS_, wScalar, alignElems);
                }
            }
        }
    }

private:
    __aicore__ inline float ReadWeight(const LocalTensor<uint8_t>& baseU8, uint64_t cIdx)
    {
        if (cacheWeightsInUb_ != 0U) {
            return SliceUb<float>(baseU8, ub_.wCacheFp32Off).GetValue(static_cast<uint32_t>(cIdx));
        }
        return ReadGmScalarAsFp32(
            weightsPtr_, cIdx,
            SliceUb<T>(baseU8, ub_.scalarRawOff),
            SliceUb<float>(baseU8, ub_.scalarFp32Off));
    }

    __aicore__ inline void RunSliceRange(
        const LocalTensor<uint8_t>& baseU8,
        uint64_t gmStart,
        uint64_t length,
        float wScalar,
        uint64_t alignElems)
    {
        if (length <= sliceElems_) {
            const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(length, alignElems));
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + gmStart, length);
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + gmStart, length);
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
            WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
            ComputeTile<T, false>(baseU8, ub_, 0U, validAligned32, calcCount, wScalar);
            SetFlag<HardEvent::V_MTE3>(EVENT_ID0);
            WaitFlag<HardEvent::V_MTE3>(EVENT_ID0);
            CopyUbToGm1D(dxPtr_ + gmStart, SliceUb<T>(baseU8, ub_.dxOutOff[0]), length);
            CopyUbToGm1D(updatePtr_ + gmStart, SliceUb<T>(baseU8, ub_.updOutOff[0]), length);
            SetFlag<HardEvent::MTE3_V>(EVENT_ID2);
            WaitFlag<HardEvent::MTE3_V>(EVENT_ID2);
            SetFlag<HardEvent::V_MTE2>(EVENT_ID2);
            WaitFlag<HardEvent::V_MTE2>(EVENT_ID2);
            return;
        }

        const uint64_t totalTiles = (length + sliceElems_ - 1ULL) / sliceElems_;
        {
            const uint64_t cur0 = (length < sliceElems_) ? length : sliceElems_;
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + gmStart, cur0);
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + gmStart, cur0);
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
        }
        for (uint64_t t = 0ULL; t < totalTiles; ++t) {
            const uint32_t curSlot = static_cast<uint32_t>(t & 1ULL);
            const uint32_t nextSlot = curSlot ^ 1U;
            const event_t curEv = (curSlot == 0U) ? EVENT_ID0 : EVENT_ID1;
            const event_t nextEv = (nextSlot == 0U) ? EVENT_ID0 : EVENT_ID1;

            if (t >= 2ULL) {
                WaitFlag<HardEvent::MTE3_V>(curEv);
            }
            if (t + 1ULL < totalTiles) {
                if (t >= 1ULL) {
                    WaitFlag<HardEvent::V_MTE2>(nextEv);
                }
                const uint64_t nextOff = (t + 1ULL) * sliceElems_;
                const uint64_t nextCur = ((length - nextOff) < sliceElems_) ? (length - nextOff) : sliceElems_;
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[nextSlot]), gradsPtr_ + gmStart + nextOff, nextCur);
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[nextSlot]), featuresPtr_ + gmStart + nextOff, nextCur);
                SetFlag<HardEvent::MTE2_V>(nextEv);
            }

            WaitFlag<HardEvent::MTE2_V>(curEv);

            const uint64_t curOff = t * sliceElems_;
            const uint64_t cur = ((length - curOff) < sliceElems_) ? (length - curOff) : sliceElems_;
            const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(cur, alignElems));
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
            ComputeTile<T, false>(baseU8, ub_, curSlot, validAligned32, calcCount, wScalar);

            if (t + 2ULL < totalTiles) {
                SetFlag<HardEvent::V_MTE2>(curEv);
            }
            SetFlag<HardEvent::V_MTE3>(curEv);
            WaitFlag<HardEvent::V_MTE3>(curEv);
            CopyUbToGm1D(dxPtr_ + gmStart + curOff, SliceUb<T>(baseU8, ub_.dxOutOff[curSlot]), cur);
            CopyUbToGm1D(updatePtr_ + gmStart + curOff, SliceUb<T>(baseU8, ub_.updOutOff[curSlot]), cur);
            if (t + 2ULL < totalTiles) {
                SetFlag<HardEvent::MTE3_V>(curEv);
            }
        }
        SetFlag<HardEvent::MTE3_V>(EVENT_ID2);
        WaitFlag<HardEvent::MTE3_V>(EVENT_ID2);
        SetFlag<HardEvent::V_MTE2>(EVENT_ID2);
        WaitFlag<HardEvent::V_MTE2>(EVENT_ID2);
    }

    TPipe pipe_;
    TBuf<TPosition::VECCALC> ubBuf_;
    UbLayout<T> ub_;

    __gm__ T* gradsPtr_ = nullptr;
    __gm__ T* featuresPtr_ = nullptr;
    __gm__ T* weightsPtr_ = nullptr;
    __gm__ T* dxPtr_ = nullptr;
    __gm__ T* updatePtr_ = nullptr;

    uint64_t taskStart_ = 0ULL;
    uint64_t taskEnd_ = 0ULL;
    uint64_t dimN_ = 1ULL;
    uint64_t dimC_ = 1ULL;
    uint64_t dimS_ = 1ULL;
    uint64_t sChunks_ = 1ULL;
    uint64_t ubTileElems_ = 64ULL;
    uint64_t sliceElems_ = 64ULL;
    uint32_t splitGroupSize_ = 1U;
    uint32_t cacheWeightsInUb_ = 0U;
    uint32_t slots_ = 1U;
    bool active_ = false;
};

// ============================================================================
// Route 2: KernelPacked2D<T>
// ============================================================================
template <typename T>
class KernelPacked2D {
public:
    __aicore__ inline KernelPacked2D() {}

    __aicore__ inline void Init(
        GM_ADDR grads, GM_ADDR features, GM_ADDR weights,
        GM_ADDR dx, GM_ADDR update,
        const PReluGradUpdateTilingData* tilingData)
    {
        const uint64_t blockIdx = static_cast<uint64_t>(GetBlockIdx());
        if (tilingData->totalOut == 0ULL || blockIdx >= static_cast<uint64_t>(tilingData->usedCores)) {
            return;
        }

        route2SubMode_ = tilingData->route2SubMode;
        blockFormer_ = tilingData->blockFormer;
        taskCount_ = tilingData->taskCount;
        dimN_ = tilingData->dimN;
        dimC_ = tilingData->dimC;
        dimS_ = tilingData->dimS;
        ubTileElems_ = tilingData->ubTileElems;
        ubPitchElems_ = tilingData->ubPitchElems;
        rowsPerBatch_ = tilingData->rowsPerBatch;
        cTileElems_ = tilingData->cTileElems;
        splitGroupSize_ = tilingData->splitGroupSize;
        cacheWeightsInUb_ = tilingData->cacheWeightsInUb;
        blockIdx_ = blockIdx;

        const uint64_t alignElems = 32ULL / sizeof(T);
        if (route2SubMode_ == ROUTE2_SUB_2A_SPLIT_C) {
            const uint64_t cStart = blockIdx * blockFormer_;
            if (cStart >= dimC_) {
                return;
            }
            const uint64_t cEnd = ((cStart + blockFormer_) < dimC_) ? (cStart + blockFormer_) : dimC_;
            const uint64_t len = cEnd - cStart;
            if (len <= ubTileElems_) {
                slots_ = 1U;
                sliceElems_ = AlignUp64(len);
            } else {
                slots_ = 2U;
                sliceElems_ = ubTileElems_;
            }
        } else if (route2SubMode_ == ROUTE2_SUB_2A_SPLIT_N) {
            const uint64_t grpStart = blockIdx * blockFormer_;
            if (grpStart >= taskCount_) {
                return;
            }
            const uint64_t grpEnd = ((grpStart + blockFormer_) < taskCount_) ? (grpStart + blockFormer_) : taskCount_;
            const uint64_t groupSize = static_cast<uint64_t>(splitGroupSize_);
            const uint64_t nStart = grpStart * groupSize;
            const uint64_t nEnd = ((grpEnd * groupSize) < dimN_) ? (grpEnd * groupSize) : dimN_;
            const uint64_t totalRows = nEnd - nStart;
            if (dimC_ <= static_cast<uint64_t>(cTileElems_) && totalRows <= static_cast<uint64_t>(rowsPerBatch_)) {
                const uint64_t ubRowElems = AlignUpElems(dimC_, alignElems);
                slots_ = 1U;
                sliceElems_ = AlignUp64(totalRows * ubRowElems);
            } else {
                slots_ = 2U;
                sliceElems_ = ubTileElems_;
            }
        } else {
            const uint64_t grpStart = blockIdx * blockFormer_;
            if (grpStart >= taskCount_) {
                return;
            }
            const uint64_t grpEnd = ((grpStart + blockFormer_) < taskCount_) ? (grpStart + blockFormer_) : taskCount_;
            const uint64_t totalSlices = dimN_ * dimC_;
            const uint64_t groupSize = static_cast<uint64_t>(splitGroupSize_);
            const uint64_t sStart = grpStart * groupSize;
            const uint64_t sEnd = ((grpEnd * groupSize) < totalSlices) ? (grpEnd * groupSize) : totalSlices;
            const uint64_t rows = sEnd - sStart;
            if (rows <= static_cast<uint64_t>(rowsPerBatch_)) {
                slots_ = 1U;
                sliceElems_ = AlignUp64(rows * static_cast<uint64_t>(ubPitchElems_));
            } else {
                slots_ = 2U;
                sliceElems_ = ubTileElems_;
            }
        }

        gradsPtr_ = reinterpret_cast<__gm__ T*>(grads);
        featuresPtr_ = reinterpret_cast<__gm__ T*>(features);
        weightsPtr_ = reinterpret_cast<__gm__ T*>(weights);
        dxPtr_ = reinterpret_cast<__gm__ T*>(dx);
        updatePtr_ = reinterpret_cast<__gm__ T*>(update);

        const uint64_t cacheC = (cacheWeightsInUb_ != 0U) ? dimC_ : 0ULL;
        const bool needScalarTmp = (route2SubMode_ == ROUTE2_SUB_2B_SHORT_S) && (cacheC == 0ULL);
        ub_.Init(sliceElems_, slots_, true, false, needScalarTmp, cacheC);
        pipe_.InitBuffer(ubBuf_, ub_.totalBytes);
        active_ = true;
    }

    __aicore__ inline void Process()
    {
        if (!active_) {
            return;
        }
        LocalTensor<uint8_t> baseU8 = ubBuf_.Get<uint8_t>();
        Duplicate(SliceUb<float>(baseU8, ub_.zero64Off), 0.0f, 64U);
        PipeBarrier<PIPE_V>();
        if (cacheWeightsInUb_ != 0U) {
            LoadWeightCache(baseU8, ub_, weightsPtr_, dimC_);
        }

        if (route2SubMode_ == ROUTE2_SUB_2A_SPLIT_N) {
            ProcessSplitN(baseU8);
        } else if (route2SubMode_ == ROUTE2_SUB_2A_SPLIT_C) {
            ProcessSplitC(baseU8);
        } else {
            ProcessShortS(baseU8);
        }
    }

private:
    __aicore__ inline float ReadWeight(const LocalTensor<uint8_t>& baseU8, uint64_t cIdx)
    {
        if (cacheWeightsInUb_ != 0U) {
            return SliceUb<float>(baseU8, ub_.wCacheFp32Off).GetValue(static_cast<uint32_t>(cIdx));
        }
        return ReadGmScalarAsFp32(
            weightsPtr_, cIdx,
            SliceUb<T>(baseU8, ub_.scalarRawOff),
            SliceUb<float>(baseU8, ub_.scalarFp32Off));
    }

    __aicore__ inline void ProcessSplitC(const LocalTensor<uint8_t>& baseU8)
    {
        const uint64_t cStart = blockIdx_ * blockFormer_;
        const uint64_t cEnd = ((cStart + blockFormer_) < dimC_) ? (cStart + blockFormer_) : dimC_;
        const uint64_t length = cEnd - cStart;
        const uint64_t alignElems = 32ULL / sizeof(T);
        LocalTensor<float> wVecFp32 = SliceUb<float>(baseU8, ub_.wVecOff);

        if (slots_ == 1U) {
            const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(length, alignElems));
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
            LocalTensor<T> gIn = SliceUb<T>(baseU8, ub_.gInOff[0]);
            LocalTensor<T> fIn = SliceUb<T>(baseU8, ub_.fInOff[0]);
            LocalTensor<T> dxOut = SliceUb<T>(baseU8, ub_.dxOutOff[0]);
            LocalTensor<T> updOut = SliceUb<T>(baseU8, ub_.updOutOff[0]);

            if constexpr (std::is_same_v<T, float>) {
                CopyGmToUb1D(wVecFp32, weightsPtr_ + cStart, length);
                CopyGmToUb1D(gIn, gradsPtr_ + cStart, length);
                CopyGmToUb1D(fIn, featuresPtr_ + cStart, length);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
            } else {
                // dxOut is free before ComputeTile; use it to stage weights[cStart..cEnd)
                CopyGmToUb1D(dxOut, weightsPtr_ + cStart, length);
                CopyGmToUb1D(gIn, gradsPtr_ + cStart, length);
                CopyGmToUb1D(fIn, featuresPtr_ + cStart, length);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
                Cast(wVecFp32, dxOut, RoundMode::CAST_NONE, validAligned32);
                PipeBarrier<PIPE_V>();
            }

            ComputeTile<T, true>(baseU8, ub_, 0U, validAligned32, calcCount, 0.0f);
            SetFlag<HardEvent::V_MTE3>(EVENT_ID0);
            WaitFlag<HardEvent::V_MTE3>(EVENT_ID0);
            CopyUbToGm1D(dxPtr_ + cStart, dxOut, length);
            CopyUbToGm1D(updatePtr_ + cStart, updOut, length);
            return;
        }

        const uint64_t totalTiles = (length + sliceElems_ - 1ULL) / sliceElems_;
        {
            const uint64_t cur0 = (length < sliceElems_) ? length : sliceElems_;
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + cStart, cur0);
            CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + cStart, cur0);
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
        }

        for (uint64_t t = 0ULL; t < totalTiles; ++t) {
            const uint32_t curSlot = static_cast<uint32_t>(t & 1ULL);
            const uint32_t nextSlot = curSlot ^ 1U;
            const event_t curEv = (curSlot == 0U) ? EVENT_ID0 : EVENT_ID1;
            const event_t nextEv = (nextSlot == 0U) ? EVENT_ID0 : EVENT_ID1;

            if (t >= 2ULL) {
                WaitFlag<HardEvent::MTE3_V>(curEv);
            }
            if (t + 1ULL < totalTiles) {
                if (t >= 1ULL) {
                    WaitFlag<HardEvent::V_MTE2>(nextEv);
                }
                const uint64_t nextOff = (t + 1ULL) * sliceElems_;
                const uint64_t nextCur = ((length - nextOff) < sliceElems_) ? (length - nextOff) : sliceElems_;
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.gInOff[nextSlot]), gradsPtr_ + cStart + nextOff, nextCur);
                CopyGmToUb1D(SliceUb<T>(baseU8, ub_.fInOff[nextSlot]), featuresPtr_ + cStart + nextOff, nextCur);
                SetFlag<HardEvent::MTE2_V>(nextEv);
            }

            const uint64_t curOff = t * sliceElems_;
            const uint64_t cur = ((length - curOff) < sliceElems_) ? (length - curOff) : sliceElems_;
            const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(cur, alignElems));
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
            const uint64_t cPos = cStart + curOff;

            if constexpr (std::is_same_v<T, float>) {
                if (t >= 1ULL) {
                    WaitFlag<HardEvent::V_MTE2>(EVENT_ID2);
                }
                CopyGmToUb1D(wVecFp32, weightsPtr_ + cPos, cur);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID2);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID2);
            } else {
                if (t >= 2ULL) {
                    SetFlag<HardEvent::V_MTE2>(EVENT_ID2);
                    WaitFlag<HardEvent::V_MTE2>(EVENT_ID2);
                }
                LocalTensor<T> dxOut = SliceUb<T>(baseU8, ub_.dxOutOff[curSlot]);
                CopyGmToUb1D(dxOut, weightsPtr_ + cPos, cur);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID2);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID2);
                Cast(wVecFp32, dxOut, RoundMode::CAST_NONE, validAligned32);
                PipeBarrier<PIPE_V>();
            }

            WaitFlag<HardEvent::MTE2_V>(curEv);
            ComputeTile<T, true>(baseU8, ub_, curSlot, validAligned32, calcCount, 0.0f);

            if constexpr (std::is_same_v<T, float>) {
                if (t + 1ULL < totalTiles) {
                    SetFlag<HardEvent::V_MTE2>(EVENT_ID2);
                }
            }
            if (t + 2ULL < totalTiles) {
                SetFlag<HardEvent::V_MTE2>(curEv);
            }
            SetFlag<HardEvent::V_MTE3>(curEv);
            WaitFlag<HardEvent::V_MTE3>(curEv);
            CopyUbToGm1D(dxPtr_ + cPos, SliceUb<T>(baseU8, ub_.dxOutOff[curSlot]), cur);
            CopyUbToGm1D(updatePtr_ + cPos, SliceUb<T>(baseU8, ub_.updOutOff[curSlot]), cur);
            if (t + 2ULL < totalTiles) {
                SetFlag<HardEvent::MTE3_V>(curEv);
            }
        }
        SetFlag<HardEvent::MTE3_V>(EVENT_ID2);
        WaitFlag<HardEvent::MTE3_V>(EVENT_ID2);
    }

    __aicore__ inline void ProcessSplitN(const LocalTensor<uint8_t>& baseU8)
    {
        const uint64_t grpStart = blockIdx_ * blockFormer_;
        const uint64_t grpEnd = ((grpStart + blockFormer_) < taskCount_) ? (grpStart + blockFormer_) : taskCount_;
        const uint64_t groupSize = static_cast<uint64_t>(splitGroupSize_);
        const uint64_t nStart = grpStart * groupSize;
        const uint64_t nEnd = ((grpEnd * groupSize) < dimN_) ? (grpEnd * groupSize) : dimN_;
        const uint64_t cTile = static_cast<uint64_t>(cTileElems_);
        const uint64_t alignElems = 32ULL / sizeof(T);
        const uint64_t maxRowsPerBatch = static_cast<uint64_t>(rowsPerBatch_);
        LocalTensor<float> wVecFp32 = SliceUb<float>(baseU8, ub_.wVecOff);

        for (uint64_t cOff = 0ULL; cOff < dimC_; cOff += cTile) {
            const uint64_t curC = ((dimC_ - cOff) < cTile) ? (dimC_ - cOff) : cTile;
            const uint64_t ubRowElems = AlignUpElems(curC, alignElems);
            const uint64_t ubRowLimit = sliceElems_ / ubRowElems;
            uint64_t batchCap = (ubRowLimit < maxRowsPerBatch) ? ubRowLimit : maxRowsPerBatch;
            if (batchCap == 0ULL) {
                batchCap = 1ULL;
            }

            // Prepare row 0 of wVecFp32
            if (cacheWeightsInUb_ != 0U) {
                LocalTensor<float> wCache = SliceUb<float>(baseU8, ub_.wCacheFp32Off);
                DataCopy(wVecFp32, wCache[static_cast<uint32_t>(cOff)], static_cast<uint32_t>(ubRowElems));
                PipeBarrier<PIPE_V>();
            } else if constexpr (std::is_same_v<T, float>) {
                CopyGmToUb1D(wVecFp32, weightsPtr_ + cOff, curC);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID2);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID2);
            } else {
                LocalTensor<T> wTmp = SliceUb<T>(baseU8, ub_.dxOutOff[0]);
                CopyGmToUb1D(wTmp, weightsPtr_ + cOff, curC);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID2);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID2);
                Cast(wVecFp32, wTmp, RoundMode::CAST_NONE, static_cast<uint32_t>(ubRowElems));
                PipeBarrier<PIPE_V>();
            }

            const uint64_t totalRowsForCore = nEnd - nStart;
            const uint64_t maxRowsUsed = (totalRowsForCore < batchCap) ? totalRowsForCore : batchCap;
            for (uint64_t r = 1ULL; r < maxRowsUsed; ++r) {
                DataCopy(wVecFp32[static_cast<uint32_t>(r * ubRowElems)], wVecFp32, static_cast<uint32_t>(ubRowElems));
            }
            if (maxRowsUsed > 1ULL) {
                PipeBarrier<PIPE_V>();
            }

            const uint64_t totalBatches = (totalRowsForCore + batchCap - 1ULL) / batchCap;
            if (totalBatches == 1ULL) {
                const uint32_t rowsThis = static_cast<uint32_t>(totalRowsForCore);
                const uint64_t gmOff = nStart * dimC_ + cOff;
                const uint32_t validAligned32 = static_cast<uint32_t>(static_cast<uint64_t>(rowsThis) * ubRowElems);
                const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
                LocalTensor<T> gIn = SliceUb<T>(baseU8, ub_.gInOff[0]);
                LocalTensor<T> fIn = SliceUb<T>(baseU8, ub_.fInOff[0]);
                CopyGmToUb2D(gIn, gradsPtr_ + gmOff, rowsThis, curC, dimC_, ubRowElems);
                CopyGmToUb2D(fIn, featuresPtr_ + gmOff, rowsThis, curC, dimC_, ubRowElems);
                SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
                WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
                ComputeTile<T, true>(baseU8, ub_, 0U, validAligned32, calcCount, 0.0f);
                SetFlag<HardEvent::V_MTE3>(EVENT_ID0);
                WaitFlag<HardEvent::V_MTE3>(EVENT_ID0);
                CopyUbToGm2D(dxPtr_ + gmOff, SliceUb<T>(baseU8, ub_.dxOutOff[0]), rowsThis, curC, dimC_, ubRowElems);
                CopyUbToGm2D(updatePtr_ + gmOff, SliceUb<T>(baseU8, ub_.updOutOff[0]), rowsThis, curC, dimC_, ubRowElems);
            } else {
                // 1-ahead Ping-Pong across batches
                {
                    const uint32_t rows0 = static_cast<uint32_t>(batchCap);
                    const uint64_t gmOff0 = nStart * dimC_ + cOff;
                    CopyGmToUb2D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + gmOff0, rows0, curC, dimC_, ubRowElems);
                    CopyGmToUb2D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + gmOff0, rows0, curC, dimC_, ubRowElems);
                    SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
                }

                for (uint64_t t = 0ULL; t < totalBatches; ++t) {
                    const uint32_t curSlot = static_cast<uint32_t>(t & 1ULL);
                    const uint32_t nextSlot = curSlot ^ 1U;
                    const event_t curEv = (curSlot == 0U) ? EVENT_ID0 : EVENT_ID1;
                    const event_t nextEv = (nextSlot == 0U) ? EVENT_ID0 : EVENT_ID1;

                    if (t >= 2ULL) {
                        WaitFlag<HardEvent::MTE3_V>(curEv);
                    }
                    if (t + 1ULL < totalBatches) {
                        if (t >= 1ULL) {
                            WaitFlag<HardEvent::V_MTE2>(nextEv);
                        }
                        const uint64_t nextNPos = nStart + (t + 1ULL) * batchCap;
                        const uint32_t nextRows = static_cast<uint32_t>(
                            ((nEnd - nextNPos) < batchCap) ? (nEnd - nextNPos) : batchCap);
                        const uint64_t nextGmOff = nextNPos * dimC_ + cOff;
                        CopyGmToUb2D(SliceUb<T>(baseU8, ub_.gInOff[nextSlot]), gradsPtr_ + nextGmOff, nextRows, curC, dimC_, ubRowElems);
                        CopyGmToUb2D(SliceUb<T>(baseU8, ub_.fInOff[nextSlot]), featuresPtr_ + nextGmOff, nextRows, curC, dimC_, ubRowElems);
                        SetFlag<HardEvent::MTE2_V>(nextEv);
                    }

                    WaitFlag<HardEvent::MTE2_V>(curEv);

                    const uint64_t nPos = nStart + t * batchCap;
                    const uint32_t rowsThis = static_cast<uint32_t>(
                        ((nEnd - nPos) < batchCap) ? (nEnd - nPos) : batchCap);
                    const uint64_t gmOff = nPos * dimC_ + cOff;
                    const uint32_t validAligned32 = static_cast<uint32_t>(static_cast<uint64_t>(rowsThis) * ubRowElems);
                    const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
                    ComputeTile<T, true>(baseU8, ub_, curSlot, validAligned32, calcCount, 0.0f);

                    if (t + 2ULL < totalBatches) {
                        SetFlag<HardEvent::V_MTE2>(curEv);
                    }
                    SetFlag<HardEvent::V_MTE3>(curEv);
                    WaitFlag<HardEvent::V_MTE3>(curEv);
                    CopyUbToGm2D(dxPtr_ + gmOff, SliceUb<T>(baseU8, ub_.dxOutOff[curSlot]), rowsThis, curC, dimC_, ubRowElems);
                    CopyUbToGm2D(updatePtr_ + gmOff, SliceUb<T>(baseU8, ub_.updOutOff[curSlot]), rowsThis, curC, dimC_, ubRowElems);
                    if (t + 2ULL < totalBatches) {
                        SetFlag<HardEvent::MTE3_V>(curEv);
                    }
                }
            }

            if (cOff + cTile < dimC_) {
                SetFlag<HardEvent::MTE3_V>(EVENT_ID2);
                WaitFlag<HardEvent::MTE3_V>(EVENT_ID2);
                SetFlag<HardEvent::V_MTE2>(EVENT_ID2);
                WaitFlag<HardEvent::V_MTE2>(EVENT_ID2);
            }
        }
    }

    __aicore__ inline void ProcessShortS(const LocalTensor<uint8_t>& baseU8)
    {
        const uint64_t grpStart = blockIdx_ * blockFormer_;
        const uint64_t grpEnd = ((grpStart + blockFormer_) < taskCount_) ? (grpStart + blockFormer_) : taskCount_;
        const uint64_t totalSlices = dimN_ * dimC_;
        const uint64_t groupSize = static_cast<uint64_t>(splitGroupSize_);
        const uint64_t sliceStart = grpStart * groupSize;
        const uint64_t sliceEnd = ((grpEnd * groupSize) < totalSlices) ? (grpEnd * groupSize) : totalSlices;
        const uint64_t ubRowElems = static_cast<uint64_t>(ubPitchElems_);
        const uint64_t batchCap = static_cast<uint64_t>(rowsPerBatch_);
        const uint64_t totalCoreSlices = sliceEnd - sliceStart;
        LocalTensor<float> wVecFp32 = SliceUb<float>(baseU8, ub_.wVecOff);

        if (totalCoreSlices <= batchCap) {
            const uint32_t rowsThis = static_cast<uint32_t>(totalCoreSlices);
            const uint64_t gmOff = sliceStart * dimS_;
            const uint32_t validAligned32 = static_cast<uint32_t>(static_cast<uint64_t>(rowsThis) * ubRowElems);
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));
            CopyGmToUb2D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + gmOff, rowsThis, dimS_, dimS_, ubRowElems);
            CopyGmToUb2D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + gmOff, rowsThis, dimS_, dimS_, ubRowElems);
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
            for (uint32_t r = 0U; r < rowsThis; ++r) {
                const uint64_t c = (sliceStart + static_cast<uint64_t>(r)) % dimC_;
                const float wVal = ReadWeight(baseU8, c);
                Duplicate(wVecFp32[static_cast<uint32_t>(static_cast<uint64_t>(r) * ubRowElems)],
                          wVal, static_cast<uint32_t>(ubRowElems));
            }
            PipeBarrier<PIPE_V>();
            WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
            ComputeTile<T, true>(baseU8, ub_, 0U, validAligned32, calcCount, 0.0f);
            SetFlag<HardEvent::V_MTE3>(EVENT_ID0);
            WaitFlag<HardEvent::V_MTE3>(EVENT_ID0);
            CopyUbToGm2D(dxPtr_ + gmOff, SliceUb<T>(baseU8, ub_.dxOutOff[0]), rowsThis, dimS_, dimS_, ubRowElems);
            CopyUbToGm2D(updatePtr_ + gmOff, SliceUb<T>(baseU8, ub_.updOutOff[0]), rowsThis, dimS_, dimS_, ubRowElems);
            return;
        }

        const uint64_t totalBatches = (totalCoreSlices + batchCap - 1ULL) / batchCap;
        {
            const uint32_t rows0 = static_cast<uint32_t>(batchCap);
            const uint64_t gmOff0 = sliceStart * dimS_;
            CopyGmToUb2D(SliceUb<T>(baseU8, ub_.gInOff[0]), gradsPtr_ + gmOff0, rows0, dimS_, dimS_, ubRowElems);
            CopyGmToUb2D(SliceUb<T>(baseU8, ub_.fInOff[0]), featuresPtr_ + gmOff0, rows0, dimS_, dimS_, ubRowElems);
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
        }

        for (uint64_t t = 0ULL; t < totalBatches; ++t) {
            const uint32_t curSlot = static_cast<uint32_t>(t & 1ULL);
            const uint32_t nextSlot = curSlot ^ 1U;
            const event_t curEv = (curSlot == 0U) ? EVENT_ID0 : EVENT_ID1;
            const event_t nextEv = (nextSlot == 0U) ? EVENT_ID0 : EVENT_ID1;

            if (t >= 2ULL) {
                WaitFlag<HardEvent::MTE3_V>(curEv);
            }
            if (t + 1ULL < totalBatches) {
                if (t >= 1ULL) {
                    WaitFlag<HardEvent::V_MTE2>(nextEv);
                }
                const uint64_t nextSPos = sliceStart + (t + 1ULL) * batchCap;
                const uint32_t nextRows = static_cast<uint32_t>(
                    ((sliceEnd - nextSPos) < batchCap) ? (sliceEnd - nextSPos) : batchCap);
                const uint64_t nextGmOff = nextSPos * dimS_;
                CopyGmToUb2D(SliceUb<T>(baseU8, ub_.gInOff[nextSlot]), gradsPtr_ + nextGmOff, nextRows, dimS_, dimS_, ubRowElems);
                CopyGmToUb2D(SliceUb<T>(baseU8, ub_.fInOff[nextSlot]), featuresPtr_ + nextGmOff, nextRows, dimS_, dimS_, ubRowElems);
                SetFlag<HardEvent::MTE2_V>(nextEv);
            }

            const uint64_t sPos = sliceStart + t * batchCap;
            const uint32_t rowsThis = static_cast<uint32_t>(
                ((sliceEnd - sPos) < batchCap) ? (sliceEnd - sPos) : batchCap);
            const uint64_t gmOff = sPos * dimS_;
            const uint32_t validAligned32 = static_cast<uint32_t>(static_cast<uint64_t>(rowsThis) * ubRowElems);
            const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));

            for (uint32_t r = 0U; r < rowsThis; ++r) {
                const uint64_t c = (sPos + static_cast<uint64_t>(r)) % dimC_;
                const float wVal = ReadWeight(baseU8, c);
                Duplicate(wVecFp32[static_cast<uint32_t>(static_cast<uint64_t>(r) * ubRowElems)],
                          wVal, static_cast<uint32_t>(ubRowElems));
            }
            PipeBarrier<PIPE_V>();

            WaitFlag<HardEvent::MTE2_V>(curEv);
            ComputeTile<T, true>(baseU8, ub_, curSlot, validAligned32, calcCount, 0.0f);

            if (t + 2ULL < totalBatches) {
                SetFlag<HardEvent::V_MTE2>(curEv);
            }
            SetFlag<HardEvent::V_MTE3>(curEv);
            WaitFlag<HardEvent::V_MTE3>(curEv);
            CopyUbToGm2D(dxPtr_ + gmOff, SliceUb<T>(baseU8, ub_.dxOutOff[curSlot]), rowsThis, dimS_, dimS_, ubRowElems);
            CopyUbToGm2D(updatePtr_ + gmOff, SliceUb<T>(baseU8, ub_.updOutOff[curSlot]), rowsThis, dimS_, dimS_, ubRowElems);
            if (t + 2ULL < totalBatches) {
                SetFlag<HardEvent::MTE3_V>(curEv);
            }
        }
    }

    TPipe pipe_;
    TBuf<TPosition::VECCALC> ubBuf_;
    UbLayout<T> ub_;

    __gm__ T* gradsPtr_ = nullptr;
    __gm__ T* featuresPtr_ = nullptr;
    __gm__ T* weightsPtr_ = nullptr;
    __gm__ T* dxPtr_ = nullptr;
    __gm__ T* updatePtr_ = nullptr;

    uint64_t blockIdx_ = 0ULL;
    uint64_t blockFormer_ = 0ULL;
    uint64_t taskCount_ = 1ULL;
    uint64_t dimN_ = 1ULL;
    uint64_t dimC_ = 1ULL;
    uint64_t dimS_ = 1ULL;
    uint64_t ubTileElems_ = 64ULL;
    uint64_t sliceElems_ = 64ULL;
    uint32_t route2SubMode_ = 0U;
    uint32_t ubPitchElems_ = 64U;
    uint32_t rowsPerBatch_ = 1U;
    uint32_t cTileElems_ = 64U;
    uint32_t splitGroupSize_ = 1U;
    uint32_t cacheWeightsInUb_ = 0U;
    uint32_t slots_ = 1U;
    bool active_ = false;
};

// ============================================================================
// Route 3: KernelBroadcastND<T>
// ============================================================================
template <typename T>
class KernelBroadcastND {
public:
    __aicore__ inline KernelBroadcastND() {}

    __aicore__ inline void Init(
        GM_ADDR grads, GM_ADDR features, GM_ADDR weights,
        GM_ADDR dx, GM_ADDR update,
        const PReluGradUpdateTilingData* tilingData)
    {
        const uint64_t blockIdx = static_cast<uint64_t>(GetBlockIdx());
        if (tilingData->totalOut == 0ULL || blockIdx >= static_cast<uint64_t>(tilingData->usedCores)) {
            return;
        }
        const uint64_t blockFormer = tilingData->blockFormer;
        taskStart_ = blockIdx * blockFormer;
        if (taskStart_ >= tilingData->taskCount) {
            return;
        }
        taskEnd_ = ((taskStart_ + blockFormer) < tilingData->taskCount)
                       ? (taskStart_ + blockFormer)
                       : tilingData->taskCount;

        td_ = tilingData;
        gradsPtr_ = reinterpret_cast<__gm__ T*>(grads);
        featuresPtr_ = reinterpret_cast<__gm__ T*>(features);
        weightsPtr_ = reinterpret_cast<__gm__ T*>(weights);
        dxPtr_ = reinterpret_cast<__gm__ T*>(dx);
        updatePtr_ = reinterpret_cast<__gm__ T*>(update);

        totalOut_ = tilingData->totalOut;
        ubTileElems_ = tilingData->ubTileElems;
        sChunks_ = tilingData->sChunks;
        splitGroupSize_ = tilingData->splitGroupSize;
        ndRank_ = tilingData->ndRank;
        innerDim_ = tilingData->ndOutDims[ndRank_ - 1U];
        outerRows_ = totalOut_ / innerDim_;

        if (sChunks_ > 0ULL && (taskEnd_ - taskStart_) == 1ULL && innerDim_ <= ubTileElems_) {
            sliceElems_ = AlignUp64(innerDim_);
        } else {
            sliceElems_ = ubTileElems_;
        }

        ub_.Init(sliceElems_, 1U, true, true, true, 0ULL);
        pipe_.InitBuffer(ubBuf_, ub_.totalBytes);
        active_ = true;
    }

    __aicore__ inline void Process()
    {
        if (!active_) {
            return;
        }
        LocalTensor<uint8_t> baseU8 = ubBuf_.Get<uint8_t>();
        Duplicate(SliceUb<float>(baseU8, ub_.zero64Off), 0.0f, 64U);
        PipeBarrier<PIPE_V>();

        if (sChunks_ > 0ULL) {
            for (uint64_t task = taskStart_; task < taskEnd_; ++task) {
                const uint64_t chunkIdx = task % sChunks_;
                const uint64_t rowIdx = task / sChunks_;
                const uint64_t colStart = chunkIdx * ubTileElems_;
                const uint64_t curElems = ((innerDim_ - colStart) < ubTileElems_) ? (innerDim_ - colStart) : ubTileElems_;
                uint64_t gBase = 0ULL;
                uint64_t fBase = 0ULL;
                uint64_t wBase = 0ULL;
                ComputeRowBases(rowIdx, gBase, fBase, wBase);
                ProcessRowChunk(baseU8, rowIdx, colStart, curElems, gBase, fBase, wBase);
            }
        } else {
            const uint64_t groupSize = static_cast<uint64_t>(splitGroupSize_);
            for (uint64_t grp = taskStart_; grp < taskEnd_; ++grp) {
                const uint64_t rStart = grp * groupSize;
                const uint64_t rEnd = ((rStart + groupSize) < outerRows_) ? (rStart + groupSize) : outerRows_;
                for (uint64_t rowIdx = rStart; rowIdx < rEnd; ++rowIdx) {
                    uint64_t gBase = 0ULL;
                    uint64_t fBase = 0ULL;
                    uint64_t wBase = 0ULL;
                    ComputeRowBases(rowIdx, gBase, fBase, wBase);
                    uint64_t colStart = 0ULL;
                    while (colStart < innerDim_) {
                        const uint64_t curElems = ((innerDim_ - colStart) < ubTileElems_) ? (innerDim_ - colStart) : ubTileElems_;
                        ProcessRowChunk(baseU8, rowIdx, colStart, curElems, gBase, fBase, wBase);
                        colStart += curElems;
                    }
                }
            }
        }
    }

private:
    __aicore__ inline void ComputeRowBases(
        uint64_t rowIdx,
        uint64_t& gBase,
        uint64_t& fBase,
        uint64_t& wBase) const
    {
        gBase = 0ULL;
        fBase = 0ULL;
        wBase = 0ULL;
        uint64_t rem = rowIdx;
        for (uint32_t d = ndRank_ - 1U; d > 0U; --d) {
            const uint32_t ax = d - 1U;
            const uint64_t dimVal = td_->ndOutDims[ax];
            const uint64_t coord = rem % dimVal;
            rem /= dimVal;
            gBase += coord * td_->ndGradsStrides[ax];
            fBase += coord * td_->ndFeaturesStrides[ax];
            wBase += coord * td_->ndWeightsStrides[ax];
        }
    }

    __aicore__ inline void ProcessRowChunk(
        const LocalTensor<uint8_t>& baseU8,
        uint64_t rowIdx,
        uint64_t colStart,
        uint64_t curElems,
        uint64_t gBase,
        uint64_t fBase,
        uint64_t wBase)
    {
        const uint32_t lastAxis = ndRank_ - 1U;
        const uint64_t gInnerStride = td_->ndGradsStrides[lastAxis];
        const uint64_t fInnerStride = td_->ndFeaturesStrides[lastAxis];
        const uint64_t wInnerStride = td_->ndWeightsStrides[lastAxis];

        const uint64_t alignElems = 32ULL / sizeof(T);
        const uint32_t validAligned32 = static_cast<uint32_t>(AlignUpElems(curElems, alignElems));
        const uint32_t calcCount = static_cast<uint32_t>(AlignUpElems(validAligned32, VECTOR_ALIGN_ELEMS));

        LocalTensor<T> tmpRaw = SliceUb<T>(baseU8, ub_.scalarRawOff);
        LocalTensor<float> tmpFp32 = SliceUb<float>(baseU8, ub_.scalarFp32Off);
        LocalTensor<float> wVecFp32 = SliceUb<float>(baseU8, ub_.wVecOff);
        LocalTensor<float> gradsFp32 = SliceUb<float>(baseU8, ub_.gradsFp32Off);
        LocalTensor<float> featuresFp32 = SliceUb<float>(baseU8, ub_.featuresFp32Off);
        LocalTensor<T> gIn = SliceUb<T>(baseU8, ub_.gInOff[0]);
        LocalTensor<T> fIn = SliceUb<T>(baseU8, ub_.fInOff[0]);
        LocalTensor<T> dxOut = SliceUb<T>(baseU8, ub_.dxOutOff[0]);
        LocalTensor<T> updOut = SliceUb<T>(baseU8, ub_.updOutOff[0]);

        // 1. Issue GM->UB for non-broadcasted g, f, w back-to-back before one MTE2_V
        bool issuedMte2 = false;
        if (gInnerStride != 0ULL) {
            CopyGmToUb1D(gIn, gradsPtr_ + gBase + colStart, curElems);
            issuedMte2 = true;
        }
        if (fInnerStride != 0ULL) {
            CopyGmToUb1D(fIn, featuresPtr_ + fBase + colStart, curElems);
            issuedMte2 = true;
        }
        if (wInnerStride != 0ULL) {
            if constexpr (std::is_same_v<T, float>) {
                CopyGmToUb1D(wVecFp32, weightsPtr_ + wBase + colStart, curElems);
            } else {
                CopyGmToUb1D(dxOut, weightsPtr_ + wBase + colStart, curElems);
            }
            issuedMte2 = true;
        }
        if (issuedMte2) {
            SetFlag<HardEvent::MTE2_V>(EVENT_ID0);
            WaitFlag<HardEvent::MTE2_V>(EVENT_ID0);
        }

        // 2. Convert / broadcast inputs to FP32
        if (gInnerStride != 0ULL) {
            if constexpr (std::is_same_v<T, float>) {
                DataCopy(gradsFp32, gIn, validAligned32);
            } else {
                Cast(gradsFp32, gIn, RoundMode::CAST_NONE, validAligned32);
            }
            if (calcCount > validAligned32) {
                Duplicate(gradsFp32[validAligned32], 0.0f, calcCount - validAligned32);
            }
        } else {
            const float gVal = ReadGmScalarAsFp32(gradsPtr_, gBase, tmpRaw, tmpFp32);
            Duplicate(gradsFp32, gVal, calcCount);
        }

        if (fInnerStride != 0ULL) {
            if constexpr (std::is_same_v<T, float>) {
                DataCopy(featuresFp32, fIn, validAligned32);
            } else {
                Cast(featuresFp32, fIn, RoundMode::CAST_NONE, validAligned32);
            }
            if (calcCount > validAligned32) {
                Duplicate(featuresFp32[validAligned32], 0.0f, calcCount - validAligned32);
            }
        } else {
            const float fVal = ReadGmScalarAsFp32(featuresPtr_, fBase, tmpRaw, tmpFp32);
            Duplicate(featuresFp32, fVal, calcCount);
        }

        if (wInnerStride != 0ULL) {
            if constexpr (!std::is_same_v<T, float>) {
                Cast(wVecFp32, dxOut, RoundMode::CAST_NONE, validAligned32);
            }
            if (calcCount > validAligned32) {
                Duplicate(wVecFp32[validAligned32], 0.0f, calcCount - validAligned32);
            }
        } else {
            const float wVal = ReadGmScalarAsFp32(weightsPtr_, wBase, tmpRaw, tmpFp32);
            Duplicate(wVecFp32, wVal, calcCount);
        }
        PipeBarrier<PIPE_V>();

        // 3. Compute (256B zero64 + Select Mode-2 eliminating zeroBuf_, zero Select src/dst aliasing)
        LocalTensor<float> wMulGrad = SliceUb<float>(baseU8, ub_.wMulGradOff);
        LocalTensor<float> fMulGrad = SliceUb<float>(baseU8, ub_.fMulGradOff);
        LocalTensor<float> zero64 = SliceUb<float>(baseU8, ub_.zero64Off);
        LocalTensor<uint8_t> gtMask = SliceUb<uint8_t>(baseU8, ub_.gtMaskOff);

        Mul(wMulGrad, gradsFp32, wVecFp32, calcCount);
        Mul(fMulGrad, featuresFp32, gradsFp32, calcCount);
        Compares(gtMask, featuresFp32, 0.0f, CMPMODE::GT, calcCount);
        PipeBarrier<PIPE_V>();

        if constexpr (std::is_same_v<T, float>) {
            Select(dxOut, gtMask, gradsFp32, wMulGrad, SELMODE::VSEL_TENSOR_TENSOR_MODE, calcCount);
            SelectZeroOrTensor(updOut, gtMask, zero64, fMulGrad, calcCount);
        } else {
            Select(featuresFp32, gtMask, gradsFp32, wMulGrad, SELMODE::VSEL_TENSOR_TENSOR_MODE, calcCount);
            PipeBarrier<PIPE_V>();
            Cast(dxOut, featuresFp32, RoundMode::CAST_RINT, validAligned32);
            SelectZeroOrTensor(gradsFp32, gtMask, zero64, fMulGrad, calcCount);
            PipeBarrier<PIPE_V>();
            Cast(updOut, gradsFp32, RoundMode::CAST_RINT, validAligned32);
        }

        // 4. Issue dx and update UB->GM back-to-back after one V_MTE3
        SetFlag<HardEvent::V_MTE3>(EVENT_ID0);
        WaitFlag<HardEvent::V_MTE3>(EVENT_ID0);
        const uint64_t outOff = rowIdx * innerDim_ + colStart;
        CopyUbToGm1D(dxPtr_ + outOff, dxOut, curElems);
        CopyUbToGm1D(updatePtr_ + outOff, updOut, curElems);

        SetFlag<HardEvent::MTE3_V>(EVENT_ID0);
        WaitFlag<HardEvent::MTE3_V>(EVENT_ID0);
        if (issuedMte2) {
            SetFlag<HardEvent::V_MTE2>(EVENT_ID0);
            WaitFlag<HardEvent::V_MTE2>(EVENT_ID0);
        }
    }

    TPipe pipe_;
    TBuf<TPosition::VECCALC> ubBuf_;
    UbLayout<T> ub_;

    const PReluGradUpdateTilingData* td_ = nullptr;
    __gm__ T* gradsPtr_ = nullptr;
    __gm__ T* featuresPtr_ = nullptr;
    __gm__ T* weightsPtr_ = nullptr;
    __gm__ T* dxPtr_ = nullptr;
    __gm__ T* updatePtr_ = nullptr;

    uint64_t taskStart_ = 0ULL;
    uint64_t taskEnd_ = 0ULL;
    uint64_t totalOut_ = 0ULL;
    uint64_t ubTileElems_ = 64ULL;
    uint64_t sChunks_ = 1ULL;
    uint64_t innerDim_ = 1ULL;
    uint64_t outerRows_ = 1ULL;
    uint64_t sliceElems_ = 64ULL;
    uint32_t splitGroupSize_ = 1U;
    uint32_t ndRank_ = 0U;
    bool active_ = false;
};

} // namespace NsPReluGradUpdate
#endif // PRELUGRADUPDATE_H
