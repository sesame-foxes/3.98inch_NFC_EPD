#!/usr/bin/env python3
"""校验 552x768 四色屏的 A0 列映射（纯软件，不依赖硬件、不依赖 numpy）。

【前提：两块屏】
    A1 屏 + A1 档：从一开始就正常，A1 分支保持直通，本脚本不碰。
    A0 屏 + A0 档：待解 —— 本脚本处理的就是它。

【唯一的实测锚点（08:2x 用户实验）】
    把【A1 直通数据】刷进 A0 屏，屏幕呈现「左右两个画面：左 = 镜像，右 = 正相」。
    这个实验的价值：输入是最干净的直通数据（块 n = 目标列 n），
    所以屏幕上看到的就是【屏幕自身的固有变换】，与我们的公式无关。

    屏幕固有变换 S（视觉列 v 上呈现的是输入的第几块）：
        v = 0..275    <- 输入块 (275 - v)     左区扫描方向自右向左
        v = 276..551  <- 输入块 v             右区扫描方向自左向右

【校验方法】
    每个公式写成置换表 perm：out[q] = in[perm[q]]。
    屏幕显示来源  source(v) = perm[ S(v) ]  —— 若 source(v) == v 全部成立，即恒等（正确）。
"""
import os
import sys

PW, PH = 552, 768
BLOCKS = PW
HALF = PW // 2


# ---------------- 屏幕固有变换（来自实测锚点） ----------------
def s_screen(v):
    """视觉列 v 显示的是输入的第几块。"""
    return (HALF - 1 - v) if v < HALF else v


# ---------------- 各公式的置换表 ----------------
def perm_identity():
    return list(range(BLOCKS))


def perm_a0_new():
    """A0 主推：前半倒序 + 后半原序（out[q] = in[275-q] 当 q<276）。"""
    return [HALF - 1 - q if q < HALF else q for q in range(BLOCKS)]


def perm_a0_fullrev():
    return [BLOCKS - 1 - q for q in range(BLOCKS)]


def perm_a0_ref():
    """参考交错公式：out[2r]=in[r] (r<276)；out[1103-2r]=in[r] (r>=276)。"""
    p = [None] * BLOCKS
    for r in range(HALF):
        p[2 * r] = r
    for r in range(HALF, BLOCKS):
        p[BLOCKS * 2 - 1 - 2 * r] = r
    assert all(x is not None for x in p), "参考公式没有覆盖全部 552 个位置"
    return p


# ---------------- 校验 ----------------
def audit(perm, name):
    wrong_left = [v for v in range(HALF) if perm[s_screen(v)] != v]
    wrong_right = [v for v in range(HALF, BLOCKS) if perm[s_screen(v)] != v]
    ok = not wrong_left and not wrong_right
    print(f"  {name:<28} 左区错 {len(wrong_left):>3} 列 / 右区错 {len(wrong_right):>3} 列  -> "
          f"{'恒等（正确）' if ok else '不恒等'}")
    return ok


def describe(perm, name):
    left = [perm[s_screen(v)] for v in range(6)]
    right = [perm[s_screen(v)] for v in range(HALF, HALF + 6)]
    print(f"  {name:<28} 左区前 6 列来源 = {left}")
    print(f"  {'':<28} 右区前 6 列来源 = {right}")


if __name__ == "__main__":
    print("=" * 78)
    print("检查 1 · 屏幕固有变换 S 与现场是否一致（防止模型写错）")
    print("  现场：A1 直通刷 A0 屏 -> 左区镜像、右区正相")
    describe(perm_identity(), "A1 直通（我们的输入）")
    print("  判读：左区来源递减 275,274,... = 左区镜像；右区来源递增 276,277,... = 右区正相")
    print()

    print("=" * 78)
    print("检查 2 · 各公式经屏幕后是否恒等（恒等 = 该公式正确）")
    ok_new = audit(perm_a0_new(), "A0 主推 reverse(A)++B")
    audit(perm_a0_ref(), "参考交错公式")
    audit(perm_a0_fullrev(), "全反转 out[q]=in[551-q]")
    print()

    print("=" * 78)
    print("结论：" + ("A0 主推公式经屏幕恒等，与实测锚点自洽。"
                     if ok_new else "A0 主推公式不恒等 —— 模型或公式有误，不要烧固件。"))
    print("局限：S 只由一次现场观察确定。若 A0 屏实为『两个 276 列子屏各自渲染整幅』，")
    print("      则 S 不成立（那样左区会看到完整图而非左半镜像），须以列标定图实测为准。")
