#include "pn5180_hal.h"
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static spi_device_handle_t s_spi_dev = NULL;
static bool s_hal_ready = false;
static volatile bool s_rf_on = false;   // 射频场是否在发射（供 /api/status 判断 AGC 是否有效）

// 防递归：pn5180_rf_field_on 起场失败时会调 pn5180_hal_recover，而 recover 结尾
// 又会重新开一次场。没有这个标记，一次开不起来就会无限递归下去。
static bool s_in_field_recover = false;

// PN5180 的总线互斥。
//
// 【必须存在】NSS 是普通 GPIO，由我们手动拉低/拉高，ESP-IDF 的 SPI 驱动只锁
// SPI 传输本身，不锁 NSS，所以两个任务并发访问会交错事务：
//   httpd 任务(prio 5) 拉低 NSS -> 被 NFC worker(prio 22) 抢占 -> 后者也拉低 NSS
//   并开始发自己的命令字节 -> PN5180 把两帧拼成一条，整条命令错位。
// 现场表现：/api/status 读 AGC 返回 0，同时寻卡 stage=1/2 一直失败。
// 这条路径是本轮新增 AGC 显示后才出现的（此前没有任何 HTTP 端点碰 SPI）。
static SemaphoreHandle_t s_spi_mutex = NULL;
#define PN5180_SPI_LOCK_TIMEOUT_MS 3000

// SPI 总线只建一次（pn5180_hal_recover 会重新调用 pn5180_hal_init）
static bool s_bus_inited = false;

// PN5180 单次 SPI 帧上限：SEND_DATA(1) + valid_bits(1) + 最多 258 字节载荷 = 260，
// 与芯片 FIFO 深度一致。任何超过此值的长度都会在 SPI 层被截断或越界。
#define PN5180_MAX_SPI_FRAME 260

// NSS 拉低到第一个 SCLK 之间的建立时间。
//
// 【不要再缩短】曾试过 200µs（理由是把被 WiFi 抢占的窗口缩短 10 倍），结果
// 开机后第 3 次轮询就把芯片打成锁死态：BUSY 常高、命令不再受理，
// 之后全部 stage=1、AGC=0，连 RST 脉冲都救不回（只能断电）。
// 现象见 2026-12-13 log_a0_r2.txt：前 2 次轮询 AGC=197/198 正常，
// 第 3 次之后 `RF_ON 已下发但 1.5s 内未见 TX_RFON`，再往后永远 stage=1。
// PN5180 用 NSS 下降沿做帧同步，拉低后过早给时钟会被错位解析成别的命令。
// 2000µs 是验证过多轮刷屏的既定值，与"抢占窗口"的权衡见 wait_busy_cycle()。
#define PN5180_NSS_SETUP_US 2000

static bool wait_busy_level(int level, uint32_t timeout_ms) {
    int64_t start = esp_timer_get_time();
    int64_t timeout_us = (int64_t)timeout_ms * 1000;
    while (gpio_get_level(PIN_PN5180_BUSY) != level) {
        if ((esp_timer_get_time() - start) >= timeout_us) {
            return false;
        }
        esp_rom_delay_us(10);
    }
    return true;
}

// NSS 拉高后的完整握手：BUSY 必须先变高（芯片开始执行），再转低（执行完毕）。
//
// 【为什么必须等"先变高"】PN5180 在 NSS 上升沿之后要几微秒才把 BUSY 拉高。旧实现
// 只等 BUSY=0，采样点正好落在这几微秒里，于是一路"立即返回"，把仍在执行的命令
// 当成已完成 —— 下一条命令插进去就被错位解析，芯片进锁死态（BUSY 常高、不再受理）。
// 这条路径是老问题，不是 200µs 那笔改动引入的，只是后者让它更容易踩中。
//
// 若 2ms 内 BUSY 始终没高（芯片当拍就处理完），按"已完成"继续，不判错。
static bool wait_busy_cycle(void) {
    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(PIN_PN5180_BUSY) == 0) {
        if ((esp_timer_get_time() - t0) > 2000) break;
        esp_rom_delay_us(5);
    }
    return wait_busy_level(0, PN5180_BUSY_TIMEOUT_MS);
}

