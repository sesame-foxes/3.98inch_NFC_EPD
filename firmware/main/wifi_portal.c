#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "esp_system.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"      // esp_ip4addr_ntoa / esp_netif_create_default_wifi_sta
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "epd_protocol.h"
#include "pn5180_hal.h"
#include "iso14443_isodep.h"
#include "epd_studio_html.h"
#include "wifi_portal.h"

static const char *TAG = "wifi_portal";

// HTTP & DNS Server Handles
static httpd_handle_t s_http_server = NULL;
static TaskHandle_t s_dns_task_handle = NULL;
static int s_dns_socket = -1;

// Dynamic refresh state
static bool s_refresh_busy = false;
static bool s_refresh_done = false;
static bool s_refresh_error = false;
static int s_progress_percent = 0;
static char s_status_msg[128] = "等待图片上传";

// 【2026-12-12 23:4x】强制停止（用户点"强行停止"按钮）
//
// 为什么需要固件侧标志，而不是前端不理了事：
//   httpd 与刷屏任务是两条独立的任务。前端放弃轮询，板子上的 nfc_refresh_worker_task
//   照样会把 34 秒保场走完、还要再花 4.5 秒做安全泄放，这期间 /upload_photo 一律被
//   s_refresh_busy 挡回 —— 用户"不想等了、想立刻重试"这个诉求在前端是做不到的，
//   只有让板子自己中断才行。
//
// 语义：
//   s_refresh_abort_req  置位 = 请 worker 在下一个可中断点退出（由 HTTP 端点写、worker 读）
//   s_refresh_aborted    置位 = worker 已确实退出，且已关场泄放完毕（供前端区分"停止"与"失败"）
//
// 可中断点只放在等待/间隙处，不放在 isodep_transceive 内部：一次 transceive 最长 5s
// （D4 的 S(WTX) 链最长约 7.5s），这一段是原子的，无法半途打断。所以停止的实际延迟
// 是"当前这个阻塞调用结束 + ≤100ms"，最坏约 7.5 秒，正常传图阶段 <0.5 秒。
static volatile bool s_refresh_abort_req = false;
static volatile bool s_refresh_aborted = false;

// Pure RAM packet stream buffer (112 KB static DRAM buffer, zero Flash erase/wear)
#define EPD_RAM_MAX_LEN     (112 * 1024)
static uint8_t s_epd_ram_buf[EPD_RAM_MAX_LEN];
static int s_packet_count = 0;
static int s_total_wire_bytes = 0;

/* ----------------- DNS 劫持 (Captive Portal) ----------------- */
static void dns_server_task(void *pvParameters)
{
    struct sockaddr_in server_addr;
    uint8_t rx_buffer[256];

    s_dns_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_dns_socket < 0) {
        ESP_LOGE(TAG, "Unable to create DNS socket: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }

    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port = htons(53);

    if (bind(s_dns_socket, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "DNS socket bind failed: errno %d", errno);
        close(s_dns_socket);
        s_dns_socket = -1;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "DNS Captive Portal Server listening on port 53");

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int len = recvfrom(s_dns_socket, rx_buffer, sizeof(rx_buffer), 0,
                           (struct sockaddr *)&client_addr, &client_len);
        if (len < 12 || len > 240) continue;

        // 构造 DNS 应答，将所有域名解析劫持到 192.168.4.1
        rx_buffer[2] |= 0x80; // QR=1 (Response)
        rx_buffer[3] |= 0x80; // RA=1
        rx_buffer[7] = 1;    // ANCOUNT = 1

        int idx = 12;
        while (idx < len && rx_buffer[idx] != 0) {
            idx += rx_buffer[idx] + 1;
        }
        idx += 5; // 跳过 0x00, QTYPE(2), QCLASS(2)

        if (idx + 16 <= (int)sizeof(rx_buffer)) {
            // Answer RRs
            rx_buffer[idx++] = 0xc0; // Name pointer
            rx_buffer[idx++] = 0x0c;
            rx_buffer[idx++] = 0x00; // Type A
            rx_buffer[idx++] = 0x01;
            rx_buffer[idx++] = 0x00; // Class IN
            rx_buffer[idx++] = 0x01;
            rx_buffer[idx++] = 0x00; // TTL: 60s
            rx_buffer[idx++] = 0x00;
            rx_buffer[idx++] = 0x00;
            rx_buffer[idx++] = 0x3c;
            rx_buffer[idx++] = 0x00; // Data length: 4
            rx_buffer[idx++] = 0x04;
            rx_buffer[idx++] = 192;  // 192.168.4.1
            rx_buffer[idx++] = 168;
            rx_buffer[idx++] = 4;
            rx_buffer[idx++] = 1;

            sendto(s_dns_socket, rx_buffer, idx, 0, (struct sockaddr *)&client_addr, client_len);
        }
    }
}

static void on_escort_progress(int current_sec, int total_sec, uint16_t agc, bool settling)
{
    int pct = 86 + (current_sec * 12) / (total_sec > 0 ? total_sec : EPD_ESCORT_HOLD_SECONDS);
    if (pct > 98) pct = 98;
    s_progress_percent = pct;
    // 刷新阶段改为持续 DE 轮询，已没有"纯载波静默"子阶段，两种文案合并为一条。
    snprintf(s_status_msg, sizeof(s_status_msg),
             "高压刷新中，正在轮询屏幕忙状态确认完成: %d/%d 秒 (AGC=%u)...",
             current_sec, total_sec, agc);
}

/* ----------------- NFC 会话管理（寻卡 / RATS / 身份 / PIN / 失步重建） ----------------- */
// 【超时必须给足 2026-12-11 02:0x 修正】
// 权威实现 PanelProtocol.java 对每个 D3 包的应答超时是 5000ms，且全程不做重发。
// 原因：每个分包（isLast=1，即"块末包"）到达后，屏幕要做一整块 2000 字节的
// LZO 解压 + 帧缓存写入，期间射频前端基本不响应。monitor_log8 实证：56 个包
// 恰好对应 56 个 2000 字节块（高度可压缩图，每块压成 ~150 字节，sub 恒为 0），
// 也就是【每一个包都是块末包】。我们把超时压到 1500ms 后，屏幕还没来得及
// 提交完就被判定"无应答"，随后连带重发/重建会话把它彻底推入沉默。
// 【2026-12-11 05:2x 反向修正：3000/5000 -> 800/1000】
// 上面"权威实现 5000ms"的推论被本工程自己的实测推翻了。monitor_test10.txt 统计了
// 全部 56 个块末包的应答耗时：avg=54ms、max=67ms，连同解压+帧缓存写入一起算在内。
// 也就是屏幕处理一块只要约 60 毫秒，5000ms 是它实际耗时的 75 倍，纯属空等。
//
// 代价是灾难性的：一旦失步，一次 isodep_transceive 内部会重发 1 次，就是 2×5000=10.3s，
// 外层再按 attempt 重来，实测单个失败包吃掉 5326+10285 ≈ 15.6 秒，test10 里共 3 次 ≈ 47s。
// 这 47 秒没有换来任何一次成功（两次都是彻底静默，重发根本不可能改变结果）。
//
// 新值：普通包 800ms（10× 实测 max，且 > ATS 的 FWT=309ms 两倍以上），
//       块末包 1000ms（留出解压抖动的余量）。
#define EPD_PKT_TIMEOUT_MS        800
#define EPD_PKT_TIMEOUT_LAST_MS   1000
// 包级尝试：传输层内部已做同块号重发，这里 3 轮足够；超时一次就是 5s，
// 再多轮只是把"屏幕正在提交"拖成"屏幕彻底失步"。
// 【2026-12-11 03:0x】由 2 提到 3：删掉 DE 探活后，重发本身就是唯一的探活手段，
// 多给一轮可以在"屏幕只是慢"的情况下保住会话，不必重建（重建要重传整块）。
// 【2026-12-11 05:2x】3 -> 2：配合下方"首次无应答立刻重建"，第 2 次尝试几乎不会被用到，
// 保留它是为了覆盖"屏幕偶发漏答一帧但链路还活着"这种真正值得重发的场景。
#define EPD_PKT_ATTEMPTS          2
// 重发前的纯载波间隔：屏幕忙时不连发，避免把半接收的帧塞进它正在提交的窗口
#define EPD_PKT_RETRY_GAP_MS      100
// 【2026-12-11 21:5x】失步后先做 RATS 链路重协商，再重发当前包。
// 参考实现（D4U web/src/core/rf/isoDep.ts:384 resync）在单包失败后就是
// 「重发 RATS 把块号归零 → 立刻重传当前包」，不重读 D1、不重发 PIN。
// 这里给一个比纯载波重发略长的间隔，让屏幕从"丢帧"状态回到能应答的节点。
#define EPD_RESYNC_GAP_MS         150
// 总开关：置 0 即回到"首次无应答直接重建"的旧行为（对照实验用）。
// 打开后每次失步多用 1 帧 RATS + 150ms，换来"链路抖动但卡还活着"时省掉 D1+PIN。
#define EPD_ENABLE_RATS_RESYNC    1
#define EPD_PKT_BLOCKHEAD_RETRY_GAP_MS 300
// 6 -> 8：允许"自适应块间隙 400→800→1200"这三级收敛各失败一次还有余量
// 断点续传模式下需要更多轮：实测单次会话续航 16~30 包，56 包约需 2~4 个会话，
// 留 15 次余量（每多轮成本仅 3.8s 重建 + 3s 预充）。
// 【2026-12-11 03:2x】15 -> 40：A0 在现场出现过"单次会话只撑 6~7 包"（monitor_test3.txt），
// 56 包按 6 包/轮要 9~10 轮，15 次余量太险；40 轮的代价上限也只是几分钟，但能保证走完。
#define EPD_MAX_SESSION_RECOVER   40
#define EPD_RECOVER_POLL_TRIES    20

