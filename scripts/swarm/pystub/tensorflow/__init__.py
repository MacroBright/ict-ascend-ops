"""极小 tensorflow 兼容层（仅用于让算子仓的 samples/reference.py 能 import）。

背景：多数算子的 reference.py 顶部无条件 `import tensorflow`，但实际 golden 计算
在 TF 缺失时会回落到 numpy 实现。本 stub 让 import 成功、TF 调用抛 NotImplementedError，
从而触发它们的 numpy 回落分支。仅用于**造性能测试输入**，不参与任何精度验收。
"""

__version__ = "2.15.0-stub"


def executing_eagerly():
    return False


class _V1:
    @staticmethod
    def disable_eager_execution():
        pass

    @staticmethod
    def placeholder(*args, **kwargs):
        raise NotImplementedError("tensorflow stub: placeholder")

    @staticmethod
    def Session(*args, **kwargs):
        raise NotImplementedError("tensorflow stub: Session")


class _Compat:
    v1 = _V1


compat = _Compat()
