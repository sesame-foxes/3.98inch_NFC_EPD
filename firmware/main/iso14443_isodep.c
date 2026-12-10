#include "iso14443_isodep.h"
#include "pn5180_hal.h"
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static uint8_t s_block_number = 0;
static bool s_saw_wtx = false;   // 最近一次 transceive 是否收到过 S(WTX)

// 单帧 INF 上限。RATS 以 FSDI=8 协商 FSD=256：一个完整帧 = PCB(1) + INF + CRC(2)，
// 所以 INF 最大为 253 字节。旧实现取 240，让 241~250 字节的 D3 分包被迫拆成
// "链接帧 + R(ACK) 往返"，凭空多出一整次空中往返和一次块号翻转——A0 屏丢应答后
// 彻底失步多半就发生在这条路径上。取 253 可让绝大部分 D3 包单帧发完，同时严格不超 FSD。
#define MAX_TX_INF 253

void isodep_reset_block_number(void) {
    s_block_number = 0;
}

bool isodep_last_saw_wtx(void) {
    return s_saw_wtx;
}

const char* isodep_sw_string(uint16_t sw) {
    switch (sw) {
        case 0x9000: return "OK (Success)";
        case 0x6502: case 0x68CA: case 0x698A: return "Low Voltage / Brownout (68CA)";
        case 0x68CB: return "Refresh Timeout";
        case 0x6992: return "LZO Decompress Failed";
        case 0x6993: return "Decompressed Length Error";
        case 0x6995: return "Packet Sequence Error";
        case 0x6982: return "Security Status Not Satisfied";
        case 0x6985: return "Access Condition Not Satisfied (PIN needed)";
        case 0x6986: case 0x68C6: return "Screen Reset Failed / Absent";
        default: return "Device Error";
    }
}

// 【2026-12-11 04:1x 寻卡诊断】把"探不到卡"拆成可区分的几种：
//   1 = RF 配置加载失败（SPI/前端问题）
//   2 = 0x7A/0x52 无 ATQA（空中无应答：卡不答、场太弱、或卡不在场）
//   3 = 防冲突无应答 / BCC 错
//   4 = SELECT 无 SAK
//   0 = 成功
// 之前这函数全静默返回 false，18 秒 60 次失败也看不出是 SPI 挂了还是卡没答。
int s_poll_fail_stage = 0;
int iso14443a_last_fail_stage(void) { return s_poll_fail_stage; }

bool iso14443a_poll_and_activate(uint8_t *uid, uint8_t *sak) {
    uint8_t buffer[10] = {0};
    uint8_t cmd[10] = {0};
    s_poll_fail_stage = 0;

    pn5180_write_register_and(REG_SYSTEM_CONFIG, 0xFFFFFFF8);
    if (!pn5180_load_rf_config(0x00, 0x80)) { s_poll_fail_stage = 1; return false; }
    if (!pn5180_write_register_and(REG_SYSTEM_CONFIG, 0xFFFFFFBF)) { s_poll_fail_stage = 1; return false; }
    if (!pn5180_write_register_and(REG_CRC_RX_CONFIG, 0xFFFFFFFE)) { s_poll_fail_stage = 1; return false; }
    if (!pn5180_write_register_and(REG_CRC_TX_CONFIG, 0xFFFFFFFE)) { s_poll_fail_stage = 1; return false; }

    // 1. 发 7-bit 0x7A 专用唤醒短帧
    cmd[0] = 0x7A;
    if (!pn5180_send_data(cmd, 1, 0x07)) { s_poll_fail_stage = 2; return false; }

    if (!pn5180_read_data(2, buffer)) { s_poll_fail_stage = 2; return false; }
    if (buffer[0] != 0x04 || buffer[1] != 0x00) {
        // 备选 0x52 (WUPA)
        cmd[0] = 0x52;
        if (!pn5180_send_data(cmd, 1, 0x07)) { s_poll_fail_stage = 2; return false; }
        if (!pn5180_read_data(2, buffer)) { s_poll_fail_stage = 2; return false; }
        if (buffer[0] != 0x04 || buffer[1] != 0x00) { s_poll_fail_stage = 2; return false; }
    }

    // 2. 发防冲突 CL1 (0x93 0x20，无 CRC)
    cmd[0] = 0x93;
    cmd[1] = 0x20;
    if (!pn5180_send_data(cmd, 2, 0x00)) { s_poll_fail_stage = 3; return false; }
    if (!pn5180_read_data(5, cmd + 2)) { s_poll_fail_stage = 3; return false; }

    // 校验 BCC
    if ((cmd[2] ^ cmd[3] ^ cmd[4] ^ cmd[5]) != cmd[6]) {
        s_poll_fail_stage = 3;
        return false;
    }

    // 3. 开启硬件 CRC 校验 (SELECT 帧带 CRC)
    if (!pn5180_write_register_or(REG_CRC_RX_CONFIG, 0x01)) { s_poll_fail_stage = 3; return false; }
    if (!pn5180_write_register_or(REG_CRC_TX_CONFIG, 0x01)) { s_poll_fail_stage = 3; return false; }

    // 4. 发 Select CL1 (0x93 0x70 + 4 字节 UID + 1 字节 BCC)
    cmd[0] = 0x93;
    cmd[1] = 0x70;
    if (!pn5180_send_data(cmd, 7, 0x00)) { s_poll_fail_stage = 4; return false; }
    if (!pn5180_read_data(1, buffer + 2)) { s_poll_fail_stage = 4; return false; }

    *sak = buffer[2];
    for (int i = 0; i < 4; i++) {
        uid[i] = cmd[2 + i];
    }

    return true;
}

