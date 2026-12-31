/*
 * Minimal SX1262 LoRa driver (explicit header, CRC on, continuous RX).
 * References: Semtech SX1261/2 datasheet rev 2.1, sections 13 (commands) and 15 (errata).
 */
#include <string.h>
#include "sx1262.h"
#include "lora_params.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sx1262";

/* Opcodes */
#define OP_SET_STANDBY          0x80
#define OP_SET_RX               0x82
#define OP_SET_TX               0x83
#define OP_SET_RF_FREQUENCY     0x86
#define OP_SET_CAD_PARAMS       0x88
#define OP_CALIBRATE            0x89
#define OP_SET_PACKET_TYPE      0x8A
#define OP_SET_MODULATION       0x8B
#define OP_SET_PACKET_PARAMS    0x8C
#define OP_SET_TX_PARAMS        0x8E
#define OP_SET_BUFFER_BASE      0x8F
#define OP_SET_PA_CONFIG        0x95
#define OP_SET_REGULATOR_MODE   0x96
#define OP_SET_DIO3_TCXO        0x97
#define OP_CALIBRATE_IMAGE      0x98
#define OP_SET_DIO2_RF_SWITCH   0x9D
#define OP_SET_CAD              0xC5
#define OP_SET_TX_CONTINUOUS    0xD1
#define OP_GET_RSSI_INST        0x15
#define OP_GET_STATUS           0xC0
#define OP_SET_DIO_IRQ_PARAMS   0x08
#define OP_CLEAR_IRQ_STATUS     0x02
#define OP_CLEAR_DEVICE_ERRORS  0x07
#define OP_WRITE_REGISTER       0x0D
#define OP_WRITE_BUFFER         0x0E
#define OP_GET_IRQ_STATUS       0x12
#define OP_GET_RX_BUFFER_STATUS 0x13
#define OP_GET_PACKET_STATUS    0x14
#define OP_GET_DEVICE_ERRORS    0x17
#define OP_READ_REGISTER        0x1D
#define OP_READ_BUFFER          0x1E

/* Registers */
#define REG_FSK_SYNC_WORD   0x06C0
#define REG_SYNC_WORD_MSB   0x0740
#define REG_IQ_POLARITY     0x0736
#define REG_TX_MODULATION   0x0889
#define REG_RX_GAIN         0x08AC
#define REG_TX_CLAMP        0x08D8
#define REG_OCP             0x08E7

#define STDBY_RC            0x00
#define STDBY_XOSC          0x01
#define MODE_STBY_RC        2
#define MODE_RX             5
#define MODE_TX             6
#define CHIP_MODE(st)       (((st) >> 4) & 0x07)
#define CMD_STATUS(st)      (((st) >> 1) & 0x07)    /* 3 = timeout, 4 = invalid, 5 = not executed */

static sx1262_config_t s_cfg;
static spi_device_handle_t s_spi;
static bool s_isr_installed;
static sx1262_dio1_isr_t s_isr;
static void *s_isr_arg;

DMA_ATTR static uint8_t s_tx[272];
DMA_ATTR static uint8_t s_rx[272];

/* ------------------------------------------------------------------ low level */

static esp_err_t wait_busy(uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    int spins = 0;
    while (gpio_get_level(s_cfg.pin_busy)) {
        if (esp_timer_get_time() > deadline) {
            ESP_LOGE(TAG, "BUSY line stuck high (>%" PRIu32 " ms)", timeout_ms);
            return ESP_ERR_TIMEOUT;
        }
        if (++spins < 200) {
            esp_rom_delay_us(5);
        } else {
            vTaskDelay(1);
        }
    }
    return ESP_OK;
}

static esp_err_t xfer(size_t n)
{
    ESP_RETURN_ON_ERROR(wait_busy(100), TAG, "busy");
    spi_transaction_t t = {
        .length = n * 8,
        .tx_buffer = s_tx,
        .rx_buffer = s_rx,
    };
    return spi_device_polling_transmit(s_spi, &t);
}

static esp_err_t cmd(uint8_t op, const uint8_t *p, size_t n)
{
    if (1 + n > sizeof(s_tx)) {
        return ESP_ERR_INVALID_SIZE;
    }
    s_tx[0] = op;
    if (n) {
        memcpy(&s_tx[1], p, n);
    }
    return xfer(1 + n);
}

