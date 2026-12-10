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
#define MAX_TX_INF 240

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

    if (ats && ats_len) {
        memcpy(ats, buf, len);
        *ats_len = len;
    }
    return true;
}

int isodep_transceive(const uint8_t *apdu, uint16_t apdu_len, uint8_t *resp, uint16_t resp_max_len, uint32_t timeout_ms) {
    s_saw_wtx = false;  // 每次调用重新统计
    size_t offset = 0;
    while (offset < apdu_len || apdu_len == 0) {
        size_t chunk_len = apdu_len - offset;
        if (chunk_len > MAX_TX_INF) {
            chunk_len = MAX_TX_INF;
        }
        bool more = (offset + chunk_len) < apdu_len;

        uint8_t tx_frame[260];
        uint8_t pcb = 0x02 | (s_block_number & 0x01);
        if (more) {
            pcb |= 0x10;
        }
        tx_frame[0] = pcb;
        if (chunk_len > 0) {
            memcpy(&tx_frame[1], &apdu[offset], chunk_len);
        }
        size_t tx_len = 1 + chunk_len;

        uint8_t orig_tx_frame[260];
        memcpy(orig_tx_frame, tx_frame, tx_len);
        size_t orig_tx_len = tx_len;

        int wtx_count = 0;
        bool chunk_done = false;
        int chunk_retries = 0;
        int rack_retries = 0;
        const int max_chunk_retries = 10;

        while (!chunk_done) {
            uint8_t rx_frame[260];
            int rx_len = pn5180_transceive_rf(tx_frame, tx_len, rx_frame, sizeof(rx_frame), timeout_ms);
            if (rx_len <= 0) {
                chunk_retries++;
                // 诊断：区分 PN5180 SPI 失败(-1) 与屏幕无应答超时(0)
                if (chunk_retries == 1 || chunk_retries == max_chunk_retries) {
                    uint32_t irq_diag = 0;
                    bool irq_ok = pn5180_read_register(REG_IRQ_STATUS, &irq_diag);
                    printf("[ISODEP-DIAG] fail retry=%d rx_len=%d(%s) irq_ok=%d irq=0x%08lx agc=%u pcb=0x%02x tx_len=%d more=%d blk=%d\n",
                           chunk_retries, rx_len,
                           rx_len < 0 ? "SPI_FAIL" : "TIMEOUT",
                           irq_ok, (unsigned long)irq_diag,
                           pn5180_get_agc(), pcb, (int)tx_len, more ? 1 : 0,
                           s_block_number);
                }
                if (chunk_retries > max_chunk_retries) {
                    return -1;
                }
                // 标准 ISO-DEP 超时重传：重发【相同块号】的 I-block。
                // 绝不能切换块号——屏幕端若已收下该帧，会以 R(ACK) 应答；
                // 切换块号会被判定为块序号错乱，直接返回 6986（屏幕复位失败）。
                // A1 屏不超时故不受影响，A0 屏一超时就踩中，这是"只有 A0 卡"的根因。
                memcpy(tx_frame, orig_tx_frame, orig_tx_len);
                tx_len = orig_tx_len;
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }

            // S(WTX)
            if ((rx_frame[0] & 0xF7) == 0xF2) {
                s_saw_wtx = true;   // 屏幕确认收到命令并声明进入处理/刷新
                wtx_count++;
                if (wtx_count > 80) return -2;
                uint8_t wtxm = rx_frame[1] & 0x3F;
                uint8_t wtx_resp[2] = { 0xF2, wtxm };
                tx_frame[0] = wtx_resp[0];
                tx_frame[1] = wtx_resp[1];
                tx_len = 2;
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
                // 非链接帧收到 R(ACK)：屏幕已收到该块只是应答丢失，
                // 按标准翻转块号并重发，等待 I-block 应答，而不是盲目切换。
                rack_retries++;
                if (rack_retries > max_chunk_retries) return -3;
                s_block_number ^= 1;
                memcpy(tx_frame, orig_tx_frame, orig_tx_len);
                tx_frame[0] = (0x02 | (s_block_number & 0x01));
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

            return -4;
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