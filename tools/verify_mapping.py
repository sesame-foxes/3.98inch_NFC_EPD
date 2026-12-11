#!/usr/bin/env python3
"""验证 552x768 四色屏的行列映射链路（纯软件，不需要硬件，不依赖 numpy）。

【背景】用户有两块屏：A1 型和 A0 型。
    A1 屏选 A1 档：从一开始就正常（A1 分支保持直通，不动）。
    A0 屏选 A0 档：画面完整但左右镜像 —— 本脚本就是为解这个。

【A0 屏的实测事实（文字图测）】
    原交错公式（两场隔行）  -> 完整，但"镜像 + 左右两半对调"
    全反转 out[q]=in[551-q] -> 左半正常、右半镜像      <-- 最强线索

【由"全反转"实测反解出 A0 屏的硬件模型】
    视觉列 v(0..275)   <- 序列块 v        （左半正常）
    视觉列 v(276..551) <- 序列块 1103-v   （右半 source 线反接 -> 镜像）
    这也是双驱动 IC 面板最常见的排布：右半边的列序是反的。

【由此得到的正确映射】
    候选1（主推）out = reverse(B) ++ A   -> 视觉列 v 显示画布列 v
    候选2（备选）out = B ++ reverse(A)   -> 对应"左半反接"的另一种假设

链路（与 tools/epd_studio.html 一一对应）：
    final  = mapCanvasToPhysicalCodes(canvas, 1)   # g_screen_rot 默认 1
    packed = packCodes(final)                       # 块 n <- final 第 551-n 列
    out    = mapPanelType(packed, 类型)
    屏幕按下表把 out 的块放到物理列

用法：python tools/verify_mapping.py
"""
PW, PH = 552, 768
STRIDE = PH // 4          # 192
SROT = 1                  # 与 UI 默认 g_screen_rot 一致


def build_final(srot=SROT):
    """mapCanvasToPhysicalCodes 的等价实现；值 = ((cx&1)<<1)|(cy&1)。"""
    final = bytearray(PW * PH)
    for Y in range(PH):
        base = Y * PW
        for X in range(PW):
            if srot == 0:
                cx, cy = 767 - Y, X
            elif srot == 1:
                cx, cy = 551 - X, 767 - Y
            elif srot == 2:
                cx, cy = Y, 551 - X
            else:
                cx, cy = X, Y
            final[base + X] = ((cx & 1) << 1) | (cy & 1)
    return final


def pack_codes(codes):
    """与 JS packCodes 等价：列 551->0，行 767->0 步 4，MSB 是较大的行号。"""
    packed = bytearray(PW * STRIDE)
    for n in range(PW):
        x = PW - 1 - n
        for j in range(STRIDE):
            y = PH - 1 - 4 * j
            b = 0
            for i in range(4):
                b |= (codes[(y - i) * PW + x] & 3) << (6 - 2 * i)
            packed[n * STRIDE + j] = b
    return packed


def _copy(dst, d_idx, src, s_idx):
    dst[d_idx * STRIDE:(d_idx + 1) * STRIDE] = src[s_idx * STRIDE:(s_idx + 1) * STRIDE]


# ---------- 面板映射公式（对应 UI 里的下拉选项） ----------
def panel_a1(inp):
    """A1 屏：直通。"""
    return inp


def panel_a0_c1(inp):
    """A0 候选1（reverse(B) ++ A）：out[q]=in[551-q] (q<276)，out[q]=in[q-276] (q>=276)."""
    out = bytearray(len(inp))
    half = PW // 2
    for q in range(half):
        _copy(out, q, inp, PW - 1 - q)
        _copy(out, half + q, inp, q)
    return out


def panel_a0_c2(inp):
    """A0 候选2（A ++ reverse(B)）：前半原样，后半倒序。"""
    out = bytearray(len(inp))
    half = PW // 2
    for q in range(half):
        _copy(out, q, inp, q)
        _copy(out, half + q, inp, PW - 1 - q)
    return out


def panel_a0_full(inp):
    """上一版（全反转 out[q]=in[551-q]）—— 实测"左正常右镜像"，用来校验面板模型。"""
    out = bytearray(len(inp))
    for q in range(PW):
        _copy(out, q, inp, PW - 1 - q)
    return out


def panel_a0_old(inp):
    """参考实现原始交错公式（两场隔行）。"""
    out = bytearray(len(inp))
    for row in range(PW):
        target = 2 * row if row < PW // 2 else 2 * PW - 1 - 2 * row
        _copy(out, target, inp, row)
    return out


# ---------- 屏幕模型：序列块 -> 视觉列 ----------
def screen(seq, kind):
    if kind == "a1":
        return seq                     # 恒等：块 p 驱动视觉列 p
    vis = bytearray(len(seq))          # a0：右半 source 线反接
    for v in range(PW):
        # 视觉 v(276..551) 由块 827-v 驱动（827-v 落在 551..276，不越界）
        src = v if v < PW // 2 else (PW + PW // 2 - 1 - v)
        _copy(vis, v, seq, src)
    return vis


def audit(panel_fn, spark, name):
    """逐列检查：视觉列 v 是否显示画布第 v 列（用列奇偶校验）。"""
    vis = screen(panel_fn(pack_codes(build_final())), spark)
    ok = bad = 0
    left_ok = left_n = right_ok = right_n = 0
    for p in range(0, PW, 3):
        blk = vis[p * STRIDE:(p + 1) * STRIDE]
        good = all(((blk[j] >> 6) & 3) == ((p & 1) << 1) for j in range(0, STRIDE, 11))
        if good:
            ok += 1
        else:
            bad += 1
        if p < PW // 2:
            left_n += 1
            left_ok += good
        else:
            right_n += 1
            right_ok += good
    pct = 100.0 * ok / max(1, ok + bad)
    l = 100.0 * left_ok / max(1, left_n)
    r = 100.0 * right_ok / max(1, right_n)
    print(f"[{name:26s}] 总 {pct:6.2f}%   左半 {l:6.2f}%   右半 {r:6.2f}%")
    return pct


if __name__ == "__main__":
    print("检查：视觉列 v 是否显示画布第 v 列（100% = 该组合正确）\n")

    print("A1 屏（已验证事实：块 p 直接驱动视觉列 p）")
    audit(panel_a1,      "a1", "A1 公式（直通）")
    print("  ^ A1 屏 + A1 直通 = 100%，与用户长期实测一致，这条是确定的。\n")

    print("A0 屏（模型未证实，仅作一致性参考，不要据此下结论）")
    audit(panel_a0_c1,   "a0", "A0 候选1  reverse(B)++A")
    audit(panel_a0_c2,   "a0", "A0 候选2  A++reverse(B)")
    audit(panel_a0_full, "a0", "上一版 全反转（实测左正常右镜像）")
    audit(panel_a0_old,  "a0", "参考交错公式")
    print()
    print("重要：上面的 A0 屏模型（视觉 v>=276 <- 块 827-v）是我猜的，")
    print("      与\"全反转实测左正常右镜像\"并不自洽，说明 A0 面板的列排布")
    print("      不是简单置换，不能靠这种模型反解公式。")
    print("      本脚本对 A0 唯一有价值的部分：能确认 A1 屏那条链路是干净的。")
    print()
    print("A0 屏的正确公式只能实测确定。做法：切 A0 / A0x 两档各刷一次，")
    print("      用带文字或箭头的【不对称】图案看左右是否都正。")