static bool nfc_poll_card(uint8_t *uid, uint8_t *sak, int max_polls)
{
    pn5180_rf_field_on();
    vTaskDelay(pdMS_TO_TICKS(150));

    for (int i = 0; i < max_polls; i++) {
        if (iso14443a_poll_and_activate(uid, sak)) {
            printf("[NFC Poll] 第 %d 次探卡成功 AGC=%u\n", i + 1, pn5180_get_agc());
            return true;
        }
        // 【2026-12-11 04:1x】寻卡失败必须可见：否则 60 次静默失败时分不清
        // "SPI 挂"、"RF 场没开"、"卡不答话"三种完全不同的故障。
        // stage: 1=RF配置/寄存器 2=0x7A/0x52 无 ATQA 3=防冲突无应答 4=SELECT 无 SAK
        if (i < 3 || (i % 10) == 9) {
            printf("[NFC Poll] 第 %d 次未探到 (stage=%d, AGC=%u)\n",
                   i + 1, iso14443a_last_fail_stage(), pn5180_get_agc());
        }
        // 关场复位：50ms -> 800ms。
        // 无源屏的储能电容要支撑整幅刷新，容量不小，50ms 根本放不完电；
        // 卡片若停在 ACTIVE/执行态（例如上一轮收下 D4 后被不合规应答打断），
        // 短关场不会让它复位，0x7A 就永远不答 —— 表现为"换了三块屏都寻不到卡"。
        if (i % 6 == 5) {
            pn5180_rf_field_off();
            vTaskDelay(pdMS_TO_TICKS(800));
            pn5180_rf_field_on();
            vTaskDelay(pdMS_TO_TICKS(150));
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    return false;
}

// RATS + D1 身份 + D8/PIN 认证。任何一步失败都视为"会话未建立"。
static bool nfc_session_open(epd_panel_info_t *info)
{
    uint8_t ats[32];
    int ats_len = 0;

    // RATS 重试：屏幕掉电重启完成瞬间常常漏接第一帧 RATS，
    // 单次失败就判定"屏已离开天线"过于武断，给 3 次机会。
    bool rats_ok = false;
    for (int i = 0; i < 3 && !rats_ok; i++) {
        if (i > 0) {
            printf("[NFC Session] RATS 无应答，重试 %d/3...\n", i + 1);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        rats_ok = isodep_rats(ats, &ats_len);
    }
    if (!rats_ok) {
        printf("[NFC Session] RATS 握手失败！\n");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(30));

    if (!epd_read_identity(info)) {
        printf("[NFC Session] D1 读取屏幕参数失败！\n");
        return false;
    }
    if (!epd_authenticate()) {
        printf("[NFC Session] D8/PIN 认证失败！\n");
        return false;
    }
    return true;
}

// 会话失步（屏幕丢应答 / 回 6986 / 内部复位）后的重建：
// 销毁 ISO-DEP 会话 → 断场复场 → 重新寻卡 → 重新 RATS/D1/D8。
static bool nfc_session_recover(epd_panel_info_t *info, int idx)
{
    printf("\n[NFC Recover] 会话失步，正在销毁旧 ISO-DEP 会话并重新激活 (%d/%d)...\n",
           idx, EPD_MAX_SESSION_RECOVER);

    isodep_deselect_and_halt();
    pn5180_rf_field_off();
    // 300 -> 800ms：monitor_log10 第三次失败后连寻卡都失败（卡已近乎无电），
    // 说明"断场 300ms"这个窗口不足以让它退出低压锁死状态。
    vTaskDelay(pdMS_TO_TICKS(800));

    uint8_t uid[4] = {0};
    uint8_t sak = 0;
    if (!nfc_poll_card(uid, &sak, EPD_RECOVER_POLL_TRIES)) {
        printf("[NFC Recover] 重新寻卡失败：屏幕可能已离开天线。\n");
        return false;
    }
    printf("  [Recover] 重新识别成功 UID %02X %02X %02X %02X (AGC=%u)，纯载波预充 3000ms...\n",
           uid[0], uid[1], uid[2], uid[3], pn5180_get_agc());
    // 800 -> 3000ms：若失步根因是欠压，卡内电容此刻一定是空的。
    // monitor_log8/9/10 三轮失败点分别呈 33→24→7、16→15→20、23→12→3 的递减，
    // 是典型的"越救越虚"：每次重连前的充电量不足以支撑下一轮连续写入。
    vTaskDelay(pdMS_TO_TICKS(3000));

    return nfc_session_open(info);
}

/* ----------------- 续传断点回退：必须落在块首 -----------------
 * 【2026-12-11 对照 huawei-epd-pn532】官方实现对 D3 是"一次会话从头传到底"，
 * 任何失步就整任务失败，从不中途续传——因为 PICC 侧的解压/块汇编器状态
 * 在会话重建（RATS）后已经清零。本工程为了绕过"单次会话只撑 12~16 包"的储能上限
 * 必须续传，那么续传点只能落在【块首 sub=0】：落在块中间的 sub=k 会让屏幕从块首开始
 * 等数据，收到标着 sub=k 的分包只会报 6995（序列错）或把一块写残。
 * 返回 true 表示发生了回退。
 */
static bool resume_rewind_to_block_start(int *pkt_index, int *ram_off)
{
    if (*ram_off + 7 > s_total_wire_bytes) return false;
    uint8_t want_block = s_epd_ram_buf[*ram_off + 5];
    uint8_t want_sub   = s_epd_ram_buf[*ram_off + 6];
    if (want_sub == 0) return false;   // 已经在块首，无需回退

    int off = 0, idx = 0;
    while (idx < s_packet_count && off + 7 <= s_total_wire_bytes) {
        if (s_epd_ram_buf[off + 5] == want_block && s_epd_ram_buf[off + 6] == 0) {
            printf("[NFC Resume] 续传点 blk=%u sub=%u 不在块首，回退到第 %d/%d 分包（blk=%u sub=0）\n",
                   want_block, want_sub, idx + 1, s_packet_count, want_block);
            *pkt_index = idx;
            *ram_off = off;
            return true;
        }
        off += 5 + s_epd_ram_buf[off + 4];
        idx++;
    }
    return false;
}

/* ----------------- NFC 物理电泳单次刷屏后台任务 (纯 RAM 内存零拷贝直传) -----------------
 * 任务优先级用 22（不是 5）：
 * ESP32-C3 是单核，WiFi 协议栈任务 prio=23，HTTP/DNS 任务 prio=5。
 * 刷屏期间手机一直连着 SoftAP，会周期性请求 /generate_204 做联网检测；
 * 只要 HTTP 任务抢到 CPU，PN5180 的 NSS 低电平窗口就会被拉长，命令帧边界错乱，
 * 表现为 RX frame discarded（rx_status 高位报错、长度 0）→ 屏幕复位 → 整幅重传。
 * 22 低于 WiFi（保证 beacon/连接不丢），但远高于 HTTP/DNS，杜绝探测请求插进 SPI 时序。
 */
/* ------------------- 刷屏流程的可中断等待 -------------------
 *
 * 背景：一次完整刷屏的等待被切成很多段（冷复位 800ms、预充 2s、每包 500ms 间隙、
 * 回血 1.5s、D4 后 4s 载波、保场 34s、最后 4s 泄放），加起来 60~80 秒。用户在看到
 * "只闪了一下 / 明显不对"时想立刻重来，只能干等。
 *
 * 做法：把这些长等待全部换成 refresh_wait_ms()，按 100ms 切片检查停止请求。
 * 100ms 是权衡：再小只是白唤醒 CPU（对 34s 的保场毫无意义），再大则停止响应变钝。
 * 唯一的硬延迟来自阻塞中的 isodep_transceive，见 s_refresh_abort_req 的注释。
 */
static bool refresh_wait_ms(uint32_t ms)
{
    while (ms > 0) {
        if (s_refresh_abort_req) return false;
        uint32_t step = (ms > 100) ? 100 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
    }
    return !s_refresh_abort_req;
}

// 强制停止的唯一收口。分成两种收尾，因为"D4 之前"和"D4 之后"的物理状态完全不同：
//
//   D4 之前（冷复位/预充/传图/回血）：屏幕还没收到刷新命令，电泳没启动，±15V 也
//     没上电。此时【唯一正确的动作是立刻关场】—— 一帧都不发。绝对不能像正常收尾
//     那样发 DE：本项目实测 DE 在传图阶段是非法命令（见 Stage 4 块间隙那段注释），
//     插进 D3 序列里会被屏幕当新指令解析，最坏情况是它拿一份残缺的帧缓存起一次
//     刷新 —— 那就等于"停止"反而触发了一次半幅刷新。关场让屏幕自己掉电复位，
//     下一轮 Stage 0 冷复位从干净状态开始，这才是干净的停止。
//     副作用：几乎没有延迟，点下去不到 100ms 场就断了。
//
//   D4 之后（探活/保场/DE 轮询）：屏幕已受理、电泳在跑、电荷泵上了 ±15V。
//     这时不能直接断电 —— 必须走 epd_safe_shutdown() 的 4 秒载波把高压泄到 0V
//     再关场，否则屏上残留电荷会让画面卡在半路且残影很久。代价 4.5 秒。
//     画面残缺是不可避免的（刷新被中途切断），重新刷一次即可覆盖。
//
// 顺序刻意是"先收尾、后置 done/busy"：收尾期间射频还在工作（post-D4 要 4.5s），
// 不能让 /upload_photo 误以为可以开始下一轮 —— 那会在旧场里重新寻卡。
// 先 aborted=true 让前端立刻知道"是用户停的，不是失败"，done 等收尾完成再置位。
static void refresh_abort_exit_impl(const char *where, bool post_d4) __attribute__((noreturn));
static void refresh_abort_exit_impl(const char *where, bool post_d4)
{
    s_progress_percent = 0;
    s_refresh_aborted = true;
    s_refresh_error = false;       // 主动停止不算错误，前端要能区分
    s_refresh_done = false;        // 收尾未完成前不置 done，避免前端抢跑下一轮上传
    s_refresh_busy = true;

    if (post_d4) {
        printf("\n[ABORT] 停止请求 @ %s —— D4 已提交，刷新中途放弃，走安全泄放（约 4.5s）。\n", where);
        printf("[ABORT] 画面可能停在半幅/残影状态，重新刷一次即可覆盖。\n");
        snprintf(s_status_msg, sizeof(s_status_msg),
                 "已强制停止（%s），正在关场泄放高压...", where);
        epd_safe_shutdown();
    } else {
        printf("\n[ABORT] 停止请求 @ %s —— D4 尚未提交，直接关场（不发射任何帧）。\n", where);
        printf("[ABORT] 屏幕会因失场自行掉电复位，帧缓存作废；下一轮冷复位从干净状态开始。\n");
        snprintf(s_status_msg, sizeof(s_status_msg),
                 "已强制停止（%s），射频已关断...", where);
        pn5180_rf_field_off();
    }

    snprintf(s_status_msg, sizeof(s_status_msg),
             "已强制停止（%s），射频已关断，可重新上传。", where);
    s_progress_percent = 100;
    s_refresh_done = true;
    s_refresh_busy = false;
    s_refresh_abort_req = false;
    printf("[ABORT] 收尾完成，状态机已复位，可以立刻重新刷。\n");
    vTaskDelete(NULL);
    // 【2026-12-12 23:5x CI 报错修正】FreeRTOS 的 vTaskDelete() 没有 noreturn 属性，
    // 所以 GCC 认为这个函数可能走到结尾正常返回，与声明的 noreturn 冲突：
    //   error: 'noreturn' function does return [-Werror]
    // 留一个不可达的永久阻塞，既满足 noreturn 语义，也不会真的执行到。
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

// 调用点用两个名字区分，避免"该发 DE 还是该直接关场"这件事在 14 处调用里靠记忆判断
#define refresh_abort_exit(w)      refresh_abort_exit_impl((w), false)
#define refresh_abort_exit_post(w) refresh_abort_exit_impl((w), true)

static void nfc_refresh_worker_task(void *pvParameters)
{
    if (!pn5180_hal_is_ready()) {
        snprintf(s_status_msg, sizeof(s_status_msg), "NFC 射频前端未就绪（PN5180 初始化失败），无法刷屏！");
        s_refresh_error = true;
        s_refresh_busy = false;
        ESP_LOGE(TAG, "Refresh aborted: PN5180 hardware is not ready.");
        vTaskDelete(NULL);
        return;
    }

    printf("\n==========================================================\n");
    printf("  [NFC Auto-Escort] 开始执行墨水屏单次物理刷屏护航 (RAM 内存直传 %d 分包)...\n", s_packet_count);
    printf("==========================================================\n");

    // Stage 0: 冷复位（关场静置，让屏幕彻底掉电）
    // 【2026-12-11 05:1x】monitor_test10.txt 的 Stage 4.8 拍到一个此前从未见过的事实：
    //   [EPD PRE-DE] 1/3: answered, status=01 (BUSY)   —— D4 还没发，屏幕就报"忙"
    // 即：屏幕把上一轮没跑完的刷新任务带进了本轮。Recover 里那 800ms 关场只能让它退回
    // IDLE 层，清不掉 pending 任务；只有让它真正掉电重启，状态机才会归零。
    // 这也是"每次改参数都在同一形态上失败"的可能原因之一：我们一直在污染状态下做实验。
    printf("\n[Stage 0/6] 冷复位：关场静置 %dms，清除屏幕上一轮残留的 BUSY 状态...\n",
           EPD_PRE_FLOW_RESET_MS);
    snprintf(s_status_msg, sizeof(s_status_msg), "正在冷复位屏幕（关场 %dms）...", EPD_PRE_FLOW_RESET_MS);
    pn5180_rf_field_off();
    if (!refresh_wait_ms(EPD_PRE_FLOW_RESET_MS)) {
        refresh_abort_exit("冷复位");
    }

    // Stage 1: Card polling
    snprintf(s_status_msg, sizeof(s_status_msg), "正在寻卡 (请确保墨水屏平放在 NFC 天线正中)...");
    s_progress_percent = 25;

    uint8_t uid[4] = {0};
    uint8_t sak = 0;
    if (!nfc_poll_card(uid, &sak, 45)) {
        printf("[WARN][NFC Escort] 寻卡超时（45 次轮询），未检测到墨水屏，已取消本次刷屏。\n");
        snprintf(s_status_msg, sizeof(s_status_msg), "寻卡超时，未检测到 3.98 寸墨水屏！");
        s_refresh_error = true;
        s_refresh_busy = false;
        pn5180_rf_field_off();
        vTaskDelete(NULL);
        return;
    }
    printf("  [OK] 成功识别被动 NFC 标签！UID: %02X %02X %02X %02X (SAK=0x%02X, AGC=%d)\n",
           uid[0], uid[1], uid[2], uid[3], sak, pn5180_get_agc());

    // Stage 2: Precharge Rail (2000ms)
    printf("\n[Stage 2/6] 纯载波预充电 3.3V 储能电容母线 (2000ms)...\n");
    snprintf(s_status_msg, sizeof(s_status_msg), "已识别标签，正在对 3.3V 储能电容预充电 (2秒)...");
    s_progress_percent = 35;
    if (!refresh_wait_ms(2000)) {
        refresh_abort_exit("预充电");
    }

    // Stage 3: ISO-DEP (RATS) + Identity + PIN Auth
    printf("\n[Stage 3/6] ISO-DEP (RATS) 握手与安全 PIN 码认证...\n");
    snprintf(s_status_msg, sizeof(s_status_msg), "建立 ISO-DEP 传输通道并校验安全 PIN 码...");
    s_progress_percent = 40;

    epd_panel_info_t info;
    if (!nfc_session_open(&info)) {
        printf("[ERROR] 建立 ISO-DEP 会话失败（RATS / D1 / PIN）！\n");
        snprintf(s_status_msg, sizeof(s_status_msg), "建立 ISO-DEP 会话失败（RATS / D1 / PIN）！");
        s_refresh_error = true;
        s_refresh_busy = false;
        pn5180_rf_field_off();
        vTaskDelete(NULL);
        return;
    }

    // Stage 4: Transmitting Packets directly from RAM buffer
    // 逐包发送；任何一包重试耗尽或屏幕回状态错误 → 重建会话并把整幅图从第 0 包重传
    // （屏幕一旦在传输中复位，帧缓存内容已不可信，续传只会刷出残缺画面）。
    printf("\n[Stage 4/6] 正在传输 %d 个 RAM 内存压缩 D3 点阵包...\n", s_packet_count);
    snprintf(s_status_msg, sizeof(s_status_msg), "正在下发压缩点阵分包 (0/%d)...", s_packet_count);
    s_progress_percent = 45;

    int pkt_index = 0;
    int ram_off = 0;
    int recoveries = 0;
    uint8_t resp[32];
    bool fatal = false;
    // 应答耗时统计：每个"块末包"的应答耗时 = 屏幕解压+写帧缓存的实际耗时。
    // 这是判断超时该设多少的唯一实测依据，也用来确认 5s 超时是否真的必要。
    uint32_t pkt_ms_max = 0;
    uint64_t pkt_ms_sum = 0;
    uint32_t pkt_ms_cnt = 0;
    // 【2026-12-11 05:2x】给 Stage 4 打总耗时。之前只有"包数 + 平均应答"，没有总时长，
    // 每次评估传输速度都得靠外部日志时间戳反推 —— 这正是之前把"112 秒充电间隙"
    // 误当成"通信本身慢"的原因。现在直接打印，作为下一轮调间隙的唯一依据。
    int64_t t_stage4 = esp_timer_get_time();
    int session_pkt_start = 0;   // 本次会话开始的包号，用于统计"单次会话续航"

    while (pkt_index < s_packet_count) {
        // 传输中最值钱的中断点：每包之间都会回到这里，点"停止"最多再等一包。
        // 放在发包之前判断，而不是发完再判断 —— 宁可少发一包，也不要多灌一包。
        if (s_refresh_abort_req) {
            refresh_abort_exit("点阵传输中");
        }

        if (ram_off + 7 > s_total_wire_bytes) {
            printf("\n[ERROR] RAM 分包 [%d] 偏移越界！\n", pkt_index + 1);
            snprintf(s_status_msg, sizeof(s_status_msg), "RAM 分包偏移越界！");
            fatal = true;
            break;
        }

        const uint8_t *pkt_ptr = &s_epd_ram_buf[ram_off];
        bool is_last_in_block = (pkt_ptr[3] == 1);
        int pkt_len = 5 + pkt_ptr[4];
        if (pkt_len > 260 || pkt_len < 7 || (ram_off + pkt_len) > s_total_wire_bytes) {
            printf("\n[ERROR] 分包 [%d] 长度非法 (%d)！\n", pkt_index + 1, pkt_len);
            snprintf(s_status_msg, sizeof(s_status_msg), "分包长度非法 (%d)！", pkt_len);
            fatal = true;
            break;
        }

        bool pkt_success = false;
        bool session_broken = false;
        // 【2026-12-11 21:5x】本包失步时是否已做过 RATS 链路重协商，以及它的结果。
        // 提到循环外，一是让"重发当前包"和"重建会话"共用同一次探活（不重复发 RATS），
        // 二是重建分支要用这个结果判断走"免断场原地重建"还是"完整重建"。
        bool rats_done = false;
        bool card_idle = false;
        uint32_t timeout = is_last_in_block ? EPD_PKT_TIMEOUT_LAST_MS : EPD_PKT_TIMEOUT_MS;

        for (int attempt = 0; attempt < EPD_PKT_ATTEMPTS; attempt++) {
            int64_t t0 = esp_timer_get_time();
            int len = isodep_transceive(pkt_ptr, pkt_len, resp, sizeof(resp), timeout);
            uint32_t dt_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
            uint16_t sw = (len >= 2) ? (((uint16_t)resp[len - 2] << 8) | resp[len - 1]) : 0;
            if (len >= 2 && sw == 0x9000) {
                pkt_success = true;
                pkt_ms_sum += dt_ms;
                pkt_ms_cnt++;
                if (dt_ms > pkt_ms_max) pkt_ms_max = dt_ms;
                // 慢包单独打印：这是"屏幕提交一块要多久"的直接读数
                if (dt_ms > 300) {
                    printf("\n  [EPD TIMING] Packet [%d/%d] blk=%d sub=%d ack=%lums (isLast=%d)\n",
                           pkt_index + 1, s_packet_count, pkt_ptr[5], pkt_ptr[6],
                           (unsigned long)dt_ms, is_last_in_block ? 1 : 0);
                }
                break;
            }
            printf("\n  [WARN][EPD RAM] Packet [%d/%d] blk=%d sub=%d attempt %d: len=%d, SW=%04X, waited=%lums (AGC=%d)\n",
                   pkt_index + 1, s_packet_count, pkt_ptr[5], pkt_ptr[6], attempt + 1,
                   len, sw, (unsigned long)dt_ms, pn5180_get_agc());

            // 屏幕明确回了状态字错误（复位/无文件/序列错/权限丢失）：不要再空转重试，
            // 立刻重建会话才是唯一有效动作。
            if (len >= 2 && (sw == 0x6986 || sw == 0x68C6 || sw == 0x6982 ||
                             sw == 0x6985 || sw == 0x6995)) {
                session_broken = true;
                break;
            }

            // ===== 探活：原块号重发，不再用 DE =====
            // 【2026-12-11 03:0x 删除 DE 探活】传图阶段 DE 一律不应答（见下方块间隙注释），
            // 拿它当"会话是否存活"的判据，会把活着的会话一律判死，直接跳到重建。
            // 正确的探活就是协议本身：卡若还活着，同一块号重发必回 9000 / R(ACK) / 6986；
            // 全部尝试都无应答，才说明会话真的死了，此时才重建。
            //
            // 【2026-12-11 03:2x 加入快速判死】
            // 【2026-12-11 05:2x 再收紧：第 2 次 -> 第 1 次】
            // monitor_test10.txt 的失败形态是"重发 100% 无效"：
            //   Packet[13] attempt1 waited=5326  -> attempt2 waited=10285 -> 仍然全静默
            //   Packet[22] attempt1 waited=5326  -> attempt2 waited=10285 -> 仍然全静默
            // 两次都证明：屏幕一旦静默，重发（哪怕换成块号原样重发）不可能把它唤醒，
            // 唯一有效的动作是复场重建（RATS 探活也证实卡已不在 IDLE）。
            // 所以第一次 NO_RESPONSE 就直接转重建，把 15.6s 压到 1.85s。
            // 注意：传输层内部那 1 次重发仍然保留，所以这里"第 1 次"实际already 试过 2 帧。
            if (len == ISODEP_RC_NO_RESPONSE && attempt + 1 >= 1) {
                // 【2026-12-11 21:5x · 借鉴 D4U 的 resync】失步后先花一帧重新协商链路层。
                // RATS 会把双方的块号归零，让"重发当前包"在协议上变成一次合法的新传输，
                // 而不是被屏幕当成重复帧丢掉。成功就重发当前包，省掉 D1(48 字节 TLV)+PIN
                // 两个往返的重建成本；失败再按原路径重建，行为与之前完全一致。
                // 只做一次：实测 A0 的真实故障是储能耗尽/卡复位，反复 RATS 唤不醒它。
                if (EPD_ENABLE_RATS_RESYNC && !rats_done) {
                    rats_done = true;
                    uint8_t ats_probe[32];
                    int ats_probe_len = 0;
                    card_idle = isodep_rats(ats_probe, &ats_probe_len);
                    if (card_idle && (attempt + 1) < EPD_PKT_ATTEMPTS) {
                        printf("\n[NFC Recover] 单包失联，RATS 重协商成功 (ATS %d 字节)，重发当前包（不重建会话）\n",
                               ats_probe_len);
                        vTaskDelay(pdMS_TO_TICKS(EPD_RESYNC_GAP_MS));
                        continue;
                    }
                }
                session_broken = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(EPD_PKT_RETRY_GAP_MS));
        }

        if (!pkt_success) {
            if (recoveries >= EPD_MAX_SESSION_RECOVER) {
                printf("\n[ERROR] 第 %d 个分包失败，且已重建会话 %d 次仍未通！\n",
                       pkt_index + 1, recoveries);
                snprintf(s_status_msg, sizeof(s_status_msg),
                         "第 %d 个分包传输失败（已重建会话 %d 次），请检查贴合度后重试！",
                         pkt_index + 1, recoveries);
                fatal = true;
                break;
            }
            recoveries++;

            // ===== 先判"卡是欠压自复位，还是真的丢场" =====
            // 直接发 RATS、不断场复场：
            //   卡若已自行复位 -> 退回 IDLE，会立刻回 ATS（探活成功）；
            //   卡若仍处在 ACTIVE 会话中 -> RATS 不应答（需要完整重建）。
            // 【重要】这一步不能受 session_broken 限制：monitor_log10 里 DE 探活先失败会置
            // session_broken，导致这段探活被整段跳过，自适应块间隙一次都没触发。
            // 探活必须永远执行，它是唯一能区分"卡复位"与"储能耗尽"的动作。
            // 【2026-12-11 21:5x】若 attempt 循环里已经为本包做过 RATS（rats_done），
            // 直接沿用那次结果，不再对同一包重复探活 —— 一次失步只花一帧做重协商。
            if (!rats_done) {
                uint8_t ats_probe[32];
                int ats_probe_len = 0;
                card_idle = isodep_rats(ats_probe, &ats_probe_len);
                if (card_idle) {
                    printf("\n[EPD PROBE] 直接 RATS 成功 (ATS len=%d, AGC=%u) -> 卡已退回 IDLE = 欠压自复位(brownout)\n",
                           ats_probe_len, pn5180_get_agc());
                } else {
                    printf("\n[EPD PROBE] 直接 RATS 无应答 (AGC=%u) -> 卡不在 IDLE：可能储能耗尽或已离开天线\n",
                           pn5180_get_agc());
                }
            } else {
                printf("\n[EPD PROBE] 沿用本包已做的 RATS 结果 (card_idle=%d, AGC=%u)\n",
                       card_idle ? 1 : 0, pn5180_get_agc());
            }

            // 【不再自适应加大块间隙】改成断点续传后，失步是"单次会话能量预算耗尽"的
            // 预期行为，而不是"参数不够"。若还每次失步都翻倍，间隙会一路涨到 4000ms，
            // 56 包光等待就要 224 秒，而续传本来就能把断掉的部分补回来。
            // 固定用 EPD_D3_BLOCK_GAP_MS（2000ms），把时间预算留给续传。

            if (card_idle && epd_read_identity(&info) && epd_authenticate()) {
                // 【断点续传】不再 pkt_index/ram_off 归零。
                // 实测单次会话续航上限只有 16~30 包（56 包总量），整幅重传在数学上
                // 就不可能成功——这正是"频繁通信失步"的真正含义：必败，而非随机失败。
                printf("[NFC Recover] 免断场复场，会话原地重建（本会话续航 %d 包）\n",
                       pkt_index - session_pkt_start);
                session_pkt_start = pkt_index;
                resume_rewind_to_block_start(&pkt_index, &ram_off);
                printf("[NFC Recover] 从第 %d/%d 分包续传\n", pkt_index + 1, s_packet_count);
                continue;
            }
            if (card_idle) {
                printf("[NFC Recover] RATS 通了但 D1/PIN 失败，回退到完整重建\n");
            }

            snprintf(s_status_msg, sizeof(s_status_msg),
                     "分包 %d 通信失步(%s)，正在重建 NFC 会话 (%d/%d)...",
                     pkt_index + 1, session_broken ? "屏幕回报状态错误" : "应答丢失",
                     recoveries, EPD_MAX_SESSION_RECOVER);

            if (!nfc_session_recover(&info, recoveries)) {
                // 【2026-12-11 03:2x】一次重建失败【不等于】屏幕没了，必须继续重试。
                // monitor_test3.txt 里就是这样翻车的：复场后 RATS/D1 全部成功，
                // 只有 D8（10 字节长帧）无应答，旧逻辑立刻判"屏幕可能已离开天线"并
                // 结束整个任务 —— 可屏幕明明还在（AGC=198，D1 刚读回 48 字节 TLV）。
                // 正确的做法是：这一轮算一次失败，间隔一下再来，直到 recoveries 耗尽。
                printf("\n[NFC Recover] 第 %d/%d 次重建未成功（RATS/D1/PIN 某步失手），稍后重试...\n",
                       recoveries, EPD_MAX_SESSION_RECOVER);
                snprintf(s_status_msg, sizeof(s_status_msg),
                         "会话重建未成功，正在重试 (%d/%d)...", recoveries, EPD_MAX_SESSION_RECOVER);
                if (!refresh_wait_ms(1500)) {
                    refresh_abort_exit("会话重建重试");
                }
                continue;
            }
            printf("[NFC Recover] 会话已重建（本会话续航 %d 包）\n", pkt_index - session_pkt_start);
            session_pkt_start = pkt_index;
            resume_rewind_to_block_start(&pkt_index, &ram_off);
            printf("[NFC Recover] 从第 %d/%d 分包断点续传（不再整幅重来）\n",
                   pkt_index + 1, s_packet_count);
            continue;
        }

        ram_off += pkt_len;
        pkt_index++;

        if (pkt_index % 10 == 0 || pkt_index == s_packet_count) {
            int p = 45 + (int)((float)pkt_index / s_packet_count * 35.0f);
            s_progress_percent = p;
            snprintf(s_status_msg, sizeof(s_status_msg), "正在传输分包: %d/%d (%d%%)...",
                     pkt_index, s_packet_count, pkt_index * 100 / s_packet_count);
            printf("[EPD Driver] Image Transfer: %3d/%d packets (%.1f%%) ack avg=%lums max=%lums gap=%dms\n",
                   pkt_index, s_packet_count, (float)pkt_index * 100.0f / s_packet_count,
                   (unsigned long)(pkt_ms_cnt ? (uint32_t)(pkt_ms_sum / pkt_ms_cnt) : 0),
                   (unsigned long)pkt_ms_max, EPD_D3_BLOCK_GAP_MS);
            fflush(stdout);
        }

        if (is_last_in_block) {
            // ===== 块间充电间隙（固定 EPD_D3_BLOCK_GAP_MS）=====
            // 【2026-12-11 03:0x 实测回归 · 彻底删除 DE 门控】
            // 上一版把这里改成"轮询 CMD_DE，报 IDLE 就立刻发下一块"。实测是灾难性的：
            // monitor_test1.txt 里从第 1 块起，每次块末都是 10~15 次 tx_len=6 的 DE 帧
            // 全部无应答（irq=0x4006，RX 位根本没置），紧接着发的 D3 也必然 TIMEOUT，
            // 会话当场判死 —— 原本能跑 12~16 包的链路被压到 1~3 个块就断。
            //
            // 原因不是储能，而是【DE 在传图阶段根本不是合法命令】：
            // 屏幕在收 D3 时状态机只认"下一个 D3 续包"，插进去的 DE 是野命令；
            // DE 只在 D4 提交之后（刷新推进阶段）才有意义，那时它才回 00/01。
            // 结论：块间只能靠固定充电间隙，不要再引入任何"查询式"门控。
            //
            // 【2026-12-12 23:5x】改用 refresh_wait_ms：间隙本身就是"纯载波空转"，
            // 期间中断不损伤任何状态（真正的坑是"中途插帧"，见下面注释），
            // 所以这里中断最安全，也正好是用户最想停的位置。
            if (!refresh_wait_ms(EPD_D3_BLOCK_GAP_MS)) {
                refresh_abort_exit("块间充电间隙");
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(EPD_D3_SUBPACKET_GAP_MS));
        }
        // 注意：这里绝不能插入 500ms 级别的纯载波"回血"间隙。
        // 无调制时间超过屏幕 FWT 会让 A0 屏直接丢弃 ISO-DEP 接收状态，
        // 之后第一个包必然 TIMEOUT，块号随即错位（实测第 32 包必挂）。
    }

    if (!fatal) {
        uint32_t stage4_ms = (uint32_t)((esp_timer_get_time() - t_stage4) / 1000);
        printf("[EPD TIMING] D3 传图完成：%d 包，总耗时 %lums (%.1fs)，应答 avg=%lums max=%lums，"
               "块间充电间隙 %dms，会话重建 %d 次\n",
               s_packet_count, (unsigned long)stage4_ms, stage4_ms / 1000.0f,
               (unsigned long)(pkt_ms_cnt ? (uint32_t)(pkt_ms_sum / pkt_ms_cnt) : 0),
               (unsigned long)pkt_ms_max, EPD_D3_BLOCK_GAP_MS, recoveries);
        printf("[EPD TIMING] 时间构成估算：充电等待 %lums，通信应答 %lums，其余(重建/重试) %lums\n",
               (unsigned long)((uint64_t)s_packet_count * EPD_D3_BLOCK_GAP_MS),
               (unsigned long)pkt_ms_sum,
               (unsigned long)(stage4_ms > (uint32_t)((uint64_t)s_packet_count * EPD_D3_BLOCK_GAP_MS + pkt_ms_sum)
                                  ? (stage4_ms - (uint32_t)((uint64_t)s_packet_count * EPD_D3_BLOCK_GAP_MS + pkt_ms_sum))
                                  : 0));
        fflush(stdout);
    }

    if (fatal) {
        s_refresh_error = true;
        s_refresh_busy = false;
        pn5180_rf_field_off();
        vTaskDelete(NULL);
        return;
    }

    // Stage 4.5: 纯载波回血
    // 【2026-12-11 03:4x】曾从 5000 砍到 2000，理由是参考实现 pre_refresh_wait=0。
    // 【2026-12-11 05:0x 回滚并加倍到 8000】那条理由不成立：参考实现面对的是耦合良好的屏，
    // 而 A0 是弱耦合。test9 的证据（D4 后 10s 零帧 + AGC 不动 + 随后能重新寻卡）
    // 指向"预充一起振就欠压复位"，此时唯一能改的就是起振前的储能水位。
    // 若这一轮给足 8 秒仍然在 D4 后复位，下一步不是继续加时间，而是降低 D4 的
    // power 字节（分多次小功率触发），因为储能上限是物理约束，时间加不出来。
    printf("\n[Stage 4.5] 点阵传输完成，纯载波回血 (%dms)...\n", EPD_PRE_D4_CARRIER_MS);
    snprintf(s_status_msg, sizeof(s_status_msg),
             "数据传输完成，为高压升压泵蓄能 (%dms)...", EPD_PRE_D4_CARRIER_MS);
    s_progress_percent = 82;
    // 【2026-12-11 06:3x】回血已缩到 1.5s，按 500ms 粒度采样，日志才有意义。
    {
        int steps = EPD_PRE_D4_CARRIER_MS / 500;
        uint16_t a_min = 0xFFFF, a_max = 0, a_last = 0;
        for (int i = 0; i < steps; i++) {
            if (!refresh_wait_ms(500)) {
                refresh_abort_exit("D4 前回血");
            }
            uint16_t a = pn5180_get_agc();
            if (a > 0) {
                if (a < a_min) a_min = a;
                if (a > a_max) a_max = a;
                a_last = a;
            }
            printf("[Stage 4.5]   recharge %dms/%dms AGC=%u\n",
                   (i + 1) * 500, EPD_PRE_D4_CARRIER_MS, a);
        }
        if (EPD_PRE_D4_CARRIER_MS % 500) {
            if (!refresh_wait_ms(EPD_PRE_D4_CARRIER_MS % 500)) {
                refresh_abort_exit("D4 前回血");
            }
        }
        if (a_min == 0xFFFF) a_min = 0;
        printf("[Stage 4.5]   回血结束：AGC %u -> %u，波动 span=%u\n",
               a_min, a_last, (unsigned)(a_max - a_min));
    }

    // Stage 4.8（D4 前置 DE 探活）已被【删除】。
    //
    // 【2026-12-11 06:3x 为什么删】用户确认这块屏本身就是无源屏、用手机能正常刷，
    // 所以"能量不足"不是死结。既然手机和参考实现都能刷成功，差异只可能在
    // 【我们多做了哪些动作】。对照参考实现，它的序列是：
    //     寻卡 -> RATS -> D1 -> PIN -> D3 连续传 -> D4（一次性等满）-> DE 每 500ms 查
    // 其中【没有任何一步】在 D4 之前查询状态。而这个 Stage 4.8 是我们自创的，
    // 每次要在 D4 前额外灌 3 条 I-block（约 600ms + 3 次收发）。
    // 它跑过 4 轮，结论永远是 status=01，从未提供过任何可行动的信息，
    // 却让屏幕在"收到刷新命令"之前就先经历一轮多余的交互 —— 这是必须排除的变量。
    // 唯一代价：少一条"链路是否活着"的前置读数。但 D4 能回 9000 本身就证明了链路，
    // 所以这条读数是冗余的。


    // Stage 5: Trigger Refresh (D4) —— 单次发送
    //
    // 【2026-12-11 06:3x 这一段的前提被彻底改写】
    // 之前这里写着"屏幕 D4 后掉电复位、帧缓存全丢"，已证伪：test14 里 D4 回了 9000，
    // 用户当场看到屏幕【闪了一下】—— 电泳动了，帧缓存也是好的（否则不会有反应）。
    // 既然手机能正常刷这块无源屏，就不存在"能量不够"这个死结。
    //
    // 现在这条链路的定位是：D4 之前的一切（Stage 4.5 的 1.5s 回血）只是收尾余量，
    // 真正要保证的是 D4 之后【不要再有任何发射】，让屏幕安静地把刷新走完。
    // 参数也逐字节对齐成功实现：F0 D4 85 80 00（power=500ms，不是原来的 2000ms）。
    //
    // WTX 之后即使拿到最终状态字，也不能凭静默定罪（见 epd_trigger_refresh），
    // DE 才是"有没有真的在刷"的判据。
    printf("\n[Stage 5/6] 触发高压电泳软启动指令 (D4: Precharge=%dms, 单次发送)...\n",
           EPD_D4_POWER_MS);
    snprintf(s_status_msg, sizeof(s_status_msg),
             "正在触发高压电泳刷新 (D4 预充 %d ms)...", EPD_D4_POWER_MS);
    s_progress_percent = 85;
    // D4 是"不可撤销"的分界线：一旦屏幕回了 9000，它就开始动电泳，此时再停止只能
    // 把它停在半路（画面残缺）。所以停止请求必须在 D4 之前生效 —— 这是最后一个
    // 能做到"干净停止"的位置。
    if (s_refresh_abort_req) {
        refresh_abort_exit("D4 之前");
    }
    int d4_rc = epd_trigger_refresh(EPD_D4_POWER_MS, false);
    printf("[EPD D4] rc=%d (1=9000 confirmed, 2=accepted/pending DE, 3=unknown->DE decides, 0=rejected) AGC=%u\n",
           d4_rc, pn5180_get_agc());

    // 【2026-12-11 05:2x 决定性的流程修正：rc=3 不再等于失败】
    // monitor_test11.txt 的 D4 是"发了、屏幕回了波形、本地解调被判协议错、0 字节入库"：
    //   RX frame discarded: protocol_err=1 len=0 rx_status=0x00052000
    // 我们据此判"屏幕没收到 D4"并结束任务，但这句话本身没有证据 ——
    // 恰恰相反，RX 位置上了，说明屏幕回了东西。真正的结论只能是【不知道】。
    // 而"不知道"交给 DE 就能变成"知道"：D4 之后继续保场 + 查 DE，
    //   若 DE 从 01 变 00 -> 刷新真的走完了
    //   若 DE 一直 01      -> D4 没被受理，屏还在等命令
    //   若 DE 全程不应答   -> 屏幕在 D4 之后掉电复位了（这才是硬伤）
    // 三种结果各自指向完全不同的修法，比"直接退出"多拿三倍信息，且代价只是一次保场。
    // 只有屏幕明确拒绝（rc=0，6985/6982 安全态丢失）才立即结束。
    if (d4_rc == 0) {
        printf("[ERROR] 触发刷新指令被屏幕明确拒绝（安全态丢失/序列错）。\n");
        snprintf(s_status_msg, sizeof(s_status_msg), "触发刷新指令被拒绝（需重建会话）！");
        s_refresh_error = true;
        s_refresh_busy = false;
        pn5180_rf_field_off();
        vTaskDelete(NULL);
        return;
    }

    // D4 结果未知时，只给一段短载波（覆盖预充即可），随后走 Stage 6 的三段式确认。
    int post_d4_carrier_ms = EPD_POST_D4_CARRIER_MS;
    if (d4_rc == 3) {
        post_d4_carrier_ms = EPD_D4_UNKNOWN_CARRIER_MS;
        printf("[EPD D4] 未收到可解析应答 = 结果未知（不是失败）。转入『盲发 + 重激活查证』：\n");
        printf("         保场 %dms 后静默等待，再周期性重激活会话查 DE，用 DE 判定刷新有没有发生。\n",
               post_d4_carrier_ms);
        snprintf(s_status_msg, sizeof(s_status_msg), "刷新结果未知，正在用屏状态反推...");
    } else if (d4_rc == 1) {
        printf("[EPD D4] 屏幕回 9000，刷新已确认启动。\n");
    } else {
        printf("[EPD D4] 屏幕以 S(WTX) 受理了 D4（未回最终状态字），转 DE 判定是否真的起刷。\n");
    }

    // ---------------------------------------------------------------
    // Stage 5.1（新增 · 2026-12-11 06:4x）：锁定"闪的那一下"的前后 3 秒
    //
    // 现场事实链（test16，A0）：
    //   D4 `F0 D4 85 80 00` 发出 -> S(WTX) #1..#15（约 7.5s）-> 回 03 90 00（受理）
    //   -> 屏幕当场【闪一次】（用户目视）
    //   -> 8s 保场期 AGC 194~196，span 仅 2（没有持续大电流）
    //   -> 60s / 122s / 185s 三次探活【全部零应答】，irq=0x00004006（RX 位不置）
    // 也就是说：闪完之后 8 秒内它就不再听我们说话了，而它并没有在刷
    // （185 秒零应答 + 画面没变）。唯一从来没被采样过的时间窗就是这 0~8 秒。
    //
    // 这里从 D4 刚回 9000 的那一刻起，用 200ms 粒度连探 3 秒，把这段空白填上：
    //   前几次能答 01(BUSY)  -> 前端活着、刷新已进入"忙"，之后才失联 => 中途掉电/被打断
    //   一开始就零应答        -> 它在回完 9000 的瞬间就关了前端 => 前端关断由刷新触发
    //   出现 00(IDLE)        -> 刷新其实在几秒内就走完了，画面没变是另一回事（帧缓存/映射）
    // 这一条读数直接决定下一步是"改能量时序"还是"改帧缓存/映射"，不再靠猜。
    if (d4_rc == 1) {
        printf("\n[Stage 5.1] 锁定闪屏瞬间：200ms 粒度连探 1 秒（起点＝D4 刚回 9000）...\n");
        int f_alive = 0, f_mute = 0, f_first_mute_ms = -1;
        // 【07:2x 15 次(3s) -> 5 次(1s)】这段的诊断结论已经稳定两轮了：
        // +200ms 就首次失联（屏幕回完 9000 当场关闭解调前端，关前端是刷新的第一步）。
        // 结论不会再变，采样缩到 1 秒足够区分"当场失联"与"先应答后失联"两种情况，
        // 其余 2 秒纯属白等 —— 而用户实测整幅刷新只需要 35 秒，每一秒都在账上。
        for (int i = 0; i < 5; i++) {
            uint8_t st = 0xFF;
            uint16_t agc = pn5180_get_agc();
            int off_ms = (i + 1) * 200;
            if (epd_query_de_to(&st, 300)) {
                f_alive++;
                printf("[Stage 5.1]   +%dms: %s AGC=%u\n", off_ms,
                       st == 0x00 ? "IDLE(00) 已完成" : "BUSY(01) 刷新中", agc);
            } else {
                f_mute++;
                if (f_first_mute_ms < 0) {
                    f_first_mute_ms = off_ms;
                    printf("[Stage 5.1]   +%dms: 无应答（首次失联）AGC=%u\n", off_ms, agc);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            if (s_refresh_abort_req) {
                refresh_abort_exit_post("D4 后探活");
            }
        }
        printf("[Stage 5.1]   汇总：应答 %d 次 / 无应答 %d 次，首次失联 %d ms\n",
               f_alive, f_mute, f_first_mute_ms);
        if (f_alive == 0) {
            printf("[Stage 5.1]   判定：屏幕回完 9000 当场就关掉解调前端 —— 关前端是它执行刷新的第一步。\n");
        } else if (f_first_mute_ms > 0) {
            printf("[Stage 5.1]   判定：先能应答、%dms 后失联 —— 刷新跑了一小段后中断（能量/时序）。\n",
                   f_first_mute_ms);
        } else {
            printf("[Stage 5.1]   判定：1 秒内全程可应答 —— 刷新期间前端没关，问题不在会话。\n");
        }
    }

    // Stage 5.5: D4 之后的纯载波静默期
    // 屏幕回 S(WTX) 后就进预充（D4 里的 power=2000ms），这段时间它对任何 I-block 都
    // 可能不作答。先给 4 倍预充时长纯载波，不插任何帧，避免"主机插队"被判协议错；
    // 之后才转 DE 轮询。这里每秒打印一次 AGC，用来看天线负载有没有变化。
    printf("\n[Stage 5.5] D4 后纯载波静默 %dms（不发送任何帧，只保场）...\n", post_d4_carrier_ms);
    snprintf(s_status_msg, sizeof(s_status_msg), "屏幕预充中，保持载波供电 (%dms)...", post_d4_carrier_ms);
    {
        int steps = post_d4_carrier_ms / 1000;
        for (int i = 0; i < steps; i++) {
            if (!refresh_wait_ms(1000)) {
                refresh_abort_exit_post("D4 后保场（已提交刷新）");
            }
            printf("[EPD D4] carrier %ds/%ds AGC=%u\n", i + 1, steps, pn5180_get_agc());
        }
        if (post_d4_carrier_ms % 1000) {
            if (!refresh_wait_ms(post_d4_carrier_ms % 1000)) {
                refresh_abort_exit_post("D4 后保场（已提交刷新）");
            }
        }
    }

    // Stage 6: 刷新确认 —— 静默 → 重激活 → 查 DE（最多 N 轮）
    //
    // 【2026-12-11 05:4x 架构修正】旧实现对着 D4 之后那个已经失效的 ISO-DEP 会话连发
    // 300 秒 DE，全部 irq=0x00004006（RX 位不置，屏幕连波形都没发）—— 因为屏幕在收下
    // D4 后退出/重启了会话，再往旧会话里灌 APDU 一条都不会回。
    // 现在每轮：纯载波静默（不打扰它自主刷新）→ 关场重开重新 RATS 回到会话 → 查 DE。
    // 这样"屏幕还活着吗"和"刷新到底完成没有"才第一次成为可回答的问题。
    snprintf(s_status_msg, sizeof(s_status_msg), "高压电泳刷新中，正在等待并查询屏幕状态...");
    s_progress_percent = 86;
    (void)on_escort_progress;   // 旧的连续轮询路径已由下面两条分支替代

    bool refresh_confirmed = false;
    int de_ans = 0, de_busy_cnt = 0, de_idle_cnt = 0, de_none_cnt = 0;
    int rounds_reactivated = 0;
    // 【07:0x】D4 回 9000 = 屏幕已受理刷新，这是比 DE 状态更强的证据。
    // test18/test19 两轮都证明：D4 回 9000 → 保场 90s → DE 三次全 BUSY(01)、两次无应答
    // → 旧逻辑打印 [ERROR] 结论E3「电泳未推进」；但用户当场看到画面【完整刷新且位置正确】。
    // 所以"DE 恒 BUSY / 不答"根本不能用来否定刷新，它只是这块屏在刷新期间的状态表现。
    // 保留 DE 采样供诊断，但【不再据此判失败】。
    bool d4_accepted = false;

    if (d4_rc == 1) {
        // ---------- 路径一：D4 已回 9000 → 同一会话上连续轮询，绝不打断 ----------
        // 【2026-12-11 06:0x 关键修正】这一段是 test14 之后新增的，也是本轮的核心。
        //
        // test14 事实：D4 在 S(WTX)x25 之后回了 `02 90 00`，说明屏幕当场受理并进入预充；
        // 但 Stage 6 走的是"静默 60s -> 关场重开 -> 重新 RATS -> 查 3 次 DE"，
        // 4 轮下来 DE 24 次全 BUSY、从未见 00，AGC 全程 195~197 几乎不动。
        //
        // 根因：D4 回 9000 时会话是【活的】（DE 能应答即为证），而关场重开会销毁会话、
        // 让屏幕跟着掉电，把正在进行的电泳刷新硬生生打断 —— 这正对应"屏幕一瞬间有反应"。
        // 参考实现就在同一会话上每 500ms 连查 refresh_status 直到 00，从不关场。
        printf("\n[Stage 6/6] D4 已回 9000 → 静默保场为主 + 稀疏探活"
               "（每 %ds 静默后探 1 次 DE，最长 %ds，不关场、不重建会话）...\n",
               EPD_D4_OK_POLL_MS / 1000, EPD_D4_OK_POLL_SECONDS);

        const uint32_t total_ms = (uint32_t)EPD_D4_OK_POLL_SECONDS * 1000u;
        uint32_t t_start = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        uint32_t elapsed = 0;
        int idle_streak = 0;
        int probe_cnt = 0;
        uint16_t agc_min = 0xFFFF, agc_max = 0;
        uint16_t agc_ref = pn5180_get_agc();   // D4 刚受理那一刻的 AGC，作为负载基线

        while (1) {
            elapsed = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS) - t_start;
            if (elapsed >= total_ms) break;

            // --- 静默保场段：完全不发射，只维持射频场 ---
            // 【为什么不再 500ms 连查】test15 实测 240s 内 87 次查询【全部】零应答、
            // 全部 irq=0x4006（RX 不置）。屏幕进入高压刷新就关掉射频前端，此时发射
            // 等于往虚空里喊，且每次都扰动天线负载。参考实现能 500ms 连查是因为它
            // 有额外供电、屏幕不需要关前端；我们没有那个前提，只能"少打扰、多保场"。
            uint32_t quiet_target = elapsed + (uint32_t)EPD_D4_OK_POLL_MS;
            if (quiet_target > total_ms) quiet_target = total_ms;
            while (elapsed < quiet_target) {
                if (!refresh_wait_ms(1000)) {
                    refresh_abort_exit_post("静默保场（已提交刷新）");
                }
                elapsed = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS) - t_start;
                uint16_t a = pn5180_get_agc();
                if (a > 0) {
                    if (a < agc_min) agc_min = a;
                    if (a > agc_max) agc_max = a;
                }
                int pct = 86 + (int)((elapsed * 12u) / total_ms);
                if (pct > 98) pct = 98;
                s_progress_percent = pct;
            }
            snprintf(s_status_msg, sizeof(s_status_msg),
                     "高压刷新中（静默保场 %lu/%ds，已探活 %d 次）...",
                     (unsigned long)(elapsed / 1000u), EPD_D4_OK_POLL_SECONDS, probe_cnt);
            if (elapsed >= total_ms) break;

            // --- 探活段：只探一次，目的是恰好抓到屏幕前端恢复的那一瞬间 ---
            probe_cnt++;
            uint8_t st = 0xFF;
            uint16_t agc_now = pn5180_get_agc();
            if (epd_query_de_to(&st, EPD_DE_POLL_TO_MS)) {
                de_ans++;
                if (st == 0x00) {
                    de_idle_cnt++;
                    idle_streak++;
                    printf("[Stage 6]   探活 #%d @%ds: IDLE(00) %d/%d AGC=%u\n",
                           probe_cnt, (int)(elapsed / 1000), idle_streak,
                           EPD_ESCORT_IDLE_CONFIRM, agc_now);
                    if (idle_streak >= EPD_ESCORT_IDLE_CONFIRM) {
                        refresh_confirmed = true;
                        printf("[Stage 6]   刷新完成确认：连续 %d 次 IDLE(00)，耗时 %lums\n",
                               EPD_ESCORT_IDLE_CONFIRM, (unsigned long)elapsed);
                        break;
                    }
                } else {
                    de_busy_cnt++;
                    idle_streak = 0;
                    printf("[Stage 6]   探活 #%d @%ds: BUSY(01) AGC=%u（基线 %u，偏移 %+d）\n",
                           probe_cnt, (int)(elapsed / 1000), agc_now, agc_ref,
                           (int)agc_now - (int)agc_ref);
                }
            } else {
                de_none_cnt++;
                printf("[Stage 6]   探活 #%d @%ds: 无应答（前端仍关闭，刷新期内属正常）AGC=%u\n",
                       probe_cnt, (int)(elapsed / 1000), agc_now);
            }
        }

        // 【2026-12-11 07:1x 已删除】"同会话零应答 -> 重激活 + 探 DE"诊断段。
        //
        // 它曾经回答了"屏幕到底还活着吗"，现在这个问题的答案已经有了：
        // test19 零应答 → 重激活成功 → DE 三次全 BUSY(01)，而画面早已完整刷出。
        // 也就是说重激活只证明了"屏幕活着"，却要付出销毁会话、重新 RATS、重发 D1、
        // 重发两次 PIN 的代价，而这段时间本该是安静保场。诊断价值已归零，删。

        // 【2026-12-11 07:1x 已删除】"二次 D4 验证"段 —— 这是本轮现场问题的直接原因。
        //
        // 用户 07:11 反馈"这里突然又刷写了一次屏幕"，对应日志正是这一段：
        //   [Stage 6] 同会话 90s 内 DE 零应答 → 重激活 → 二次 D4 → D4 accepted(SW=9000)
        // 二次 D4 一被受理，屏幕就【重新开始一次完整刷新】，也就是整幅再刷一遍。
        // 而这段代码后面紧接着就是 Stage 6.5 汇总 + epd_safe_shutdown()：
        // 第二遍刷新刚启动约 20 秒就被四步断电硬切断 —— 残影/半幅/偏色的风险全在这里。
        //
        // 它当初只是排查"一次触发为什么跑不到底"的临时手段；根因（PIN 必须验证两次）
        // 已在 00f92c2 修好，这段就成了纯副作用，而且直接违反参考实现的硬规则：
        //   D4 之后不得重发 D4（D4U / kur0neko 两份实现都只发一次，从不回头发第二次）。
        // 结论：D4 之后除了"保场 + 读 DE"之外，不发任何会改变屏幕状态的东西。

        if (agc_min == 0xFFFF) agc_min = 0;
        printf("[Stage 6] 探活结束：DE 应答 %d 次（BUSY %d / IDLE %d），无应答 %d 次；"
               "AGC min=%u max=%u span=%u\n",
               de_ans, de_busy_cnt, de_idle_cnt, de_none_cnt, agc_min, agc_max,
               (unsigned)(agc_max - agc_min));
    } else {
        // ---------- 路径二：D4 结果未知/仅受理 → 静默 + 周期重激活查证 ----------
        printf("\n[Stage 6/6] 刷新确认：静默 %ds → 重激活会话 → 查 DE，最多 %d 轮...\n",
               EPD_REFRESH_QUIET_SECONDS, EPD_REFRESH_VERIFY_ROUNDS);

    for (int round = 0; round < EPD_REFRESH_VERIFY_ROUNDS && !refresh_confirmed; round++) {
        int quiet_s = (round == 0) ? EPD_REFRESH_QUIET_SECONDS : EPD_REFRESH_QUIET_STEP_SECONDS;
        printf("\n[Stage 6] 第 %d/%d 轮：纯载波静默 %ds（不发任何帧，让屏幕自主完成刷新）...\n",
               round + 1, EPD_REFRESH_VERIFY_ROUNDS, quiet_s);
        for (int i = 0; i < quiet_s; i++) {
            if (!refresh_wait_ms(1000)) {
                refresh_abort_exit_post("静默保场（已提交刷新）");
            }
            if ((i + 1) % 15 == 0 || i + 1 == quiet_s) {
                printf("[Stage 6]   quiet %ds/%ds AGC=%u\n", i + 1, quiet_s, pn5180_get_agc());
            }
            if (s_progress_percent < 96) s_progress_percent++;
        }

        printf("[Stage 6] 第 %d 轮：重激活 ISO-DEP 会话（D4 后旧会话已失效，必须重新 RATS 才能查 DE）...\n",
               round + 1);
        if (!nfc_session_recover(&info, round + 1)) {
            printf("[Stage 6] 第 %d 轮重激活失败：屏幕可能仍在刷新并关闭了射频前端，继续等待。\n",
                   round + 1);
            de_none_cnt++;
            continue;
        }
        rounds_reactivated++;
        printf("[Stage 6] 第 %d 轮重激活成功，查询 DE 3 次...\n", round + 1);

        for (int k = 0; k < 3; k++) {
            uint8_t st = 0xFF;
            if (epd_query_de_to(&st, EPD_DE_POLL_TO_MS)) {
                de_ans++;
                if (st == 0x00) {
                    de_idle_cnt++;
                    refresh_confirmed = true;   // 00 = 已完成（参考实现 parse_refresh_status）
                } else {
                    de_busy_cnt++;
                }
                printf("[Stage 6]   DE %d/3: status=%02X (%s) AGC=%u\n",
                       k + 1, st, (st == 0x00) ? "IDLE 已完成" : "BUSY 仍在刷新",
                       pn5180_get_agc());
                if (refresh_confirmed) break;
            } else {
                de_none_cnt++;
                printf("[Stage 6]   DE %d/3: no answer AGC=%u\n", k + 1, pn5180_get_agc());
            }
            if (!refresh_wait_ms(1000)) {
                refresh_abort_exit_post("DE 轮询间隔（已提交刷新）");
            }
        }
    }
    }   // end else (d4_rc != 1)

    // Stage 6.5: 汇总判定
    snprintf(s_status_msg, sizeof(s_status_msg), "正在汇总屏幕忙状态，确认刷新是否真正完成...");
    s_progress_percent = 98;
    if (refresh_confirmed) {
        printf("[EPD Driver] 刷新已确认完成：DE 回 00（IDLE）。\n");
    } else if (d4_rc == 1) {
        // D4 已回 9000 —— 这是最强的一层证据，必须按【成功】处理。
        //
        // 【2026-12-11 07:0x 实测纠正】这条分支以前会打印 [ERROR] 结论E1/E2/E3，
        // 把"D4 受理 + 保场 90s + DE 恒 BUSY/不答"判成"电泳未推进"。test18、test19
        // 两轮的事实是：同样的日志形态，用户目视看到的都是【整幅画面刷新完成】。
        // 结论：这块屏一旦进入刷新就只回 01 或干脆关掉解调前端，00(IDLE) 极可能
        // 根本不会在 D4 后 90 秒内出现 —— 用"等不到 IDLE"否定刷新，是纯粹的方法论错误。
        // 现在改成：D4 受理即成功，DE 采样全部降级为诊断信息。
        d4_accepted = true;
        printf("\n[Stage 6.5] D4 已回 9000 → 刷新已受理并执行，判定【成功】（不再以 DE 状态否定刷新）。\n");
        printf("[Stage 6.5] DE 采样（仅供参考）：应答 %d 次（BUSY %d / IDLE %d），无应答 %d 次；"
               "额外重激活成功 %d 轮\n",
               de_ans, de_busy_cnt, de_idle_cnt, de_none_cnt, rounds_reactivated);
        if (de_ans == 0 && rounds_reactivated > 0) {
            printf("[Stage 6.5]   形态E2：同会话零应答、重激活后才回 BUSY —— 刷新期间屏幕关闭 NFC 前端。\n");
            printf("[Stage 6.5]   这是无源屏进入高压电泳后的正常行为，与刷新成败无关。\n");
        } else if (de_ans == 0) {
            printf("[Stage 6.5]   形态E1：同会话零应答，重激活也未答 —— 前端整段关闭，同样正常。\n");
        } else {
            printf("[Stage 6.5]   形态E3：全程可应答但恒 BUSY(01) —— 01 在这块屏上不代表失败。\n");
        }
        printf("[Stage 6.5]   判定依据改为：D4→9000 + 24~25 次 S(WTX) 连续受理 + 保场 %ds。\n",
               EPD_D4_OK_POLL_SECONDS);
    } else {
        // 按"重激活是否成功"和"DE 是否应答"给出可执行的结论，而不是一句笼统的"未发生"。
        printf("[ERROR][EPD Driver] 刷新未确认完成。DE 查询：应答 %d 次（BUSY %d / IDLE %d），"
               "无应答 %d 次；重激活成功 %d 轮\n",
               de_ans, de_busy_cnt, de_idle_cnt, de_none_cnt, rounds_reactivated);
        printf("[ERROR][EPD Driver] D4 返回码 rc=%d (1=9000 / 2=受理 / 3=本地解调失败即未知)\n", d4_rc);
        if (rounds_reactivated == 0) {
            printf("[ERROR] 结论A：每一轮重激活都失败 → 屏幕彻底不可寻，射频前端完全关闭。\n");
            printf("[ERROR]       优先怀疑能量：D4 起振抽干储能后 MCU 没能重启。下一步降 D4 power 并延长供场。\n");
        } else if (de_ans == 0) {
            printf("[ERROR] 结论B：重激活成功（能寻卡、能 RATS、能读 D1）但 DE 零应答。\n");
            printf("[ERROR]       屏幕活着且已退出刷新态，却拒绝 DE → 命令/权限层问题。\n");
            printf("[ERROR]       下一步：核对 DE 请求前是否必须先做 D8/PIN（认证在重激活里已做），或 DE 前置状态。\n");
        } else if (de_busy_cnt == de_ans) {
            printf("[ERROR] 结论C：DE 恒 BUSY(01) → 屏幕承认\"尚未刷完\"，但刷新从未推进。\n");
            printf("[ERROR]       这是好消息：链路、命令、会话全都通，缺的只是能量。下一步降到 D4 power=500ms 试试。\n");
        } else {
            printf("[ERROR] 结论D：DE 偶发应答 → 链路不稳，需先稳定寻卡/会话再谈刷新。\n");
        }
        snprintf(s_status_msg, sizeof(s_status_msg),
                 "刷新未确认：DE 应答 %d 次(BUSY %d/IDLE %d)、无应答 %d 次、重激活 %d 轮",
                 de_ans, de_busy_cnt, de_idle_cnt, de_none_cnt, rounds_reactivated);
        s_refresh_error = true;
        s_refresh_done = false;
        s_refresh_busy = false;
        epd_safe_shutdown();
        vTaskDelete(NULL);
        return;
    }

    // 4-Step Safe Shutdown & RF Cut Off
    snprintf(s_status_msg, sizeof(s_status_msg), "正在执行 4 步高压电荷泵安全泄放与关场...");
    s_progress_percent = 99;
    epd_safe_shutdown();

    s_progress_percent = 100;
    s_refresh_done = true;
    s_refresh_busy = false;
    if (refresh_confirmed) {
        snprintf(s_status_msg, sizeof(s_status_msg), "[完成] 墨水屏刷新完成（DE 忙→空闲已确认），画面已固化。");
    } else if (d4_accepted) {
        snprintf(s_status_msg, sizeof(s_status_msg), "[完成] 墨水屏刷新完成（D4 已受理 9000 + 保场完成），画面已固化。");
    } else {
        snprintf(s_status_msg, sizeof(s_status_msg), "[完成] 流程已跑完，但刷新未获确认，请目视确认画面。");
    }
    printf("\n==========================================================\n");
    printf("  [SUCCESS] 墨水屏物理刷新流程结束（DE 确认=%s / D4 受理=%s），射频天线场已断电！\n",
           refresh_confirmed ? "yes" : "no", d4_accepted ? "yes" : "no");
    printf("==========================================================\n\n");
    vTaskDelete(NULL);
}

/* ================== STA 联网（连接外部路由器） ==================
 *
 * 【2026-12-12】新增：设置页可以让板子连家里的 Wi-Fi，连上后打印/显示
 * 局域网 IP，手机电脑接到同一个路由器就能直接访问，不必再切到板子热点。
 *
 * 设计取舍：
 *  1) 保留 AP，模式改 WIFI_MODE_APSTA。板子同时开热点和连路由器：
 *     配网密码输错、路由器没开、或者连到别的网络找不到设备时，
 *     192.168.4.1 依然是能救回来的入口。纯 STA 一旦失败就只能重烧固件。
 *     代价是单射频分时复用——扫描时 AP 会断流 1~2 秒，连上后 AP 信道
 *     会跟随路由器信道切换一次。
 *  2) 凭据存 NVS（namespace wifi_cfg），开机自动连；失败自动重试 3 次。
 *  3) 连接必须异步：POST /api/wifi/connect 只下发配置就返回，前端轮询
 *     /api/wifi/status 取结果。httpd 默认单任务，handler 里等 DHCP 会把
 *     整个页面卡死十几秒（而且轮询请求本身也会排在后面）。
 *  4) POST 用 application/x-www-form-urlencoded，不用 JSON。IDF 6.x 的
 *     cJSON 不一定在默认依赖里，为两个字段引一个 JSON 库不划算；
 *     表单解析二十行就能写完，也没有 JSON 转义的坑。
 */

#define WIFI_CFG_NVS_NS       "wifi_cfg"
#define WIFI_CFG_KEY_SSID     "ssid"
#define WIFI_CFG_KEY_PASS     "pass"
#define WIFI_STA_MAX_RETRY    3
#define WIFI_SCAN_MAX_AP      24

typedef enum {
    WIFI_STA_IDLE = 0,        // 从未配置过
    WIFI_STA_CONNECTING,
    WIFI_STA_CONNECTED,
    WIFI_STA_FAILED,
} wifi_sta_state_t;

static struct {
    wifi_sta_state_t state;
    char ssid[33];
    char ip[16];
    int  rssi;
    int  reason;              // 最近一次断开原因码
    int  retry_left;
} s_sta = { .state = WIFI_STA_IDLE };

static esp_netif_t *s_sta_netif = NULL;

static const char *sta_state_str(void)
{
    switch (s_sta.state) {
    case WIFI_STA_CONNECTING: return "connecting";
    case WIFI_STA_CONNECTED:  return "connected";
    case WIFI_STA_FAILED:     return "failed";
    default:                  return "idle";
    }
}

// 把 802.11 原因码翻成人话，前端直接显示，省得用户对着 15 / 201 猜
static const char *sta_reason_str(int reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:             return "找不到这个 Wi-Fi（超出范围或名称有误）";
    case WIFI_REASON_AUTH_FAIL:               return "密码错误或加密方式不支持";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:  return "密码错误（四次握手超时）";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:       return "握手超时：信号太弱或密码错误";
    case WIFI_REASON_ASSOC_FAIL:              return "路由器拒绝关联";
    case WIFI_REASON_BEACON_TIMEOUT:          return "信号丢失";
    default:                                  return "连接中断";
    }
}

/* ---- NVS 读写 ---- */

static bool sta_load_cred(char *ssid, size_t ssid_sz, char *pass, size_t pass_sz)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_CFG_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;

    size_t len = ssid_sz;
    bool ok = (nvs_get_str(h, WIFI_CFG_KEY_SSID, ssid, &len) == ESP_OK) && ssid[0];

    len = pass_sz;
    if (nvs_get_str(h, WIFI_CFG_KEY_PASS, pass, &len) != ESP_OK) pass[0] = '\0';

    nvs_close(h);
    return ok;
}

static esp_err_t sta_save_cred(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_CFG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_set_str(h, WIFI_CFG_KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, WIFI_CFG_KEY_PASS, pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static void sta_clear_cred(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_CFG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---- 事件回调（运行在 event task，禁止阻塞调用） ---- */

static void sta_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            printf("[WIFI] STA 接口已启动（AP 仍在 %s）\n", WIFI_PORTAL_IP);
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
            s_sta.reason = d ? d->reason : -1;
            s_sta.ip[0] = '\0';
            s_sta.rssi = 0;

            if (s_sta.retry_left > 0) {
                s_sta.retry_left--;
                s_sta.state = WIFI_STA_CONNECTING;
                printf("[WIFI] STA 断开 (reason=%d)，重试中，剩余 %d 次\n",
                       s_sta.reason, s_sta.retry_left);
                esp_wifi_connect();
            } else {
                s_sta.state = WIFI_STA_FAILED;
                printf("[WIFI] STA 连接失败 (reason=%d)：%s\n",
                       s_sta.reason, sta_reason_str(s_sta.reason));
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        esp_ip4addr_ntoa(&e->ip_info.ip, s_sta.ip, sizeof(s_sta.ip));
        s_sta.state = WIFI_STA_CONNECTED;
        s_sta.reason = 0;
        s_sta.retry_left = WIFI_STA_MAX_RETRY;

        printf("\n==========================================================\n");
        printf("  [WIFI] 已连接 %s\n", s_sta.ssid);
        printf("  [WIFI] 局域网访问地址: http://%s/\n", s_sta.ip);
        printf("         手机/电脑连同一个路由器即可打开上面的地址\n");
        printf("==========================================================\n\n");
    }
}

// 下发凭据并立即发起连接（非阻塞：esp_wifi_connect 会立刻返回）
static void sta_apply_cred(const char *ssid, const char *pass)
{
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    // SSID 最长 32 字节，正好填满 wifi_config_t 的 ssid[32]，不能用
    // strncpy(..., sizeof-1) —— 那样 32 字节的 SSID 会被吃掉最后一个字符。
    // 结构体已整体清零，未填部分天然是 '\0'。
    size_t slen = strnlen(ssid, sizeof(wc.sta.ssid));
    memcpy(wc.sta.ssid, ssid, slen);
    size_t plen = strnlen(pass, sizeof(wc.sta.password) - 1);
    memcpy(wc.sta.password, pass, plen);
    // 开放网络与 WPA2/WPA3 都接受；密码为空即开放网络
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;

    strncpy(s_sta.ssid, ssid, sizeof(s_sta.ssid) - 1);
    s_sta.ssid[sizeof(s_sta.ssid) - 1] = '\0';
    s_sta.ip[0] = '\0';
    s_sta.reason = 0;
    s_sta.retry_left = WIFI_STA_MAX_RETRY;
    s_sta.state = WIFI_STA_CONNECTING;

    // 顺序很重要：先断开，让 DISCONNECTED 事件在换配置之前跑完。
    // 否则事件处理任务可能在 set_config 之后才执行，用旧配置再 connect 一次，
    // 结果卡在上一个网络上。60ms 是给事件队列留的余量，实测足够。
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(60));

    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_connect();
}

/* ---- 表单解析与 URL 解码 ---- */

static int hex_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_sz)
{
    size_t o = 0;
    for (size_t i = 0; src[i] && (o + 1) < dst_sz; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[o++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        // 注意：不把 '+' 当空格。前端用 encodeURIComponent，空格是 %20，
        // SSID 里真出现 '+' 时不该被吃掉。
        dst[o++] = src[i];
    }
    dst[o] = '\0';
}

// 从 form-urlencoded body 里取字段：匹配 "key=" 出现在开头或 '&' 之后
static bool form_get(const char *body, const char *key, char *out, size_t out_sz)
{
    size_t klen = strlen(key);
    const char *p = body;

    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t vlen = strcspn(v, "&");
            char raw[512];
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, v, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, out_sz);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    out[0] = '\0';
    return false;
}

/* ---- HTTP 端点 ---- */

// GET /api/wifi/scan -> 阻塞扫描一次（约 1~3s），返回周围 AP 列表
static esp_err_t wifi_scan_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    esp_wifi_set_ps(WIFI_PS_NONE);       // 扫描期间关省电，否则结果会漏

    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err != ESP_OK) {
        char b[128];
        snprintf(b, sizeof(b), "{\"ok\":false,\"error\":\"扫描启动失败: %s\"}",
                 esp_err_to_name(err));
        return httpd_resp_sendstr(req, b);
    }

    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > WIFI_SCAN_MAX_AP) n = WIFI_SCAN_MAX_AP;

    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(n ? n : 1, sizeof(wifi_ap_record_t));
    if (!recs) {
        esp_wifi_clear_ap_list();
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"内存不足\"}");
    }
    esp_wifi_scan_get_ap_records(&n, recs);

    char head[64];
    snprintf(head, sizeof(head), "{\"ok\":true,\"count\":%u,\"aps\":[", (unsigned)n);
    httpd_resp_send_chunk(req, head, HTTPD_RESP_USE_STRLEN);

    for (uint16_t i = 0; i < n; i++) {
        char item[320];
        size_t o = 0;

        // 拼装时每一步都要重新算剩余空间：snprintf 返回的是"想写多少"，
        // 截断时返回值会大于实际写入，直接累加 o 会让后面的 size 变成负数
        // （转成 size_t 就是巨大值），进而踩穿缓冲区。
        int room = (int)sizeof(item) - (int)o;
        int w = snprintf(item + o, (size_t)room, "%s{\"ssid\":\"", i ? "," : "");
        if (w < 0) break;
        o += (size_t)(w >= room ? room - 1 : w);

        for (int k = 0; recs[i].ssid[k]; k++) {
            unsigned char c = recs[i].ssid[k];
            room = (int)sizeof(item) - (int)o;
            if (room <= 8) break;          // 留出转义与结尾的余量

            if (c == '"' || c == '\\') {
                item[o++] = '\\';
                item[o++] = (char)c;
            } else if (c < 0x20) {
                w = snprintf(item + o, (size_t)room, "\\u%04x", c);
                if (w < 0) break;
                o += (size_t)(w >= room ? room - 1 : w);
            } else {
                item[o++] = (char)c;
            }
        }

        room = (int)sizeof(item) - (int)o;
        if (room > 1) {
            w = snprintf(item + o, (size_t)room,
                         "\",\"rssi\":%d,\"secure\":%s}",
                         recs[i].rssi,
                         recs[i].authmode == WIFI_AUTH_OPEN ? "false" : "true");
            if (w > 0) o += (size_t)(w >= room ? room - 1 : w);
        }

        httpd_resp_send_chunk(req, item, (ssize_t)o);
    }

    free(recs);
    httpd_resp_send_chunk(req, "]}", HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, NULL, 0);      // 结束分块响应
    return ESP_OK;
}

