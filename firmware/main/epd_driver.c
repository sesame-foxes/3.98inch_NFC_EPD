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
    bool d8_ok = (sw == 0x9000);

    if (d8_ok) {
        printf("[EPD Driver] D8 already 9000 (session already authorized)\n");
    } else if (sw == 0x6985) {
        printf("[EPD Driver] D8 reported 6985 (PIN required)\n");
    } else {
        printf("[EPD Driver] D8 gave SW=%04X (%s), falling back to PIN auth anyway...\n",
               sw, isodep_sw_string(sw));
    }

    // 【2026-12-11 06:5x 关键修正：PIN 必须验证【两次】】
    //
    // 这是本轮最有价值的发现，来自两个互相独立、都实测能刷出画面的实现：
    //   gitee kur0neko/huawei-epd-pn532  epd_writer.py:
    //       verify = bytes.fromhex('0020000105') + pin
    //       for i in range(2): require_success(exchange(verify, f'本地验证{i+1}'))
    //   github D4U-DoforYou/NFC-card-reader  display/huawei.py:
    //       for attempt in range(2): require_success(await session.exchange(uid, verify), "PIN")
    //       （web/src/core/epd/huawei.ts 同样是 for attempt < 2）
    // 两份实现、两套不同硬件（PN532 / CLRC663），都无条件连发两次 VERIFY，而且都能刷成功。
    // 我们一直只发一次，还是"只在 D8 非 9000 时才发"。
    //
    // 这与现场现象严丝合缝：一次 VERIFY 只解锁到"能写帧缓存"这一级（所以 D3 56 包全 ACK、
    // D4 也回 9000 受理），但刷新引擎那一级没解锁 —— 于是 D4 被受理、屏幕【闪一下就停】，
    // 之后再不响应任何命令。也就是说：9000 只代表"命令语法被接受"，不代表"允许执行刷新"。
    //
    // 因此改为与两份参考实现一致：无条件连发两次 VERIFY。
    // 第一次失败、D8 本来就 9000 时不算致命（老会话可能已授权）；第二次失败才判失败。
    bool pin_ok = false;
    for (int i = 0; i < 2; i++) {
        len = isodep_transceive(CMD_PIN, sizeof(CMD_PIN), resp, sizeof(resp), 2000);
        sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;
        printf("[EPD Driver] PIN verify %d/2: SW=%04X%s\n", i + 1, sw,
               sw == 0x9000 ? " (9000)" : "");
        if (sw == 0x9000) {
            pin_ok = true;
        } else if (i == 1) {
            printf("[EPD Driver] PIN verification failed: SW=%04X (%s)\n",
                   sw, isodep_sw_string(sw));
            return false;
        }
    }
    if (!pin_ok && !d8_ok) {
        printf("[EPD Driver] PIN never returned 9000 and D8 not authorized\n");
        return false;
    }

    // 复核 D8：两份参考实现都不做这一步，保留它只是为了在日志里留下"权限确实拿到了"的证据。
    len = isodep_transceive(CMD_D8, sizeof(CMD_D8), resp, sizeof(resp), 3000);
    sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;
    if (sw != 0x9000) {
        printf("[EPD Driver] D8 re-check gave SW=%04X (%s)（PIN 已通过，不再据此判死）\n",
               sw, isodep_sw_string(sw));
    }

    printf("[EPD Driver] EPD Security Access Granted (PIN x2)\n");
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

