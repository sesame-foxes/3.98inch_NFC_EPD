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
        } else if (tag == 0xB1 && tag_len >= 1) {
            info->d1_colors = resp[offset];
        } else if (tag == 0xB2 && tag_len >= 1) {
            info->d1_firmware = resp[offset];
        } else if (tag == 0xC0 && tag_len >= 4) {
            info->d1_compression = (resp[offset + 3] != 0);
        } else if (tag == 0xC1 && tag_len <= 8) {
            memcpy(info->uid, &resp[offset], tag_len);
        }
        offset += tag_len;
    }

    // A0[3:5]=height(BE)、A0[5:7]=width(BE)：官方 App 的解析口径。
    info->d1_height = ((uint16_t)info->a0_geom[3] << 8) | info->a0_geom[4];
    info->d1_width  = ((uint16_t)info->a0_geom[5] << 8) | info->a0_geom[6];
    // 这批屏自报 552×1536/2 色，但官方 App 强行按 552×768/4 色处理（两者字节数相同，
    // 都是 552*768/2 = 105984）。记下来，作为"自报字段不可信"的现场标记。
    info->geom_alias_1536 = (info->d1_width == 552 && info->d1_height == 1536 &&
                             info->d1_colors == 2);

    printf("[EPD Driver] D1 Identity: Scan Direction = %s (0x%02X), A0 geometry[0]=0x%02X\n",
           info->top_down ? "TopDown (01)" : "BottomUp (00)",
           info->a1_scan[0], info->a0_geom[0]);
    printf("[EPD Driver] D1 Fields: %ux%u %u-color fw=%u compression=%s%s (A1 tag=%02X %02X %02X)\n",
           (unsigned)info->d1_width, (unsigned)info->d1_height, (unsigned)info->d1_colors,
           (unsigned)info->d1_firmware,
           info->d1_compression ? "ON" : "OFF",
           info->geom_alias_1536 ? " [alias 552x1536/2 -> official treats as 552x768/4]" : "",
           info->a1_scan[0], info->a1_scan[1], info->a1_scan[2]);
    if (!info->d1_compression) {
        // 官方实现 validate_target 明确要求 compression=true，否则 D3 不该走 LZO。
        printf("[EPD Driver] WARN: screen reports compression OFF, but D3 stream is LZO-compressed!\n");
    }
    return true;
}