// POST /api/wifi/connect  body: ssid=xxx&password=yyy
static esp_err_t wifi_connect_post_handler(httpd_req_t *req)
{
    char body[512];
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(body)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"请求体长度不合法\"}");
    }

    int got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, body + got, total - got);
        if (r <= 0) {
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"读取请求体失败\"}");
        }
        got += r;
    }
    body[got] = '\0';

    char ssid_raw[200] = {0}, ssid[33] = {0};
    char pass_raw[200] = {0}, pass[65] = {0};

    if (!form_get(body, "ssid", ssid_raw, sizeof(ssid_raw)) || !ssid_raw[0]) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"SSID 不能为空\"}");
    }
    form_get(body, "password", pass_raw, sizeof(pass_raw));

    // 截断到协议上限：SSID 32 字节、WPA2 密码 63 字节
    snprintf(ssid, sizeof(ssid), "%.32s", ssid_raw);
    snprintf(pass, sizeof(pass), "%.63s", pass_raw);

    esp_err_t err = sta_save_cred(ssid, pass);
    printf("[WIFI] 收到配网请求: ssid=\"%s\" pass=%s (NVS 保存 %s)\n",
           ssid, pass[0] ? "已填写" : "空", err == ESP_OK ? "成功" : "失败");

    // 即便落盘失败也继续连，只是重启后要重配
    sta_apply_cred(ssid, pass);

    char b[160];
    snprintf(b, sizeof(b), "{\"ok\":true,\"ssid\":\"%.32s\",\"saved\":%s}",
             ssid, err == ESP_OK ? "true" : "false");

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, b);
}