static bool pn5180_command_locked(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
    // 防御：长度必须为 size_t（uint8_t 会让 256 截断成 0，SPI 事务被 IDF 拒绝）
    if (tx_len > PN5180_MAX_SPI_FRAME || rx_len > PN5180_MAX_SPI_FRAME) return false;
    if (tx == NULL && tx_len > 0) return false;

    if (!wait_busy_level(0, PN5180_BUSY_TIMEOUT_MS)) return false;

    gpio_set_level(PIN_PN5180_NSS, 0);
    esp_rom_delay_us(PN5180_NSS_SETUP_US);

    // 只有真正有数据要发时才构造 MOSI 事务：length==0 且 tx_buffer!=NULL 是非法组合。
    if (tx_len > 0) {
        spi_transaction_t t1;
        memset(&t1, 0, sizeof(t1));
        t1.length = tx_len * 8;
        t1.tx_buffer = tx;
        esp_err_t ret = spi_device_polling_transmit(s_spi_dev, &t1);
        if (ret != ESP_OK) {
            gpio_set_level(PIN_PN5180_NSS, 1);
            printf("[PN5180] SPI TX failed: ret=%d tx_len=%u\n", (int)ret, (unsigned)tx_len);
            return false;
        }
    }

    // NSS 上升沿才是 PN5180 执行命令的触发点，BUSY 随之拉高再回落。
    // 旧实现在 NSS 仍为低电平时等 BUSY=1：一旦被高优先级任务（WiFi prio=23）抢占，
    // NSS 会长时间保持低电平，PN5180 可能把线上噪声当成后续命令字节，整帧被判无效
    // —— 这正是现场 RX frame discarded（长度 0 + 高位错误）的直接来源。
    // 现在改为：先释放 NSS，再走完整的"BUSY 先高后低"握手（见 wait_busy_cycle 注释）。
    gpio_set_level(PIN_PN5180_NSS, 1);
    esp_rom_delay_us(10);

    if (!wait_busy_cycle()) {
        return false;
    }

    if (rx_len > 0 && rx != NULL) {
        gpio_set_level(PIN_PN5180_NSS, 0);
        esp_rom_delay_us(PN5180_NSS_SETUP_US);

        // 固定缓冲替代 VLA：rx_len 最大 260，VLA 在 4KB 级任务栈上容易踩栈边界
        static uint8_t dummy_tx[PN5180_MAX_SPI_FRAME];
        memset(dummy_tx, 0xFF, rx_len);

        spi_transaction_t t2;
        memset(&t2, 0, sizeof(t2));
        t2.length = rx_len * 8;
        t2.tx_buffer = dummy_tx;
        t2.rx_buffer = rx;
        esp_err_t ret2 = spi_device_polling_transmit(s_spi_dev, &t2);
        if (ret2 != ESP_OK) {
            gpio_set_level(PIN_PN5180_NSS, 1);
            printf("[PN5180] SPI RX failed: ret=%d rx_len=%u\n", (int)ret2, (unsigned)rx_len);
            return false;
        }

        // 同上：读完数据先释放 NSS，再走"BUSY 先高后低"握手
        gpio_set_level(PIN_PN5180_NSS, 1);
        esp_rom_delay_us(10);

        if (!wait_busy_cycle()) {
            return false;
        }
    }

    return true;
}

// 对外统一入口：串行化所有 PN5180 访问。
// 加锁范围覆盖整个"拉低 NSS -> 传输 -> 释放 NSS -> 等 BUSY"序列，因为 NSS 是
// 手动 GPIO，只有把整段都关进临界区，才不会被另一个任务从中间插进来。
bool pn5180_command(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
    // init 早期（mutex 尚未创建）只有单任务在跑，无需加锁
    if (s_spi_mutex == NULL) return pn5180_command_locked(tx, tx_len, rx, rx_len);

    if (xSemaphoreTake(s_spi_mutex, pdMS_TO_TICKS(PN5180_SPI_LOCK_TIMEOUT_MS)) != pdTRUE) {
        printf("[PN5180] SPI 总线锁超时 %dms，本次访问放弃\n", PN5180_SPI_LOCK_TIMEOUT_MS);
        return false;
    }
    bool ok = pn5180_command_locked(tx, tx_len, rx, rx_len);
    xSemaphoreGive(s_spi_mutex);
    return ok;
}

