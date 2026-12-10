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

bool iso14443a_poll_and_activate(uint8_t *uid, uint8_t *sak) {
    uint8_t buffer[10] = {0};
    uint8_t cmd[10] = {0};

    pn5180_write_register_and(REG_SYSTEM_CONFIG, 0xFFFFFFF8);
    if (!pn5180_load_rf_config(0x00, 0x80)) return false;
    if (!pn5180_write_register_and(REG_SYSTEM_CONFIG, 0xFFFFFFBF)) return false;
    if (!pn5180_write_register_and(REG_CRC_RX_CONFIG, 0xFFFFFFFE)) return false;
    if (!pn5180_write_register_and(REG_CRC_TX_CONFIG, 0xFFFFFFFE)) return false;

    // 1. 发 7-bit 0x7A 专用唤醒短帧
    cmd[0] = 0x7A;
    if (!pn5180_send_data(cmd, 1, 0x07)) return false;

    if (!pn5180_read_data(2, buffer)) return false;
    if (buffer[0] != 0x04 || buffer[1] != 0x00) {
        // 备选 0x52 (WUPA)
        cmd[0] = 0x52;
        if (!pn5180_send_data(cmd, 1, 0x07)) return false;
        if (!pn5180_read_data(2, buffer)) return false;
        if (buffer[0] != 0x04 || buffer[1] != 0x00) return false;
    }

    // 2. 发防冲突 CL1 (0x93 0x20，无 CRC)
    cmd[0] = 0x93;
    cmd[1] = 0x20;
    if (!pn5180_send_data(cmd, 2, 0x00)) return false;
    if (!pn5180_read_data(5, cmd + 2)) return false;

    // 校验 BCC
    if ((cmd[2] ^ cmd[3] ^ cmd[4] ^ cmd[5]) != cmd[6]) {
        return false;
    }

    // 3. 开启硬件 CRC 校验 (SELECT 帧带 CRC)
    if (!pn5180_write_register_or(REG_CRC_RX_CONFIG, 0x01)) return false;
    if (!pn5180_write_register_or(REG_CRC_TX_CONFIG, 0x01)) return false;

    // 4. 发 Select CL1 (0x93 0x70 + 4 字节 UID + 1 字节 BCC)
    cmd[0] = 0x93;
    cmd[1] = 0x70;
    if (!pn5180_send_data(cmd, 7, 0x00)) return false;
    if (!pn5180_read_data(1, buffer + 2)) return false;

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

    // ATS 诊断：TL, T0(FSCI 在高 4 位)... 不同批次屏 FSC 可能不同，
    // FSC 小于我们单帧长度时会出现"能寻卡、能认证、传几个包就丢应答"，必须先看清。
    if (len >= 2) {
        // ISO 14443-4: FSC = 16 * 2^FSCI（FSCI 合法值 0..8，对应 16B..4096B）。
        // 注意别和 PCD 侧的 FSDI 混淆：本端 RATS 声明 FSDI=8 → FSD=256B，是接收上限；
        // PICC 的 FSCI 是它的接收上限，只要 >= 我们的单帧 254B 就不会因超长被丢。
        int fsci = (buf[1] >> 4) & 0x0F;
        int fsc = (fsci <= 8) ? (16 << fsci) : 0;
        printf("[ISODEP] ATS len=%d FSCI=%d (FSC=%dB, 本端 FSD=256B, 单帧=%dB) :",
               len, fsci, fsc, MAX_TX_INF + 1);
        for (int i = 0; i < len && i < 16; i++) printf(" %02X", buf[i]);
        printf("\n");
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
        int chunk_retries = 0;
        int rack_retries = 0;
        int spi_fail_count = 0;                // 本地发送失败次数（与空中失步分开统计）
        // 主动重同步（A0 随机失步恢复；A1 不超时故不进入）
        int resync_count = 0;                  // 已翻转块号试探的次数
        uint8_t base_block = s_block_number;   // 本 APDU 初始块号
        // 次数压到很小：失步后与其在这里空转（旧版 10×4s = 40s 的"卡死"假象），
        // 不如尽快返回 ISODEP_RC_NO_RESPONSE，让上层重建会话后整包重传。
        const int max_chunk_retries = 3;
        const int max_resync = 1;              // 最多"翻过去"一次
        // 本地 SPI 失败允许比空中重传多试几次：这类失败不消耗屏幕侧状态，纯属本地重试。
        const int max_spi_fail_retries = 6;

        while (!chunk_done) {
            uint8_t rx_frame[264];
            int rx_len = pn5180_transceive_rf(tx_frame, tx_len, rx_frame, sizeof(rx_frame), timeout_ms);

            // ===== SPI/本地发送失败（rx_len < 0）与"屏幕无应答"必须严格区分 =====
            // rx_len<0 表示帧压根没上过天线（PN5180 写失败、SPI 事务被拒等），
            // 屏幕侧状态完全没变，此时翻转块号是纯破坏性动作——实测会把屏推进 6986。
            // 因此这里只做"同块号原样重发"，且不消耗失步重同步配额。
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
                // 诊断：屏幕收到了载波但没有给出可解析的应答
                if (chunk_retries == 1 || chunk_retries == max_chunk_retries) {
                    uint32_t irq_diag = 0;
                    bool irq_ok = pn5180_read_register(REG_IRQ_STATUS, &irq_diag);
                    printf("[ISODEP-DIAG] no response retry=%d irq_ok=%d irq=0x%08lx agc=%u pcb=0x%02x tx_len=%d more=%d blk=%d\n",
                           chunk_retries,
                           irq_ok, (unsigned long)irq_diag,
                           pn5180_get_agc(), pcb, (int)tx_len, more ? 1 : 0,
                           s_block_number);
                }
                if (chunk_retries > max_chunk_retries) {
                    if (resync_count >= max_resync) {
                        s_block_number = base_block;  // 恢复，避免污染下一个 APDU
                        return ISODEP_RC_NO_RESPONSE;
                    }
                    // ===== 主动重同步探测 =====
                    // 同块号已重发 max_chunk_retries 次仍无应答，说明屏幕可能已失步
                    // （收下该帧但应答丢失 → 屏幕期望另一块号 → 一直重发同块号被丢）。
                    // 只翻转【一次】，若仍无应答就交给上层重建会话，绝不持续用错块号。
                    resync_count++;
                    s_block_number ^= 1;
                    chunk_retries = 0;
                    memcpy(tx_frame, orig_tx_frame, orig_tx_len);
                    tx_frame[0] = (0x02 | (s_block_number & 0x01)) | (orig_tx_frame[0] & 0x10);
                    tx_len = orig_tx_len;
                    printf("[ISODEP-DIAG] active-resync %d/%d: toggle blk=%d (base=%d)\n",
                           resync_count, max_resync, s_block_number, base_block);
                    vTaskDelay(pdMS_TO_TICKS(20));
                    continue;
                }
                // 标准 ISO-DEP 超时重传：先重发【相同块号】的 I-block。
                memcpy(tx_frame, orig_tx_frame, orig_tx_len);
                tx_len = orig_tx_len;
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }

            // S(WTX)
            if ((rx_frame[0] & 0xF7) == 0xF2) {
                s_saw_wtx = true;   // 屏幕确认收到命令并声明进入处理/刷新
                wtx_count++;
                if (wtx_count > 80) return ISODEP_RC_WTX_OVERFLOW;
                uint8_t wtxm = rx_frame[1] & 0x3F;
                uint8_t wtx_resp[2] = { 0xF2, wtxm };
                tx_frame[0] = wtx_resp[0];
                tx_frame[1] = wtx_resp[1];
                tx_len = 2;
                if (return_on_wtx) {
                    // 长耗时命令（D4）：屏幕已收下命令进入高压刷新，后续它会停止应答。
                    // 这里应答完 WTX 就立刻返回，不再空等到超时。
                    uint8_t scratch[16];
                    pn5180_transceive_rf(tx_frame, tx_len, scratch, sizeof(scratch), 100);
                    return ISODEP_RC_WTX_ACCEPTED;
                }
                continue;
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