// POST /api/wifi/forget -> 清除保存的凭据并断开
static esp_err_t wifi_forget_post_handler(httpd_req_t *req)
{
    sta_clear_cred();
    esp_wifi_disconnect();
    s_sta.state = WIFI_STA_IDLE;
    s_sta.ip[0] = '\0';
    s_sta.ssid[0] = '\0';
    s_sta.reason = 0;
    s_sta.retry_left = 0;
    printf("[WIFI] 已清除保存的 Wi-Fi 凭据\n");

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// GET /api/wifi/status -> 前端轮询连接状态
static esp_err_t wifi_status_get_handler(httpd_req_t *req)
{
    // 连接状态下补一次实时 RSSI，比断开时的旧值有意义
    if (s_sta.state == WIFI_STA_CONNECTED) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) s_sta.rssi = ap.rssi;
    }

    char saved[40] = {0};
    char s_ssid[33] = {0}, s_pass[65] = {0};
    if (sta_load_cred(s_ssid, sizeof(s_ssid), s_pass, sizeof(s_pass))) {
        snprintf(saved, sizeof(saved), "%.32s", s_ssid);
    }

    char b[420];
    snprintf(b, sizeof(b),
             "{\"ok\":true,\"state\":\"%s\",\"ssid\":\"%.32s\",\"ip\":\"%s\",\"rssi\":%d,"
             "\"reason\":%d,\"reason_text\":\"%s\",\"saved_ssid\":\"%s\","
             "\"ap_ssid\":\"%s\",\"ap_ip\":\"%s\"}",
             sta_state_str(), s_sta.ssid, s_sta.ip, s_sta.rssi,
             s_sta.reason, sta_reason_str(s_sta.reason), saved,
             WIFI_PORTAL_SSID, WIFI_PORTAL_IP);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, b);
}