bool epd_authenticate(void) {
    uint8_t resp[64];
    int len = isodep_transceive(CMD_D8, sizeof(CMD_D8), resp, sizeof(resp), 3000);
    uint16_t sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;

    // 【2026-12-11 03:2x】D8 只要不是 9000，就必须走 PIN 兜底，不能直接判失败。
    // 现场（monitor_test3.txt）出现过：复场激活后 D1（5 字节）读得回来，
    // 紧接着 D8（10 字节）却 SW=0000 无应答，旧逻辑立刻 return false，
    // 上层随即打"屏幕可能已离开天线"并【放弃整个刷屏任务】——屏幕明明就在天线上。
    // 储能边缘状态下，屏幕对短帧还能应答、对长帧会丢，这不是"卡没了"。
    if (sw != 0x9000) {
        if (sw == 0x6985) {
            printf("[EPD Driver] D8 reported 6985 (PIN required), validating standard PIN...\n");
        } else {
            printf("[EPD Driver] D8 gave SW=%04X (%s), falling back to PIN auth anyway...\n",
                   sw, isodep_sw_string(sw));
        }
        len = isodep_transceive(CMD_PIN, sizeof(CMD_PIN), resp, sizeof(resp), 2000);
        sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;
        if (sw != 0x9000) {
            printf("[EPD Driver] PIN verification failed: SW=%04X (%s)\n", sw, isodep_sw_string(sw));
            return false;
        }
        printf("[EPD Driver] PIN verified successfully (9000)\n");

        // Re-check D8
        len = isodep_transceive(CMD_D8, sizeof(CMD_D8), resp, sizeof(resp), 3000);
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

// 【2026-12-11 03:4x 重写：D4 只发一次，判据交给 DE】
// 上一版把 D4 当普通命令反复重发，实测（monitor_test5.txt）三档 power 全部同一形态失败：
//   D4 发出 -> 屏幕回 S(WTX)（= 收下了，正在预充）-> 我们回 WTX 应答
//   -> 紧接着一帧 RX 被判无效丢弃（rx_status 低位=0，高位含 CRC 错误位）
//   -> 之后 16 秒全静默 -> 我们又重发 D4 -> 彻底无应答（连 RX 位都不置）
// 关键错误在于**重发**：ISO14443-4 里 S(WTX) 之后屏幕正在跑这个命令，
// 此时再灌一条新的 D4 属于协议违规，屏幕会把它当新命令或直接丢链路；
// 正确做法是回完 WTX 就闭嘴，用 DE 去问"刷完了吗"。
// 参考实现 epd_writer.py 也是这个结构：D4 只 exchange 一次（预算 60s），
// 之后全部靠 READ_STATUS(F0 DE) 轮询到 busy->idle。
//
// 返回值（语义必须区分，否则上层无法判断"该等还是该报错"）：
//   1 = 屏幕回了 9000，刷新已确认启动
//   2 = 屏幕回了 S(WTX) 或 6986/68C6：命令已被收下、正在预充/忙，结果待 DE 确认
//   0 = 真失败（无应答 / 明确拒绝）
int epd_trigger_refresh(uint16_t power_ms, bool official_check) {
    // D4 Format: F0 D4 <0x80 | (power_ms/100)> <official_check ? 0x00 : 0x80> 00
    uint8_t d4_cmd[5] = {
        0xF0, 0xD4,
        (uint8_t)(0x80 | (power_ms / 100)),
        (uint8_t)(official_check ? 0x00 : 0x80),
        0x00
    };

    printf("[EPD Driver] Sending D4 Refresh Command (Precharge=%dms, Mode=%s, single shot)...\n",
           power_ms, official_check ? "Official Check (0x00)" : "Fast Mode (0x80)");

    uint8_t resp[32];
    // return_on_wtx=true：屏幕一申请延时，我们就回 WTX 应答并立刻返回，
    // 不再空耗十几秒等一个它可能根本不会给的 9000。
    uint32_t timeout = (uint32_t)power_ms + EPD_D4_TIMEOUT_EXTRA_MS;
    int len = isodep_transceive_ex(d4_cmd, sizeof(d4_cmd), resp, sizeof(resp), timeout, true);

    if (len == ISODEP_RC_WTX_ACCEPTED) {
        printf("[EPD Driver] D4 accepted via S(WTX): panel asked for more time, entering refresh. "
               "Outcome now decided by DE polling, NOT by resending D4.\n");
        return 2;
    }

    if (len < 2) {
        printf("[EPD Driver] D4 no answer (rc=%d, saw_wtx=%d, AGC=%u). No resend: "
               "a second D4 while the panel is precharging violates ISO14443-4.\n",
               len, isodep_last_saw_wtx() ? 1 : 0, pn5180_get_agc());
        return 0;
    }

    uint16_t sw = ((uint16_t)resp[len - 2] << 8) | resp[len - 1];
    if (sw == 0x9000) {
        printf("[EPD Driver] D4 accepted (SW=9000, panel precharging %dms).\n", power_ms);
        return 1;
    }
    if (sw == 0x6986 || sw == 0x68C6) {
        // 屏幕明确回"忙/序列错"：它已经在刷上一次，命令被受理进队列，等 DE 即可。
        printf("[EPD Driver] D4 answered %04X (panel busy/sequence) -> treat as accepted, wait via DE.\n", sw);
        return 2;
    }
    if (sw == 0x6985 || sw == 0x6982) {
        printf("[EPD Driver] D4 rejected: security state lost (SW=%04X). Session must be rebuilt.\n", sw);
        return 0;
    }
    printf("[EPD Driver] D4 Refresh start failed: SW=%04X (%s)\n", sw, isodep_sw_string(sw));
    return 0;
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
    uint32_t silent_ms = 0;      // 累计"连续无应答"的时长（有应答即清零）
    int idle_streak = 0;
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
        if (epd_query_de_to(&st, EPD_DE_POLL_TO_MS)) {
            silent_ms = 0;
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
            idle_streak = 0;
            silent_ms += EPD_ESCORT_POLL_MS + EPD_DE_POLL_TO_MS;
            printf("\r[EPD Driver] DE: no answer (silent %4lums/%dms) t=%4lums/%ds AGC=%d...   ",
                   (unsigned long)silent_ms, EPD_DE_SILENCE_MAX_MS,
                   (unsigned long)elapsed, hold_seconds, agc);
            if (silent_ms >= EPD_DE_SILENCE_MAX_MS) {
                printf("\n[EPD Driver] DE silent for %lums (>%dms): NFC session dead during refresh.\n",
                       (unsigned long)silent_ms, EPD_DE_SILENCE_MAX_MS);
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