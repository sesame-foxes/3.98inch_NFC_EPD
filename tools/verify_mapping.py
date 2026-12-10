#!/usr/bin/env python3
"""验证 552x768 四色屏的行列映射链路（纯软件模拟，不需要硬件，不依赖 numpy）。

【这个脚本回答的唯一问题】
    A1 直通时，物理列 p 上显示的像素，是否正好来自画布第 p 列？
    是 -> 100%，说明 A1 正确（本机实测结论），不需要任何重排。

【2026-12-11 07:5x 结论】
    本机这块屏必须用 A1。UI 默认值曾被误改成 A0（因刷方块图看不出错位），
    由此引发的镜像/左右对调/左右两幅，全部是"多做了 A0 重排"造成的。

链路（与 tools/epd_studio.html 一一对应）：
    final  = mapCanvasToPhysicalCodes(canvas, srot)   # g_screen_rot 默认 1
    packed = packCodes(final)                          # 块 n <- final 第 551-n 列
    out    = mapPanelType(packed, 'A1')                # 直通
    屏幕把 out 的第 c 块（192 字节）当作【物理列 c】的垂直数据

用法：python tools/verify_mapping.py
"""
PW, PH = 552, 768
STRIDE = PH // 4          # 192
SROT_DEFAULT = 1          # 与 UI 默认 g_screen_rot = 1 一致


def build_final(srot):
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


def _blk(dst, d_idx, src, s_idx):
    dst[d_idx * STRIDE:(d_idx + 1) * STRIDE] = src[s_idx * STRIDE:(s_idx + 1) * STRIDE]


def panel_a1(inp):
    """直通 —— 本机正确档位。"""
    return inp


def panel_a0_ref(inp):
    """参考实现原始公式（另一批面板用）：前一半行->偶数行，后一半行->奇数行倒序。"""
    out = bytearray(len(inp))
    for row in range(PW):
        target = 2 * row if row < PW // 2 else 2 * PW - 1 - 2 * row
        _blk(out, target, inp, row)
    return out


def audit(panel_fn, name, srot=SROT_DEFAULT):
    """逐点反查：物理列 p 是否显示画布第 p 列（用列奇偶做校验）。"""
    out = panel_fn(pack_codes(build_final(srot)))
    ok = bad = 0
    bad_cols = 0
    for p in range(0, PW, 3):
        blk = out[p * STRIDE:(p + 1) * STRIDE]
        col_ok = True
        for j in range(0, STRIDE, 11):
            # packCodes 已把 final 的列反转（块 n <- final 第 551-n 列），
            # 而 srot=1 又把画布列反转一次（final 列 551-m <- 画布列 m），
            # 两次反转抵消：块 m 里装的正是画布第 m 列的数据。
            # 所以"物理列 p 显示画布第 p 列"⇔ out 块 p 里是画布列 p 的奇偶。
            exp = (p & 1) << 1
            got = (blk[j] >> 6) & 3
            if got == exp:
                ok += 1
            else:
                bad += 1
                col_ok = False
        if not col_ok:
            bad_cols += 1
    pct = 100.0 * ok / max(1, ok + bad)
    print(f"[{name:14s}] 一致率 {pct:6.2f}%   异常列 {bad_cols}（采样 1/3 列）")
    return pct


if __name__ == "__main__":
    print("问题：物理列 p 是否显示画布第 p 列？（100% = 正确）")
    print(f"使用 srot={SROT_DEFAULT}（与 UI 默认 g_screen_rot 一致）\n")
    a1 = audit(panel_a1, "A1 直通")
    a0 = audit(panel_a0_ref, "A0 参考公式")
    print()
    print("结论：")
    print(f"  A1 直通  {a1:6.2f}%  <- 本机正确档位，UI 默认值")
    print(f"  A0 重排  {a0:6.2f}%  <- 另一批面板的排布，本机不适用")
    print()
    print("说明：本脚本只能校验列奇偶（2bit 编码容量限制），足以识别镜像/两半对调，")
    print("      不能证明具体列号。真实方向必须用带文字或箭头的不对称图案实测。")
