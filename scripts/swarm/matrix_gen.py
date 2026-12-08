#!/usr/bin/env python3
"""matrix_gen.py — 为算子生成「形状代理矩阵」的输入数据（接近官方量级的形状多样性）。

背景：仓库内 `samples/case.json` 每题只有一个形状、5 个 case 形状完全相同，
无法反映官网 50 个用例的形状分布。本脚本按算子生成一组**结构多样**的 case
（rank / 对齐 / dtype / 广播 / 边界），每个 case 一个目录，目录内是
`input/*.bin`（喂给 `examples/build/sample <dir> <dev>`）。

用法（在远端运行，需要算子自己的 samples/reference.py 可 import）：
  python3 matrix_gen.py --op LayerNormV3 \
      --samples-dir /mnt/workspace/huawei_ACT_ascend/LayerNormV3/code/samples \
      --out /mnt/workspace/_matrix/LayerNormV3

产物：
  <out>/<case_name>/input/*.bin
  <out>/<case_name>/output/          （空目录，sample 会写这里）
  <out>/manifest.json                （case 列表与形状说明）
"""
import argparse
import json
import os
import sys

import numpy as np


def _mk(out, name):
    d = os.path.join(out, name)
    os.makedirs(os.path.join(d, 'input'), exist_ok=True)
    os.makedirs(os.path.join(d, 'output'), exist_ok=True)
    return d


def _w(d, fname, arr):
    arr = np.ascontiguousarray(arr)
    arr.tofile(os.path.join(d, 'input', fname))


def _norm_dtype(name):
    return {'f32': np.float32, 'fp32': np.float32, 'f16': np.float16, 'fp16': np.float16,
            'bf16': 'bf16', 'i32': np.int32, 'i8': np.int8}[name]


def _bf16(arr32):
    """float32 -> bfloat16 原始位（截断低 16 位）。"""
    u = np.asarray(arr32, dtype=np.float32).view(np.uint32)
    return (u >> 16).astype(np.uint16)


# ---------------------------------------------------------------- LayerNormV3
def gen_layernormv3(out, ref, rng):
    cases = []
    specs = [
        ('t_111', [1, 1, 1], 1, 'f32'),
        ('s_468', [4, 6, 8], 1, 'f32'),
        ('s_467_unaligned', [4, 6, 7], 1, 'f32'),
        ('m_32x64x128', [32, 64, 128], 1, 'f32'),
        ('d2_512x1024', [512, 1024], 1, 'f32'),
        ('d1_4096', [4096], 0, 'f32'),
        ('wide_2x8192', [2, 8192], 1, 'f32'),
        ('many_4096x8', [4096, 8], 1, 'f32'),
        ('f16_8x16x32', [8, 16, 32], 1, 'f16'),
        ('bf16_8x16x32', [8, 16, 32], 1, 'bf16'),
    ]
    for name, xs, axis, dt in specs:
        d = _mk(out, name)
        x32 = rng.uniform(-5, 5, xs).astype(np.float32)
        pshape = list(xs[axis:]) if axis < len(xs) else [1]
        g32 = rng.uniform(0.5, 2.0, pshape).astype(np.float32)
        b32 = rng.uniform(-1, 1, pshape).astype(np.float32)
        if dt == 'f32':
            x, g, b = x32, g32, b32
        elif dt == 'f16':
            x, g, b = x32.astype(np.float16), g32.astype(np.float16), b32.astype(np.float16)
        else:
            x, g, b = _bf16(x32), _bf16(g32), _bf16(b32)
        _w(d, 'x.bin', x); _w(d, 'gamma.bin', g); _w(d, 'beta.bin', b)
        cases.append({'case': name, 'x': xs, 'axis': axis, 'dtype': dt,
                      'elems': int(np.prod(xs))})
    return cases


# ------------------------------------------------------- MultilabelMarginLoss
def gen_multilabel(out, ref, rng):
    cases = []
    specs = [
        ('t_1x1', 1, 1), ('s_4x6', 4, 6), ('n_1x16', 1, 16),
        ('m_64x64', 64, 64), ('w_16x1024', 16, 1024), ('l_1024x128', 1024, 128),
        # 判分带横切（2~8KB）：验证 R1 提高核数后逐 shape 的数值正确性
        ('b4_4x64', 4, 64), ('b8_8x64', 8, 64), ('b16_16x128', 16, 128),
        ('b32_32x32', 32, 32), ('b128_128x16', 128, 16), ('b2_2x256', 2, 256),
    ]
    for name, n, c in specs:
        d = _mk(out, name)
        _w(d, 'x.bin', rng.uniform(-5, 5, [n, c]).astype(np.float32))
        # 每行至多 c 个合法标签（>=0 为有效，-1 为无效/填充）
        tgt = rng.integers(-1, c, size=[n, c], dtype=np.int32)
        _w(d, 'target.bin', tgt)
        cases.append({'case': name, 'x': [n, c], 'elems': n * c})
    return cases


