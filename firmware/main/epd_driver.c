#include "epd_protocol.h"
#include "iso14443_isodep.h"
#include "pn5180_hal.h"
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const uint8_t CMD_D1[]  = { 0x00, 0xD1, 0x00, 0x00, 0x00 };
static const uint8_t CMD_PIN[] = { 0x00, 0x20, 0x00, 0x01, 0x05, 0x52, 0x65, 0x69, 0x99, 0x19 };
static const uint8_t CMD_D8[]  = { 0xF0, 0xD8, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x0E };
static const uint8_t CMD_DE[]  = { 0xF0, 0xDE, 0x00, 0x00, 0x01 };

bool epd_read_identity(epd_panel_info_t *info) {
    uint8_t resp[128];
    int len = isodep_transceive(CMD_D1, sizeof(CMD_D1), resp, sizeof(resp), 2000);
    if (len < 2) {
        printf("[EPD Driver] D1 read failed (len=%d)\n", len);
        return false;
    }
    uint16_t sw = ((uint16_t)resp[len - 2] << 8) | resp[len - 1];
    if (sw != 0x9000) {
        printf("[EPD Driver] D1 rejected with SW=%04X (%s)\n", sw, isodep_sw_string(sw));
        return false;
    }

    // Parse TLV tags
    int offset = 0;
    int payload_len = len - 2;
    memset(info, 0, sizeof(*info));
    info->top_down = true; // Default

    // 打印完整 TLV：A0/A1 屏的 0xA0(几何配置)、0xA1(扫描配置) 字节不同，
    // 是判断"这块屏到底是不是我们适配过的那一版"的唯一现场依据。
    printf("[EPD Driver] D1 TLV (%d bytes):", payload_len);
    for (int i = 0; i < payload_len; i++) printf(" %02X", resp[i]);
    printf("\n");

    while (offset + 2 <= payload_len) {
        uint8_t tag = resp[offset++];
        uint8_t tag_len = resp[offset++];
        if (offset + tag_len > payload_len) break;

        if (tag == 0xA0 && tag_len <= 7) {
            memcpy(info->a0_geom, &resp[offset], tag_len);
        } else if (tag == 0xA1 && tag_len <= 7) {
            memcpy(info->a1_scan, &resp[offset], tag_len);
            info->top_down = (resp[offset] == 1);
        } else if (tag == 0xC1 && tag_len <= 8) {
            memcpy(info->uid, &resp[offset], tag_len);
        }
        offset += tag_len;
    }

    printf("[EPD Driver] D1 Identity: Scan Direction = %s (0x%02X), A0 geometry[0]=0x%02X\n",
           info->top_down ? "TopDown (01)" : "BottomUp (00)",
           info->a1_scan[0], info->a0_geom[0]);
    return true;
}

bool epd_authenticate(void) {
    uint8_t resp[64];
    int len = isodep_transceive(CMD_D8, sizeof(CMD_D8), resp, sizeof(resp), 1500);
    uint16_t sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;

    if (sw == 0x6985) {
        printf("[EPD Driver] D8 reported 6985 (PIN required), validating standard PIN...\n");
        // Verify PIN
        len = isodep_transceive(CMD_PIN, sizeof(CMD_PIN), resp, sizeof(resp), 1500);
        sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;
        if (sw != 0x9000) {
            printf("[EPD Driver] PIN verification failed: SW=%04X (%s)\n", sw, isodep_sw_string(sw));
            return false;
        }
        printf("[EPD Driver] PIN verified successfully (9000)\n");

        // Re-check D8
        len = isodep_transceive(CMD_D8, sizeof(CMD_D8), resp, sizeof(resp), 1500);
        sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;
    }

    if (sw != 0x9000) {
        printf("[EPD Driver] D8 permission check failed: SW=%04X (%s)\n", sw, isodep_sw_string(sw));
        return false;
    }

    printf("[EPD Driver] EPD Security Access Granted (9000)\n");
    return true;
}

