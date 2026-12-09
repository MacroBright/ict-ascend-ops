/*!
 * \file p_relu_grad_update.cpp
 * \brief PReluGradUpdate 算子 kernel 入口 (dtypeMode x routeCls 静态特化分发)
 */

#include "p_relu_grad_update.h"

template <uint32_t dtypeMode, uint32_t routeCls>
__global__ __aicore__ void p_relu_grad_update(
    GM_ADDR grads, GM_ADDR features, GM_ADDR weights,
    GM_ADDR dx, GM_ADDR update,
    GM_ADDR workspace, GM_ADDR tiling)
{
    (void)workspace;
    REGISTER_TILING_DEFAULT(PReluGradUpdateTilingData);
    GET_TILING_DATA_WITH_STRUCT(PReluGradUpdateTilingData, tilingData, tiling);
    if (tilingData.totalOut == 0ULL) {
        return;
    }

    using T = typename NsPReluGradUpdate::DtypeTraits<dtypeMode>::Type;
    if constexpr (routeCls == PRELUGRADUPDATE_ROUTE_SCALAR_1D) {
        NsPReluGradUpdate::KernelScalar1D<T> op;
        op.Init(grads, features, weights, dx, update, &tilingData);
        op.Process();
    } else if constexpr (routeCls == PRELUGRADUPDATE_ROUTE_CHANNEL_SLICE) {
        NsPReluGradUpdate::KernelChannelSlice<T> op;
        op.Init(grads, features, weights, dx, update, &tilingData);
        op.Process();
    } else if constexpr (routeCls == PRELUGRADUPDATE_ROUTE_PACKED_2D) {
        NsPReluGradUpdate::KernelPacked2D<T> op;
        op.Init(grads, features, weights, dx, update, &tilingData);
        op.Process();
    } else if constexpr (routeCls == PRELUGRADUPDATE_ROUTE_BROADCAST_ND) {
        NsPReluGradUpdate::KernelBroadcastND<T> op;
        op.Init(grads, features, weights, dx, update, &tilingData);
        op.Process();
    }
}
