#include "pn5180_hal.h"
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static spi_device_handle_t s_spi_dev = NULL;
static bool s_hal_ready = false;

// PN5180 单次 SPI 帧上限：SEND_DATA(1) + valid_bits(1) + 最多 258 字节载荷 = 260，
// 与芯片 FIFO 深度一致。任何超过此值的长度都会在 SPI 层被截断或越界。
#define PN5180_MAX_SPI_FRAME 260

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

bool pn5180_command(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
    // 防御：长度必须为 size_t（uint8_t 会让 256 截断成 0，SPI 事务被 IDF 拒绝）
    if (tx_len > PN5180_MAX_SPI_FRAME || rx_len > PN5180_MAX_SPI_FRAME) return false;
    if (tx == NULL && tx_len > 0) return false;

    if (!wait_busy_level(0, PN5180_BUSY_TIMEOUT_MS)) return false;

    gpio_set_level(PIN_PN5180_NSS, 0);
    esp_rom_delay_us(2000);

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
    // 旧实现是在 NSS 【仍为低电平】时等 BUSY=1：一旦被高优先级任务（WiFi prio=23）抢占，
    // NSS 会长时间保持低电平，PN5180 可能把线上噪声当成后续命令字节，整帧被判无效
    // —— 这正是现场 RX frame discarded（长度 0 + 高位错误）的直接来源。
    // 改为：先释放 NSS，再只等 BUSY 回落（不检测瞬态高电平，避免处理过快时漏判）。
    gpio_set_level(PIN_PN5180_NSS, 1);
    esp_rom_delay_us(10);

    if (!wait_busy_level(0, PN5180_BUSY_TIMEOUT_MS)) {
        return false;
    }

    if (rx_len > 0 && rx != NULL) {
        gpio_set_level(PIN_PN5180_NSS, 0);
        esp_rom_delay_us(2000);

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

        // 同上：读完数据先释放 NSS，再等 BUSY 回落
        gpio_set_level(PIN_PN5180_NSS, 1);
        esp_rom_delay_us(10);

        if (!wait_busy_level(0, PN5180_BUSY_TIMEOUT_MS)) {
            return false;
        }
    }

    return true;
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
    if (!pn5180_command(cmd, sizeof(cmd), NULL, 0)) return false;

    uint32_t irq = 0;
    int64_t start = esp_timer_get_time();
    while ((esp_timer_get_time() - start) < 1500000) {
        if (pn5180_read_register(REG_IRQ_STATUS, &irq) && (irq & IRQ_TX_RFON)) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    pn5180_write_register(REG_IRQ_CLEAR, IRQ_TX_RFON);
    return true;
}

bool pn5180_rf_field_off(void) {
    const uint8_t cmd[] = { CMD_RF_OFF, 0x00 };
    return pn5180_command(cmd, sizeof(cmd), NULL, 0);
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
        // 现场诊断：IRQ_RX 已置位却读出 0 长度，说明屏幕确实回了波形但被 PN5180 判为
        // 无效帧（CRC/帧格式/冲突错误位会把整帧丢弃）。这类失败以前被混记为 TIMEOUT，
        // 是"A0 屏偶发丢应答"最可疑的物理层来源，务必把 rx_status 原始值打出来。
        //
        // 【2026-12-11 05:2x 按 datasheet 补上位定义，不再只看魔数】
        // RX_STATUS_REG(0x13) 的真实位域是：
        //   bit 8:0   RX_NUM_BYTES_RECEIVED  收到的字节数
        //   bit 9:12  RX_NUM_FRAMES_RECEIVED
        //   bit 13:15 RX_NUM_LAST_BITS
        //   bit 15    RX_DATA_INTEGRITY_ERROR 奇偶/CRC 错（收到数据但内容不可信）
        //   bit 16    RX_PROTOCOL_ERROR       停止位/EOF 错，或字节数不符
        //             —— datasheet 明确写：该位置位时【立即停止接收】，
        //                所以长度一定是 0，这正是我们看到的形态。
        // 历史样本代进去：0x00052000 / 0x0015e000 / 0x002dc000 / 0x00254000 / 0x004d4000
        // 【全部】都置了 bit16 协议错，且字节数多为 0。
        // 结论：这不是"屏幕没回"，而是屏幕回帧时射频环境（负载/供电）突变导致解调失败。
        // 它发生在屏幕开始抽电的那一刻，属于物理层现实，不应再靠"重发"去救。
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
    spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 7000000,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 7,
    };
    spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi_dev);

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

    s_hal_ready = pn5180_rf_field_on();
    printf("[DIAG] 最终 rf_field_on()=%d\n", s_hal_ready);
    return s_hal_ready;
}

bool pn5180_hal_is_ready(void) {
    return s_hal_ready;
}