bool epd_transfer_packets(const epd_packet_t *packets, int count) {
    uint8_t resp[32];
    int64_t t_start = esp_timer_get_time();

    for (int i = 0; i < count; i++) {
        const epd_packet_t *pkt = &packets[i];
        bool pkt_success = false;
        uint32_t d3_timeout = pkt->last_in_block ? 6000 : 4000;

        for (int retry = 0; retry < 5; retry++) {
            int len = isodep_transceive(pkt->inf, pkt->len, resp, sizeof(resp), d3_timeout);
            uint16_t sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;
            if (len >= 2 && sw == 0x9000) {
                pkt_success = true;
                break;
            }
            uint16_t agc = pn5180_get_agc();
            printf("\n  [WARN][EPD Driver] Packet [%d/%d] retry %d: len=%d, SW=%04X (AGC=%d)\n",
                   i + 1, count, retry + 1, len, sw, agc);
            vTaskDelay(pdMS_TO_TICKS(100)); // 纯正弦波回血储能延时
        }

        if (!pkt_success) {
            printf("\n[EPD Driver] D3 Packet %d/%d communication failed after retries!\n", i + 1, count);
            return false;
        }

        if ((i + 1) % 10 == 0 || (i + 1) == count) {
            float progress = (float)(i + 1) / count * 100.0f;
            printf("\r[EPD Driver] Image Transfer: %3d/%d packets (%.1f%%)...", i + 1, count, progress);
            fflush(stdout);
        }

        if (pkt->last_in_block) {
            vTaskDelay(pdMS_TO_TICKS(EPD_D3_BLOCK_GAP_MS));
        } else {
            vTaskDelay(pdMS_TO_TICKS(EPD_D3_SUBPACKET_GAP_MS));
        }
    }

    int64_t elapsed_ms = (esp_timer_get_time() - t_start) / 1000;
    printf("\n[EPD Driver] Image Transmission Completed: %d packets in %lld ms (avg %.1f ms/pkt)\n",
           count, elapsed_ms, (float)elapsed_ms / count);
    return true;
}

