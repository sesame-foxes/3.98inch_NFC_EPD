#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ================= D3 点阵传输节奏 =================
 *
 * 无源屏靠 NFC 场取能。收到一块（2000 字节）后要把内容解压写进帧缓存，
 * 这段时间储能只出不进，所以块间必须留纯载波回血。
 *
 * 【硬规律】ACK 只代表"帧收到了"，不代表"2000 字节已落盘"。
 * 间隙太小时下一包会覆盖还没写完的块，帧缓存残缺 —— D4 照样回 9000
 * （那只是语法接受），屏幕却拒绝推进电泳，表现为"只闪一下 / 局部残影"。
 * 这不是能量问题：AGC 全程正常，加长预充也救不回来。
 *
 * 失败形态对照（改参数前先认形态，两者症状不同、调的地方也不同）：
 *   整幅没变 / 只闪一下 / 局部残影  -> 帧缓存没写进去，调大 EPD_D3_BLOCK_GAP_MS
 *   画面缺一块 / 只刷了一半          -> 能量没跟上，调大 EPD_D4_OK_POLL_SECONDS
 *
 * 【2026-12-13 03:4x 定 300ms】用户判断 gap 够用，直接在仓库里改值测试，本轮统一落 300。
 * 已知锚点：150ms 第 16 包失步（通信断）、300ms 曾出现传输全通但帧缓存写坏（只闪一下）、
 * 400ms 概率坏块、450ms 第 42 包被拒、500ms 零失步且画面正确。
 * 300ms 是已知失败档，这轮在【修好 SPI 互斥】的链路上重验：若传输全通且画面正确，
 * 说明当年 300ms 的失败另有原因；若仍是只闪一下，就坐实了帧缓存被覆盖。
 * 回退值 450，已验证的完美值是 500。
 *
 * 【禁令】D3 传输期间不得插入任何 DE 查询等"查询式门控"：
 * 屏幕在收 D3 时状态机只认下一个 D3 续包，DE 会被当野命令，紧接着的 D3
 * 必然 TIMEOUT、会话当场判死（实测从 12~16 包缩到 1~3 块就断）。
 * 同理也不得插入 500ms 级别的长回血：无调制时间超过屏幕 FWT 会丢掉
 * ISO-DEP 接收状态，块号随即错位。
 */
#define EPD_D3_SUBPACKET_GAP_MS 12
#define EPD_D3_BLOCK_GAP_MS     500

// ================= D4 之后允许的主机发射（诊断开关）=================
//
// 【硬规律】D4 回 9000 那一刻屏就开始电泳，此后它对任何主机发射都可能判成
// "主机插队"而打断高压泵时序。整个 D4 之后只有两处会发射，共 6 次：
//   Stage 5.1  +0~1s   5 次 DE（300ms 超时 + 200ms 间隔）
//   Stage 6    @30s    1 次 DE（EPD_D4_OK_POLL_MS=30000，34s 预算内正好命中一次）
// A0 屏的失败形态是"只闪一下、在保场结束前就停"，两种干扰都可能造成它。
//
// 诊断取值（两个都置 0 = 纯载波 + 读 AGC，全程不发射）：
//   0/0  排除整族"发射干扰"假设，一轮定论
//   5/0  只留 1s 内的连发，测"起振期被打断"
//   0/1  只留 30s 那次，测"末段电泳被打断"
// 关掉探活不影响收尾判定：d4_rc==1 已足以判成功（见 Stage 6.5），
// 只是 Stage 6.5 的 DE 采样汇总会全 0，那不是异常。
#define EPD_D4_POST_1S_PROBE_COUNT  0   // Stage 5.1 连发次数（原 5）
#define EPD_D4_HOLD_PROBE_ENABLE    0   // Stage 6 保场期是否在 30s 处探 1 次（原 1）

// D4 报文里的高压泵预充脉宽（单位 100ms，合法范围 100~12700）。
// 报文固定 `F0 D4 94 80 00`，即 power=2000ms，与两份实测能刷出画面的实现
// （huawei-epd-pn532 的 build_refresh_command 默认值、D4U 的 HUAWEI_REFRESH）逐字节一致。
// 500ms（0x85）也能拿到 9000，但没人验证过它能否刷完 —— 这个字节不要再动。
#define EPD_D4_POWER_MS 2000

// D4 之前的纯载波余量（不调制，只给屏充储能电容）。
// 参考实现是 0（D3 结束直接发 D4），这里留 1.5s 作为传输收尾。
// 曾试着加到 3s 想"起振前补能"，复查现场 AGC 后判定无效并回退：
// 泵是 D4 后 200ms 冲到 187、1 秒内跌回 146 —— 属于"起振了又掉下来"，
// 不是"没能量起振"。起振前多等 1.5 秒改变不了这个形态，只是白拖时长。
#define EPD_PRE_D4_CARRIER_MS 1500

// D4 等最终应答的兜底预算（屏幕一帧都不回时用）。
// S(WTX) 之后的等待由传输层按 WTXM 窗口控制，这里只兜底 power + 8s ≈ 10s。
#define EPD_D4_TIMEOUT_EXTRA_MS 8000

// 旧的"持续 DE 轮询护航"参数（epd_hold_and_keepalive 用，当前主流程不调用）。
// 保留定义是为了需要时能手动跑一遍原始护航逻辑做对照。
#define EPD_ESCORT_HOLD_SECONDS          300
#define EPD_ESCORT_POLL_MS               2000
#define EPD_ESCORT_IDLE_CONFIRM          3    // 连续 N 次 IDLE 才认定完成

// DE 单次查询超时。必须大于 ATS 给出的 FWT（实测 309ms），
// 否则"活着但慢半拍"会被当成无应答。1000ms 够容纳 FWT + 屏幕处理。
#define EPD_DE_POLL_TO_MS                1000

