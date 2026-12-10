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
// 传到固定包数必然 brownout；高于此阈值则可一直充上去。
// 因此起始间隙直接取阈值以上的 1000ms，失步时再自适应翻倍到 2000ms。
// 正常包应答实测只需 55ms，所以这 1 秒几乎全是给卡充电，不是等它处理。
#define EPD_D3_SUBPACKET_GAP_MS 12
#define EPD_D3_BLOCK_GAP_MS     1000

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

// D4 之后的高压电泳护航时长（纯载波零调制，保护升压泵不被 ASK 切波打垮）
#define EPD_ESCORT_HOLD_SECONDS          30
#define EPD_ESCORT_PURE_CARRIER_SECONDS  30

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
} epd_panel_info_t;

// Optional progress callback during electrophoretic refresh escort
typedef void (*epd_escort_cb_t)(int current_sec, int total_sec, uint16_t agc, bool settling);

// EPD Protocol APIs (Ported & refined from QPoll Lite PanelProtocol.java)
bool epd_read_identity(epd_panel_info_t *info);
bool epd_authenticate(void);
bool epd_transfer_packets(const epd_packet_t *packets, int count);
bool epd_trigger_refresh(uint16_t power_ms, bool official_check);
bool epd_query_de(uint8_t *status);      // DE 忙状态查询：true=响应有效, status 1=忙 0=空闲
bool epd_hold_and_keepalive(int hold_seconds);
bool epd_hold_and_keepalive_cb(int hold_seconds, epd_escort_cb_t cb);
void epd_safe_shutdown(void);

#ifdef __cplusplus
}
#endif