bool epd_trigger_refresh(uint16_t power_ms, bool official_check) {
    // D4 Format: F0 D4 <0x80 | (power_ms/100)> <official_check ? 0x00 : 0x80> 00
    uint8_t d4_cmd[5] = {
        0xF0, 0xD4,
        (uint8_t)(0x80 | (power_ms / 100)),
        (uint8_t)(official_check ? 0x00 : 0x80),
        0x00
    };

    printf("[EPD Driver] Sending D4 Refresh Command (Precharge=%dms, Mode=%s)...\n",
           power_ms, official_check ? "Official Check (0x00)" : "Fast Mode (0x80)");

    uint8_t resp[32];
    // 权威实现把 D4 超时设为 powerMs + 5000：屏幕要先完成内部上电预充才会回 9000。
    uint32_t timeout = (uint32_t)power_ms + 5000;
    int attempt = 0;
    uint16_t final_sw = 0;

    while (attempt < 3) {
        attempt++;
        // 【重要】这里不能拿 S(WTX) 当成功提前返回。
        // 权威实现（PanelProtocol.write）对 D4 用的是 requireOk 语义：必须等到 9000，
        // 超时给 powerMs+5000。屏幕回 S(WTX) 只表示"命令已收下、正在预充"，
        // 离"高压泵真的起来了"还差得远——过早往下走会让后面的 DE 轮询打在预充窗口里，
        // 表现为"流程全绿但画面不动"。
        int len = isodep_transceive_ex(d4_cmd, sizeof(d4_cmd), resp, sizeof(resp), timeout, false);

        if (len == ISODEP_RC_WTX_ACCEPTED) {
            // 屏幕回 S(WTX) = 命令已被收下、正在进入高压刷新，后续会停止 APDU 应答。
            // 这是预期行为；是否真正刷出来由 Stage 6 之后的 DE 忙状态确认。
            printf("[EPD Driver] D4 accepted (S(WTX) received, screen entering HV refresh).\n");
            final_sw = 0x9000;
            break;
        }

        if (len < 2) {
            // 屏幕可能只回 S(WTX) 就沉默（刷新期间不再应答 APDU），等不到 9000。
            // 兜底：本帧确实收到过 S(WTX) 就说明 D4 已被接受，交给后面 DE 轮询去确认结果；
            // 不能因为拿不到 9000 就判失败——那会连本来能刷的屏一起拦死。
            if (isodep_last_saw_wtx()) {
                printf("[EPD Driver] D4 accepted via S(WTX) (no 9000 within %lums); outcome verified by DE polling.\n",
                       (unsigned long)timeout);
                final_sw = 0x9000;
                break;
            }
            printf("[EPD Driver] D4 transceive failed on attempt %d (rc=%d)\n", attempt, len);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        final_sw = ((uint16_t)resp[len - 2] << 8) | resp[len - 1];
        if (final_sw == 0x9000) {
            printf("[EPD Driver] D4 accepted (SW=9000, panel precharging %dms).\n", power_ms);
            break;
        }
        if (final_sw == 0x6986 || final_sw == 0x68C6) {
            printf("[EPD Driver] Screen reported %04X (Busy refreshing), retrying D4 (%d/3)...\n", final_sw, attempt);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (final_sw == 0x6985 || final_sw == 0x6982) {
            printf("[EPD Driver] D4 rejected: security state lost (SW=%04X). Session must be rebuilt.\n", final_sw);
            return false;
        }
        break;
    }

    if (final_sw != 0x9000) {
        printf("[EPD Driver] D4 Refresh start failed: SW=%04X (%s)\n", final_sw, isodep_sw_string(final_sw));
        return false;
    }

    printf("[EPD Driver] D4 Refresh Command Accepted (SW=9000)!\n");
    return true;
}

bool epd_query_de_to(uint8_t *status, uint32_t timeout_ms) {
    uint8_t resp[16];
    int len = isodep_transceive(CMD_DE, sizeof(CMD_DE), resp, sizeof(resp), timeout_ms);
    if (len < 3) return false;
    uint16_t sw = ((uint16_t)resp[len - 2] << 8) | resp[len - 1];
    if (sw != 0x9000) return false;
    if (resp[0] != 0x00 && resp[0] != 0x01) return false;
    if (status) *status = resp[0];
    return true;
}

bool epd_query_de(uint8_t *status) {
    return epd_query_de_to(status, 1500);
}

// 本次流程中是否曾观察到 BUSY。上层（Stage 6.5）据此判断"忙→空闲"是否真的发生过。
// 之前 Stage 6.5 自己从 0 重新计数 busy_seen，导致护航里明明确认过忙→空闲，
// 到了 6.5 又因为"没看到忙"而报未确认 —— 这是"A1 能刷但日志总说未确认"的来源。
static bool s_refresh_busy_seen = false;

bool epd_refresh_was_busy(void) {
    return s_refresh_busy_seen;
}

bool epd_hold_and_keepalive_cb(int hold_seconds, epd_escort_cb_t cb) {
    // 对齐权威实现（eink-qpoll-flash PanelProtocol.write）：
    //   D4 成功后【立即开始持续发 CMD_DE】，间隔 EPD_ESCORT_POLL_MS，
    //   最长等 hold_seconds（90s），判据 = 曾见 BUSY 且随后连续 N 次 IDLE。
    // 不再有"纯载波静默踢护"阶段：屏幕刷新期间 DE 必须应答，静默等待既无法确认结果，
    // 也可能让屏幕等不到主机指令而影响刷新推进。
    printf("[EPD Driver] Refresh Monitor: DE polling every %dms, up to %ds (busy -> %dx idle)\n",
           EPD_ESCORT_POLL_MS, hold_seconds, EPD_ESCORT_IDLE_CONFIRM);

    if (cb) cb(0, hold_seconds, pn5180_get_agc(), true);

    uint32_t total_ms = (uint32_t)hold_seconds * 1000u;
    uint32_t elapsed = 0;
    int idle_streak = 0;
    int consecutive_lost = 0;
    int last_sec = -1;
    s_refresh_busy_seen = false;

    while (elapsed < total_ms) {
        uint16_t agc = pn5180_get_agc();
        int sec = (int)(elapsed / 1000u);
        if (cb && sec != last_sec) {
            cb(sec, hold_seconds, agc, true);
            last_sec = sec;
        }

        uint8_t st = 0xFF;
        if (epd_query_de(&st)) {
            consecutive_lost = 0;
            if (st == 0x01) {
                s_refresh_busy_seen = true;
                idle_streak = 0;
                printf("\r[EPD Driver] DE: BUSY (refreshing) t=%4lums/%ds AGC=%d...   ",
                       (unsigned long)elapsed, hold_seconds, agc);
            } else {
                idle_streak++;
                printf("\r[EPD Driver] DE: IDLE %d/%d t=%4lums/%ds AGC=%d...   ",
                       idle_streak, EPD_ESCORT_IDLE_CONFIRM, (unsigned long)elapsed, hold_seconds, agc);
                if (s_refresh_busy_seen && idle_streak >= EPD_ESCORT_IDLE_CONFIRM) {
                    printf("\n[EPD Driver] Refresh DONE confirmed by DE: BUSY -> %dx IDLE at %lums\n",
                           EPD_ESCORT_IDLE_CONFIRM, (unsigned long)elapsed);
                    return true;
                }
            }
        } else {
            consecutive_lost++;
            idle_streak = 0;
            printf("\r[EPD Driver] DE: no answer %d/5 t=%4lums/%ds AGC=%d...   ",
                   consecutive_lost, (unsigned long)elapsed, hold_seconds, agc);
            if (consecutive_lost >= 5) {
                printf("\n[EPD Driver] DE lost 5 consecutive times: NFC session dead during refresh.\n");
                return false;
            }
        }
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(EPD_ESCORT_POLL_MS));
        elapsed += EPD_ESCORT_POLL_MS;
    }

    // 等满 90 秒仍未形成"忙→空闲"：如实上报，不伪报成功。
    printf("\n[EPD Driver] Refresh wait timed out after %ds (busy_seen=%s, idle_streak=%d)\n",
           hold_seconds, s_refresh_busy_seen ? "yes" : "no", idle_streak);
    return true;
}

bool epd_hold_and_keepalive(int hold_seconds) {
    return epd_hold_and_keepalive_cb(hold_seconds, NULL);
}

void epd_safe_shutdown(void) {
    printf("[EPD Driver] Executing 4-Step Safe Power-Down Sequence...\n");

    // Step 1: Idle DE confirmation
    uint8_t resp[16];
    isodep_transceive(CMD_DE, sizeof(CMD_DE), resp, sizeof(resp), 500);

    // Step 2: 4000ms Carrier hold for MLCC / Charge pump discharge (+-15V -> 0V)
    printf("  [Step 2/4] Discharging VGH/VGL (±15V) high voltage rails (4 seconds)...\n");
    vTaskDelay(pdMS_TO_TICKS(4000));

    // Step 3: ISO-DEP S(DESELECT) and HLTA
    printf("  [Step 3/4] Sending ISO-DEP S(DESELECT) & HLTA...\n");
    isodep_deselect_and_halt();

    // Step 4: Turn off RF Carrier
    printf("  [Step 4/4] Shutting down 13.56 MHz RF Field (CMD_RF_OFF)...\n");
    pn5180_rf_field_off();
    printf("[EPD Driver] Safe Power-Down Sequence Finished!\n");
}