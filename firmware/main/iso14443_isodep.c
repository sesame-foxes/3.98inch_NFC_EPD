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

// 单帧 INF 上限。RATS 以 FSDI=8 协商 FSD=256，完整帧 = PCB(1) + INF + CRC(2)，
// 所以 INF 最大 253。取 240 会让 241~250 字节的 D3 分包被迫拆成"链接帧 + R(ACK)"，
// 凭空多一次空中往返和一次块号翻转 —— 那正是丢应答后彻底失步的高发路径。
#define MAX_TX_INF 253

// S(WTX) 应答次数上限。实测屏幕在 D4 之后会连续申请八十次以上延时（刷新以分钟计），
// 360 次 × 500ms ≈ 180 秒，够覆盖一次完整电泳刷新；超过就是真卡死。
#define ISODEP_MAX_WTX 360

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

// 寻卡失败阶段码：把"探不到卡"拆成可区分的几种，避免 60 次静默失败分不清
// 是 SPI 挂了还是卡没答。1=RF 配置失败 2=无 ATQA 3=防冲突无应答/BCC 错 4=SELECT 无 SAK 0=成功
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
    // ISO14443-4 的 T0：0x80=Y(1)、0x40=TC、0x20=TB、0x10=TA 存在，低 4 位才是 FSCI。
    // 早期按 (T0>>4)&0x0F 读 FSCI 是错的（本屏 T0=0x78 → 真值 FSCI=8/FSC=4096）。
    // TB 给 FWI/SFGI：FWT = 4096/13560 × 2^FWI，屏幕的延时应答按 FWT×WTXM 计。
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
        // 接收窗口固定取上层给的时间预算。S(WTX) 之后的窗口放大放在下方 WTX 分支里单独处理，
        // 这里不再被 WTXM 改写（WTXM 只表示"再给我 FWT×WTXM"，不等于屏幕总共需要多久）。
        int chunk_retries = 0;
        int rack_retries = 0;
        int spi_fail_count = 0;                // 本地发送失败次数（与空中失步分开统计）
        uint8_t base_block = s_block_number;   // 本 APDU 初始块号
        // 传输层不做"多次连发"：屏幕每收一个块末包要解压 2000 字节 + 写帧缓存，
        // 期间对 APDU 完全沉默。在正忙的窗口里连续丢帧只会把这帧越推越远，最后失步。
        // 一次超时 = 一次完整等待；仍无应答只补发一次（250ms 纯载波），再不行就返回，
        // 由上层判断"是忙还是死"。
        const int max_chunk_retries = 1;
        const int retry_gap_ms = 250;          // 期间射频场保持开启 = 纯载波回血
        // 本地 SPI 失败允许比空中重传多试几次：这类失败不消耗屏幕侧状态，纯属本地重试。
        const int max_spi_fail_retries = 6;

        while (!chunk_done) {
            uint8_t rx_frame[264];
            int rx_len = pn5180_transceive_rf(tx_frame, tx_len, rx_frame, sizeof(rx_frame), timeout_ms);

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

            // S(WTX)：屏幕收到命令、正在处理，主动申请延时。
            // WTXM 只表示"再给我 FWT×WTXM"，【不是】屏幕总共需要多久 —— D4 的真实预算
            // 在上层（power_ms + 8000ms）。所以窗口取上层预算，并允许屏幕连续申请多次。
            if ((rx_frame[0] & 0xF7) == 0xF2) {
                s_saw_wtx = true;   // 屏幕确认收到命令并声明进入处理/刷新
                if (++wtx_count > ISODEP_MAX_WTX) return ISODEP_RC_WTX_OVERFLOW;

                uint8_t wtxm = (rx_len >= 2) ? (uint8_t)(rx_frame[1] & 0x3F) : 1;
                // 【WTX 应答必须回 0xF2，不能回 0xFA】
                // 教科书条文说 S(WTX) 应答 b3=1 表示 response，但实测这块屏不认：
                //   回 0xFA -> 500ms 内屏幕完全沉默；改发 R(NAK) 0xB2 -> 它立刻重发 WTX。
                // 连续 80 次都是这个节奏。也就是说它对 b3 敏感，收到 b3=1 当非法帧丢弃。
                // 参考实现 iso_dep.py 同样恒回 0xF2、并用 pcb & 0xF7 掩码判断 —— 实测优先。
                uint8_t wtx_resp[2] = { 0xF2, wtxm };

                // 【WTX 之后用短窗口 + R(NAK) 敲门，不要干等】
                // 参考实现：WTX 后只等约 313ms（FWT 309ms + 余量），超时不干等而是发 R(NAK)
                // 让屏把结果重发一次，最多重试几次；所谓 60 秒是整趟 exchange 的总预算，
                // 不是单次窗口。此前把总预算当单次窗口，等于"站在门外干等、从不敲门"，
                // 这才是窗口从 1.5s 加到 10s 全无效果的真正原因。
                const uint32_t wtx_win_ms = 500u;     // FWT(309ms) + 余量
                const int max_rnak = 4;               // R(NAK) 敲门次数
                int rnak_tries = 0;

                uint8_t r_frame[1] = { (uint8_t)(0xB2 | (s_block_number & 0x01)) };
                const uint8_t *next_tx = wtx_resp;
                int next_tx_len = 2;

                printf("[ISODEP] S(WTX) #%d: panel asked WTXM=%d -> replying 0xF2, window=%lums\n",
                       wtx_count, wtxm, (unsigned long)wtx_win_ms);

                for (;;) {
                    uint8_t after[264];
                    int after_len = pn5180_transceive_rf(next_tx, next_tx_len, after, sizeof(after), wtx_win_ms);

                    // 只把 b3=0 的 0xF2 当作"屏幕再次申请延时"。
                    // 0xFA 是应答语义（b3=1），若屏幕真把它回传过来，不能当请求继续循环，
                    // 否则会陷入"我应答 / 它回传"的自激死循环。
                    if (after_len >= 1 && (after[0] & 0xF7) == 0xF2 && (after[0] & 0x08) == 0) {
                        // 屏幕再次申请延时：完全合规，继续给时间。
                        // 期间绝对不能发新的 I-block（也不许重发 D4），否则屏幕判协议错。
                        if (++wtx_count > ISODEP_MAX_WTX) return ISODEP_RC_WTX_OVERFLOW;
                        wtxm = (after_len >= 2) ? (uint8_t)(after[1] & 0x3F) : 1;
                        wtx_resp[1] = wtxm;
                        printf("[ISODEP]   S(WTX) #%d again: WTXM=%d -> reply 0xF2\n", wtx_count, wtxm);
                        next_tx = wtx_resp;
                        next_tx_len = 2;
                        rnak_tries = 0;
                        continue;
                    }

                    if (after_len >= 3) {
                        // I-block：PCB + SW1SW2，这才是 D4 的最终答复
                        int n = (after_len > (int)resp_max_len) ? (int)resp_max_len : after_len;
                        memcpy(resp, after, (size_t)n);
                        printf("[ISODEP]   WTX flow done after #%d: final len=%d :", wtx_count, after_len);
                        for (int k = 0; k < after_len && k < 8; k++) printf(" %02X", after[k]);
                        printf("\n");
                        return n;
                    }

                    if (after_len > 0) {
                        printf("[ISODEP]   short frame after S(WTX) #%d: len=%d first=0x%02X (not an I-block)\n",
                               wtx_count, after_len, after[0]);
                    }

                    // 没有可解析的答复：发 R(NAK) 主动要它重发，而不是把窗口拉长干等。
                    if (rnak_tries < max_rnak) {
                        rnak_tries++;
                        printf("[ISODEP]   no frame in %lums -> R(NAK) probe %d/%d PCB=0x%02X\n",
                               (unsigned long)wtx_win_ms, rnak_tries, max_rnak, r_frame[0]);
                        next_tx = r_frame;
                        next_tx_len = 1;
                        continue;
                    }

                    printf("[ISODEP]   silent after S(WTX) #%d: %d x %lums + %d x R(NAK), 0 final frame\n",
                           wtx_count, rnak_tries + 1, (unsigned long)wtx_win_ms, max_rnak);
                    // 屏幕在 WTX 之后始终没给东西：不能再发新的 I-block（也不能重发 D4），
                    // 只能如实上报"这条命令没有拿到最终响应"，由上层决定策略。
                    s_block_number = base_block;
                    return ISODEP_RC_NO_RESPONSE;
                }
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
                // 非链接帧收到 R(ACK)：屏幕已收下该块，只是它的应答丢了。
                // 必须用【同一个块号】重发（重复块检测），屏会把应答再发一遍。
                // 翻转块号会让它把重发当"下一块"收下，两边块号从此错位 → 后续全 TIMEOUT。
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