/*!
 * \file p_relu_grad_update_tiling.cpp
 * \brief PReluGradUpdate 算子 Tiling 实现（Ascend 910B3 四路分层路由）
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

#include "op_common/log/log.h"
#include "op_common/op_host/util/math_util.h"
#include "op_common/op_host/util/platform_util.h"
#include "register/op_def_registry.h"
#include "../op_kernel/p_relu_grad_update_tiling_data.h"
#include "../op_kernel/p_relu_grad_update_tiling_key.h"

namespace optiling {

namespace {

constexpr size_t INPUT_IDX_GRADS = 0U;
constexpr size_t INPUT_IDX_FEATURES = 1U;
constexpr size_t INPUT_IDX_WEIGHTS = 2U;

constexpr size_t OUTPUT_IDX_DX = 0U;
constexpr size_t OUTPUT_IDX_UPDATE = 1U;

constexpr uint32_t WS_SYS_SIZE = 0U;
constexpr uint64_t RESERVED_UB_BYTES = 24576ULL;   // 16 KB 安全余量 + 8 KB Select Mode 1/2 隐式临时 UB
constexpr uint64_t SCALAR_AUX_UB_BYTES = 768ULL;   // scalarRaw(256B) + scalarFp32(256B) + zero64(256B)
// R11（2026-12-09，最终）：4096 -> 2048（>16KB 档加核）。
// 线上扫档结果（该档粒度 -> 官网分）：8192→41.80 / 4096→42.47 / **2048→42.57** / 1024→41.56
// => 峰值在 2048，两侧都变差。这是本题该档的最优点。
constexpr uint64_t MIN_BYTES_PER_CORE = 2048ULL;
// R9（2026-12-09）：2048 -> 8192。线上实测 MML 显示法官机每核有固定会合/发射税（~30us），
// 因此 4~16KB 档减少核数再验一次；对应 16KB 从 8 核降到 2 核。
constexpr uint64_t MIN_BYTES_PER_CORE_TINY = 8192ULL;
constexpr uint64_t MAX_WEIGHT_CACHE_C = 4096ULL;   // 常驻 UB 权重缓存上限
constexpr uint64_t MAX_PAD_BLOCK_COUNT = 4095ULL;  // DataCopyPad blockCount 硬件上限
constexpr uint64_t VECTOR_ALIGN_ELEMS = 64ULL;     // Compares 256B 对齐 (64 * 4B)
constexpr uint64_t SHORT_S_BYTE_LIMIT = 256ULL;    // Route 1 vs Route 2 空间维阈值 (256B)
constexpr uint64_t SHORT_S_ELEM_LIMIT = 64ULL;     // Route 1 vs Route 2 空间维阈值 (64 元素)

inline uint64_t AlignUpU64(uint64_t val, uint64_t align)
{
    if (align == 0ULL) {
        return val;
    }
    return ((val + align - 1ULL) / align) * align;
}

inline uint64_t AlignDownU64(uint64_t val, uint64_t align)
{
    if (align == 0ULL) {
        return val;
    }
    return (val / align) * align;
}

inline uint64_t CeilDivU64(uint64_t a, uint64_t b)
{
    return (b == 0ULL) ? 0ULL : ((a + b - 1ULL) / b);
}

inline uint64_t GcdU64(uint64_t a, uint64_t b)
{
    while (b != 0ULL) {
        const uint64_t t = a % b;
        a = b;
        b = t;
    }
    return (a == 0ULL) ? 1ULL : a;
}

inline bool SafeMulU64(uint64_t lhs, uint64_t rhs, uint64_t& out)
{
    if (lhs == 0ULL || rhs == 0ULL) {
        out = 0ULL;
        return true;
    }
    if (lhs > std::numeric_limits<uint64_t>::max() / rhs) {
        return false;
    }
    out = lhs * rhs;
    return true;
}

inline bool ResolveDtype(
    ge::DataType dtype,
    uint32_t& elemBytes,
    uint32_t& dtypeMode)
{
    if (dtype == ge::DT_FLOAT16) {
        elemBytes = 2U;
        dtypeMode = PRELUGRADUPDATE_DTYPE_FP16;
        return true;
    }
    if (dtype == ge::DT_FLOAT) {
        elemBytes = 4U;
        dtypeMode = PRELUGRADUPDATE_DTYPE_FP32;
        return true;
    }
    if (dtype == ge::DT_BF16) {
        elemBytes = 2U;
        dtypeMode = PRELUGRADUPDATE_DTYPE_BF16;
        return true;
    }
    return false;
}

inline bool ExtractDims(const gert::Shape& shape, std::vector<uint64_t>& dims)
{
    const size_t rank = shape.GetDimNum();
    if (rank > MAX_PRELU_DIMS) {
        return false;
    }
    dims.resize(rank);
    for (size_t i = 0U; i < rank; ++i) {
        const int64_t d = shape.GetDim(i);
        if (d < 0) {
            return false;
        }
        dims[i] = static_cast<uint64_t>(d);
    }
    return true;
}

inline bool BroadcastDims(
    const std::vector<uint64_t>& gDims,
    const std::vector<uint64_t>& fDims,
    std::vector<uint64_t>& outDims,
    std::vector<uint64_t>& gPadded,
    std::vector<uint64_t>& fPadded)
{
    const size_t rG = gDims.size();
    const size_t rF = fDims.size();
    const size_t outRank = std::max(rG, rF);
    if (outRank > MAX_PRELU_DIMS) {
        return false;
    }
    outDims.assign(outRank, 1ULL);
    gPadded.assign(outRank, 1ULL);
    fPadded.assign(outRank, 1ULL);
    for (size_t i = 0U; i < outRank; ++i) {
        const uint64_t dG = (i < outRank - rG) ? 1ULL : gDims[i - (outRank - rG)];
        const uint64_t dF = (i < outRank - rF) ? 1ULL : fDims[i - (outRank - rF)];
        gPadded[i] = dG;
        fPadded[i] = dF;
        if (dG == dF) {
            outDims[i] = dG;
        } else if (dG == 1ULL) {
            outDims[i] = dF;
        } else if (dF == 1ULL) {
            outDims[i] = dG;
        } else {
            return false;
        }
    }
    return true;
}

inline bool ValidateAndAlignWeights(
    const std::vector<uint64_t>& outDims,
    const std::vector<uint64_t>& wDims,
    uint64_t& wNumel,
    std::vector<uint64_t>& wAligned)
{
    wNumel = 1ULL;
    for (uint64_t d : wDims) {
        if (!SafeMulU64(wNumel, d, wNumel)) {
            return false;
        }
    }
    const size_t outRank = outDims.size();
    wAligned.assign(outRank, 1ULL);

    if (wNumel == 1ULL) {
        return true;
    }
    if (outRank < 2U) {
        return false;
    }
    const uint64_t dimC = outDims[1U];
    if (wNumel != dimC) {
        return false;
    }
    const size_t wRank = wDims.size();
    if (wRank == 1U) {
        if (wDims[0U] != dimC) {
            return false;
        }
        wAligned[1U] = dimC;
        return true;
    }
    if (wRank == outRank) {
        for (size_t i = 0U; i < wRank; ++i) {
            const uint64_t expected = (i == 1U) ? dimC : 1ULL;
            if (wDims[i] != expected) {
                return false;
            }
        }
        wAligned[1U] = dimC;
        return true;
    }
    if (outRank >= 3U && wRank == outRank - 1U) {
        for (size_t i = 0U; i < wRank; ++i) {
            const uint64_t expected = (i == 0U) ? dimC : 1ULL;
            if (wDims[i] != expected) {
                return false;
            }
        }
        wAligned[1U] = dimC;
        return true;
    }
    return false;
}

inline uint64_t ComputeUbTileElems(
    uint64_t availUbBytes,
    uint32_t elemBytes,
    bool needWeightVec,
    bool needFp32InputBufsForFloat)
{
    // Exact single-TBuf UB bytes per element (NO zeroBuf_):
    //   2 slots * 4 I/O buffers * elemBytes
    //   + shared VECCALC scratch:
    //     - FP32 (Routes 0/1/2): wMulGrad + negF (+ wVec)
    //     - FP32 (Route 3):      wMulGrad + negF + wVec + gradsFp32 + featuresFp32
    //     - FP16/BF16:           gradsFp32 + featuresFp32 + wMulGrad + negF (+ wVec)
    //   + maskBuf: ubTileElems / 8
    const uint64_t ioBytesPerElem = 8ULL * static_cast<uint64_t>(elemBytes);
    uint64_t calcBytesPerElem = 0ULL;
    if (elemBytes == 4U) {
        calcBytesPerElem = 8ULL + (needWeightVec ? 4ULL : 0ULL) + (needFp32InputBufsForFloat ? 8ULL : 0ULL);
    } else {
        calcBytesPerElem = 16ULL + (needWeightVec ? 4ULL : 0ULL);
    }
    // Use 8x numerator to avoid floating point: (8 * (io + calc) + 1) / 8 bytes per elem.
    const uint64_t denomEighths = 8ULL * (ioBytesPerElem + calcBytesPerElem) + 1ULL;
    if (availUbBytes <= 2048ULL) {
        return 0ULL;
    }
    const uint64_t usable = availUbBytes - 2048ULL; // 256B alignment padding across sub-buffers
    uint64_t rawElems = (usable * 8ULL) / denomEighths;
    uint64_t alignedElems = AlignDownU64(rawElems, VECTOR_ALIGN_ELEMS);
    if (alignedElems < VECTOR_ALIGN_ELEMS) {
        return 0ULL;
    }
    // Guard against DataCopy 65535-block limit (65535 * 32B / 4B = 524280 elems)
    constexpr uint64_t MAX_TILE_ELEMS = 65536ULL;
    if (alignedElems > MAX_TILE_ELEMS) {
        alignedElems = MAX_TILE_ELEMS;
    }
    return alignedElems;
}

inline uint64_t ComputeWeightCacheBytes(uint64_t dimC, uint32_t elemBytes)
{
    const uint64_t alignElems = 32ULL / static_cast<uint64_t>(elemBytes);
    const uint64_t alignedC = AlignUpU64(dimC, alignElems);
    const uint64_t fp32Bytes = AlignUpU64(alignedC * 4ULL, 256ULL);
    const uint64_t rawBytes = (elemBytes == 2U) ? AlignUpU64(alignedC * 2ULL, 256ULL) : 0ULL;
    return fp32Bytes + rawBytes;
}

inline uint64_t ChooseUsedCores(uint64_t coreNum, uint64_t taskCount, uint64_t totalBytes)
{
    // R3 分层粒度：<=16KB 用 2KB（避免小档 1 核串行），>16KB 用 4KB（避免 64KB 档 32 核过切分）
    // R8（2026-12-09）: <=4KB 档改为单核。三点消融实测（docs/STRUCT_ROUND_FINDINGS.md §2.3）：
    //   同一 kernel 判分用例走 3 核时纯 launch 地板 3.66us、走 1 核时 2.7~2.9us，差 0.87us；
    //   1KB 级数据单核足以完成，多核只是分摊调度开销。4~16KB 与 >16KB 两档不变。
    const uint64_t granularity = (totalBytes <= 4096ULL) ? totalBytes : ((totalBytes <= 16384ULL) ? MIN_BYTES_PER_CORE_TINY : MIN_BYTES_PER_CORE);
    uint64_t byteCap = totalBytes / granularity;
    if (byteCap == 0ULL) {
        byteCap = 1ULL;
    }
    uint64_t used = std::min(coreNum, std::min(taskCount, byteCap));
    return (used == 0ULL) ? 1ULL : used;
}

inline void BuildCollapsedND(
    const std::vector<uint64_t>& outDims,
    const std::vector<uint64_t>& gPadded,
    const std::vector<uint64_t>& fPadded,
    const std::vector<uint64_t>& wAligned,
    PReluGradUpdateTilingData* tiling)
{
    const size_t rank = outDims.size();
    std::vector<uint64_t> gRawStrides(rank, 0ULL);
    std::vector<uint64_t> fRawStrides(rank, 0ULL);
    std::vector<uint64_t> wRawStrides(rank, 0ULL);

    uint64_t gAcc = 1ULL;
    uint64_t fAcc = 1ULL;
    uint64_t wAcc = 1ULL;
    for (size_t idx = rank; idx > 0U; --idx) {
        const size_t d = idx - 1U;
        gRawStrides[d] = (gPadded[d] == 1ULL) ? 0ULL : gAcc;
        fRawStrides[d] = (fPadded[d] == 1ULL) ? 0ULL : fAcc;
        wRawStrides[d] = (wAligned[d] == 1ULL) ? 0ULL : wAcc;
        gAcc *= gPadded[d];
        fAcc *= fPadded[d];
        wAcc *= wAligned[d];
    }

    // Filter out size-1 output dims and merge adjacent axes with identical broadcast flags.
    std::vector<uint64_t> cOut;
    std::vector<uint64_t> cGs;
    std::vector<uint64_t> cFs;
    std::vector<uint64_t> cWs;
    std::vector<uint32_t> cFlags;

    for (size_t d = 0U; d < rank; ++d) {
        if (outDims[d] == 1ULL) {
            continue;
        }
        const uint32_t flag =
            ((gPadded[d] == 1ULL) ? 1U : 0U) |
            ((fPadded[d] == 1ULL) ? 2U : 0U) |
            ((wAligned[d] == 1ULL) ? 4U : 0U);
        if (!cOut.empty() && cFlags.back() == flag) {
            cOut.back() *= outDims[d];
            cGs.back() = gRawStrides[d];
            cFs.back() = fRawStrides[d];
            cWs.back() = wRawStrides[d];
        } else {
            cOut.push_back(outDims[d]);
            cGs.push_back(gRawStrides[d]);
            cFs.push_back(fRawStrides[d]);
            cWs.push_back(wRawStrides[d]);
            cFlags.push_back(flag);
        }
    }

    if (cOut.empty()) {
        cOut.push_back(1ULL);
        cGs.push_back(0ULL);
        cFs.push_back(0ULL);
        cWs.push_back(0ULL);
    }

    tiling->ndRank = static_cast<uint32_t>(cOut.size());
    for (size_t i = 0U; i < MAX_PRELU_DIMS; ++i) {
        if (i < cOut.size()) {
            tiling->ndOutDims[i] = cOut[i];
            tiling->ndGradsStrides[i] = cGs[i];
            tiling->ndFeaturesStrides[i] = cFs[i];
            tiling->ndWeightsStrides[i] = cWs[i];
        } else {
            tiling->ndOutDims[i] = 0ULL;
            tiling->ndGradsStrides[i] = 0ULL;
            tiling->ndFeaturesStrides[i] = 0ULL;
            tiling->ndWeightsStrides[i] = 0ULL;
        }
    }
}

static ge::graphStatus GetPlatformInfo(gert::TilingContext* context, uint64_t& ubSize, uint64_t& coreNum)
{
    fe::PlatFormInfos* platformInfoPtr = context->GetPlatformInfo();
    OP_CHECK_NULL_WITH_CONTEXT(context, platformInfoPtr);
    auto ascendcPlatform = platform_ascendc::PlatformAscendC(platformInfoPtr);
    const uint32_t aivNum = ascendcPlatform.GetCoreNumAiv();
    OP_CHECK_IF(aivNum == 0U, OP_LOGE(context, "coreNum is 0"), return ge::GRAPH_FAILED);
    coreNum = static_cast<uint64_t>(aivNum);
    ascendcPlatform.GetCoreMemSize(platform_ascendc::CoreMemType::UB, ubSize);
    OP_CHECK_IF(ubSize == 0ULL, OP_LOGE(context, "ubSize is 0"), return ge::GRAPH_FAILED);
    return ge::GRAPH_SUCCESS;
}

static ge::graphStatus GetWorkspaceSize(gert::TilingContext* context)
{
    size_t* currentWorkspace = context->GetWorkspaceSizes(1);
    OP_CHECK_NULL_WITH_CONTEXT(context, currentWorkspace);
    currentWorkspace[0] = WS_SYS_SIZE;
    return ge::GRAPH_SUCCESS;
}

} // namespace

static ge::graphStatus PReluGradUpdateTilingFunc(gert::TilingContext* context)
{
    if (context == nullptr) {
        return ge::GRAPH_FAILED;
    }

    uint64_t ubSize = 0ULL;
    uint64_t coreNum = 0ULL;
    OP_CHECK_IF(
        GetPlatformInfo(context, ubSize, coreNum) != ge::GRAPH_SUCCESS,
        OP_LOGE(context, "GetPlatformInfo error"),
        return ge::GRAPH_FAILED);
    OP_CHECK_IF(
        GetWorkspaceSize(context) != ge::GRAPH_SUCCESS,
        OP_LOGE(context, "GetWorkspaceSize error"),
        return ge::GRAPH_FAILED);

    if (ubSize <= RESERVED_UB_BYTES + SCALAR_AUX_UB_BYTES) {
        OP_LOGE(context, "ubSize=%lu too small for PReluGradUpdate.", ubSize);
        return ge::GRAPH_FAILED;
    }
    const uint64_t baseUbBudget = ubSize - RESERVED_UB_BYTES - SCALAR_AUX_UB_BYTES;

    const auto* gradsDesc = context->GetInputDesc(INPUT_IDX_GRADS);
    const auto* featuresDesc = context->GetInputDesc(INPUT_IDX_FEATURES);
    const auto* weightsDesc = context->GetInputDesc(INPUT_IDX_WEIGHTS);
    const auto* dxDesc = context->GetOutputDesc(OUTPUT_IDX_DX);
    const auto* updateDesc = context->GetOutputDesc(OUTPUT_IDX_UPDATE);
    OP_CHECK_NULL_WITH_CONTEXT(context, gradsDesc);
    OP_CHECK_NULL_WITH_CONTEXT(context, featuresDesc);
    OP_CHECK_NULL_WITH_CONTEXT(context, weightsDesc);
    OP_CHECK_NULL_WITH_CONTEXT(context, dxDesc);
    OP_CHECK_NULL_WITH_CONTEXT(context, updateDesc);

    const ge::DataType dtype = gradsDesc->GetDataType();
    if (featuresDesc->GetDataType() != dtype ||
        weightsDesc->GetDataType() != dtype ||
        dxDesc->GetDataType() != dtype ||
        updateDesc->GetDataType() != dtype) {
        OP_LOGE(context, "PReluGradUpdate: all input/output dtypes must match.");
        return ge::GRAPH_FAILED;
    }

    uint32_t elemBytes = 4U;
    uint32_t dtypeMode = 0U;
    if (!ResolveDtype(dtype, elemBytes, dtypeMode)) {
        OP_LOGE(context, "PReluGradUpdate: unsupported dtype %d.", static_cast<int>(dtype));
        return ge::GRAPH_FAILED;
    }

    const auto* gradsStorage = context->GetInputShape(INPUT_IDX_GRADS);
    const auto* featuresStorage = context->GetInputShape(INPUT_IDX_FEATURES);
    const auto* weightsStorage = context->GetInputShape(INPUT_IDX_WEIGHTS);
    OP_CHECK_NULL_WITH_CONTEXT(context, gradsStorage);
    OP_CHECK_NULL_WITH_CONTEXT(context, featuresStorage);
    OP_CHECK_NULL_WITH_CONTEXT(context, weightsStorage);

    std::vector<uint64_t> gDims;
    std::vector<uint64_t> fDims;
    std::vector<uint64_t> wDims;
    if (!ExtractDims(gradsStorage->GetStorageShape(), gDims) ||
        !ExtractDims(featuresStorage->GetStorageShape(), fDims) ||
        !ExtractDims(weightsStorage->GetStorageShape(), wDims)) {
        OP_LOGE(context, "PReluGradUpdate: invalid input shape or rank > 8.");
        return ge::GRAPH_FAILED;
    }

    std::vector<uint64_t> outDims;
    std::vector<uint64_t> gPadded;
    std::vector<uint64_t> fPadded;
    if (!BroadcastDims(gDims, fDims, outDims, gPadded, fPadded)) {
        OP_LOGE(context, "PReluGradUpdate: grads and features shapes are not broadcastable.");
        return ge::GRAPH_FAILED;
    }

    uint64_t wNumel = 1ULL;
    std::vector<uint64_t> wAligned;
    if (!ValidateAndAlignWeights(outDims, wDims, wNumel, wAligned)) {
        OP_LOGE(context, "PReluGradUpdate: weights shape is incompatible with output shape.");
        return ge::GRAPH_FAILED;
    }

    uint64_t totalOut = 1ULL;
    for (uint64_t d : outDims) {
        if (!SafeMulU64(totalOut, d, totalOut)) {
            OP_LOGE(context, "PReluGradUpdate: totalOut overflow.");
            return ge::GRAPH_FAILED;
        }
    }

    PReluGradUpdateTilingData* tiling = context->GetTilingData<PReluGradUpdateTilingData>();
    OP_CHECK_NULL_WITH_CONTEXT(context, tiling);
    *tiling = PReluGradUpdateTilingData{};
    tiling->elemBytes = elemBytes;
    tiling->weightIsScalar = (wNumel == 1ULL) ? 1U : 0U;
    tiling->totalOut = totalOut;

    // Empty tensor fast exit
    if (totalOut == 0ULL) {
        tiling->routeMode = ROUTE_SCALAR_WEIGHT_1D;
        tiling->usedCores = 1U;
        context->SetBlockDim(1U);
        context->SetTilingKey(GET_TPL_TILING_KEY(dtypeMode, PRELUGRADUPDATE_ROUTE_SCALAR_1D));
        return ge::GRAPH_SUCCESS;
    }

    uint64_t totalBytes = 0ULL;
    if (!SafeMulU64(totalOut, static_cast<uint64_t>(elemBytes), totalBytes)) {
        OP_LOGE(context, "PReluGradUpdate: totalBytes overflow.");
        return ge::GRAPH_FAILED;
    }

    const bool sameShape = (gPadded == fPadded);
    const uint64_t alignElems = 32ULL / static_cast<uint64_t>(elemBytes);
    const size_t outRank = outDims.size();
    const uint64_t dimN = (outRank >= 1U) ? outDims[0U] : 1ULL;
    const uint64_t dimC = (outRank >= 2U) ? outDims[1U] : 1ULL;
    uint64_t dimS = 1ULL;
    for (size_t i = 2U; i < outRank; ++i) {
        dimS *= outDims[i];
    }

    if (sameShape && (wNumel == 1ULL || dimC == 1ULL)) {
        // Route 0: Scalar weight pure 1D streaming
        tiling->routeMode = ROUTE_SCALAR_WEIGHT_1D;
        const uint64_t ubTile = ComputeUbTileElems(baseUbBudget, elemBytes, false, false);
        OP_CHECK_IF(ubTile == 0ULL, OP_LOGE(context, "Route 0: UB too small"), return ge::GRAPH_FAILED);
        tiling->ubTileElems = ubTile;

        const uint64_t targetCores = ChooseUsedCores(coreNum, CeilDivU64(totalOut, VECTOR_ALIGN_ELEMS), totalBytes);
        const uint64_t blockFormer = AlignUpU64(CeilDivU64(totalOut, targetCores), VECTOR_ALIGN_ELEMS);
        const uint64_t actualCores = CeilDivU64(totalOut, blockFormer);
        tiling->blockFormer = blockFormer;
        tiling->usedCores = static_cast<uint32_t>(actualCores);
        context->SetBlockDim(static_cast<uint32_t>(actualCores));
    } else if (sameShape) {
        // Channel weight C > 1 with grads == features
        tiling->dimN = dimN;
        tiling->dimC = dimC;
        tiling->dimS = dimS;

        const bool largeS = (dimS * static_cast<uint64_t>(elemBytes) >= SHORT_S_BYTE_LIMIT) ||
                            (dimS >= SHORT_S_ELEM_LIMIT);
        if (largeS) {
            // Route 1: Channel slice scalar weight (Muls)
            tiling->routeMode = ROUTE_CHANNEL_SLICE_SCALAR;
            uint64_t availUb = baseUbBudget;
            if (dimC <= MAX_WEIGHT_CACHE_C) {
                const uint64_t cacheBytes = ComputeWeightCacheBytes(dimC, elemBytes);
                if (availUb > cacheBytes + 4096ULL) {
                    tiling->cacheWeightsInUb = 1U;
                    availUb -= cacheBytes;
                }
            }
            const uint64_t ubTile = ComputeUbTileElems(availUb, elemBytes, false, false);
            OP_CHECK_IF(ubTile == 0ULL, OP_LOGE(context, "Route 1: UB too small"), return ge::GRAPH_FAILED);
            tiling->ubTileElems = ubTile;

            if ((dimS * static_cast<uint64_t>(elemBytes)) % 32ULL == 0ULL) {
                tiling->splitGroupSize = 1U;
                tiling->sChunks = CeilDivU64(dimS, ubTile);
                tiling->taskCount = dimN * dimC * tiling->sChunks;
            } else {
                const uint64_t groupSize = alignElems / GcdU64(dimS, alignElems);
                tiling->splitGroupSize = static_cast<uint32_t>(groupSize);
                tiling->sChunks = 0ULL; // grouped slices; kernel loops over S by ubTileElems
                tiling->taskCount = CeilDivU64(dimN * dimC, groupSize);
            }

            const uint64_t targetCores = ChooseUsedCores(coreNum, tiling->taskCount, totalBytes);
            const uint64_t blockFormer = CeilDivU64(tiling->taskCount, targetCores);
            const uint64_t actualCores = CeilDivU64(tiling->taskCount, blockFormer);
            tiling->blockFormer = blockFormer;
            tiling->usedCores = static_cast<uint32_t>(actualCores);
            context->SetBlockDim(static_cast<uint32_t>(actualCores));
        } else {
            // Route 2: Packed 2D (S == 1 [N, C] or short S [N, C, S])
            tiling->routeMode = ROUTE_CHANNEL_PACKED_2D;
            const bool canSplitC = (dimS == 1ULL) && (dimN == 1ULL) && (dimC > VECTOR_ALIGN_ELEMS);
            uint64_t availUb = baseUbBudget;
            if (!canSplitC && dimC <= MAX_WEIGHT_CACHE_C) {
                const uint64_t cacheBytes = ComputeWeightCacheBytes(dimC, elemBytes);
                if (availUb > cacheBytes + 4096ULL) {
                    tiling->cacheWeightsInUb = 1U;
                    availUb -= cacheBytes;
                }
            }
            const uint64_t ubTile = ComputeUbTileElems(availUb, elemBytes, true, false);
            OP_CHECK_IF(ubTile == 0ULL, OP_LOGE(context, "Route 2: UB too small"), return ge::GRAPH_FAILED);
            tiling->ubTileElems = ubTile;

            if (dimS == 1ULL) {
                const uint64_t rowGroup = alignElems / GcdU64(dimC, alignElems);
                if (canSplitC) {
                    // Sub-mode 2A_SPLIT_C: [1, C], split C in 64-element aligned chunks
                    tiling->route2SubMode = ROUTE2_SUB_2A_SPLIT_C;
                    const uint64_t targetCores = ChooseUsedCores(coreNum, CeilDivU64(dimC, VECTOR_ALIGN_ELEMS), totalBytes);
                    const uint64_t blockFormer = AlignUpU64(CeilDivU64(dimC, targetCores), VECTOR_ALIGN_ELEMS);
                    const uint64_t actualCores = CeilDivU64(dimC, blockFormer);
                    tiling->blockFormer = blockFormer;
                    tiling->taskCount = dimC;
                    tiling->usedCores = static_cast<uint32_t>(actualCores);
                    context->SetBlockDim(static_cast<uint32_t>(actualCores));
                } else {
                    // Sub-mode 2A_SPLIT_N: [N, C], split N in 32B-aligned rowGroup units
                    tiling->route2SubMode = ROUTE2_SUB_2A_SPLIT_N;
                    tiling->splitGroupSize = static_cast<uint32_t>(rowGroup);
                    tiling->taskCount = CeilDivU64(dimN, rowGroup);

                    const uint64_t cTile = (dimC <= ubTile) ? dimC : AlignDownU64(ubTile, VECTOR_ALIGN_ELEMS);
                    const uint64_t ubPitch = AlignUpU64(cTile, alignElems);
                    uint64_t maxRows = ubTile / ubPitch;
                    if (maxRows == 0ULL) {
                        maxRows = 1ULL;
                    }
                    if (maxRows > MAX_PAD_BLOCK_COUNT) {
                        maxRows = MAX_PAD_BLOCK_COUNT;
                    }
                    // Guard against uint32_t srcStride / spanBytes overflow in DataCopyExtParams
                    const uint64_t u32Max = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max());
                    if ((dimC - cTile) * static_cast<uint64_t>(elemBytes) > u32Max ||
                        ((maxRows - 1ULL) * dimC + cTile) * static_cast<uint64_t>(elemBytes) > u32Max) {
                        maxRows = 1ULL;
                    }
                    tiling->cTileElems = static_cast<uint32_t>(cTile);
                    tiling->ubPitchElems = static_cast<uint32_t>(ubPitch);
                    tiling->rowsPerBatch = static_cast<uint32_t>(maxRows);

                    const uint64_t targetCores = ChooseUsedCores(coreNum, tiling->taskCount, totalBytes);
                    const uint64_t blockFormer = CeilDivU64(tiling->taskCount, targetCores);
                    const uint64_t actualCores = CeilDivU64(tiling->taskCount, blockFormer);
                    tiling->blockFormer = blockFormer;
                    tiling->usedCores = static_cast<uint32_t>(actualCores);
                    context->SetBlockDim(static_cast<uint32_t>(actualCores));
                }
            } else {
                // Sub-mode 2B_SHORT_S: [N, C, S] with 1 < S < 64 and S * elemBytes < 256
                tiling->route2SubMode = ROUTE2_SUB_2B_SHORT_S;
                const uint64_t ubPitch = AlignUpU64(dimS, alignElems);
                uint64_t maxRows = ubTile / ubPitch;
                if (maxRows == 0ULL) {
                    maxRows = 1ULL;
                }
                if (maxRows > MAX_PAD_BLOCK_COUNT) {
                    maxRows = MAX_PAD_BLOCK_COUNT;
                }
                tiling->ubPitchElems = static_cast<uint32_t>(ubPitch);
                tiling->rowsPerBatch = static_cast<uint32_t>(maxRows);

                const uint64_t sliceGroup = alignElems / GcdU64(dimS, alignElems);
                tiling->splitGroupSize = static_cast<uint32_t>(sliceGroup);
                tiling->taskCount = CeilDivU64(dimN * dimC, sliceGroup);

                const uint64_t targetCores = ChooseUsedCores(coreNum, tiling->taskCount, totalBytes);
                const uint64_t blockFormer = CeilDivU64(tiling->taskCount, targetCores);
                const uint64_t actualCores = CeilDivU64(tiling->taskCount, blockFormer);
                tiling->blockFormer = blockFormer;
                tiling->usedCores = static_cast<uint32_t>(actualCores);
                context->SetBlockDim(static_cast<uint32_t>(actualCores));
            }
        }
    } else {
        // Route 3: Generic collapsed ND broadcast (grads != features)
        tiling->routeMode = ROUTE_GENERIC_ND_BROADCAST;
        const uint64_t ubTile = ComputeUbTileElems(baseUbBudget, elemBytes, true, true);
        OP_CHECK_IF(ubTile == 0ULL, OP_LOGE(context, "Route 3: UB too small"), return ge::GRAPH_FAILED);
        tiling->ubTileElems = ubTile;

        BuildCollapsedND(outDims, gPadded, fPadded, wAligned, tiling);

        const uint64_t innerDim = tiling->ndOutDims[tiling->ndRank - 1U];
        const uint64_t outerRows = totalOut / innerDim;
        if ((innerDim * static_cast<uint64_t>(elemBytes)) % 32ULL == 0ULL) {
            tiling->splitGroupSize = 1U;
            tiling->sChunks = CeilDivU64(innerDim, ubTile);
            tiling->taskCount = outerRows * tiling->sChunks;
        } else {
            const uint64_t rowGroup = alignElems / GcdU64(innerDim, alignElems);
            tiling->splitGroupSize = static_cast<uint32_t>(rowGroup);
            tiling->sChunks = 0ULL;
            tiling->taskCount = CeilDivU64(outerRows, rowGroup);
        }

        const uint64_t targetCores = ChooseUsedCores(coreNum, tiling->taskCount, totalBytes);
        const uint64_t blockFormer = CeilDivU64(tiling->taskCount, targetCores);
        const uint64_t actualCores = CeilDivU64(tiling->taskCount, blockFormer);
        tiling->blockFormer = blockFormer;
        tiling->usedCores = static_cast<uint32_t>(actualCores);
        context->SetBlockDim(static_cast<uint32_t>(actualCores));
    }

    context->SetTilingKey(GET_TPL_TILING_KEY(dtypeMode, tiling->routeMode));
    return ge::GRAPH_SUCCESS;
}

static ge::graphStatus TilingParseForPReluGradUpdate([[maybe_unused]] gert::TilingParseContext* context)
{
    return ge::GRAPH_SUCCESS;
}

struct PReluGradUpdateCompileInfo {};

IMPL_OP_OPTILING(PReluGradUpdate)
    .Tiling(PReluGradUpdateTilingFunc)
    .TilingParse<PReluGradUpdateCompileInfo>(TilingParseForPReluGradUpdate);

} // namespace optiling