/* op + params, then one status byte, then `nout` data bytes */
static esp_err_t cmd_read(uint8_t op, const uint8_t *p, size_t np, uint8_t *out, size_t nout, uint8_t *status)
{
    size_t total = 1 + np + 1 + nout;
    if (total > sizeof(s_tx)) {
        return ESP_ERR_INVALID_SIZE;
    }
    s_tx[0] = op;
    if (np) {
        memcpy(&s_tx[1], p, np);
    }
    memset(&s_tx[1 + np], 0, 1 + nout);
    ESP_RETURN_ON_ERROR(xfer(total), TAG, "spi");
    if (status) {
        *status = s_rx[1 + np];
    }
    if (nout) {
        memcpy(out, &s_rx[2 + np], nout);
    }
    return ESP_OK;
}

static esp_err_t write_reg(uint16_t addr, const uint8_t *data, size_t n)
{
    uint8_t p[2 + 8];
    if (n > 8) {
        return ESP_ERR_INVALID_SIZE;
    }
    p[0] = addr >> 8;
    p[1] = addr & 0xFF;
    memcpy(&p[2], data, n);
    return cmd(OP_WRITE_REGISTER, p, 2 + n);
}

static esp_err_t read_reg(uint16_t addr, uint8_t *out, size_t n)
{
    uint8_t p[2] = { addr >> 8, addr & 0xFF };
    return cmd_read(OP_READ_REGISTER, p, 2, out, n, NULL);
}

static esp_err_t write_reg1(uint16_t addr, uint8_t v)
{
    return write_reg(addr, &v, 1);
}

static esp_err_t get_status(uint8_t *st)
{
    return cmd_read(OP_GET_STATUS, NULL, 0, NULL, 0, st);
}

static esp_err_t set_standby(void)
{
    uint8_t m = STDBY_RC;
    return cmd(OP_SET_STANDBY, &m, 1);
}

static void IRAM_ATTR dio1_isr(void *arg)
{
    if (s_isr) {
        s_isr(s_isr_arg);
    }
}

/* ------------------------------------------------------------------ config helpers */

static uint8_t bw_code(uint32_t bw_hz)
{
    switch (bw_hz) {
    case 62500:  return 0x03;
    case 250000: return 0x05;
    case 500000: return 0x06;
    default:     return 0x04;   /* 125 kHz; callers have validated bw_hz */
    }
}

static esp_err_t set_frequency(uint32_t hz)
{
    /* Image calibration for the band of operation (datasheet 9.2.1) */
    uint8_t cal[2];
    uint32_t mhz = hz / 1000000;
    if (mhz >= 902) {
        cal[0] = 0xE1; cal[1] = 0xE9;
    } else if (mhz >= 863) {
        cal[0] = 0xD7; cal[1] = 0xDB;
    } else if (mhz >= 779) {
        cal[0] = 0xC1; cal[1] = 0xC5;
    } else if (mhz >= 470) {
        cal[0] = 0x75; cal[1] = 0x81;
    } else {
        cal[0] = 0x6B; cal[1] = 0x6F;
    }
    ESP_RETURN_ON_ERROR(cmd(OP_CALIBRATE_IMAGE, cal, 2), TAG, "cal image");
    ESP_RETURN_ON_ERROR(wait_busy(50), TAG, "cal image busy");

    uint32_t frf = (uint32_t)(((uint64_t)hz << 25) / 32000000ULL);
    uint8_t p[4] = { frf >> 24, frf >> 16, frf >> 8, frf };
    return cmd(OP_SET_RF_FREQUENCY, p, 4);
}

static esp_err_t set_packet_params(uint8_t payload_len)
{
    uint8_t p[6] = {
        LORA_PREAMBLE_LEN >> 8, LORA_PREAMBLE_LEN & 0xFF,
        0x00,           /* explicit header */
        payload_len,    /* TX: exact length, RX: max length */
        0x01,           /* CRC on */
        0x00,           /* standard IQ */
    };
    return cmd(OP_SET_PACKET_PARAMS, p, sizeof(p));
}

