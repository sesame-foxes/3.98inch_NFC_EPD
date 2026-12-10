#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_EPD_PACKETS 480

// D3 pacing: 权威实现（qpoll-lite / eink-qpoll-flash PanelProtocol.java）在分包之间
// 只依赖屏幕自己的 ISO-DEP 应答做节流，不插长暂停。这里保留毫秒级间隔用于无源屏储能。
// 【块间隙 · 2026-12-11 02:4x 定量结论】
// monitor_log9/10 给出两组"间隙 vs 传图坚持包数"的实测：
//   间隙 150ms -> 第 16 包复位（连续工作约 3.3s）
//   间隙 400ms -> 第 23 包复位（连续工作约 10.5s）
// 设每块屏幕写入耗能相当于 E_w 秒采集量、采集功率 P_h，按"净亏空累计到储能上限即复位"守恒：
//   16·(E_w − 0.15·P_h) = 23·(E_w − 0.40·P_h)  =>  E_w ≈ 0.97·P_h
// 即【每个块需要约 1 秒纯载波才刚好收回写入耗能】。低于此阈值卡内储能持续净流出，
// 传到固定包数必然失步；高于此阈值则可一直充上去。
// 正常包应答实测只需 55ms，所以这几秒几乎全是给卡充电，不是等它处理。
//
// 【2026-12-11 03:0x 第三次实测修正】monitor_log11 在 2000ms 间隙下一路跑到 30/56
// （前 30 包零 WARN，最后是被串口重连复位打断，属外部干扰而非卡片问题），
// 而 1000ms 时只能到 19/56 —— 说明 1000ms 仍在阈值附近、1000 与 2000 之间跨越了临界点。
// 因此基线直接取实测有效的 2000ms，失步时再自适应翻倍到 4000ms。
// 代价：56 包 × (55ms 应答 + 2000ms 充电) ≈ 115 秒。先保证能刷上，再谈提速。
#define EPD_D3_SUBPACKET_GAP_MS 12
#define EPD_D3_BLOCK_GAP_MS     2000

// 【已废弃 · 2026-12-11 03:0x 实测证伪】块间 DE 就绪门控。
// 02:3x 曾把固定盲等改成"块末轮询 CMD_DE，报 IDLE 就立刻发下一块，间隙自适应"，
// 理由是"屏幕 55ms 就能应答，白等 2 秒太浪费"。
// 实测（monitor_test1.txt）证明这条路是错的：传图阶段屏幕对 DE 【完全不答】——
// 每次块末 10~15 个 6 字节 DE 帧全部 irq=0x4006（RX 位没置），紧接着的 D3 也必然
// TIMEOUT，会话当场判死；原本能跑 12~16 包的链路被压到 1~3 块就断。
// 屏幕上电到 D4 提交之间，状态机只认 D3 续包，DE 是野命令；DE 只在刷新推进阶段有意义。
// 结论：块间只能用固定充电间隙 EPD_D3_BLOCK_GAP_MS，禁止任何查询式门控。
// #define EPD_BLOCK_READY_MAX_MS   2500
// #define EPD_BLOCK_READY_POLL_MS  100
// #define EPD_BLOCK_READY_DE_TO_MS 400

// 【已废弃】周期性 500ms 纯载波回血：
// 实测 A0 屏在第 32 包回血后立刻 rx_len=0(TIMEOUT) 且块号停摆（AGC 正常，非欠压），
// 说明屏幕在无调制间隙超过 FWT 后已丢弃 ISO-DEP 接收状态。
// 储能由毫秒级分包间隔已足够，故彻底移除（不要再打开）。
// #define EPD_RECHARGE_EVERY_N 32
// #define EPD_RECHARGE_MS      500

// D4 上电等待（屏幕内部高压泵预充脉宽，单位 100ms）。
// 权威实现默认 6000ms，可调 100~12700ms；耦合偏弱（AGC>190）的屏必须给足，
// 否则刷新会中途掉电、画面不动。
#define EPD_D4_POWER_MS 6000

// D4 等待 9000 的额外预算（权威实现取 powerMs + 5000）。
// 【2026-12-11 对照 huawei-epd-pn532 修正】屏幕回 S(WTX) 只代表"命令已收下、正在预充"，
// 绝不能当成功——那正是"网页报完成、屏幕没动"的来源。这里放宽到 +10000ms，
// 让真机上预充偏慢的屏也有机会回 9000，而不是被过早判超时后走兜底假成功。
#define EPD_D4_TIMEOUT_EXTRA_MS 10000

// D4 之后的刷新等待时长与方式。
//
// 【2026-12-11 03:1x 对齐权威实现，推翻"纯载波静默护航"】
// 对照 eink-qpoll-flash 的 PanelProtocol.write()：D4 之后它【立刻开始持续发 CMD_DE】，
// 间隔 pollMs（0~500ms，默认量级 300ms），最长等 90 秒，判据是
//   「曾观察到 BUSY，且随后连续 3 次 IDLE」才算真正刷完。
// 本工程此前自创的"纯载波静默 30 秒、零查询"没有任何依据，且屏幕在静默窗口里
// 等不到主机指令时可能根本不起刷——这正是"A1 能刷、A0 刷不动"最合理的解释方向。
// 因此纯载波阶段彻底取消（=0），改为全程 DE 闭环轮询。
// 注意：屏幕刷新期间 DE 是必须应答的，权威实现对该查询用 requireOk 语义。
#define EPD_ESCORT_HOLD_SECONDS          90   // 权威上限 90s；真正刷完会提前返回
#define EPD_ESCORT_PURE_CARRIER_SECONDS  0    // 已废弃：不再静默等，改为持续 DE 轮询
#define EPD_ESCORT_POLL_MS               300  // DE 轮询间隔（权威 pollMs 范围 0~500）
#define EPD_ESCORT_IDLE_CONFIRM          3    // 连续 N 次 IDLE 才认定完成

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
    // D1 里另外三个字段。字段布局来自 huawei-epd-pn532 的 parse_device_info()：
    //   A0[3:5]=height(BE)  A0[5:7]=width(BE)  B1=colors  B2=firmware  C0[3]=压缩开关
    // 【重要】这批 3.98" 屏自报的是 552×1536 / 2 色（官方式修正：按 552×768 / 4 色处理），
    // A1 与 A0 两块屏实测 48 字节 TLV 完全一致。所以这些字段【只能打印，不能拿来做分支】，
    // 尤其不能用来区分 A0/A1——身份层根本区分不出来（连 UID 都是同一个 FE F0 72 1E）。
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
bool epd_trigger_refresh(uint16_t power_ms, bool official_check);
bool epd_query_de(uint8_t *status);      // DE 忙状态查询：true=响应有效, status 1=忙 0=空闲
// 带超时的 DE 查询：块间"就绪门控"用短超时（400ms），避免屏幕忙不应答时白等 1.5s×N 次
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
