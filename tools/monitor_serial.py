#!/usr/bin/env python3
"""Pure serial monitor (no flashing). Logs ESP32-C3 output to file until a TERMINAL marker.

用法: python monitor_serial.py [PORT] [LOGFILE]

端口默认自动探测 ESP32（VID 303A / CH340 / CP210x），日志默认写到脚本同目录。
关键点：s.dtr=False / s.rts=False —— 默认串口工具一开就拉 DTR 复位芯片，会吃掉日志头部。

终止标记只认"终态"，绝不能用 6986 / 68c6 / wtx 这类中间态：
刷屏流程中 6986 会自然出现（随后自动重建会话续传），用它当终止标记会让监听
在刷屏中途退出、丢失最终结果——这是 2026-12-11 现场踩过的坑。

断线自动重连：ESP32-C3 用 USB-Serial/JTAG，芯片复位（烧写后重启、brownout、看门狗）
会让 COM 口瞬间消失，Windows 上表现为 ClearCommError / PermissionError。
以前脚本遇到这个直接崩，把后半段日志丢掉，现在改为原地重开端口继续抓。
"""
import os
import sys
import time

import serial

try:
    import serial.tools.list_ports as list_ports
except ImportError:
    list_ports = None

# 只在这几种情况收工：成功、明确失败、固件崩溃、屏已离开
TERMINAL_MARKERS = (
    "[success]",
    "刷屏出错",
    "safe power-down",
    "会话重建失败",
    "屏幕可能已离开天线",
    "guru meditation",
    "panic'ed",
)
MAX_DURATION_S = 600        # 10 分钟守卫


def find_esp32_port():
    if list_ports is None:
        return None
    ports = list(list_ports.comports())
    for p in ports:
        desc = (p.description or "").lower()
        hwid = (p.hwid or "").lower()
        if "303a" in hwid or "esp32" in desc or "usb-serial" in desc or "ch340" in desc or "cp210" in desc:
            return p.device
    return ports[0].device if ports else None


def open_port(port):
    s = serial.Serial(port=port, baudrate=115200, timeout=0.2)
    # 绝不拉 DTR/RTS：一拉就把芯片复位，日志头会被吃掉
    s.dtr = False
    s.rts = False
    return s


def reconnect(port, log, f):
    """掉线后重开端口。返回新句柄或 None。

    【重要】ESP32-C3 用 USB-Serial/JTAG，重开 CDC 口会扯 DTR/RTS，被芯片判为
    "USB 主机要求复位"，日志里就出现 rst:0x15 (USB_UART_CHIP_RESET)。
    重连本身会复位芯片 -> 口再消失 -> 再重连，形成 4 秒一次的共振自毁循环
    （2026-12-11 现场实测，把 SoftAP 打掉、手机连不上）。
    因此这里必须：次数上限 3、逐次退避（2s/5s/10s），到点就放弃退出。
    """
    backoff = [2.0, 5.0, 10.0]
    for i, wait_s in enumerate(backoff):
        time.sleep(wait_s)
        try:
            s = open_port(port)
            note = (f"=== serial reopened {time.strftime('%H:%M:%S')} "
                    f"(attempt {i + 1}/3, note: reopening may reset the chip) ===\n")
            sys.stdout.write(note)
            sys.stdout.flush()
            f.write(note)
            f.flush()
            return s
        except Exception:
            continue
    note = "=== reconnect gave up (3 attempts) — stop touching the port so the chip can stay up ===\n"
    sys.stdout.write(note)
    sys.stdout.flush()
    f.write(note)
    f.flush()
    return None


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else find_esp32_port()
    if not port:
        print("[MONITOR] 未找到可用串口，请显式传入端口名", flush=True)
        return 1

    default_log = os.path.join(os.path.dirname(os.path.abspath(__file__)), "monitor_log.txt")
    logfile = sys.argv[2] if len(sys.argv) > 2 else default_log

    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")

    s = open_port(port)
    print(f"[MONITOR] Opened {port} at 115200 -> {logfile}", flush=True)

    start = time.time()
    terminal_hit = None
    try:
        with open(logfile, "w", encoding="utf-8", errors="replace") as f:
            f.write(f"=== monitor start {time.strftime('%H:%M:%S')} on {port} ===\n")
            f.flush()
            while time.time() - start < MAX_DURATION_S:
                try:
                    data = s.read(s.in_waiting or 1)
                except Exception:
                    # 芯片复位导致 COM 口短暂消失：重连后继续，不退出
                    try:
                        s.close()
                    except Exception:
                        pass
                    s = reconnect(port, logfile, f)
                    if s is None:
                        break
                    continue

                if not data:
                    # 空转时也试探一下端口是否还在（复位瞬间 read 可能不报错）
                    try:
                        _ = s.in_waiting
                    except Exception:
                        try:
                            s.close()
                        except Exception:
                            pass
                        s = reconnect(port, logfile, f)
                        if s is None:
                            break
                        continue
                    time.sleep(0.01)
                    continue

                text = data.decode("utf-8", errors="replace")
                sys.stdout.write(text)
                sys.stdout.flush()
                f.write(text)
                f.flush()

                low = text.lower()
                for marker in TERMINAL_MARKERS:
                    if marker in low:
                        terminal_hit = marker
                        break
                if terminal_hit:
                    # 留 3 秒尾巴，把收尾日志（关场、DE 状态）一并抓到
                    tail_end = time.time() + 3
                    while time.time() < tail_end:
                        try:
                            d = s.read(s.in_waiting or 1)
                        except Exception:
                            break
                        if d:
                            t = d.decode("utf-8", errors="replace")
                            sys.stdout.write(t)
                            sys.stdout.flush()
                            f.write(t)
                            f.flush()
                    break
            f.write(f"\n=== monitor end {time.strftime('%H:%M:%S')} marker={terminal_hit} ===\n")
    except KeyboardInterrupt:
        pass
    finally:
        try:
            s.close()
        except Exception:
            pass
    print(f"\n[MONITOR] Closed {port}. terminal marker: {terminal_hit}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