// DE 连续无应答的容忍上限（按时间累计，不是按次数）。
// 屏幕预充/刷新期间本来就可能长时间不答，用次数判死会误杀；只在旧护航路径上用。
#define EPD_DE_SILENCE_MAX_MS            300000

// 流程开始前的关场冷复位：让屏彻底掉电，清掉上一轮残留状态。
// 500ms 只保证"场上没有残留会话"就够。曾经拉到 5s 想清"残留 BUSY"，
// 但 01(BUSY) 在屏幕刚上电时本来就是常态，那 5 秒从未解决过任何问题，
// 反而让屏以最冷的断电状态开始（手机刷图前不做这个动作）。
#define EPD_PRE_FLOW_RESET_MS 500

// D4 之后的纯载波静默期（不插任何帧）。D4 里的预充是 2000ms，
// 取 2 倍覆盖起振阶段；这段时间插帧会被屏幕判"主机插队"。
// 剩下的时间交给 Stage 6 保场 —— 那里才是需要长时间安静供电的窗口。
#define EPD_POST_D4_CARRIER_MS 4000

// D4 本地解调失败时（RX 位置了但一个字节都没解出，如 rx_status=0x00052000）
// 的结果是【未知】而不是失败：给短档保场，靠 DE 反推。
//   DE 01 -> 00 = 刷新真的走完 ; DE 恒 01 = D4 没被受理 ; 全程无应答 = 屏掉电复位
#define EPD_D4_UNKNOWN_CARRIER_MS        3000

// D4 结果未知 / 仅受理时的兜底路径：静默保场 -> 关场重开 -> 重新 RATS -> 查 DE。
// 只有 d4_rc != 1 才会走；9000 已确认时走下面的 EPD_D4_OK_POLL_*，绝不打断会话。
#define EPD_REFRESH_QUIET_SECONDS        60
#define EPD_REFRESH_QUIET_STEP_SECONDS   45
#define EPD_REFRESH_VERIFY_ROUNDS        4

// D4 回 9000 之后：同一会话上"静默保场为主 + 稀疏探活"，全程不关场、不重建会话。
//
// 【硬规律】屏幕进入电泳刷新后，对任何主机发射都不应答；发射越多越容易被它判成
// "主机插队"而打断高压泵时序。所以 D4 之后除读 AGC（不发射）外一帧都不发，宁可少探。
// 实测整幅刷新约 35s（从屏幕开始变化到画面定住）；当前 D4 后总等待
// = 探活 1s + 纯载波 4s + 保场 34s = 39s，余量约 4s。
// 若出现"缺一块 / 半幅"，第一个加回去的是这里的保场时长（34 -> 42），不要动块间隙。
#define EPD_D4_OK_POLL_MS                30000  // 探活间隔：纯保场为主，30s 才打扰一次
#define EPD_D4_OK_POLL_SECONDS           34     // 同会话探活总预算（不打断会话）

typedef struct {
    uint8_t block;
    uint8_t subpacket;
    bool last_in_block;
    uint16_t len;
    uint8_t inf[260];
} epd_packet_t;

typedef struct {
    uint8_t uid[8];
    uint8_t a0_geom[7];
    uint8_t a1_scan[7];
    bool top_down;
    // D1 里另外三个字段。布局来自 huawei-epd-pn532 的 parse_device_info()：
    //   A0[3:5]=height(BE)  A0[5:7]=width(BE)  B1=colors  B2=firmware  C0[3]=压缩开关
    // 【重要】这批 3.98" 屏自报 552×1536 / 2 色（按 552×768 / 4 色处理），
    // A0 与 A1 两块屏的 48 字节 TLV 完全一致（连 UID 都是同一个 FE F0 72 1E）。
    // 所以这些字段【只能打印，不能拿来做分支】，尤其不能用来区分 A0/A1。
    uint16_t d1_width;
    uint16_t d1_height;
    uint8_t  d1_colors;
    uint8_t  d1_firmware;
    bool     d1_compression;
    // 自报几何是否为"552×1536 + 2 色"这一官方等价形式（105984 字节总量相同）。
    bool     geom_alias_1536;
} epd_panel_info_t;

// Optional progress callback during electrophoretic refresh escort
typedef void (*epd_escort_cb_t)(int current_sec, int total_sec, uint16_t agc, bool settling);

// EPD Protocol APIs (Ported & refined from QPoll Lite PanelProtocol.java)
bool epd_read_identity(epd_panel_info_t *info);
bool epd_authenticate(void);
bool epd_transfer_packets(const epd_packet_t *packets, int count);
// D4 只发一次（任何情况下都不重发）。返回：1=9000 已确认启动, 2=已被受理(WTX/6986)待 DE 确认,
// 3=未收到可解析应答(结果未知，禁判死，必须由 DE 反推), 0=屏幕明确拒绝
int epd_trigger_refresh(uint16_t power_ms, bool official_check);
bool epd_query_de(uint8_t *status);      // DE 忙状态查询：true=响应有效, status 1=忙 0=空闲
// 带超时的 DE 查询（仅用于 D4 之后的探活；D3 传输期间禁止任何 DE 查询）
bool epd_query_de_to(uint8_t *status, uint32_t timeout_ms);
// 本次流程中是否曾观察到屏幕报告 BUSY（由护航/DE 轮询期间记录）。
// 上层用它判断"忙→空闲"这个转换是否真的发生过，避免重复从零计数导致误判未确认。
bool epd_refresh_was_busy(void);
bool epd_hold_and_keepalive(int hold_seconds);
bool epd_hold_and_keepalive_cb(int hold_seconds, epd_escort_cb_t cb);
void epd_safe_shutdown(void);

#ifdef __cplusplus
}
#endif