/* ----------------- HTTP 请求路由处理 ----------------- */

// GET /favicon.ico -> 204 No Content
static esp_err_t favicon_get_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// GET / -> 返回内置 Gzip 压缩的高级 Web 刷图工作台
static esp_err_t index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    httpd_resp_send(req, (const char *)EPD_STUDIO_HTML_GZ, EPD_STUDIO_HTML_GZ_LEN);
    return ESP_OK;
}

// GET /api/status -> 轮询当前墨水屏刷新进度与状态
static esp_err_t status_get_handler(httpd_req_t *req)
{
    // 缓冲 320：s_status_msg 本身可到 127 字节，再加大括号里的五个字段，
    // 256 已经贴着极限，加 aborted 后必须放宽，否则 snprintf 会静默截断 JSON。
    char json_buf[320];
    snprintf(json_buf, sizeof(json_buf),
             "{\"busy\":%s,\"percent\":%d,\"status\":\"%s\",\"done\":%s,\"error\":%s,\"aborted\":%s}",
             s_refresh_busy ? "true" : "false",
             s_progress_percent,
             s_status_msg,
             s_refresh_done ? "true" : "false",
             s_refresh_error ? "true" : "false",
             s_refresh_aborted ? "true" : "false");

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, json_buf);
    return ESP_OK;
}

