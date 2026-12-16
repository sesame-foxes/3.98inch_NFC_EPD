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

// 强制停止（前端"强行停止"按钮）。必须放在固件侧：前端停止轮询也拦不住
// nfc_refresh_worker_task 把 34s 保场 + 4.5s 泄放走完，期间 /upload_photo 一直被拒。
//   s_refresh_abort_req  置位 = 请 worker 在下一个可中断点退出
//   s_refresh_aborted    置位 = 已确实退出并关场完毕（前端用它与"失败"区分）
// 中断点只放在等待/间隙处，不放在 isodep_transceive 内部：一次收发最长约 7.5s（D4 的
// S(WTX) 链），那段是原子的。所以停止延迟 = 当前阻塞调用结束 + ≤100ms。
static volatile bool s_refresh_abort_req = false;
static volatile bool s_refresh_aborted = false;

// Pure RAM packet stream buffer (112 KB static DRAM buffer, zero Flash erase/wear)
#define EPD_RAM_MAX_LEN     (112 * 1024)
static uint8_t s_epd_ram_buf[EPD_RAM_MAX_LEN];
static int s_packet_count = 0;
static int s_total_wire_bytes = 0;

// ---------------- AGC 实时监测（设置页开关驱动）----------------
//
// 为什么单独开一个任务采样、而不是让 HTTP handler 来了就读：
//   /api/status 的节拍由前端决定（2.5s），调整屏幕位置时根本看不出读数怎么变；
//   而且每次请求都现场读寄存器，等于让 SPI 访问频率跟着浏览器走，无法预期。
// 独立任务固定 10Hz 采样、HTTP 只取缓存，总线占用恒定且与请求数无关。
//
// 10Hz（100ms）的取法：一次 REG_RF_STATUS 读约 30~60µs，占空比 <0.1%，
// 对射频毫无影响；人眼调位置要看出变化至少需要 5Hz，10Hz 已经足够顺滑，
// 再快只会让前端多拉几次请求而不增加信息。
//
// 读到 0 一律不写进统计：场开着时也会读到 0（两次寻卡之间的 RX 空闲期，
// 寄存器归 0；或 SPI 读失败），把它当样本会让显示在 195 和 0 之间乱跳。
// 所以缓存保留"最近一次有效值 + 采样时刻"，前端用 age_ms 表达"多久没读到有效值"。
#define AGC_MON_PERIOD_MS   100
#define AGC_MON_IDLE_MS     200     // 关闭时任务的自旋周期，避免空转吃 CPU
static volatile bool     s_agc_mon_on  = false;
static volatile uint16_t s_agc_mon_val = 0;
static volatile int64_t  s_agc_mon_ts  = 0;      // 最近一次有效采样时刻（us，0=还没有）
static volatile uint16_t s_agc_mon_min = 0xFFFF;
static volatile uint16_t s_agc_mon_max = 0;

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