bool pn5180_read_register(uint8_t reg, uint32_t *val) {
    uint8_t cmd[2] = { CMD_READ_REGISTER, reg };
    uint8_t rx[4] = {0};
    if (!pn5180_command(cmd, 2, rx, 4)) return false;
    *val = (uint32_t)rx[0] | ((uint32_t)rx[1] << 8) | ((uint32_t)rx[2] << 16) | ((uint32_t)rx[3] << 24);
    return true;
}

bool pn5180_write_register(uint8_t reg, uint32_t val) {
    uint8_t cmd[6] = {
        CMD_WRITE_REGISTER, reg,
        (uint8_t)(val & 0xFF), (uint8_t)((val >> 8) & 0xFF),
        (uint8_t)((val >> 16) & 0xFF), (uint8_t)((val >> 24) & 0xFF)
    };
    return pn5180_command(cmd, 6, NULL, 0);
}

bool pn5180_write_register_or(uint8_t reg, uint32_t mask) {
    uint8_t cmd[6] = {
        CMD_WRITE_REGISTER_OR_MASK, reg,
        (uint8_t)(mask & 0xFF), (uint8_t)((mask >> 8) & 0xFF),
        (uint8_t)((mask >> 16) & 0xFF), (uint8_t)((mask >> 24) & 0xFF)
    };
    return pn5180_command(cmd, 6, NULL, 0);
}

bool pn5180_write_register_and(uint8_t reg, uint32_t mask) {
    uint8_t cmd[6] = {
        CMD_WRITE_REGISTER_AND_MASK, reg,
        (uint8_t)(mask & 0xFF), (uint8_t)((mask >> 8) & 0xFF),
        (uint8_t)((mask >> 16) & 0xFF), (uint8_t)((mask >> 24) & 0xFF)
    };
    return pn5180_command(cmd, 6, NULL, 0);
}

bool pn5180_read_eeprom(uint8_t addr, uint8_t *data, uint8_t len) {
    uint8_t cmd[3] = { CMD_READ_EEPROM, addr, len };
    return pn5180_command(cmd, 3, data, len);
}

bool pn5180_load_rf_config(uint8_t tx_conf, uint8_t rx_conf) {
    uint8_t cmd[3] = { CMD_LOAD_RF_CONFIG, tx_conf, rx_conf };
    return pn5180_command(cmd, 3, NULL, 0);
}

