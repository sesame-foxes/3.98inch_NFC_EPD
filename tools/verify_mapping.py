#!/usr/bin/env python3
"""校验 552x768 四色屏的 A0 列映射（纯软件，不依赖硬件、不依赖 numpy）。

【实测锚点 —— 08:38 列标定图（决定性）】
    A1 直通数据刷 A0 屏，从左到右看到：
        左半区  = 镜像的 11 .. 0
        右半区  = 正向的 0 .. 11
    两半区各 276 列，都出现完整的 12 个区块 -> 屏幕把 552 块**隔一块取一块**分成两组：
        视觉左区 v (0..275)  <- 输入块 (551 - 2v)   奇数块，自右向左
        视觉右区 v (276..551) <- 输入块 2(v - 276)  偶数块，自左向右

【用这个模型回算历史三次实测，全部对上（交叉验证）】
    A1 直通      -> 左区 551,549,... 递减 = 镜像 ; 右区 0,2,... 递增 = 正相
    全反转       -> 左区 2v 递增 = 正常 ; 右区 551-2u 递减 = 镜像        （"左正常右镜像"）
    参考交错公式 -> 左区 = 后半正序 ; 右区 = 前半正序                     （"左右两半对调"）

【反解出的正确公式】
        out[551 - 2v] = in[v]        v = 0..275   奇数位倒着装前半
        out[2u]       = in[276 + u]  u = 0..275   偶数位正着装后半
    两组正好覆盖全部 552 个位置（奇数 276 + 偶数 276），是双射。
"""
PW, PH = 552, 768
BLOCKS = PW
HALF = PW // 2


# ---------------- 屏幕固有变换（来自列标定图） ----------------
def s_screen(v):
    """视觉列 v 显示的是输入的第几块。"""
    return (BLOCKS - 1 - 2 * v) if v < HALF else 2 * (v - HALF)


# ---------------- 各公式的置换表：out[q] = in[perm[q]] ----------------
def perm_identity():
    return list(range(BLOCKS))


def perm_a0_new():
    p = [None] * BLOCKS
    for v in range(HALF):
        p[BLOCKS - 1 - 2 * v] = v           # 奇数位倒序装前半
    for u in range(HALF):
        p[2 * u] = HALF + u                 # 偶数位正序装后半
    assert all(x is not None for x in p), "未覆盖全部位置"
    assert len(set(p)) == BLOCKS, "不是双射"
    return p


def perm_a0_fullrev():
    return [BLOCKS - 1 - q for q in range(BLOCKS)]


def perm_a0_ref():
    """参考交错：out[2r]=in[r] (r<276)；out[1103-2r]=in[r] (r>=276)。"""
    p = [None] * BLOCKS
    for r in range(HALF):
        p[2 * r] = r
    for r in range(HALF, BLOCKS):
        p[BLOCKS * 2 - 1 - 2 * r] = r
    assert all(x is not None for x in p)
    return p


# ---------------- 校验 ----------------
def audit(perm, name, verbose=False):
    wrong_left = [v for v in range(HALF) if perm[s_screen(v)] != v]
    wrong_right = [v for v in range(HALF, BLOCKS) if perm[s_screen(v)] != v]
    ok = not wrong_left and not wrong_right
    print(f"  {name:<12} 左区错 {len(wrong_left):>3} / 右区错 {len(wrong_right):>3} 列  -> "
          f"{'恒等（正确）' if ok else '不恒等'}")
    if verbose:
        L = [perm[s_screen(v)] for v in range(0, 552, 46)]
        R = [perm[s_screen(v)] for v in range(HALF, BLOCKS, 46)]
        print(f"     区块采样：左区 {L}")
        print(f"               右区 {R}")
    return ok


if __name__ == "__main__":
    print("=" * 80)
    print("检查 1 · 模型能否复现历史三次实测（复现不出 = 模型错）")
    print("  现场 A1 直通：左 = 镜像 11..0，右 = 正相 0..11")
    audit(perm_identity(), "A1 直通", verbose=True)
    print("  现场 全反转：左半正常、右半镜像")
    audit(perm_a0_fullrev(), "全反转", verbose=True)
    print("  现场 参考交错：镜像 + 左右两半对调")
    audit(perm_a0_ref(), "参考交错", verbose=True)
    print()

    print("=" * 80)
    print("检查 2 · 新公式经屏幕后是否恒等（恒等 = 正确）")
    ok = audit(perm_a0_new(), "A0 新公式", verbose=True)
    print()
    print("结论：" + ("A0 新公式恒等，且模型三次复现历史实测 —— 可以烧。" if ok
                     else "新公式不恒等，不要烧。"))