static void agc_monitor_task(void *pvParameters)
{
    while (1) {
        if (!s_agc_mon_on) {
            vTaskDelay(pdMS_TO_TICKS(AGC_MON_IDLE_MS));
            continue;
        }
        // 场没开时不采样：关场后寄存器里是上一轮的残留值，读出来会显得"场还在"。
        if (pn5180_is_rf_on()) {
            uint16_t v = pn5180_get_agc();
            if (v > 0) {          // 0 = RX 空闲期或 SPI 读失败，不写进统计（见上方注释）
                s_agc_mon_val = v;
                s_agc_mon_ts  = esp_timer_get_time();
                if (v < s_agc_mon_min) s_agc_mon_min = v;
                if (v > s_agc_mon_max) s_agc_mon_max = v;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(AGC_MON_PERIOD_MS));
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
// D3 单包应答超时。实测屏幕处理一块（LZO 解压 + 帧缓存写入）avg=54ms / max=67ms，
// 800ms 已是 max 的 10 倍、且远超 ATS 的 FWT(309ms)。给到秒级只是空等：
// 一旦失步，超时会被重发次数乘上去，反而把"屏幕慢"拖成"屏幕彻底失步"。
#define EPD_PKT_TIMEOUT_MS        800
#define EPD_PKT_TIMEOUT_LAST_MS   1000   // 块末包：留出解压抖动余量
// 包级尝试次数。传输层内部已按同块号重发，2 轮足够：
// 第 2 次只覆盖"偶发漏答一帧但链路还活着"，真正失步交给重建逻辑。
#define EPD_PKT_ATTEMPTS          2
// 重发前的纯载波间隔：屏幕忙时不连发，避免把半接收的帧塞进它正在提交的窗口
#define EPD_PKT_RETRY_GAP_MS      100
// 失步后先做一次 RATS 链路重协商再重发当前包（参考 D4U isoDep.ts 的 resync：
// 重发 RATS 归零块号 -> 立刻重传，不重读 D1、不重发 PIN）。置 0 回到"失步直接重建"。
#define EPD_RESYNC_GAP_MS         150
#define EPD_ENABLE_RATS_RESYNC    1
#define EPD_PKT_BLOCKHEAD_RETRY_GAP_MS 300
// 会话重建次数上限。断点续传下单个会话只能撑 16~30 包（现场见过 6~7 包），
// 56 包需要 2~10 轮；40 次是"每轮约 3.8s 重建 + 3s 预充"的成本上限与走完之间的折中。
#define EPD_MAX_SESSION_RECOVER   40
#define EPD_RECOVER_POLL_TRIES    20

static bool nfc_poll_card(uint8_t *uid, uint8_t *sak, int max_polls)
{
    // RF_ON 命令下发 != 场真的起来（SPI 错位、芯片异常都会让 TX_RFON 等不到）。
    // 场没起时后面 20 次寻卡全是白探，现场现象就是"AGC 恒为 0 + 卡在寻卡"。
    // 这里显式确认一次，失败就重发命令，避免在无场状态下空转。
    pn5180_rf_field_on();
    vTaskDelay(pdMS_TO_TICKS(150));
    if (!pn5180_is_rf_on()) {
        printf("[NFC Poll] 开场未确认（TX_RFON 未到），重发 RF_ON 并延长稳定时间...\n");
        vTaskDelay(pdMS_TO_TICKS(50));
        pn5180_rf_field_on();
        vTaskDelay(pdMS_TO_TICKS(250));
        if (!pn5180_is_rf_on()) {
            printf("[NFC Poll] 开场仍失败（AGC=%u）—— 后续探卡大概率落空，请查场/天线/供电\n",
                   pn5180_get_agc());
        }
    }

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
    bool polled = nfc_poll_card(uid, &sak, EPD_RECOVER_POLL_TRIES);
    if (!polled) {
        int stage = iso14443a_last_fail_stage();
        printf("[NFC Recover] 重新寻卡失败（stage=%d, AGC=%u）\n", stage, pn5180_get_agc());
        // stage=1 = RF 配置 / 寄存器写入失败，说明 PN5180 的 SPI 命令通道已经坏了。
        // 现场实测这种情况下再怎么轮询都是 stage=1（45 次全败），必须硬复位芯片；
        // 复位后给一轮新的寻卡机会，救回来就继续断点续传，不动整幅数据。
        if (stage == 1 && pn5180_hal_recover()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            polled = nfc_poll_card(uid, &sak, EPD_RECOVER_POLL_TRIES);
            printf("[NFC Recover] 硬复位后重新寻卡：%s\n", polled ? "成功" : "仍失败");
        }
    }
    if (!polled) {
        printf("[NFC Recover] 寻卡最终失败（stage=%d）：屏幕可能已离开天线。\n",
               iso14443a_last_fail_stage());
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
 * 屏幕的块汇编器状态在会话重建（RATS）后就清零，所以续传点只能落在块首 sub=0。
 * 从块中间的 sub=k 续传会让它从块首开始等数据，收到标着 sub=k 的分包只会报
 * 6995（序列错）或把一整块写残。返回 true 表示发生了回退。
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

/* ------------------- 刷屏流程的可中断等待 -------------------
 * 一次完整刷屏的等待被切成很多段（冷复位、预充、每包间隙、回血、D4 后载波、保场），
 * 合计 60~80 秒。全部走 refresh_wait_ms()：按 100ms 切片检查停止请求。
 * 100ms 是权衡 —— 再小只是白唤醒 CPU，再大则停止响应变钝。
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

// 强制停止的唯一收口。两种收尾，因为 D4 前后的物理状态完全不同：
//   D4 之前：屏没收到刷新命令、电泳没启动，直接关场即可，一帧都不发。
//     【绝不能发 DE】DE 在传图阶段是非法命令（见块间隙那段），会被屏幕当新指令，
//     最坏是拿一份残缺帧缓存起一次刷新 —— "停止"反而触发半幅刷新。关场让屏
//     自己掉电复位，下一轮冷复位从干净状态开始。延迟 <100ms。
//   D4 之后：电泳在跑、电荷泵上了 ±15V，必须走 epd_safe_shutdown() 的 4s 载波
//     把高压泄到 0V 再关场，否则残压会让画面卡在半路、残影很久。代价 4.5s。
//     画面残缺不可避免（刷新被中途切断），重刷一次即可覆盖。
// 顺序是"先收尾、后置 done/busy"：收尾期间射频还在工作，不能让 /upload_photo 抢跑。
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

// 单次刷屏后台任务（纯 RAM 零拷贝直传）。
// 优先级 22 不是随手取的：ESP32-C3 单核，WiFi 栈是 23、HTTP/DNS 是 5。
// 刷屏期间手机连着 SoftAP 会周期性请求 /generate_204；只要 HTTP 任务抢到 CPU，
// PN5180 的 NSS 低电平窗口就被拉长、帧边界错乱（RX frame discarded），屏幕复位重传。
// 22 低于 WiFi（beacon 不断）又远高于 HTTP/DNS（探测请求插不进 SPI 时序）。
static void nfc_refresh_worker_task(void *pvParameters)
{
    // 刷写一开始就强制关掉 AGC 监测：D3 每块的收发对总线时序极敏感，
    // 多一路 10Hz 的寄存器读虽然不会交错（mutex 保证原子），但会排进间隙里
    // 拉长交互。设置页那个开关由此自动关闭，前端从 /api/agc 的 on 字段同步过去。
    // 场不用在这里关：紧跟着的 Stage 0 冷复位会 pn5180_rf_field_off()，
    // 刷写全程自己接管场，无需重复操作（重复关场还会跟后续开场抢时序）。
    if (s_agc_mon_on) {
        s_agc_mon_on = false;
        printf("[AGC MON] 刷写开始，已自动关闭 AGC 实时检测（场交由刷写流程接管）\n");
    }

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

    // Stage 0: 冷复位（关场静置，让屏彻底掉电）
    // 目的：屏会把上一轮没跑完的刷新任务带进本轮（D4 还没发就回 01 BUSY），
    // 而关场只让它退回 IDLE 层、清不掉 pending 任务，只有真正掉电状态机才归零。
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
    printf("\n[Stage 2/6] 纯载波预充电 3.3V 储能电容母线 (3000ms)...\n");
    snprintf(s_status_msg, sizeof(s_status_msg), "已识别标签，正在对 3.3V 储能电容预充电 (3秒)...");
    s_progress_percent = 35;
    if (!refresh_wait_ms(3000)) {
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

            // ===== 探活：原块号重发，不用 DE =====
            // 传图阶段 DE 一律不应答（见块间隙那段），拿它判"会话存活"会把活会话全判死。
            // 协议本身才是探活：卡还活着，同块号重发必回 9000 / R(ACK) / 6986。
            // 屏幕一旦静默，重发不可能唤醒它（实测重发 100% 无效），所以第一次
            // NO_RESPONSE 就直接转重建 —— 唯一有效的动作，把 15.6s 压到 1.85s。
            // （传输层内部还保留 1 次同块号重发，所以"第 1 次"其实已试过 2 帧。）
            if (len == ISODEP_RC_NO_RESPONSE && attempt + 1 >= 1) {
                // 借鉴 D4U 的 resync：先花一帧重协商链路层。RATS 把双方块号归零，
                // "重发当前包"在协议上就成了合法新传输，而不是被当重复帧丢掉；
                // 成功就重发、省掉 D1(48 字节 TLV) + PIN 两个往返，失败再按原路径重建。
                // 只做一次：A0 的真实故障是储能耗尽/卡复位，反复 RATS 唤不醒。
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

            // ===== 判"卡是欠压自复位，还是真的丢场" =====
            // 直接发 RATS、不断场：卡若已自行复位会退回 IDLE 并立刻回 ATS（探活成功）；
            // 仍处在 ACTIVE 会话中则 RATS 不应答（需完整重建）。
            // 这一步【必须无条件执行】，不能被 session_broken 之类的前置条件跳过 ——
            // 它是唯一能区分"卡复位"与"储能耗尽"的动作。
            // 若 attempt 循环里已为本包做过 RATS，直接沿用，不重复探活。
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

            // 【不做自适应加大块间隙】断点续传之后，失步是"单次会话能量预算耗尽"的
            // 预期行为，不是"参数不够"。若每次失步翻倍，间隙会涨到 4000ms（56 包光等待
            // 就 224 秒），而续传本来就能把断掉的部分补回来。

            if (card_idle && epd_read_identity(&info) && epd_authenticate()) {
                // 【断点续传】不归零：单次会话续航只有 16~30 包（总量 56 包），
                // 整幅重传在数学上就不可能成功 —— 这才是"频繁失步"的真正含义，必败而非随机。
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
            // 【只能盲等，禁止查询式门控】曾经改成"轮询 DE，报 IDLE 就发下一块"，
            // 结果从第 1 块起每次块末的 DE 全部无应答（irq=0x4006，RX 位没置），
            // 紧接着的 D3 必然 TIMEOUT、会话当场判死，链路从 12~16 包缩到 1~3 块。
            // 原因是 DE 在传图阶段根本不是合法命令：屏幕只认"下一个 D3 续包"，
            // DE 只在 D4 提交之后才有意义。间隙本身是纯载波空转，中途中断不损伤状态，
            // 所以这里也是"强行停止"最安全的落点。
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

    // Stage 4.5: 纯载波回血（D4 之前的收尾余量，参数见 EPD_PRE_D4_CARRIER_MS）。
    // 曾经一路加到 8~20 秒想"攒够能量"，问题依旧 —— 现场 AGC 显示泵是
    // "起振后 1 秒就掉"，不是"没能量起振"，加长回血改变不了这个形态。
    printf("\n[Stage 4.5] 点阵传输完成，纯载波回血 (%dms)...\n", EPD_PRE_D4_CARRIER_MS);
    snprintf(s_status_msg, sizeof(s_status_msg),
             "数据传输完成，为高压升压泵蓄能 (%dms)...", EPD_PRE_D4_CARRIER_MS);
    s_progress_percent = 82;
    // 按 500ms 粒度采样，日志里的 AGC 才有意义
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

    // 【Stage 4.8（D4 前置 DE 探活）已删除，不要加回来】
    // 参考实现的序列是 寻卡 -> RATS -> D1 -> PIN -> D3 -> D4，D4 之前【没有任何一步】
    // 查询状态。我们自创的前置探活跑过 4 轮，结论永远是 01(BUSY)，从未提供可行动信息，
    // 却让屏在收到刷新命令前先经历一轮多余交互。"链路是否活着"由 D4 能否回 9000 证明。

    // Stage 5: Trigger Refresh (D4) —— 单次发送
    //
    // D4 只发一次，任何情况下都不重发（D4U 与 kur0neko 两份实现都只发一次）。
    // 重发会让屏【重新开始一次完整刷新】，接着被安全断电硬切断 → 半幅/残影。
    // WTX 之后即使拿到最终状态字也不能凭静默定罪，DE 才是"有没有真的在刷"的判据。
    // D4 之后【不要再有任何发射】，让屏安静把刷新走完。
    // 报文由 EPD_D4_POWER_MS 生成，当前为 F0 D4 94 80 00（2000ms + Fast Mode），
    // 与 huawei-epd-pn532 / D4U 逐字节一致。预充与模式位都已验证无效，不要再改。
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

    // 【rc=3（本地解调失败）等于"不知道"，不等于失败】
    // 典型形态是 RX frame discarded: protocol_err=1 len=0 rx_status=0x00052000 ——
    // RX 位置了说明屏确实回了东西，只是我们一个字节都没解出来。
    // "不知道"交给 DE 就能变成"知道"：
    //   DE 01 -> 00 = 刷新真的走完 ; DE 恒 01 = D4 没被受理 ; 全程无应答 = 屏掉电复位
    // 三种结果指向完全不同的修法，比直接退出多拿三倍信息，代价只是一次保场。
    // 只有明确拒绝（rc=0，6985/6982 安全态丢失）才立即结束。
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
    // Stage 5.1：D4 回 9000 之后 1 秒内的探活。
    // 现象是 D4 受理那一刻屏幕会【闪一下】，紧接着就对任何 APDU 失联。
    // 这段采样用来区分三种形态：
    //   一上来就零应答 -> 屏在回完 9000 的瞬间关掉解调前端（关前端是刷新的第一步）
    //   先能应答后失联 -> 刷新跑了一小段被中断（能量/时序问题）
    //   出现 00(IDLE)  -> 刷新几秒内就走完了，画面没变是帧缓存/映射的问题
    // 采样只要 1 秒：结论已稳定，再多等纯属白等（整幅刷新实测约 35s，每秒都在账上）。
    if (d4_rc == 1) {
        printf("\n[Stage 5.1] 锁定闪屏瞬间：200ms 粒度连探 1 秒（起点＝D4 刚回 9000）...\n");
        int f_alive = 0, f_mute = 0, f_first_mute_ms = -1;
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
    // 屏回 S(WTX) 就进预充（D4 里 power=2000ms），这段时间它对任何 I-block 都可能不作答，
    // 插帧会被判"主机插队"。给 2 倍预充覆盖起振，之后才转 Stage 6 的保场/查证。每秒打一次 AGC。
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

    // Stage 6: 刷新确认。两条路径，取决于 D4 是否有明确应答：
    //   d4_rc == 1（9000）：同一会话上静默保场 + 稀疏探活，绝不关场重建（见下）
    //   其它：静默 -> 关场重开 -> 重新 RATS -> 查 DE，最多 N 轮
    snprintf(s_status_msg, sizeof(s_status_msg), "高压电泳刷新中，正在等待并查询屏幕状态...");
    s_progress_percent = 86;
    (void)on_escort_progress;   // 旧的连续轮询路径已由下面两条分支替代

    bool refresh_confirmed = false;
    int de_ans = 0, de_busy_cnt = 0, de_idle_cnt = 0, de_none_cnt = 0;
    int rounds_reactivated = 0;
    // D4 回 9000 = 屏已受理刷新，这是比 DE 更强的证据，必须按成功处理。
    // 实测同形态下 DE 恒 BUSY(01) 或干脆不应答，而用户看到的都是完整刷新 ——
    // 所以 DE 采样只作诊断，不能用来否定刷新（用"等不到 IDLE"判失败是方法论错误）。
    bool d4_accepted = false;

    if (d4_rc == 1) {
        // 路径一：D4 已回 9000。此时会话是活的（DE 能应答即为证），
        // 而关场重开会销毁会话、让屏跟着掉电，把正在进行的电泳硬生生打断。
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

        // 【这里曾是两段"诊断代码"，务必不要再加回来】
        //   ① 同会话零应答 -> 重激活 + 探 DE：只证明"屏还活着"，却要销毁会话、重发
        //      D1 + 两次 PIN，把本该安静保场的时间全占了。诊断价值为零。
        //   ② 二次 D4 验证：D4 被受理后重发 D4，屏会【重新开始一次完整刷新】，
        //      再被四步断电硬切 → 残影/半幅/偏色。直接违反"D4 只发一次"的硬规则。
        // 结论：D4 之后除了"保场 + 读 DE"，不发任何会改变屏幕状态的东西。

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
        // D4 已回 9000 —— 最强的一层证据，按【成功】处理。
        // 曾经这里会打印"结论E1/E2/E3"把"DE 恒 BUSY/不答"判成电泳未推进，但同样日志下
        // 用户目视看到的都是整幅刷新完成：这块屏进入刷新后只回 01 或干脆关前端，
        // 00(IDLE) 基本不会出现。用"等不到 IDLE"否定刷新是方法论错误。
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
        // 未确认：按"重激活是否成功"与"DE 是否应答"给可执行的结论，不写笼统的"未发生"。
        printf("[ERROR][EPD Driver] 刷新未确认完成。DE 查询：应答 %d 次（BUSY %d / IDLE %d），"
               "无应答 %d 次；重激活成功 %d 轮\n",
               de_ans, de_busy_cnt, de_idle_cnt, de_none_cnt, rounds_reactivated);
        printf("[ERROR][EPD Driver] D4 返回码 rc=%d (1=9000 / 2=受理 / 3=本地解调失败即未知)\n", d4_rc);
        if (rounds_reactivated == 0) {
            printf("[ERROR] 结论A：每轮重激活都失败 → 屏彻底不可寻，射频前端完全关闭。\n");
            printf("[ERROR]       先查贴合度/天线位置，再怀疑供能。\n");
        } else if (de_ans == 0) {
            printf("[ERROR] 结论B：重激活成功（能寻卡/RATS/D1）但 DE 零应答 → 命令层或权限问题。\n");
            printf("[ERROR]       核对 DE 之前是否必须先做 D8/PIN，以及 DE 的前置状态。\n");
        } else if (de_busy_cnt == de_ans) {
            printf("[ERROR] 结论C：DE 恒 BUSY(01) → 屏承认尚未刷完，但刷新没推进。\n");
            printf("[ERROR]       链路/命令/会话都通，缺的是能量：优先查耦合与贴合，别改 D4 power。\n");
        } else {
            printf("[ERROR] 结论D：DE 偶发应答 → 链路不稳，先把寻卡/会话稳定下来再谈刷新。\n");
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
 * 设置页可以让板子连家里的 Wi-Fi，连上后显示局域网 IP，手机电脑接同一个路由器
 * 就能直接访问，不必切到板子热点。四条设计取舍：
 *  1) 保留 AP，模式 APSTA：配网密码输错、路由器不在、连到别的网络找不到设备时，
 *     192.168.4.1 永远能救回来；纯 STA 一旦失败只能重烧。代价是单射频分时复用，
 *     扫描时 AP 断流 1~2 秒，连上后 AP 信道会跟随路由器切换一次。
 *  2) 凭据存 NVS（namespace wifi_cfg），开机自动连，失败重试 3 次。
 *  3) 连接必须异步：POST /api/wifi/connect 只下发配置就返回，前端轮询 status 取结果。
 *     httpd 单任务，handler 里等 DHCP 会把整个页面连轮询一起卡死十几秒。
 *  4) POST 用 form-urlencoded 不用 JSON：IDF 6.x 的 cJSON 不一定在默认依赖里，
 *     为两个字段引一个库不划算，表单解析二十行就够，也没有转义坑。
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

// GET /api/agc -> 读监测缓存。开启监测时完全不碰 SPI（HTTP 请求再多也不影响总线）；
// 关闭监测且场开着时现场读一次，方便"只想看一眼"的场景。
// age_ms = 距最近一次有效采样的毫秒数，-1 表示这一轮还没采到过有效值。
static esp_err_t agc_get_handler(httpd_req_t *req)
{
    char json_buf[192];
    bool rf_on = pn5180_is_rf_on();
    unsigned val = 0;
    long long age_ms = -1;

    if (s_agc_mon_on) {
        val = s_agc_mon_val;
        if (s_agc_mon_ts > 0) {
            age_ms = (esp_timer_get_time() - s_agc_mon_ts) / 1000;
        }
    } else if (rf_on) {
        val = pn5180_get_agc();
        age_ms = 0;
    }

    snprintf(json_buf, sizeof(json_buf),
             "{\"on\":%s,\"agc\":%u,\"min\":%u,\"max\":%u,\"age_ms\":%lld,\"rf\":%d}",
             s_agc_mon_on ? "true" : "false",
             val,
             (unsigned)(s_agc_mon_min == 0xFFFF ? 0 : s_agc_mon_min),
             (unsigned)s_agc_mon_max,
             age_ms,
             rf_on ? 1 : 0);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, json_buf);
    return ESP_OK;
}

// POST /api/agc/monitor?on=1|0 -> 开 / 关持续采样（设置页那个开关）。
// 开关直接联动射频场：开 = 起场 + 开始采样，关 = 停采样 + 关场。
// 否则会出现"开关开了但场是关的"——采样任务被 is_rf_on() 挡住，前端永远显示 "--"。
// 刷写中拒绝开启：D3 的每块收发对总线时序敏感，多一路 10Hz 寄存器读会插进间隙里。
static esp_err_t agc_monitor_post_handler(httpd_req_t *req)
{
    char qbuf[32] = {0};
    char vbuf[8]  = {0};
    bool want = true;                       // 没带参数时按"开启"处理
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK &&
        httpd_query_key_value(qbuf, "on", vbuf, sizeof(vbuf)) == ESP_OK) {
        want = (vbuf[0] != '0');
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (want && s_refresh_busy) {
        httpd_resp_sendstr(req,
            "{\"ok\":false,\"msg\":\"刷写进行中，AGC 检测已被自动关闭，请等本轮结束\"}");
        return ESP_OK;
    }

    if (want) {
        // 先起场再置采样开关：采样任务以 is_rf_on() 为门槛，场没起来时置 on 也没用。
        // rf_field_on 内部会等 TX_RFON（失败还会硬复位重试），返回 true 只代表命令已下发，
        // 必须再查 is_rf_on() 才是真实场状态。
        printf("[AGC MON] 开启检测，发起 RF_ON...\n");
        pn5180_rf_field_on();
        if (!pn5180_is_rf_on()) {
            printf("[AGC MON] 起场失败，检测未开启\n");
            httpd_resp_sendstr(req,
                "{\"ok\":false,\"msg\":\"射频场开启失败，请检查天线/供电后重试\"}");
            return ESP_OK;
        }
        // 每次开启都从空白统计开始，否则 min/max 会带着上一轮的历史值。
        s_agc_mon_val = 0;
        s_agc_mon_ts  = 0;
        s_agc_mon_min = 0xFFFF;
        s_agc_mon_max = 0;
    } else {
        // 关场前确认不在刷写：刷写流程自己管场，别把它的场误关了。
        // 正常路径下前端此时已因 on=false 停表，这里是防御性判断。
        if (!s_refresh_busy) {
            pn5180_rf_field_off();
            printf("[AGC MON] 关闭检测，射频场已关闭\n");
        }
    }
    s_agc_mon_on = want;

    char json_buf[64];
    snprintf(json_buf, sizeof(json_buf), "{\"ok\":true,\"on\":%s}", want ? "true" : "false");
    httpd_resp_sendstr(req, json_buf);
    return ESP_OK;
}

// GET /api/status -> 轮询当前墨水屏刷新进度与状态
static esp_err_t status_get_handler(httpd_req_t *req)
{
    // 缓冲 384：s_status_msg 可到 127 字节，再加 busy/percent/done/error/aborted/agc/rf
    // 七个字段，320 已贴近上限，加 AGC 后必须再放宽，否则 snprintf 会静默截断 JSON。
    char json_buf[384];
    // AGC 只在射场开着时才有意义：场关闭时寄存器里是上一轮的残留值，
    // 直接给前端看会让人以为"场还在"，所以这里明确区分 rf=0。
    // 监测任务开着时直接用它的缓存 —— 它 10Hz 采样，比这里现场读一次更准，
    // 也避免 /api/status 每 2.5s 额外插一次 SPI 事务。
    bool rf_on = pn5180_is_rf_on();
    unsigned agc;
    if (s_agc_mon_on && s_agc_mon_ts > 0) {
        agc = s_agc_mon_val;
    } else {
        agc = rf_on ? pn5180_get_agc() : 0;
    }
    snprintf(json_buf, sizeof(json_buf),
             "{\"busy\":%s,\"percent\":%d,\"status\":\"%s\",\"done\":%s,\"error\":%s,"
             "\"aborted\":%s,\"agc\":%u,\"rf\":%d}",
             s_refresh_busy ? "true" : "false",
             s_progress_percent,
             s_status_msg,
             s_refresh_done ? "true" : "false",
             s_refresh_error ? "true" : "false",
             s_refresh_aborted ? "true" : "false",
             agc, rf_on ? 1 : 0);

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
 * 三个必须这么做的理由：
 *  1) handler 里不能直接 esp_restart()：200 响应还没发完就复位，前端拿到的是连接
 *     中断，只能看到"重启失败"。所以起一个 300ms 后执行的小任务。
 *  2) 必须先 pn5180_rf_field_off()：场的状态由 PN5180 自己的寄存器维持，
 *     esp_restart() 只复位 ESP32、不复位 PN5180。不断场就重启，天线会在重启后
 *     继续输出 13.56MHz —— 白耗电，屏还处在"被供电但没人管"的半上电状态。
 *  3) 刷屏中直接拒绝：中断刷新需要 4s 载波把 ±15V 泄到 0V（见 refresh_abort_exit_impl），
 *     重启给不了这 4 秒，会把高压硬切在屏上。让前端提示"先点强行停止"。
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

    // 3.5 AGC 实时监测任务（常驻，采样开关由设置页控制）。
    // 优先级 4 低于 HTTP(5)：它只是周期性读一个寄存器，不该跟 HTTP 抢 CPU；
    // 关闭状态下每 200ms 只醒一次看一眼标志就继续睡，几乎不吃调度。
    xTaskCreate(agc_monitor_task, "agc_mon", 2560, NULL, 4, NULL);

    // 4. 启动 HTTP 嵌入式 Web 工作台服务
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.max_uri_handlers = 16;      // 现有 12 个（页面/状态/上传/停止/重启/AGC×2 + Wi-Fi 4 个），留余量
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

        // 设置页：AGC 实时检测开关（GET 取缓存值 / POST 开关采样）
        httpd_uri_t agc_get_uri = {
            .uri = "/api/agc",
            .method = HTTP_GET,
            .handler = agc_get_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &agc_get_uri);

        httpd_uri_t agc_mon_uri = {
            .uri = "/api/agc/monitor",
            .method = HTTP_POST,
            .handler = agc_monitor_post_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(s_http_server, &agc_mon_uri);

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
