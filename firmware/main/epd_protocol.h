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
 *   画面缺一块 / 只刷了一半          -> 能量没跟上，调大 EPD_D4_DE_POLL_BUDGET_MS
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
#define EPD_D3_BLOCK_GAP_MS     300

// D4 报文里的高压泵预充脉宽（单位 100ms，合法范围 100~12700）。
//
// 【2026-12-13 能量实验已证伪，回到 2000ms】
// 上一版把预充抬到 4800ms（报文 B0 80 00），从全白起点刷 calib_a1 连续三次仍只闪一下。
// 同一块屏、同一耦合、同一固件下 A1 直通档刷同一张图稳定成功 —— 能量、贴合、供电
// 三者完全相同，唯一差别是那 552 列的排列。所以瓶颈不在能量预算，预充这条到此为止，
// 不要再往上加（加了无效，只会拉长 S(WTX) 与失败窗口）。
//   能刷：纯色、全白+0.85% 内容、左右镜像图（两块内容一致）—— 负载高低都能过
//   不能刷：满幅却左右不同的图 —— 与 D4 预充无关
//
// 本轮改为只动第 4 字节：Fast Mode(0x80) -> Official Check(0x00)，报文 `F0 D4 94 00 00`。
// 依据：Fast Mode 很可能是"两块驱动 IC 并行高速推进"，而 A0 屏由两块 276 列拼接，
// 并行模式下两块内容不一致时电流互相打架；Official Check 走标准波形流程，理论上更稳。
// 此前只试过 `0x85 00 00`（500ms + Official），预充和模式一起变，是混合变量，说明不了问题。
#define EPD_D4_POWER_MS 2000

// D4 第 4 字节（模式位）：true = Official Check(0x00)，false = Fast Mode(0x80)。
// 改动它等于改报文语义，必须单独一轮验证，不要和预充/保场一起动。
#define EPD_D4_OFFICIAL_CHECK true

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
// 只在 D4 结果不明（rc=2/3）时用；rc=1 已确认启动的直接进 EPD_D4_DE_POLL_* 轮询。
#define EPD_POST_D4_CARRIER_MS 4000

// D4 本地解调失败时（RX 位置了但一个字节都没解出，如 rx_status=0x00052000）
// 的结果是【未知】而不是失败：给短档保场，靠 DE 反推。
//   DE 01 -> 00 = 刷新真的走完 ; DE 恒 01 = D4 没被受理 ; 全程无应答 = 屏掉电复位
#define EPD_D4_UNKNOWN_CARRIER_MS        3000

// D4 结果未知 / 仅受理时的兜底路径：静默保场 -> 关场重开 -> 重新 RATS -> 查 DE。
// 只有 d4_rc != 1 才会走；9000 已确认时走上面的 EPD_D4_DE_POLL_*，绝不打断会话。
#define EPD_REFRESH_QUIET_SECONDS        60
#define EPD_REFRESH_QUIET_STEP_SECONDS   45
#define EPD_REFRESH_VERIFY_ROUNDS        4

// D4 回 9000 之后：模仿 D4U-DoforYou/NFC-card-reader 的 _trigger_refresh()。
//
// D4U 的行为（Python 与 TS 两份实现逐行一致）：D4 发一次 -> 立刻开始轮询 DE，
// 两次查询之间 sleep(0.5)，DE=00 立即判完成并返回，DE=01 继续等，其它状态直接报错，
// 总预算 120s。它【没有】"纯载波静默保场"这一段 —— 射频场是靠每次 DE 交互持续喂住的。
//
// 我们照抄它的节奏与完成判据，只改两处，都有实测依据：
//   1) 预算 120s -> 40s：整幅刷新实测约 35s，40s 留 5s 余量，再长只是拖时间。
//   2) 无应答不判错：D4U 的屏全程都能答，我们的屏一进刷新就关掉解调前端
//      （test15 实测同会话 240s 内 87 次查询全部零应答）。照抄"异常即失败"
//      会让每一轮在第一秒就报错退出，所以无应答只计数、继续下一轮；
//      完成判据不变，仍然只有 DE=00 才算完成。
//   3) 单次查询超时 1000ms -> 200ms，间隔 500ms -> 100ms。
//      【为什么】屏无应答时，传输层会"等超时 + 250ms 纯载波 + 再发一次"，
//      所以一次查询的墙钟时间 = 2×超时 + 250ms + 间隔。原来 2×1000+250+500 = 2.75s，
//      40s 预算里只发得出 15 次（实测日志 @6ms / @2795ms / @5581ms）；
//      D4U 在 40s 里能发约 80 次。改成 200ms 后一轮约 0.65s，40s 能发约 60 次，
//      与它的节奏同一量级。200ms 远大于实测应答时间（ack avg 60ms），不会把
//      "活着但慢半拍"误判成无应答 —— 真漏一次也只是下一轮再问，代价很小。
#define EPD_D4_DE_POLL_TO_MS             200    // 单次 DE 查询的空中等待预算
#define EPD_D4_DE_POLL_GAP_MS            100    // 两次查询之间的额外间隔（总节奏约 0.65s）
#define EPD_D4_DE_POLL_BUDGET_MS         40000  // D4 之后 DE 轮询的总预算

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