// POST /api/refresh/abort -> 强制停止当前刷屏流程（用户点"强行停止"按钮）
//
// 这个 handler 只置一个标志就返回，绝不在这里等待任务退出：
// httpd 是单任务，等 4.5 秒泄放会把整个页面（含状态轮询）一起卡死，
// 前端反而看不到"已停止"。真正的收尾在 worker 里做。
static esp_err_t refresh_abort_post_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (!s_refresh_busy) {
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"msg\":\"当前没有正在进行的刷屏流程\"}");
        return ESP_OK;
    }

    s_refresh_abort_req = true;
    snprintf(s_status_msg, sizeof(s_status_msg),
             "已收到停止请求（%d%%），正在中断并关场泄放...", s_progress_percent);
    printf("\n[ABORT] HTTP 收到强制停止请求，当前进度 %d%%，已置中断标志。\n", s_progress_percent);
    httpd_resp_sendstr(req, "{\"ok\":true,\"msg\":\"已请求停止\"}");
    return ESP_OK;
}

/* ------------------- 重启（POST /api/reboot） -------------------
 *
 * 为什么不在 handler 里直接 esp_restart()：
 *   handler 返回前必须让 200 响应真的发出去，否则前端拿到的是连接中断，
 *   只能看到"重启失败"而不是"已重启"。所以起一个 300ms 后执行的小任务。
 *
 * 为什么必须先关场：
 *   PN5180 一旦被置为发射，场是由它自己的寄存器维持的，esp_restart() 只复位
 *   ESP32、不复位 PN5180。不断场就重启，重启后天线会继续输出 13.56MHz 载波 ——
 *   白耗电，而且屏会一直处在"被供电但没人管"的半上电状态。所以关场这一步
 *   不是可选优化，是重启的必要前置动作。
 *
 * 为什么刷屏中直接拒绝：
 *   中断刷新需要 4 秒载波把 ±15V 泄到 0V（见 refresh_abort_exit_impl），
 *   重启给不了这 4 秒，会把电荷泵的高压硬切在屏上，残影很久甚至卡在半幅。
 *   所以刷屏时返回 ok:false，让前端提示"先点强行停止"——那条路径是干净的。
 */
