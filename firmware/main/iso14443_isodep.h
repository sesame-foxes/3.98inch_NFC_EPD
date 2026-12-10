#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 传输层返回码（负值）
#define ISODEP_RC_NO_RESPONSE   (-1)    // 重传耗尽仍无应答：会话已失步，调用方需重建会话
#define ISODEP_RC_WTX_OVERFLOW  (-2)    // S(WTX) 次数超限
#define ISODEP_RC_RACK_OVERFLOW (-3)    // R(ACK) 重传次数超限
#define ISODEP_RC_BAD_FRAME     (-4)    // 收到无法识别的帧
#define ISODEP_RC_LOCAL_TX_FAIL (-5)    // 本地发送失败：帧没上过天线，屏幕状态未变，会话仍可信
#define ISODEP_RC_WTX_ACCEPTED  (-100)  // 专用：收到 S(WTX) 即视为命令已被接受（长耗时命令用）

// ISO 14443-3A & ISO-DEP (14443-4) API
bool iso14443a_poll_and_activate(uint8_t *uid, uint8_t *sak);
// 寻卡失败点：0=成功 1=RF配置/寄存器 2=0x7A/0x52 无 ATQA 3=防冲突无应答 4=SELECT 无 SAK
int iso14443a_last_fail_stage(void);
bool isodep_rats(uint8_t *ats, int *ats_len);
int isodep_transceive(const uint8_t *apdu_tx, uint16_t tx_len, uint8_t *apdu_rx, uint16_t max_rx, uint32_t timeout_ms);
// return_on_wtx=true 时，一旦屏幕回 S(WTX)（表示"命令已收下、正在处理"）就立即返回
// ISODEP_RC_WTX_ACCEPTED，不再傻等 9000。专供 D4 刷屏这类长达数秒的高压命令使用。
int isodep_transceive_ex(const uint8_t *apdu_tx, uint16_t tx_len, uint8_t *apdu_rx, uint16_t max_rx,
                         uint32_t timeout_ms, bool return_on_wtx);
bool isodep_last_saw_wtx(void);      // 最近一次 transceive 是否收到过 S(WTX) 帧
void isodep_reset_block_number(void);
void isodep_deselect_and_halt(void);
const char* isodep_sw_string(uint16_t sw);

#ifdef __cplusplus
}
#endif