/* Program SF / bandwidth / coding rate from s_cfg. *accepted = the chip did not report an error. */
static esp_err_t write_modulation(bool *accepted)
{
    uint8_t ldro = lora_ldro(s_cfg.sf, s_cfg.bw_hz) ? 1 : 0;
    uint8_t mod[4] = { s_cfg.sf, bw_code(s_cfg.bw_hz), (uint8_t)(s_cfg.cr - 4), ldro };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_MODULATION, mod, 4), TAG, "modulation");
    uint8_t st = 0;
    ESP_RETURN_ON_ERROR(get_status(&st), TAG, "status");
    *accepted = CMD_STATUS(st) < 3 || CMD_STATUS(st) > 5;
    if (!*accepted) {
        ESP_LOGE(TAG, "SF%u / %.1f kHz: radio reports an error (status=0x%02X)", s_cfg.sf, s_cfg.bw_hz / 1000.0, st);
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ public */

esp_err_t sx1262_init(const sx1262_config_t *cfg, sx1262_dio1_isr_t isr, void *isr_arg)
{
    if (!lora_params_valid(cfg->sf, cfg->bw_hz)) {
        return ESP_ERR_INVALID_ARG;
    }
    s_cfg = *cfg;
    s_isr = isr;
    s_isr_arg = isr_arg;

    if (!s_spi) {
        gpio_config_t out = {
            .pin_bit_mask = 1ULL << cfg->pin_rst,
            .mode = GPIO_MODE_OUTPUT,
        };
        ESP_RETURN_ON_ERROR(gpio_config(&out), TAG, "rst gpio");
        gpio_config_t in = {
            .pin_bit_mask = (1ULL << cfg->pin_busy) | (1ULL << cfg->pin_dio1),
            .mode = GPIO_MODE_INPUT,
        };
        ESP_RETURN_ON_ERROR(gpio_config(&in), TAG, "in gpio");

        spi_bus_config_t bus = {
            .mosi_io_num = cfg->pin_mosi,
            .miso_io_num = cfg->pin_miso,
            .sclk_io_num = cfg->pin_sck,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = sizeof(s_tx),
        };
        ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");
        spi_device_interface_config_t dev = {
            .clock_speed_hz = 8 * 1000 * 1000,
            .mode = 0,
            .spics_io_num = cfg->pin_nss,
            .queue_size = 1,
        };
        ESP_RETURN_ON_ERROR(spi_bus_add_device(SPI2_HOST, &dev, &s_spi), TAG, "spi dev");
    }
    if (!s_isr_installed) {
        esp_err_t e = gpio_install_isr_service(0);
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
            return e;
        }
        gpio_set_intr_type(cfg->pin_dio1, GPIO_INTR_POSEDGE);
        ESP_RETURN_ON_ERROR(gpio_isr_handler_add(cfg->pin_dio1, dio1_isr, NULL), TAG, "isr");
        s_isr_installed = true;
    }

    /* Hardware reset */
    gpio_set_level(cfg->pin_rst, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(cfg->pin_rst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(wait_busy(100), TAG, "no response after reset");
    ESP_RETURN_ON_ERROR(set_standby(), TAG, "standby");

    /* Detect: chip must report STBY_RC and the sync word register its reset value 0x14 */
    uint8_t st = 0, sw = 0;
    ESP_RETURN_ON_ERROR(get_status(&st), TAG, "status");
    ESP_RETURN_ON_ERROR(read_reg(REG_SYNC_WORD_MSB, &sw, 1), TAG, "read reg");
    if (CHIP_MODE(st) != MODE_STBY_RC || sw != 0x14) {
        ESP_LOGE(TAG, "SX1262 not detected (status=0x%02X, syncword MSB=0x%02X). "
                 "Wrong board variant or wiring?", st, sw);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "SX1262 detected (status=0x%02X)", st);

    if (cfg->tcxo_1v8) {
        /* 1.8 V, 5 ms start-up (320 x 15.625 us) */
        uint8_t p[4] = { 0x02, 0x00, 0x01, 0x40 };
        ESP_RETURN_ON_ERROR(cmd(OP_SET_DIO3_TCXO, p, 4), TAG, "tcxo");
    }
    /* Calibrate all blocks (required after enabling the TCXO) */
    uint8_t cal = 0x7F;
    ESP_RETURN_ON_ERROR(cmd(OP_CALIBRATE, &cal, 1), TAG, "calibrate");
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_RETURN_ON_ERROR(wait_busy(50), TAG, "calibrate busy");

    uint8_t errs[2] = { 0 };
    ESP_RETURN_ON_ERROR(cmd_read(OP_GET_DEVICE_ERRORS, NULL, 0, errs, 2, NULL), TAG, "errors");
    uint16_t dev_err = (errs[0] << 8) | errs[1];
    if (dev_err) {
        /* bit5 XOSC_START_ERR is expected once when the TCXO is configured */
        if (dev_err & ~0x0020) {
            ESP_LOGW(TAG, "device errors after calibration: 0x%04X", dev_err);
        }
        uint8_t z[2] = { 0, 0 };
        cmd(OP_CLEAR_DEVICE_ERRORS, z, 2);
    }

    uint8_t v;
    v = 0x01; /* DC-DC regulator */
    ESP_RETURN_ON_ERROR(cmd(OP_SET_REGULATOR_MODE, &v, 1), TAG, "regulator");
    v = 0x01; /* LoRa */
    ESP_RETURN_ON_ERROR(cmd(OP_SET_PACKET_TYPE, &v, 1), TAG, "packet type");
    uint8_t base[2] = { 0x00, 0x00 };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_BUFFER_BASE, base, 2), TAG, "buffer base");
    if (cfg->dio2_rf_switch) {
        v = 0x01;
        ESP_RETURN_ON_ERROR(cmd(OP_SET_DIO2_RF_SWITCH, &v, 1), TAG, "dio2");
    }
    ESP_RETURN_ON_ERROR(set_frequency(cfg->freq_hz), TAG, "freq");

    /* PA: SX1262 high-power PA, up to +22 dBm */
    uint8_t pa[4] = { 0x04, 0x07, 0x00, 0x01 };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_PA_CONFIG, pa, 4), TAG, "pa");
    ESP_RETURN_ON_ERROR(write_reg1(REG_OCP, 0x38), TAG, "ocp"); /* 140 mA */
    int8_t pwr = cfg->power_dbm;
    if (pwr > 22) pwr = 22;
    if (pwr < -9) pwr = -9;
    uint8_t txp[2] = { (uint8_t)pwr, 0x04 /* 200 us ramp */ };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_TX_PARAMS, txp, 2), TAG, "tx params");

    /* Errata 15.2: better PA tolerance to antenna mismatch */
    uint8_t clamp;
    ESP_RETURN_ON_ERROR(read_reg(REG_TX_CLAMP, &clamp, 1), TAG, "clamp");
    write_reg1(REG_TX_CLAMP, clamp | 0x1E);

    /* Modulation */
    bool accepted;  /* only logged here: a questionable status must not keep the radio down */
    ESP_RETURN_ON_ERROR(write_modulation(&accepted), TAG, "modulation");
    ESP_RETURN_ON_ERROR(set_packet_params(255), TAG, "packet params");

    /* Errata 15.4: IQ polarity register fix for standard IQ */
    uint8_t iq;
    ESP_RETURN_ON_ERROR(read_reg(REG_IQ_POLARITY, &iq, 1), TAG, "iq");
    write_reg1(REG_IQ_POLARITY, iq | 0x04);

    /* Sync word: SX127x byte 0xXY -> 0xX4 0xY4 */
    uint8_t swb[2] = { (uint8_t)((cfg->sync_word & 0xF0) | 0x04), (uint8_t)(((cfg->sync_word & 0x0F) << 4) | 0x04) };
    ESP_RETURN_ON_ERROR(write_reg(REG_SYNC_WORD_MSB, swb, 2), TAG, "sync word");

    /* Boosted RX gain (~+3 dB sensitivity) */
    ESP_RETURN_ON_ERROR(write_reg1(REG_RX_GAIN, 0x96), TAG, "rx gain");

    uint16_t mask = SX1262_IRQ_TX_DONE | SX1262_IRQ_RX_DONE | SX1262_IRQ_HEADER_ERR | SX1262_IRQ_CRC_ERR |
                    SX1262_IRQ_TIMEOUT | SX1262_IRQ_CAD_DONE | SX1262_IRQ_CAD_DETECTED |
                    SX1262_IRQ_PREAMBLE_DET | SX1262_IRQ_HEADER_VALID;
    uint16_t dio1 = SX1262_IRQ_TX_DONE | SX1262_IRQ_RX_DONE | SX1262_IRQ_HEADER_ERR | SX1262_IRQ_CRC_ERR |
                    SX1262_IRQ_TIMEOUT | SX1262_IRQ_CAD_DONE;
    uint8_t irq[8] = { mask >> 8, mask & 0xFF, dio1 >> 8, dio1 & 0xFF, 0, 0, 0, 0 };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_DIO_IRQ_PARAMS, irq, 8), TAG, "irq params");

    ESP_RETURN_ON_ERROR(sx1262_start_rx(), TAG, "rx");
    ESP_LOGI(TAG, "configured: %.3f MHz, SF%u, BW %.1f kHz, CR 4/%u, %d dBm, sync 0x%02X, preamble %u, LDRO %u",
             cfg->freq_hz / 1e6, cfg->sf, cfg->bw_hz / 1000.0, cfg->cr, pwr, cfg->sync_word,
             LORA_PREAMBLE_LEN, lora_ldro(cfg->sf, cfg->bw_hz));
    return ESP_OK;
}