static void reboot_task(void *pvParameters)
{
    (void)pvParameters;
    vTaskDelay(pdMS_TO_TICKS(300));     // 留出时间让 HTTP 响应发完
    printf("\n[REBOOT] 用户请求重启，执行 esp_restart()（屏上图像保持，WiFi 凭据从 NVS 恢复）\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
}

static esp_err_t reboot_post_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (s_refresh_busy) {
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"msg\":\"正在刷屏中，请先点进度条右侧的「强行停止」再重启\"}");
        return ESP_OK;
    }

    pn5180_rf_field_off();
    printf("\n[REBOOT] HTTP 收到重启请求，已先关断射频场，300ms 后重启。\n");
    xTaskCreate(reboot_task, "device_reboot", 3072, NULL, 5, NULL);

    httpd_resp_sendstr(req, "{\"ok\":true,\"msg\":\"设备正在重启，约 3 秒后恢复\"}");
    return ESP_OK;
}

// POST /upload_photo -> 流式接收数据直接写入 RAM 内存缓冲区 (0 Flash 擦写、0 磨损、毫秒级响应)
static esp_err_t upload_post_handler(httpd_req_t *req)
{
    int total_len = req->content_len;
    ESP_LOGI(TAG, "Incoming upload stream (RAM direct): content_len = %d", total_len);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (total_len <= 0 || total_len > EPD_RAM_MAX_LEN) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"无效的数据包长度\"}");
        return ESP_OK;
    }

    if (s_refresh_busy) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"墨水屏当前正在物理刷新中，请稍候！\"}");
        return ESP_OK;
    }

    if (!pn5180_hal_is_ready()) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"NFC 射频前端未就绪，请检查 PN5180 接线与供电！\"}");
        return ESP_OK;
    }

    // 1. 接收数据直接存入 112KB 动态 DRAM 静态内存缓冲区
    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, (char *)&s_epd_ram_buf[received], total_len - received);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ESP_LOGE(TAG, "HTTP receive failed: %d", ret);
            httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"接收图片二进制流失败\"}");
            return ESP_FAIL;
        }
        received += ret;
    }

    // 2. 遍历校验并统计分包数量
    int pkt_count = 0;
    int off = 0;
    while (off + 7 <= total_len) {
        if (s_epd_ram_buf[off] != 0xF0 || s_epd_ram_buf[off + 1] != 0xD3) {
            ESP_LOGW(TAG, "Invalid D3 header at offset %d", off);
            break;
        }
        uint8_t len_plus_2 = s_epd_ram_buf[off + 4];
        int pkt_len = 5 + len_plus_2;
        if (pkt_len < 7 || pkt_len > 260 || (off + pkt_len) > total_len) break;
        pkt_count++;
        off += pkt_len;
    }

    if (pkt_count == 0) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"msg\":\"数据中未找到有效的 D3 压缩分包\"}");
        return ESP_OK;
    }

    s_total_wire_bytes = off;
    s_packet_count = pkt_count;
    s_refresh_busy = true;
    s_refresh_done = false;
    s_refresh_error = false;
    s_refresh_abort_req = false;    // 新一轮开始，清掉上一轮可能残留的停止请求
    s_refresh_aborted = false;
    s_progress_percent = 20;
    snprintf(s_status_msg, sizeof(s_status_msg), "已接收 %d 个分包 (RAM 内存直传)，准备刷屏...", pkt_count);

    // 3. 启动异步电泳护航任务
    xTaskCreate(nfc_refresh_worker_task, "nfc_ram_escort", 4096, NULL, 22, NULL);

    char resp_buf[128];
    snprintf(resp_buf, sizeof(resp_buf),
             "{\"ok\":true,\"packets\":%d,\"bytes\":%d,\"msg\":\"上传成功，开始刷屏\"}",
             pkt_count, off);
    httpd_resp_sendstr(req, resp_buf);
    return ESP_OK;
}