# ----------------------------------------------------------- StridedSliceGrad
def gen_stridedslicegrad(out, ref, rng):
    cases = []
    specs = [
        ('t_1111', [1, 1, 1, 1], [0, 0, 0, 0], [1, 1, 1, 1]),
        ('s_official', [2, 4, 5, 6], [0, 1, 0, 0], [2, 4, 5, 6]),
        ('d1_4096_half', [4096], [0], [2048]),
        ('d2_64x128_step2', [64, 128], [0, 0], [64, 128]),
        ('d3_8x16x7', [8, 16, 7], [0, 0, 0], [8, 16, 7]),
        ('big_64x1024x16', [64, 1024, 16], [0, 0, 0], [64, 1024, 16]),
        ('shrink_first', [4, 8, 16], [1, 0, 0], [2, 8, 16]),
    ]
    for name, shape, begin, end in specs:
        d = _mk(out, name)
        rank = len(shape)
        if name == 'd2_64x128_step2':
            strides = [2, 1]
        else:
            strides = [1] * rank
        dy_shape = []
        for i in range(rank):
            span = end[i] - begin[i]
            dy_shape.append((span + strides[i] - 1) // strides[i])
        _w(d, 'shape.bin', np.asarray(shape, np.int32))
        _w(d, 'begin.bin', np.asarray(begin, np.int32))
        _w(d, 'end.bin', np.asarray(end, np.int32))
        _w(d, 'strides.bin', np.asarray(strides, np.int32))
        _w(d, 'dy.bin', rng.uniform(-10, 10, dy_shape).astype(np.float32))
        cases.append({'case': name, 'shape': shape, 'begin': begin, 'end': end,
                      'strides': strides, 'dy': dy_shape,
                      'elems': int(np.prod(shape))})
    return cases


# --------------------------------------------------- SyncBatchNormGatherStats
def gen_syncbn(out, ref, rng):
    cases = []
    specs = [
        ('t_c1', 1, 1, 1), ('s_c6', 1, 6, 100), ('m_c64', 1, 64, 1000),
        ('n8_c64', 8, 64, 1000), ('l_c1024', 1, 1024, 10000), ('xl_c4096', 1, 4096, 10000),
    ]
    for name, n, c, cnt in specs:
        d = _mk(out, name)
        _w(d, 'total_sum.bin', rng.uniform(100, 500, [n, c]).astype(np.float32))
        _w(d, 'total_square_sum.bin', rng.uniform(1000, 5000, [n, c]).astype(np.float32))
        _w(d, 'sample_count.bin', np.full([n], cnt, np.int32))
        _w(d, 'mean.bin', rng.uniform(1, 10, [c]).astype(np.float32))
        _w(d, 'variance.bin', rng.uniform(1, 10, [c]).astype(np.float32))
        cases.append({'case': name, 'n': n, 'c': c, 'count': cnt, 'elems': n * c})
    return cases


# ------------------------------------------------------- ConfusionTransposeD
def gen_confusion(out, ref, rng):
    cases = []
    specs = [
        ('t_1111', [1, 1, 1, 1], [0, 1, 2, 3]),
        ('s_2345', [2, 3, 4, 5], [0, 2, 1, 3]),
        ('d2_64x128', [64, 128], [1, 0]),
        ('d3_8x16x32', [8, 16, 32], [0, 2, 1]),
        ('m_16x32x8x8', [16, 32, 8, 8], [0, 2, 1, 3]),
        ('unaligned_3x5x7x9', [3, 5, 7, 9], [0, 2, 1, 3]),
    ]
    for name, xs, perm in specs:
        d = _mk(out, name)
        _w(d, 'x.bin', rng.uniform(-10, 10, xs).astype(np.float32))
        out_shape = [xs[p] for p in perm]
        cases.append({'case': name, 'x': xs, 'perm': perm, 'out': out_shape,
                      'elems': int(np.prod(xs))})
    return cases


# -------------------------------------------------------- QuantUpdateScatter
def gen_quantupdatescatter(out, ref, rng):
    cases = []
    # (name, var_shape, n_indices)  axis=-2
    specs = [
        ('t_1x1x32', [1, 1, 32], 1), ('s_1x2x32', [1, 2, 32], 1),
        ('m_8x16x64', [8, 16, 64], 4), ('l_1024x64', [1024, 64], 8),
        ('xl_4096x128', [4096, 128], 16),
    ]
    for name, vs, ni in specs:
        d = _mk(out, name)
        rank = len(vs)
        us = list(vs); us[-2] = ni
        _w(d, 'var.bin', rng.integers(-128, 127, size=vs, dtype=np.int8))
        _w(d, 'indices.bin', rng.integers(0, vs[-2], size=[ni], dtype=np.int32))
        _w(d, 'updates.bin', rng.uniform(-10, 10, us).astype(np.float16))
        _w(d, 'quant_scales.bin', rng.uniform(0.5, 4.0, us).astype(np.float32))
        _w(d, 'quant_zero_points.bin', rng.integers(-8, 8, size=us, dtype=np.int32))
        cases.append({'case': name, 'var': vs, 'indices': ni, 'updates': us,
                      'elems': int(np.prod(vs))})
    return cases


GENERATORS = {
    'LayerNormV3': gen_layernormv3,
    'MultilabelMarginLoss': gen_multilabel,
    'StridedSliceGrad': gen_stridedslicegrad,
    'SyncBatchNormGatherStats': gen_syncbn,
    'ConfusionTransposeD': gen_confusion,
    'QuantUpdateScatter': gen_quantupdatescatter,
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--op', required=True)
    ap.add_argument('--samples-dir', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--seed', type=int, default=42)
    args = ap.parse_args()

    if args.op not in GENERATORS:
        print('unknown op: %s (supported: %s)' % (args.op, ', '.join(GENERATORS)))
        return 2
    sys.path.insert(0, args.samples_dir)
    import reference  # noqa: E402

    rng = np.random.default_rng(args.seed)
    os.makedirs(args.out, exist_ok=True)
    cases = GENERATORS[args.op](args.out, reference, rng)
    manifest = {'op': args.op, 'seed': args.seed, 'cases': cases}
    with open(os.path.join(args.out, 'manifest.json'), 'w', encoding='utf-8') as f:
        json.dump(manifest, f, ensure_ascii=False, indent=1)
    print(json.dumps({'op': args.op, 'cases': len(cases),
                      'names': [c['case'] for c in cases]}, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    sys.exit(main())