esp_err_t sx1262_set_modulation(uint8_t sf, uint32_t bw_hz)
{
    if (!lora_params_valid(sf, bw_hz)) {
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(set_standby(), TAG, "standby");
    s_cfg.sf = sf;
    s_cfg.bw_hz = bw_hz;
    bool accepted;
    ESP_RETURN_ON_ERROR(write_modulation(&accepted), TAG, "modulation");
    if (!accepted) {
        return ESP_FAIL;
    }
    ESP_RETURN_ON_ERROR(sx1262_start_rx(), TAG, "rx");
    ESP_LOGI(TAG, "modulation changed: SF%u, BW %.1f kHz, CR 4/%u, LDRO %u",
             sf, bw_hz / 1000.0, s_cfg.cr, lora_ldro(sf, bw_hz));
    return ESP_OK;
}

esp_err_t sx1262_get_irq(uint16_t *irq)
{
    uint8_t b[2];
    ESP_RETURN_ON_ERROR(cmd_read(OP_GET_IRQ_STATUS, NULL, 0, b, 2, NULL), TAG, "get irq");
    *irq = (b[0] << 8) | b[1];
    return ESP_OK;
}

esp_err_t sx1262_clear_irq(uint16_t irq)
{
    uint8_t p[2] = { irq >> 8, irq & 0xFF };
    return cmd(OP_CLEAR_IRQ_STATUS, p, 2);
}

bool sx1262_dio1_active(void)
{
    return gpio_get_level(s_cfg.pin_dio1) != 0;
}

esp_err_t sx1262_start_rx(void)
{
    ESP_RETURN_ON_ERROR(set_standby(), TAG, "standby");
    ESP_RETURN_ON_ERROR(set_packet_params(255), TAG, "packet params");
    ESP_RETURN_ON_ERROR(sx1262_clear_irq(0xFFFF), TAG, "clear irq");
    uint8_t t[3] = { 0xFF, 0xFF, 0xFF }; /* continuous RX */
    return cmd(OP_SET_RX, t, 3);
}

/* Poll DIO1 until it rises or the timeout expires. */
static bool wait_dio1(uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (!gpio_get_level(s_cfg.pin_dio1)) {
        if (esp_timer_get_time() > deadline) {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

esp_err_t sx1262_transmit(const uint8_t *data, uint8_t len, uint32_t timeout_ms)
{
    ESP_RETURN_ON_ERROR(set_standby(), TAG, "standby");

    /* Errata 15.1: modulation quality fix (bit 2 cleared only for 500 kHz) */
    uint8_t m;
    ESP_RETURN_ON_ERROR(read_reg(REG_TX_MODULATION, &m, 1), TAG, "txmod");
    m = (s_cfg.bw_hz == 500000) ? (m & ~0x04) : (m | 0x04);
    write_reg1(REG_TX_MODULATION, m);

    ESP_RETURN_ON_ERROR(set_packet_params(len), TAG, "packet params");
    uint8_t hdr_and_data[1 + 255];
    hdr_and_data[0] = 0x00; /* buffer offset */
    memcpy(&hdr_and_data[1], data, len);
    ESP_RETURN_ON_ERROR(cmd(OP_WRITE_BUFFER, hdr_and_data, 1 + len), TAG, "write buffer");
    ESP_RETURN_ON_ERROR(sx1262_clear_irq(0xFFFF), TAG, "clear irq");

    uint32_t to = timeout_ms * 64; /* 15.625 us units */
    if (to > 0xFFFFFF) to = 0xFFFFFF;
    uint8_t t[3] = { to >> 16, to >> 8, to };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_TX, t, 3), TAG, "set tx");

    bool fired = wait_dio1(timeout_ms + 200);
    uint16_t irq = 0;
    sx1262_get_irq(&irq);
    sx1262_clear_irq(0xFFFF);
    if (!fired || !(irq & SX1262_IRQ_TX_DONE)) {
        ESP_LOGE(TAG, "TX failed (dio1=%d irq=0x%04X)", fired, irq);
        set_standby();
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t sx1262_channel_busy(bool *busy)
{
    /* Detection thresholds per Semtech AN1200.48 (BW 125 kHz) */
    static const uint8_t det_peak[13] = { 0, 0, 0, 0, 0, 0, 0, 22, 22, 23, 24, 25, 28 };
    uint8_t sf = s_cfg.sf;
    uint8_t p[7] = {
        sf < 9 ? 0x01 : 0x02,   /* 2 or 4 symbols */
        det_peak[sf], 10,
        0x00,                   /* CAD_ONLY -> back to standby */
        0, 0, 0,
    };
    *busy = false;
    ESP_RETURN_ON_ERROR(set_standby(), TAG, "standby");
    ESP_RETURN_ON_ERROR(cmd(OP_SET_CAD_PARAMS, p, 7), TAG, "cad params");
    ESP_RETURN_ON_ERROR(sx1262_clear_irq(0xFFFF), TAG, "clear irq");
    ESP_RETURN_ON_ERROR(cmd(OP_SET_CAD, NULL, 0), TAG, "cad");

    uint32_t sym_ms = ((1u << sf) * 1000u) / s_cfg.bw_hz + 1;
    bool fired = wait_dio1(sym_ms * 8 + 50);
    uint16_t irq = 0;
    sx1262_get_irq(&irq);
    sx1262_clear_irq(0xFFFF);
    if (!fired || !(irq & SX1262_IRQ_CAD_DONE)) {
        ESP_LOGW(TAG, "CAD did not complete (irq=0x%04X)", irq);
        return ESP_ERR_TIMEOUT;
    }
    *busy = (irq & SX1262_IRQ_CAD_DETECTED) != 0;
    return ESP_OK;
}

esp_err_t sx1262_read_packet(uint8_t *buf, size_t cap, uint8_t *len, int16_t *rssi_dbm, int8_t *snr_x4)
{
    uint8_t rb[2];
    ESP_RETURN_ON_ERROR(cmd_read(OP_GET_RX_BUFFER_STATUS, NULL, 0, rb, 2, NULL), TAG, "rx buf status");
    uint8_t n = rb[0], off = rb[1];
    if (n > cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (n) {
        ESP_RETURN_ON_ERROR(cmd_read(OP_READ_BUFFER, &off, 1, buf, n, NULL), TAG, "read buffer");
    }
    uint8_t ps[3];
    ESP_RETURN_ON_ERROR(cmd_read(OP_GET_PACKET_STATUS, NULL, 0, ps, 3, NULL), TAG, "pkt status");
    *len = n;
    *rssi_dbm = -(int16_t)ps[0] / 2;
    *snr_x4 = (int8_t)ps[1];
    return ESP_OK;
}

esp_err_t sx1262_ensure_rx(bool *was_ok)
{
    uint8_t st = 0;
    ESP_RETURN_ON_ERROR(get_status(&st), TAG, "status");
    *was_ok = CHIP_MODE(st) == MODE_RX;
    if (!*was_ok) {
        ESP_LOGW(TAG, "radio not in RX (status=0x%02X) - restarting RX", st);
        return sx1262_start_rx();
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ Morse: plain carrier and RSSI */

static esp_err_t standby_xosc(void)
{
    uint8_t m = STDBY_XOSC;     /* keeps the TCXO running, so the carrier starts without delay */
    return cmd(OP_SET_STANDBY, &m, 1);
}

static esp_err_t tune_to(uint32_t hz)
{
    uint32_t frf = (uint32_t)(((uint64_t)hz << 25) / 32000000ULL);
    uint8_t p[4] = { frf >> 24, frf >> 16, frf >> 8, frf };
    return cmd(OP_SET_RF_FREQUENCY, p, 4);
}

esp_err_t sx1262_rssi_start(uint32_t freq_hz, sx1262_width_t width)
{
    static const uint8_t bw[] = { [SX1262_WIDTH_4K8] = 0x1F, [SX1262_WIDTH_9K7] = 0x1E, [SX1262_WIDTH_19K5] = 0x1D };
    ESP_RETURN_ON_ERROR(standby_xosc(), TAG, "standby");
    uint8_t type = 0x00;        /* FSK: the LoRa modem has no channel filter this narrow */
    ESP_RETURN_ON_ERROR(cmd(OP_SET_PACKET_TYPE, &type, 1), TAG, "packet type");
    ESP_RETURN_ON_ERROR(tune_to(freq_hz), TAG, "freq");
    /* 600 bit/s, no shaping, channel filter, 600 Hz deviation. Only the filter matters here. */
    uint8_t mod[8] = { 0x1A, 0x0A, 0xAB, 0x00, bw[width], 0x00, 0x02, 0x75 };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_MODULATION, mod, sizeof(mod)), TAG, "modulation");
    /* A long preamble check and a 64-bit sync word: the modem never finds a "packet" */
    uint8_t pkt[9] = { 0x00, 0x20, 0x07, 0x40, 0x00, 0x00, 0xFF, 0x01, 0x00 };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_PACKET_PARAMS, pkt, sizeof(pkt)), TAG, "packet params");
    static const uint8_t sync[8] = { 0x9D, 0x2B, 0xE4, 0x71, 0xC6, 0x3A, 0x58, 0x0F };
    ESP_RETURN_ON_ERROR(write_reg(REG_FSK_SYNC_WORD, sync, sizeof(sync)), TAG, "sync word");
    uint8_t irq[8] = { 0 };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_DIO_IRQ_PARAMS, irq, sizeof(irq)), TAG, "irq params");
    ESP_RETURN_ON_ERROR(sx1262_clear_irq(0xFFFF), TAG, "clear irq");
    uint8_t t[3] = { 0xFF, 0xFF, 0xFF };
    ESP_RETURN_ON_ERROR(cmd(OP_SET_RX, t, 3), TAG, "set rx");
    uint8_t st = 0;
    ESP_RETURN_ON_ERROR(get_status(&st), TAG, "status");
    if (CMD_STATUS(st) >= 3 && CMD_STATUS(st) <= 5) {
        ESP_LOGE(TAG, "signal strength mode: radio reports an error (status=0x%02X)", st);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t sx1262_rssi_retune(uint32_t freq_hz)
{
    ESP_RETURN_ON_ERROR(standby_xosc(), TAG, "standby");
    ESP_RETURN_ON_ERROR(tune_to(freq_hz), TAG, "freq");
    uint8_t t[3] = { 0xFF, 0xFF, 0xFF };
    return cmd(OP_SET_RX, t, 3);
}

esp_err_t sx1262_rssi_read(uint8_t *half_dbm)
{
    return cmd_read(OP_GET_RSSI_INST, NULL, 0, half_dbm, 1, NULL);
}

esp_err_t sx1262_carrier_prepare(uint32_t freq_hz)
{
    ESP_RETURN_ON_ERROR(standby_xosc(), TAG, "standby");
    return tune_to(freq_hz);
}

esp_err_t sx1262_carrier(bool on)
{
    return on ? cmd(OP_SET_TX_CONTINUOUS, NULL, 0) : standby_xosc();
}

esp_err_t sx1262_get_mode(bool *rx, bool *tx)
{
    uint8_t st = 0;
    ESP_RETURN_ON_ERROR(get_status(&st), TAG, "status");
    *rx = CHIP_MODE(st) == MODE_RX;
    *tx = CHIP_MODE(st) == MODE_TX;
    return ESP_OK;
}

uint32_t sx1262_airtime_ms(uint8_t len)
{
    return lora_airtime_ms(s_cfg.sf, s_cfg.bw_hz, s_cfg.cr, len);
}