// 供串口 'u' 指令直接向 RAM 缓冲区加载数据并触发刷新
uint8_t *wifi_portal_get_ram_buf(void)
{
    return s_epd_ram_buf;
}

bool wifi_portal_start_ram_refresh(int total_len)
{
    if (!pn5180_hal_is_ready()) {
        return false;
    }
    if (s_refresh_busy || total_len <= 0 || total_len > EPD_RAM_MAX_LEN) {
        return false;
    }

    int pkt_count = 0;
    int off = 0;
    while (off + 7 <= total_len) {
        if (s_epd_ram_buf[off] != 0xF0 || s_epd_ram_buf[off + 1] != 0xD3) break;
        uint8_t len_plus_2 = s_epd_ram_buf[off + 4];
        int pkt_len = 5 + len_plus_2;
        if (pkt_len < 7 || pkt_len > 260 || (off + pkt_len) > total_len) break;
        pkt_count++;
        off += pkt_len;
    }

    if (pkt_count == 0) {
        return false;
    }

    s_total_wire_bytes = off;
    s_packet_count = pkt_count;
    s_refresh_busy = true;
    s_refresh_done = false;
    s_refresh_error = false;
    s_refresh_abort_req = false;    // 新一轮开始，清掉上一轮可能残留的停止请求
    s_refresh_aborted = false;
    s_progress_percent = 20;
    snprintf(s_status_msg, sizeof(s_status_msg), "已接收 %d 个分包 (RAM 内存直传)，准备刷屏...", pkt_count);

    xTaskCreate(nfc_refresh_worker_task, "nfc_ram_escort", 4096, NULL, 22, NULL);
    return true;
}

// 触发 RAM 缓冲区中已上传图像的再次刷入 (供串口 'r' 快捷重刷使用)
bool wifi_portal_trigger_ram_refresh(void)
{
    if (!pn5180_hal_is_ready()) {
        return false;
    }
    if (s_refresh_busy || s_packet_count <= 0 || s_total_wire_bytes <= 0) {
        return false;
    }

    s_refresh_busy = true;
    s_refresh_done = false;
    s_refresh_error = false;
    s_refresh_abort_req = false;
    s_refresh_aborted = false;
    s_progress_percent = 20;
    snprintf(s_status_msg, sizeof(s_status_msg), "正在重新触发 RAM 图像刷新 (%d 分包)...", s_packet_count);

    xTaskCreate(nfc_refresh_worker_task, "nfc_ram_escort", 4096, NULL, 22, NULL);
    return true;
}

/* ----------------- Web 服务器初始化与启动 ----------------- */
esp_err_t wifi_portal_start(void)
{
    // 1. 初始化 TCP/IP 适配层
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    // STA 接口必须先建出来，APSTA 模式下两个 netif 同时存在。
    // 建了但没连路由器也不影响 AP —— 这是"配网失败仍能救回来"的基础。
    s_sta_netif = esp_netif_create_default_wifi_sta();

    // 配置 AP 的静态网关 IP: 192.168.4.1
    esp_netif_ip_info_t ip_info;
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_set_ip_info(ap_netif, &ip_info);
    esp_netif_dhcps_start(ap_netif);

    // 2. 配置并启动 Wi-Fi SoftAP
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = {
        .ap = {
            .ssid = WIFI_PORTAL_SSID,
            .ssid_len = strlen(WIFI_PORTAL_SSID),
            .channel = 1,
            .password = "",
            .max_connection = 4,
            .authmode = WIFI_AUTH_OPEN
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));

    // 事件必须在 esp_wifi_start 之前注册，否则会漏掉 STA_START
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &sta_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &sta_event_handler, NULL));

    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Wi-Fi SoftAP started. SSID: %s, IP: %s", WIFI_PORTAL_SSID, WIFI_PORTAL_IP);

    // 开机自动连上次保存的网络：连上就多一个局域网 IP，连不上也不影响热点
    {
        char a_ssid[33] = {0}, a_pass[65] = {0};
        if (sta_load_cred(a_ssid, sizeof(a_ssid), a_pass, sizeof(a_pass))) {
            printf("[WIFI] 发现已保存的网络 \"%s\"，开机自动连接\n", a_ssid);
            sta_apply_cred(a_ssid, a_pass);
        } else {
            printf("[WIFI] 尚无保存的 Wi-Fi，仅开热点模式（可在设置页配网）\n");
        }
    }

    // 3. 启动 DNS 劫持后台服务
    xTaskCreate(dns_server_task, "dns_server", 2560, NULL, 5, &s_dns_task_handle);

    // 4. 启动 HTTP 嵌入式 Web 工作台服务
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.max_uri_handlers = 16;      // 现有 6 个（含 /api/reboot）+ Wi-Fi 配网 4 个，留余量
    http_cfg.stack_size = 8192;
    http_cfg.lru_purge_enable = true;

    if (httpd_start(&s_http_server, &http_cfg) == ESP_OK) {
        httpd_uri_t favicon_uri = {
            .uri = "/favicon.ico",
            .method = HTTP_GET,
            .handler = favicon_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &favicon_uri);

        httpd_uri_t index_uri = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = index_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &index_uri);

        httpd_uri_t status_uri = {
            .uri = "/api/status",
            .method = HTTP_GET,
            .handler = status_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &status_uri);

        httpd_uri_t upload_uri = {
            .uri = "/upload_photo",
            .method = HTTP_POST,
            .handler = upload_post_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &upload_uri);

        // 前端"强行停止"按钮：只置标志，实际中断由刷屏任务自己完成
        httpd_uri_t refresh_abort_uri = {
            .uri = "/api/refresh/abort",
            .method = HTTP_POST,
            .handler = refresh_abort_post_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &refresh_abort_uri);

        // 头部"重启"按钮
        httpd_uri_t reboot_uri = {
            .uri = "/api/reboot",
            .method = HTTP_POST,
            .handler = reboot_post_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &reboot_uri);

        // 设置页：Wi-Fi 配网三件套 + 忘记网络
        httpd_uri_t wifi_scan_uri = {
            .uri = "/api/wifi/scan",
            .method = HTTP_GET,
            .handler = wifi_scan_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &wifi_scan_uri);

        httpd_uri_t wifi_connect_uri = {
            .uri = "/api/wifi/connect",
            .method = HTTP_POST,
            .handler = wifi_connect_post_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &wifi_connect_uri);

        httpd_uri_t wifi_status_uri = {
            .uri = "/api/wifi/status",
            .method = HTTP_GET,
            .handler = wifi_status_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &wifi_status_uri);

        httpd_uri_t wifi_forget_uri = {
            .uri = "/api/wifi/forget",
            .method = HTTP_POST,
            .handler = wifi_forget_post_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &wifi_forget_uri);

        ESP_LOGI(TAG, "HTTP Server started on http://%s/", WIFI_PORTAL_IP);
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Failed to start HTTP server!");
    return ESP_FAIL;
}

void wifi_portal_stop(void)
{
    if (s_http_server) {
        httpd_stop(s_http_server);
        s_http_server = NULL;
    }
    if (s_dns_socket >= 0) {
        close(s_dns_socket);
        s_dns_socket = -1;
    }
    if (s_dns_task_handle) {
        vTaskDelete(s_dns_task_handle);
        s_dns_task_handle = NULL;
    }
    esp_wifi_stop();
}

bool wifi_portal_is_busy(void)
{
    return s_refresh_busy;
}