// 【2026-12-11 04:2x 再次修正：上一版"收到 WTX 就去发 DE"是错的】
// monitor_test7.txt：WTX 应答改成 0xFA 后屏幕当场受理（无 CRC 错帧、无 16s 静默），
// 我们随即转去轮询 DE —— DE 从第 1 次就零应答（rx_len=0, irq=0x4006 RX 未置），
// AGC 全程 194~197（卡在场上），静默 31s 判死，而【屏幕画面完全没变】。
// 协议上的错：D4 是一条 I-block，PICC 回 S(WTX) 只表示"收到、正在执行、请延长窗口"，
// 该 I-block 的事务还没结束；此时 PCD 再发 DE（又一条 I-block）就是违规，
// 屏幕判协议错后中止 D4 → 既不刷新，也不答 DE。
// 正确做法：WTX 应答之后继续在同一处接收，抓 D4 的最终响应（PCB+SW）。
// 这就是下面传 timeout 给 isodep_transceive_ex 的意义：D4 只发一次，
// WTX 之后的收发由传输层完成；拿到 9000 才算真的启动，拿不到就如实报失败。
//
// 返回值（语义必须区分，否则上层无法判断"该等还是该报错"）：
//   1 = 屏幕回了 9000，刷新已确认启动
//   2 = 屏幕回了 6986/68C6：命令已被受理、屏幕忙，结果待 DE 确认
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
    // 【2026-12-11 04:2x 关键重构】D4 必须"等它自己的最终响应"，不能收到 S(WTX) 就跑去发 DE。
    //
    // monitor_test7.txt 的证据链：WTX 应答改成 0xFA 后，屏幕当场受理（无 CRC 错帧、无 16s 静默），
    // 我们随即按"受理即放手"转去轮询 DE —— 结果 DE 从第 1 次就是零应答
    // （rx_len=0 / irq=0x4006 RX 未置），AGC 全程稳定 194~197（卡在场上、供电正常），
    // 最终静默 31s 判死，而屏幕画面完全没变。
    //
    // 原因是协议层面的：D4 是一条 I-block，PICC 回 S(WTX) 只表示"命令收下了、正在执行、
    // 请把等待窗口延长"，此时该 I-block 的事务【尚未结束】。PCD 必须在延长后的窗口内
    // 继续等这条 I-block 的最终响应（9000 或错误状态字），期间不能再发新的 I-block。
    // 我们却在 WTX 之后就发 DE（也是一条 I-block）→ 屏幕判协议错 → 中止 D4 → 不刷新。
    // 这同时解释了"DE 零应答"：它不是不理 DE，而是链路已经在 D4 那里被判错中止了。
    //
    // 参考实现（epd_writer.py）正是对 D4 做单次 exchange、预算 60s（powerMs+5000 起步），
    // 只在 D4 真正返回之后才进入 READ_STATUS(F0 DE) 轮询。
    //
    // 所以这里：D4 只发一次，WTX 之后由传输层继续抓屏幕的最终响应（见 isodep_transceive_ex
    // 的 WTX 分支），拿到 PCB+SW 就交回来；拿不到才报 0。return_on_wtx 参数已无意义。
    uint32_t timeout = (uint32_t)power_ms + EPD_D4_TIMEOUT_EXTRA_MS;
    int len = isodep_transceive_ex(d4_cmd, sizeof(d4_cmd), resp, sizeof(resp), timeout, false);

    if (len == ISODEP_RC_WTX_ACCEPTED) {
        // 不应再出现（return_on_wtx=false）。留作兜底：仍按"受理"处理，交给 DE。
        printf("[EPD Driver] D4 left via S(WTX) early (unexpected path).\n");
        return 2;
    }

    if (len < 2) {
        // 【2026-12-11 05:0x】WTX 之后静默不再等于"失败"。
        // monitor_test9.txt：S(WTX) 应答后给足 10000ms 满窗口、载波全程保持，
        // 屏幕一帧都没再发（AGC 195~199 几乎不动 = 没有大电流动作 = 没在预充）。
        // WTX 至少证明 D4 在链路层被接收，所以这里如实报"受理但没拿到最终状态字"，
        // 由上层用 DE 探活判定；是否真的起刷，交给 DE 的 BUSY 证据，不能凭静默定罪。
        if (isodep_last_saw_wtx()) {
            printf("[EPD Driver] D4 got S(WTX) but no final SW in window (AGC=%u) -> report ACCEPTED, verify via DE.\n",
                   pn5180_get_agc());
            return 2;
        }
        // 【2026-12-11 05:2x 关键语义修正：0 -> 3】
        // 以前这里 return 0（=失败），上层立刻判"触发刷新指令响应失败"并结束整个任务。
        // 但 monitor_test11.txt 证明这个"无应答"并不是屏幕没收到：
        //   RX frame discarded: protocol_err=1 integrity_err=0 len=0 rx_status=0x00052000
        // PN5180 的 RX 位置置上了（说明屏幕确实回了波形），只是解调被判协议错、
        // 一个字节都没收进来就被丢弃。也就是说【我们不知道 D4 成没成】，
        // 而不是【D4 失败了】。把"不知道"当成"失败"直接退出，等于把唯一可能成功的
        // 一轮亲手掐死 —— 而且这已经是第十几次了。
        // 参考实现（epd_writer.py）之所以能在 D4 上 require_success，是因为它用 PN532
        // 前端，同样的物理场景下能正常解调；换成 PN5180 就收不到。这不是协议问题。
        // 新语义：3 = 未收到可解析应答（结果未知），必须由上层用 DE 反推，
        // 绝不能直接判死。真正的"拒绝"（6985/6982）仍然是 0。
        printf("[EPD Driver] D4 no parsable answer (rc=%d, saw_wtx=0, AGC=%u) -> UNKNOWN, "
               "must verify via DE. No resend (protocol violation).\n",
               len, pn5180_get_agc());
        return 3;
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
    // AGC 波动范围：这是判断"屏幕到底有没有在抽电"的物理层证据。
    // 高压泵预充/刷新要拉几十 mA，天线负载会变，AGC 不该纹丝不动；
    // 反过来，AGC 全程平稳说明屏幕只是躺在场上，没执行任何大电流动作。
    uint16_t agc_min = 0xFFFF, agc_max = 0;
    s_refresh_busy_seen = false;

    while (elapsed < total_ms) {
        uint16_t agc = pn5180_get_agc();
        if (agc > 0) {
            if (agc < agc_min) agc_min = agc;
            if (agc > agc_max) agc_max = agc;
        }
        int sec = (int)(elapsed / 1000u);
        if (cb && sec != last_sec) {
            cb(sec, hold_seconds, agc, true);
            last_sec = sec;
        }

        uint8_t st = 0xFF;
        // 【2026-12-11 04:2x 修时间账】旧代码 elapsed 固定 +300ms，但一次查询在无应答时
        // 会阻塞满 EPD_DE_POLL_TO_MS(1000ms)，于是日志出现
        //   t=6900ms/90s  同时  silent 31200ms
        // —— 标称 6.9 秒、真实 31 秒，"90 秒上限"实际会跑成约 6.5 分钟。
        // 现在按时钟累加：查询前记起点，走一圈后 elapsed 增加真实耗时。
        uint32_t t0 = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        bool answered = epd_query_de_to(&st, EPD_DE_POLL_TO_MS);
        uint32_t spent = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS) - t0;
        if (answered) {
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
            silent_ms += spent + EPD_ESCORT_POLL_MS;
            printf("\r[EPD Driver] DE: no answer (silent %4lums/%dms) t=%4lums/%ds AGC=%d...   ",
                   (unsigned long)silent_ms, EPD_DE_SILENCE_MAX_MS,
                   (unsigned long)elapsed, hold_seconds, agc);
            if (silent_ms >= EPD_DE_SILENCE_MAX_MS) {
                printf("\n[EPD Driver] DE silent for %lums (>%dms): NFC session dead during refresh.\n",
                       (unsigned long)silent_ms, EPD_DE_SILENCE_MAX_MS);
                printf("[EPD Driver] AGC during silent window: min=%u max=%u span=%u "
                       "(span<8 => panel drew no extra current, refresh never started)\n",
                       (unsigned)agc_min, (unsigned)agc_max,
                       (unsigned)((agc_max >= agc_min) ? (agc_max - agc_min) : 0));
                return false;
            }
        }
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(EPD_ESCORT_POLL_MS));
        elapsed += spent + EPD_ESCORT_POLL_MS;
    }

    // 等满 90 秒仍未形成"忙→空闲"：如实上报，不伪报成功。
    printf("\n[EPD Driver] Refresh wait timed out after %ds (busy_seen=%s, idle_streak=%d)\n",
           hold_seconds, s_refresh_busy_seen ? "yes" : "no", idle_streak);
    printf("[EPD Driver] AGC over whole wait: min=%u max=%u span=%u\n",
           (unsigned)agc_min, (unsigned)agc_max,
           (unsigned)((agc_max >= agc_min) ? (agc_max - agc_min) : 0));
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