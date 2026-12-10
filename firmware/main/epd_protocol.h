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
// 【块间隙】2026-12-11 现场统计（monitor_log5/6 共 11 次失败）：10 次发生在 sub=0，
// 即"上一块刚提交、屏幕正在解压/写帧缓存"的窗口。但把间隙从 60 拉到 400ms 后
// （monitor_log7）失败点仍落在 sub=0，说明那不是"忙"而是"复位"，纯等待无效且白白
// 拉长总传输时间（无源屏撑不住长会话）。回调到 150ms：够屏幕处理，又不拖时间。
#define EPD_D3_SUBPACKET_GAP_MS 12
#define EPD_D3_BLOCK_GAP_MS     150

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