bool isodep_rats(uint8_t *ats, int *ats_len) {
    isodep_reset_block_number();
    const uint8_t rats_cmd[] = { 0xE0, 0x80 }; // FSDI=8 (256 bytes), CID=0
    uint8_t buf[32];
    int len = pn5180_transceive_rf(rats_cmd, sizeof(rats_cmd), buf, sizeof(buf), 200);
    if (len <= 0) return false;

    // ATS 诊断：TL, T0, [TA], [TB], [TC], historical bytes
    // 【2026-12-11 对照 huawei-epd-pn532 修正位序】
    // ISO14443-4 的 T0 布局是：0x80=Y(1)、0x40=TC 存在、0x20=TB 存在、0x10=TA 存在、
    // 低 4 位 = FSCI。此前按"(T0>>4)&0x0F"读的是 TA/TB/TC 存在位，FSCI 一直读错
    // （实测 A1/A0 两块屏 T0=0x78 → 真值 FSCI=8/FSC=4096，被误读成 7/2048）。
    // TB 给出 FWI/SFGI：FWT = 4096/13560 × 2^FWI，屏幕延时应答（S(WTX)）按 FWT×WTXM 计。
    if (len >= 2) {
        uint8_t t0 = buf[1];
        int fsci = t0 & 0x0F;
        int fsc = (fsci <= 8) ? (16 << fsci) : 0;
        int pos = 2;
        bool has_ta = (t0 & 0x10), has_tb = (t0 & 0x20), has_tc = (t0 & 0x40);
        int fwt_ms = 0, cid_ok = 0;
        if (has_ta && pos < len) pos++;
        if (has_tb && pos < len) {
            int fwi = (buf[pos] >> 4) & 0x0F;
            if (fwi <= 14) fwt_ms = (int)(4096.0 / 13560.0 * (1 << fwi));
            pos++;
        }
        if (has_tc && pos < len) {
            cid_ok = (buf[pos] & 0x02) ? 1 : 0;
            pos++;
        }
        printf("[ISODEP] ATS len=%d FSCI=%d (FSC=%dB, 本端 FSD=256B, 单帧=%dB) FWT=%dms CID=%d TA/TB/TC=%d%d%d :",
               len, fsci, fsc, MAX_TX_INF + 1, fwt_ms, cid_ok,
               has_ta ? 1 : 0, has_tb ? 1 : 0, has_tc ? 1 : 0);
        for (int i = 0; i < len && i < 16; i++) printf(" %02X", buf[i]);
        printf("\n");
        // FSCI 太小会把我们 253 字节的单帧判为超长（PICC 侧 FSC 是它的接收上限）。
        // 实测两块屏都是 4096，这里只做保险告警，不改帧长策略。
        if (fsc > 0 && (MAX_TX_INF + 3) > fsc) {
            printf("[ISODEP] WARN: frame %dB exceeds PICC FSC=%dB, PICC may silently drop it!\n",
                   MAX_TX_INF + 3, fsc);
        }
    }

    if (ats && ats_len) {
        memcpy(ats, buf, len);
        *ats_len = len;
    }
    return true;
}

