#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_EPD_PACKETS 480

// D3 pacing: 权威实现（qpoll-lite / eink-qpoll-flash PanelProtocol.java）在分包之间
// 只依赖屏幕自己的 ISO-DEP 应答做节流，不插长暂停。这里保留毫秒级间隔用于无源屏储能。
//
// 【块间隙 · 2026-12-11 02:3x 结论修正】
// monitor_log9 给出了此前从未测过的硬数据：正常包应答只需 55ms（ack avg=55 max=56），
// 所以"屏幕提交一块很慢"这个假设不成立，间隙不是用来等它处理的。
// 真正的现象是：某个包发出去后屏幕沉默整整 5 秒，重发才回一个坏帧
// （rx_status=0x002de000 长度 0），随后连 5 字节 DE 都不应答 —— 这是
// 【欠压自复位 brownout】：卡在写帧缓存/内部存入时瞬间拉流过大，储能电容撑不住，
// 协议层重启（所以 RATS/D1/PIN 立刻又能成功）。
// 因此间隙的作用是【给储能电容充电】，而不是等它忙完：--150ms -> 400ms--。
// 每包都多发 250ms 纯载波，代价是 56 包多约 14 秒，换来卡内电容在每次写之前更满。
#define EPD_D3_SUBPACKET_GAP_MS 12
#define EPD_D3_BLOCK_GAP_MS     400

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
