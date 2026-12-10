#!/usr/bin/env python3
"""验证 552x768 四色屏的行列映射链路（纯软件模拟，不需要硬件，不依赖 numpy）。

思路：把画布每个像素的 (x,y) 奇偶性编码成 2bit 值，走完整个链路后反查
"物理列 p、行 y 上的像素来自画布哪一列"，若恒等则说明映射正确（无镜像、无对调）。

链路与 tools/epd_studio.html 一一对应：
    final  = mapCanvasToPhysicalCodes(canvas, srot)   # 552x768，2bit/像素
    packed = packCodes(final)                          # 552x192，列 551->0，行 767->0 步 4
    out    = mapPanelType(packed, 'A0')                # 552x192
    屏幕把 out 的第 c 块（192 字节）当作【物理列 c】的垂直数据

用法：python tools/verify_mapping.py
"""
PW, PH = 552, 768
STRIDE = PH // 4          # 192


def build_final(srot):
    """mapCanvasToPhysicalCodes 的等价实现（无镜像），值 = ((x&1)<<1)|(y&1)。"""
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


def _copy_blocks(dst, d_idx, src, s_idx):
    dst[d_idx * STRIDE:(d_idx + 1) * STRIDE] = src[s_idx * STRIDE:(s_idx + 1) * STRIDE]


def panel_a0_old(inp):
    """旧公式：out[2k]=in[k]（k<276），out[1103-2row]=in[row]（row>=276）。"""
    out = bytearray(len(inp))
    for row in range(PW):
        target = 2 * row if row < PW // 2 else 2 * PW - 1 - 2 * row
        _copy_blocks(out, target, inp, row)
    return out


def panel_a0_new(inp):
    """新公式（待验证）：物理偶位 2k <- 输入块 551-2k；物理奇位 551-2k <- 输入块 2k。"""
    out = bytearray(len(inp))
    for k in range(PW // 2):
        _copy_blocks(out, 2 * k, inp, PW - 1 - 2 * k)
        _copy_blocks(out, PW - 1 - 2 * k, inp, 2 * k)
    return out


def panel_a1(inp):
    return inp


def audit(panel_fn, name):
    ok_total = bad_total = 0
    detail = []
    for srot in (0, 1, 2, 3):
        final = build_final(srot)
        out = panel_fn(pack_codes(final))

        ok = bad = 0
        for p in range(0, PW, 3):
            blk = out[p * STRIDE:(p + 1) * STRIDE]
            for j in range(0, STRIDE, 11):
                got = blk[j] >> 6                    # 4bit 组首 = 较大行号
                y = PH - 1 - 4 * j
                # 期望：物理 (p, y) 来自画布上经 srot 映射到 (X=p, Y=y) 的那个源坐标
                if srot == 0:
                    cx, cy = 767 - y, p
                elif srot == 1:
                    cx, cy = 551 - p, 767 - y
                elif srot == 2:
                    cx, cy = y, 551 - p
                else:
                    cx, cy = p, y
                exp = ((cx & 1) << 1) | (cy & 1)
                if got == exp:
                    ok += 1
                else:
                    bad += 1
        ok_total += ok
        bad_total += bad
        detail.append(f"srot={srot}:{100.0 * ok / max(1, ok + bad):5.1f}%")

    pct = 100.0 * ok_total / max(1, ok_total + bad_total)
    print(f"[{name:12s}] 一致率 {pct:6.2f}%   ({'  '.join(detail)})")
    return pct


if __name__ == "__main__":
    print("用 (x&1,y&1) 反查物理列来源；100% = 映射恒等（无镜像、无左右对调）\n")
    a1 = audit(panel_a1, "A1 直通")
    old = audit(panel_a0_old, "A0 旧公式")
    new = audit(panel_a0_new, "A0 新公式")
    print(f"\n结论：A1={a1:.2f}%   A0旧={old:.2f}%   A0新={new:.2f}%")