int isodep_transceive(const uint8_t *apdu, uint16_t apdu_len, uint8_t *resp, uint16_t resp_max_len, uint32_t timeout_ms) {
    return isodep_transceive_ex(apdu, apdu_len, resp, resp_max_len, timeout_ms, false);
}

int isodep_transceive_ex(const uint8_t *apdu, uint16_t apdu_len, uint8_t *resp, uint16_t resp_max_len,
                         uint32_t timeout_ms, bool return_on_wtx) {
    // 【2026-12-11 04:2x】return_on_wtx 已失去意义：WTX 之后必须继续收发、抓取屏幕的
    // 最终响应（见下方 WTX 分支），不可能"收到 WTX 就放手"。保留参数仅为不改上层签名。
    (void)return_on_wtx;
    s_saw_wtx = false;  // 每次调用重新统计
    size_t offset = 0;
    while (offset < apdu_len || apdu_len == 0) {
        size_t chunk_len = apdu_len - offset;
        if (chunk_len > MAX_TX_INF) {
            chunk_len = MAX_TX_INF;
        }
        bool more = (offset + chunk_len) < apdu_len;

        uint8_t tx_frame[264];
        uint8_t pcb = 0x02 | (s_block_number & 0x01);
        if (more) {
            pcb |= 0x10;
        }
        tx_frame[0] = pcb;
        if (chunk_len > 0) {
            memcpy(&tx_frame[1], &apdu[offset], chunk_len);
        }
        size_t tx_len = 1 + chunk_len;

        uint8_t orig_tx_frame[264];
        memcpy(orig_tx_frame, tx_frame, tx_len);
        size_t orig_tx_len = tx_len;

        int wtx_count = 0;
        bool chunk_done = false;
        // 本轮实际使用的接收窗口。屏幕一旦申请 S(WTX)，说明它需要的时间比 FWT 长，
        // 应答之后必须按 FWT×WTXM 放大等待窗口（FWT 实测 309ms），否则刚给完时间就又超时。
        uint32_t rx_timeout_ms = timeout_ms;
        int chunk_retries = 0;
        int rack_retries = 0;
        int spi_fail_count = 0;                // 本地发送失败次数（与空中失步分开统计）
        uint8_t base_block = s_block_number;   // 本 APDU 初始块号
        // 【2026-12-11 02:0x 修正】传输层不再做"多次连发"。
        // 权威实现（PanelProtocol.java）对单个 D3 包只等 5000ms、从不重发，因为它面对的是
        // 同一个屏幕：每收到一个块末包，屏幕要解压 2000 字节并写帧缓存，这段时间它对
        // APDU 完全沉默。此前的做法是 800ms 超时 + 3 次连发（间隔 120ms），等于在屏幕
        // 正忙的窗口里连续丢帧进去，把这帧越推越远，最后连 ISO-DEP 都失步。
        // 现在：一次超时就是一次完整 5s 等待；仍无应答只补发【一次】（间隔 250ms 纯载波），
        // 再不行立刻返回，交给上层用 DE 探活判断"是忙还是死"。
        const int max_chunk_retries = 1;
        const int retry_gap_ms = 250;          // 期间射频场保持开启 = 纯载波回血
        // 本地 SPI 失败允许比空中重传多试几次：这类失败不消耗屏幕侧状态，纯属本地重试。
        const int max_spi_fail_retries = 6;

        while (!chunk_done) {
            uint8_t rx_frame[264];
            int rx_len = pn5180_transceive_rf(tx_frame, tx_len, rx_frame, sizeof(rx_frame), rx_timeout_ms);

            // ===== SPI/本地发送失败（rx_len < 0）与"屏幕无应答"必须严格区分 =====
            // rx_len<0 表示帧压根没上过天线（PN5180 写失败、SPI 事务被拒等），
            // 屏幕侧状态完全没变，此时任何块号动作都是破坏性的。
            if (rx_len < 0) {
                spi_fail_count++;
                printf("[ISODEP-DIAG] local tx fail retry=%d/%d tx_len=%d blk=%d (frame NOT sent, keep block number)\n",
                       spi_fail_count, max_spi_fail_retries, (int)tx_len, s_block_number);
                if (spi_fail_count > max_spi_fail_retries) {
                    s_block_number = base_block;
                    return ISODEP_RC_LOCAL_TX_FAIL;
                }
                memcpy(tx_frame, orig_tx_frame, orig_tx_len);
                tx_len = orig_tx_len;
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }

            if (rx_len == 0) {
                chunk_retries++;
                // 诊断：屏幕收到了载波但没有给出可解析的应答。
                // irq 里 RX 位置位却 len=0 = 屏幕回了但被判为无效帧（CRC/增益问题）；
                // 完全没有 RX 位 = 屏幕没回（储能不足或内部忙）。
                if (chunk_retries == 1 || chunk_retries == max_chunk_retries) {
                    uint32_t irq_diag = 0;
                    bool irq_ok = pn5180_read_register(REG_IRQ_STATUS, &irq_diag);
                    printf("[ISODEP-DIAG] no response retry=%d/%d irq_ok=%d irq=0x%08lx agc=%u pcb=0x%02x tx_len=%d more=%d blk=%d\n",
                           chunk_retries, max_chunk_retries,
                           irq_ok, (unsigned long)irq_diag,
                           pn5180_get_agc(), pcb, (int)tx_len, more ? 1 : 0,
                           s_block_number);
                }
                if (chunk_retries > max_chunk_retries) {
                    // 块号原样保留：屏幕若只是漏答，会话仍然有效，上层可直接重发同一包。
                    s_block_number = base_block;
                    return ISODEP_RC_NO_RESPONSE;
                }
                // 【2026-12-11 04:0x】已经走过 S(WTX) 的帧不允许再重发原命令。
                // 屏幕正在执行那条命令，此时再灌一条新命令=协议违规（正是 D4 三档全灭的成因）。
                // 只如实返回"这一轮没拿到应答"，由上层下一轮重新发起。
                if (wtx_count > 0) {
                    printf("[ISODEP-DIAG] no reply after S(WTX) x%d -> NOT resending command (panel still executing)\n",
                           wtx_count);
                    s_block_number = base_block;
                    return ISODEP_RC_NO_RESPONSE;
                }
                // 标准 ISO-DEP 超时重传：重发【同一块号】的 I-block。
                // 间隔 120ms 期间射频场持续开启（不关场、不调制），等价于给无源屏纯载波回血。
                memcpy(tx_frame, orig_tx_frame, orig_tx_len);
                tx_len = orig_tx_len;
                vTaskDelay(pdMS_TO_TICKS(retry_gap_ms));
                continue;
            }

            // S(WTX)
            if ((rx_frame[0] & 0xF7) == 0xF2) {
                s_saw_wtx = true;   // 屏幕确认收到命令并声明进入处理/刷新
                wtx_count++;
                if (wtx_count > 80) return ISODEP_RC_WTX_OVERFLOW;
                uint8_t wtxm = rx_frame[1] & 0x3F;
                // 【2026-12-11 04:0x 关键修正】S(WTX) 的应答 PCB 必须是 0xFA，不是 0xF2。
                // ISO/IEC 14443-4 的 S-block：b7b6=11，b5b4=11 表示 WTX，b3 = 0 请求 / 1 应答。
                //   请求 F2 = 1111 0010，应答 FA = 1111 1010（同一规则下 DESELECT 是 C2/CA）。
                // 旧代码回的是 0xF2 —— 那是一个"WTX 请求"，等于主机又反过来向屏幕要时间。
                // 屏幕收到意料之外的 S-block 只能判协议错，于是就地中止当前命令、返回静默：
                // 现场日志里"回完 WTX 应答后紧跟一帧 CRC 错被丢弃，然后 16 秒无声"正是这个。
                // 这一条同时解释了 D4 三档全灭、以及 Stage 6 里 DE 24 次全部"无应答"
                // （DE 其实每次都回了 WTX，只是应答不合规导致每轮都被推翻）。
                uint8_t wtx_resp[2] = { 0xFA, wtxm };
                printf("[ISODEP] S(WTX) #%d: panel asked WTXM=%d -> replying 0xFA/WTXM\n",
                       wtx_count, wtxm);
                // 【2026-12-11 04:2x】等待窗口给足：WTXM=1 时旧代码只等 300ms，
                // 屏幕真要执行几秒的话必然等不到。窗口下限 1500ms、上限 8000ms。
                uint32_t win = (uint32_t)wtxm * 300u;
                if (win < 1500u) win = 1500u;
                if (win > 8000u) win = 8000u;
                rx_timeout_ms = win;

                // 【2026-12-11 04:2x 关键】旧代码把 WTX 应答之后的接收丢进 scratch【直接忽略】。
                // 但 WTX 应答本身也是一次完整收发：屏幕紧接着发的那一帧，
                // 极可能就是 D4 这条 I-block 的最终响应（PCB+90 00，或 69xx 错误）。
                // 把它扔掉 = 把"D4 到底成没成"的唯一直接证据扔掉，只能靠 DE 反推（而 DE 一路静默）。
                // 现在：收到 >=2 字节就当作 D4 的答复返回，交给上层判 9000 / 69xx。
                uint8_t after[64];
                int after_len = pn5180_transceive_rf(wtx_resp, 2, after, sizeof(after), win);
                printf("[ISODEP]   WTX ack sent, follow-up rx_len=%d", after_len);
                for (int k = 0; k < after_len && k < 8; k++) printf(" %02X", after[k]);
                printf("\n");
                if (after_len >= 2) {
                    int n = (after_len > (int)resp_max_len) ? (int)resp_max_len : after_len;
                    memcpy(resp, after, (size_t)n);
                    return n;
                }
                // 屏幕在 WTX 之后没给任何东西：不能再发新的 I-block（也不能重发 D4），
                // 只能如实上报"这条命令没有拿到最终响应"，由上层决定策略。
                s_block_number = base_block;
                printf("[ISODEP]   no final response after S(WTX) x%d -> report NO_RESPONSE (no resend)\n",
                       wtx_count);
                return ISODEP_RC_NO_RESPONSE;
            }

            // R(ACK)/R(NAK) 响应，标准 ISO-DEP 的块号翻转只由屏幕的 R 帧驱动。
            // 匹配 0xA2/0xA3 (LED=0)：确认上一块已收到。
            if ((rx_frame[0] & 0xE6) == 0xA2) {
                if (more) {
                    // 链接帧：翻转块号，继续发下一片
                    s_block_number ^= 1;
                    offset += chunk_len;
                    chunk_done = true;
                    break;
                }
                // 非链接帧收到 R(ACK)：屏幕已收到该块，只是它的应答（I-block）丢了。
                // 按 ISO14443-4 重复块检测规则，必须用【同一个块号】重发，
                // 屏幕会把应答重发一遍。旧实现翻转块号会把重发数据当成"下一块"收下，
                // 从此两边块号错位 → 后续全部 TIMEOUT → 6986。
                rack_retries++;
                if (rack_retries > max_chunk_retries) return ISODEP_RC_RACK_OVERFLOW;
                memcpy(tx_frame, orig_tx_frame, orig_tx_len);
                tx_frame[0] = (0x02 | (s_block_number & 0x01));
                tx_len = orig_tx_len;
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }

            // I-block Response
            if ((rx_frame[0] & 0xC2) == 0x02) {
                size_t payload_len = rx_len - 1;
                if (payload_len > resp_max_len) payload_len = resp_max_len;
                memcpy(resp, &rx_frame[1], payload_len);
                s_block_number = (rx_frame[0] & 0x01) ^ 1;
                return (int)payload_len;
            }

            return ISODEP_RC_BAD_FRAME;
        }

        if (apdu_len == 0) break;
    }

    return 0;
}

void isodep_deselect_and_halt(void) {
    const uint8_t deselect_cmd[] = { 0xC2 };
    uint8_t resp[16];
    pn5180_transceive_rf(deselect_cmd, sizeof(deselect_cmd), resp, sizeof(resp), 100);

    const uint8_t hlta_cmd[] = { 0x50, 0x00 };
    pn5180_transceive_rf(hlta_cmd, sizeof(hlta_cmd), resp, sizeof(resp), 100);
}