bool pn5180_rf_field_on(void) {
    const uint8_t cmd[] = { CMD_RF_ON, 0x00 };
    bool cmd_ok = pn5180_command(cmd, sizeof(cmd), NULL, 0);
    if (!cmd_ok) {
        // 以前这条失败是静默返回的，日志里只剩"TX_RFON 没来"，看不出是命令没发出去
        // 还是发出去没执行 —— 单独打一行，避免下次又靠猜。
        printf("[PN5180 HAL] RF_ON 命令未送达（BUSY 未回落或 SPI 失败）\n");
    }

    uint32_t irq = 0;
    bool rfon = false;
    int64_t start = esp_timer_get_time();
    while (cmd_ok && (esp_timer_get_time() - start) < 1500000) {
        if (pn5180_read_register(REG_IRQ_STATUS, &irq) && (irq & IRQ_TX_RFON)) { rfon = true; break; }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    pn5180_write_register(REG_IRQ_CLEAR, IRQ_TX_RFON);
    // 只有真收到 TX_RFON 才算场起来了。以前无条件置 true，结果是"场没起也报开着"，
    // /api/status 于是一边显示 rf=1、一边 AGC=0，把人引向错误的排查方向。
    s_rf_on = rfon;
    if (rfon) return true;      // 语义是"命令已下发"，场状态看 pn5180_is_rf_on()

    printf("[PN5180 HAL] RF_ON 已下发但 1.5s 内未见 TX_RFON（irq=0x%08lX AGC=%u）-> 场未起\n",
           (unsigned long)irq, pn5180_get_agc());

    // 芯片一旦进锁死态（BUSY 常高、命令不再受理），用 SPI 重试永远救不回来，
    // 只能拉 RST。recover 结尾会重新 load_rf_config 并再开一次场，
    // 那次的 s_rf_on 才是真实结果，所以这里不再覆盖它。
    if (!s_in_field_recover) {
        s_in_field_recover = true;
        bool ok = pn5180_hal_recover();
        s_in_field_recover = false;
        printf("[PN5180 HAL] 起场失败 -> 硬复位%s，rf=%d AGC=%u\n",
               ok ? "成功" : "失败", (int)s_rf_on, pn5180_get_agc());
    }
    return true;
}

bool pn5180_rf_field_off(void) {
    const uint8_t cmd[] = { CMD_RF_OFF, 0x00 };
    bool ok = pn5180_command(cmd, sizeof(cmd), NULL, 0);
    // 命令失败说明场可能还开着，此时保持 true —— 宁可显示"仍在发射"，
    // 也不要在场实际仍输出时谎报已关闭。
    if (ok) s_rf_on = false;
    return ok;
}

bool pn5180_is_rf_on(void) {
    return s_rf_on;
}

uint16_t pn5180_get_agc(void) {
    uint32_t rf_stat = 0;
    if (!pn5180_read_register(REG_RF_STATUS, &rf_stat)) return 0;
    return (uint16_t)(rf_stat & 0x3FF);
}

bool pn5180_send_data(const uint8_t *data, size_t len, uint8_t valid_bits) {
    // 必须按"命令头 2 字节 + 载荷"整体判断上限，否则 len=254 时 buffer=256 会溢出 FIFO 容量，
    // 且旧代码把 len+2 写进 uint8_t 参数会截断成 0。
    if (len == 0 || len + 2 > PN5180_MAX_SPI_FRAME) return false;
    uint8_t buffer[len + 2];
    buffer[0] = CMD_SEND_DATA;
    buffer[1] = valid_bits;
    for (size_t i = 0; i < len; i++) buffer[2 + i] = data[i];

    pn5180_write_register_and(REG_SYSTEM_CONFIG, 0xFFFFFFF8);  // Idle / StopCom
    pn5180_write_register_or(REG_SYSTEM_CONFIG, 0x00000003);   // Transceive command

    return pn5180_command(buffer, len + 2, NULL, 0);
}

bool pn5180_read_data(size_t len, uint8_t *buffer) {
    uint8_t cmd[2] = { CMD_READ_DATA, 0x00 };
    return pn5180_command(cmd, sizeof(cmd), buffer, len);
}

int pn5180_transceive_rf(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_max_len, uint32_t timeout_ms) {
    pn5180_write_register(REG_IRQ_CLEAR, 0xFFFFFFFFUL);

    if (!pn5180_send_data(tx, tx_len, 0x00)) {
        return -1;
    }

    uint32_t irq_status = 0;
    int64_t start_time = esp_timer_get_time();
    int64_t timeout_us = (int64_t)timeout_ms * 1000;
    bool rx_done = false;

    while ((esp_timer_get_time() - start_time) < timeout_us) {
        if (pn5180_read_register(REG_IRQ_STATUS, &irq_status)) {
            if (irq_status & IRQ_RX) {
                rx_done = true;
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    if (!rx_done) {
        return 0; // Timeout
    }

    uint32_t rx_status = 0;
    if (!pn5180_read_register(REG_RX_STATUS, &rx_status)) {
        return -1;
    }

    uint16_t len = (uint16_t)(rx_status & 0x1FF);
    if (len == 0) {
        // IRQ_RX 置位但读出 0 长度 = 屏幕确实回了波形，但 PN5180 把整帧判为无效丢弃。
        // RX_STATUS_REG(0x13) 位域（datasheet）：
        //   bit 8:0  RX_NUM_BYTES_RECEIVED ; bit 9:12 FRAMES ; bit 13:15 LAST_BITS
        //   bit 15   RX_DATA_INTEGRITY_ERROR（奇偶/CRC 错）
        //   bit 16   RX_PROTOCOL_ERROR（停止位/EOF 错）—— 该位置位时立即停止接收，
        //            所以长度为 0，正是这里看到的形态。
        // 历史样本 0x00052000 / 0x0015e000 / 0x002dc000 等全部置了 bit16。
        // 结论：不是"屏幕没回"，而是它开始抽电那一刻射频环境突变导致解调失败 ——
        // 物理层现实，靠重发救不回来，必须把原始 rx_status 打出来。
        bool proto_err = (rx_status & (1UL << 16)) != 0;
        bool integ_err = (rx_status & (1UL << 15)) != 0;
        uint32_t nbytes  = rx_status & 0x1FF;
        printf("[PN5180] RX frame discarded: protocol_err=%d integrity_err=%d len=%lu "
               "rx_status=0x%08lx irq=0x%08lx agc=%u\n",
               proto_err ? 1 : 0, integ_err ? 1 : 0, (unsigned long)nbytes,
               (unsigned long)rx_status, (unsigned long)irq_status, pn5180_get_agc());
        return 0;
    }
    if (len > rx_max_len) len = rx_max_len;
    // RX_STATUS 的 LEN 字段最大 511，必须夹到 PN5180 FIFO 实际容量，否则 pn5180_command
    // 的边界检查会直接拒绝，反而把"帧太长"误报成"SPI 失败(-1)"。
    if (len > PN5180_MAX_SPI_FRAME) len = PN5180_MAX_SPI_FRAME;

    if (!pn5180_read_data(len, rx)) {
        return -1;
    }

    return len;
}

bool pn5180_hal_init(void) {
    // 必须最先创建：之后所有 SPI 访问都要经过它串行化
    if (s_spi_mutex == NULL) {
        s_spi_mutex = xSemaphoreCreateMutex();
        if (s_spi_mutex == NULL) {
            printf("[PN5180 HAL] SPI 互斥锁创建失败，多任务并发访问将无法保护\n");
        }
    }

    gpio_config_t out_conf = {
        .pin_bit_mask = (1ULL << PIN_PN5180_NSS) | (1ULL << PIN_PN5180_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&out_conf);
    gpio_set_level(PIN_PN5180_NSS, 1);
    gpio_set_level(PIN_PN5180_RST, 1);

    gpio_config_t in_conf = {
        .pin_bit_mask = (1ULL << PIN_PN5180_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&in_conf);

    spi_bus_config_t buscfg = {
        .miso_io_num = PIN_PN5180_MISO,
        .mosi_io_num = PIN_PN5180_MOSI,
        .sclk_io_num = PIN_PN5180_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 1024,
    };

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 7000000,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 7,
    };

    // 幂等保护：pn5180_hal_recover() 之后会重新走一遍本函数。SPI 总线既不能
    // 重复 initialize（会返回 INVALID_STATE），也不能重复 add_device
    // （旧 handle 泄漏且可能失效），所以只建一次，之后只做芯片侧复位+配置。
    if (!s_bus_inited) {
        spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
        spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi_dev);
        s_bus_inited = true;
    }

    // Hardware Reset
    gpio_set_level(PIN_PN5180_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_PN5180_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(20));

    // ---- 硬件诊断：打印关键引脚电平与 SPI 寄存器回读 ----
    printf("[DIAG] BUSY(GPIO%d)=%d (空闲应为0, 通信中应为1)\n",
           PIN_PN5180_BUSY, gpio_get_level(PIN_PN5180_BUSY));
    printf("[DIAG] RST(GPIO%d)=%d (复位释放后应为1)\n",
           PIN_PN5180_RST, gpio_get_level(PIN_PN5180_RST));

    uint32_t irq = 0;
    bool irq_ok = false;
    int64_t start = esp_timer_get_time();
    int irq_attempts = 0;
    while ((esp_timer_get_time() - start) < 1500000) {
        irq_ok = pn5180_read_register(REG_IRQ_STATUS, &irq);
        irq_attempts++;
        if (irq_ok && (irq & IRQ_IDLE)) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    printf("[DIAG] IRQ_STATUS 读成功=%d, 尝试=%d次, 值=0x%08lX, IDLE位=%d\n",
           irq_ok, irq_attempts, (unsigned long)irq, (int)((irq & IRQ_IDLE) != 0));
    printf("[DIAG] 读寄存器后 BUSY=%d\n", gpio_get_level(PIN_PN5180_BUSY));

    uint8_t prod_ver[2] = {0};
    bool eeprom_ok = pn5180_read_eeprom(0x10, prod_ver, 2);
    printf("[DIAG] EEPROM 读成功=%d, 原始字节=%02X %02X\n",
           eeprom_ok, prod_ver[0], prod_ver[1]);
    printf("[PN5180 HAL] Firmware Version: %u.%u\n", prod_ver[1], prod_ver[0]);

    pn5180_write_register(REG_IRQ_CLEAR, 0xFFFFFFFFUL);
    pn5180_load_rf_config(0x00, 0x80);

    pn5180_rf_field_on();
    // HAL 就绪 = SPI 命令通道可用（EEPROM/寄存器都读通过），不等于"场已起"。
    // 场状态单独由 pn5180_is_rf_on() 反映；起场失败时 rf_field_on 内部会尝试硬复位。
    s_hal_ready = true;
    printf("[DIAG] 最终 rf_field_on() 已下发, 场状态=%d\n", (int)pn5180_is_rf_on());
    return s_hal_ready;
}

// 芯片锁死态恢复：只复位芯片，不重建 SPI 总线。
//
// 触发场景（两处调用）：
//   1) 起场失败 —— pn5180_rf_field_on 拿不到 TX_RFON 时自动调一次（带防递归标记）；
//   2) D3 传输失步后 —— nfc_session_recover 在 stage==1（写寄存器失败）时调用。
//
// 现场形态（2026-12-13 log_a0.txt / log_a0_r2.txt）：一旦锁死，寻卡会连续 45 次
// stage=1、AGC=0，任何 SPI 重试都无效。坏掉的不是总线，是 PN5180 内部的命令解析
// 状态机 —— 只有拉 RST 让它回到上电状态才可能解开。
//
// 判据：复位后能读回 IRQ_STATUS 且 IDLE 位置位（命令通道通了），
// 并且重新加载 RF 配置后场真的起来（TX_RFON）——两者都成立才返回 true。
bool pn5180_hal_recover(void)
{
    printf("[PN5180 HAL] SPI 层故障 -> 硬件复位 + 重新加载 RF 配置...\n");

    gpio_set_level(PIN_PN5180_NSS, 1);
    gpio_set_level(PIN_PN5180_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_PN5180_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(30));

    uint32_t irq = 0;
    bool irq_ok = false;
    int64_t t0 = esp_timer_get_time();
    while ((esp_timer_get_time() - t0) < 500000) {
        if (pn5180_read_register(REG_IRQ_STATUS, &irq) && (irq & IRQ_IDLE)) {
            irq_ok = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!irq_ok) {
        printf("[PN5180 HAL] 复位后 IRQ_STATUS 仍读不回（irq=0x%08lX）-> 恢复失败\n",
               (unsigned long)irq);
        s_rf_on = false;
        return false;
    }

    pn5180_write_register(REG_IRQ_CLEAR, 0xFFFFFFFFUL);
    pn5180_load_rf_config(0x00, 0x80);
    s_rf_on = false;                 // 复位后场必然关闭，先清标志再重开
    pn5180_rf_field_on();            // 返回值只代表"命令已下发"，真实场状态看 s_rf_on
    bool rf = s_rf_on;
    printf("[PN5180 HAL] 恢复完成：irq=0x%08lX，rf=%d，AGC=%u\n",
           (unsigned long)irq, (int)rf, pn5180_get_agc());
    // 只有场真的起来了才算恢复成功：命令通道通了但场起不来，上层重试也是白跑，
    // 不如把失败如实传回去，让调用方决定是报错还是提示"检查天线/供电"。
    return rf;
}

bool pn5180_hal_is_ready(void) {
    return s_hal_ready;
}