// components/bsp/src/bsp_battery.c
// CW2017 电量计驱动。
#include "bsp_battery.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdbool.h>

static const char *TAG = "bsp_batt";

#define CW_REG_VERSION   0x00   // 版本号,上电应答即代表芯片在位
#define CW_REG_VCELL_H   0x02   // 14bit 电压,V(uV) = raw * 312.5
#define CW_REG_SOC_H     0x04   // 高字节 = 整数百分比;低字节(0x05)= 1/256 %
#define CW_REG_CONFIG    0x08   // 0xF0=睡眠 / 0x30=复位态 / 0x00=正常
#define CW_REG_SOC_ALERT 0x0B   // bit7=profile UPDATE_FLAG;bit6:0=SOC 告警阈值
#define CW_REG_PROFILE   0x10   // 80 字节电池 profile 起始地址

#define CW_CONFIG_ACTIVE  0x00
#define CW_CONFIG_RESTART 0x30
#define CW_CONFIG_SLEEP   0xF0
#define CW_UPDATE_FLAG    0x80
#define CW_PROFILE_SIZE   80

// Wanli New Energy 500 mAh, profile2 / XIL40X / 2026-10-20.
// Exact vendor bytes: assets/battery/wanli-500mah-profile2-xil40x-20261020.txt.
// Infer the array length so the assertion also catches missing initializer bytes.
static const uint8_t s_battery_profile[] = {
    0x5A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xAF, 0xCA, 0xCA, 0xC0, 0xB4, 0xA8, 0xCB, 0xAA,
    0x9F, 0xCF, 0xB5, 0x8A, 0x70, 0x56, 0x4B, 0x40,
    0x34, 0x2B, 0x22, 0x55, 0x41, 0xD2, 0x30, 0xD7,
    0xC9, 0xBE, 0xAE, 0xC8, 0xAE, 0x97, 0x9D, 0x98,
    0x94, 0x9F, 0xB6, 0x89, 0x73, 0x65, 0x57, 0x49,
    0x3D, 0x50, 0x74, 0x87, 0xA3, 0x9B, 0x5E, 0x38,
    0x00, 0x00, 0xAB, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xB7,
};

_Static_assert(sizeof(s_battery_profile) == CW_PROFILE_SIZE,
               "CW2017 battery profile must contain exactly 80 bytes");

static i2c_master_dev_handle_t s_dev;
// 读数可用标志:等待成功或等待超时软降级(保留句柄)后为 true,此后
// soc()/mv() 才放行;init 进行中(profile 重写/重启计算)保持为假,
// 上层保留缓存值而不是显示 transient 0。
static bool s_ready;
// init 是否已完整成功(等待窗口内读到可信 SOC)。与 s_ready 区分:
// 软降级超时时 s_ready=true(运行期读数继续可用)但 s_init_ok=false,
// 重试 init 仍重跑等待段而不是直接返回成功。
static bool s_init_ok;
// Deep sleep 会 reboot，RAM 缓存丢失。入睡前把最后一次有效 SOC 存入
// RTC slow memory，唤醒后 UI 可立即显示缓存值，而不是 0% 或 "--"。
// RTC 在冷启动后内容未定义，用 magic + 范围双重校验；掉电后自然失效。
#define BATT_RTC_MAGIC 0x42415454u  // "BATT"
static RTC_DATA_ATTR uint32_t s_rtc_magic;
static RTC_DATA_ATTR int s_rtc_soc;

static esp_err_t cw_read(uint8_t reg, uint8_t *buf, size_t n) {
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, n, 100);
}

static esp_err_t cw_write(uint8_t reg, uint8_t val) {
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(s_dev, b, 2, 100);
}

// CONFIG 的低 4 bit 为保留位。复位、睡眠和激活均按芯片规定的时序切换。
static int cw_enter_sleep(void) {
    if (cw_write(CW_REG_CONFIG, CW_CONFIG_RESTART) != 0) return -1;
    vTaskDelay(pdMS_TO_TICKS(20));
    if (cw_write(CW_REG_CONFIG, CW_CONFIG_SLEEP) != 0) return -1;
    vTaskDelay(pdMS_TO_TICKS(10));
    return 0;
}

static int cw_enter_active(void) {
    if (cw_write(CW_REG_CONFIG, CW_CONFIG_RESTART) != 0) return -1;
    vTaskDelay(pdMS_TO_TICKS(20));
    if (cw_write(CW_REG_CONFIG, CW_CONFIG_ACTIVE) != 0) return -1;
    vTaskDelay(pdMS_TO_TICKS(10));
    return 0;
}

// 同时检查 UPDATE_FLAG 和 80 字节内容，避免只凭标志误用旧电芯参数。
static int cw_profile_matches(bool *matches) {
    uint8_t val = 0;
    *matches = false;

    if (cw_read(CW_REG_SOC_ALERT, &val, 1) != 0) return -1;
    if ((val & CW_UPDATE_FLAG) == 0) return 0;

    for (size_t i = 0; i < CW_PROFILE_SIZE; i++) {
        if (cw_read((uint8_t)(CW_REG_PROFILE + i), &val, 1) != 0) return -1;
        if (val != s_battery_profile[i]) return 0;
    }

    *matches = true;
    return 0;
}

// Profile 必须在睡眠态逐字节写入，读回校验后置 UPDATE_FLAG，再重启计算。
static int cw_update_profile(void) {
    uint8_t val = 0;
    if (cw_enter_sleep() != 0) return -1;

    for (size_t i = 0; i < CW_PROFILE_SIZE; i++) {
        if (cw_write((uint8_t)(CW_REG_PROFILE + i), s_battery_profile[i]) != 0) {
            ESP_LOGE(TAG, "写 profile 失败:index=%u", (unsigned)i);
            return -1;
        }
    }

    for (size_t i = 0; i < CW_PROFILE_SIZE; i++) {
        if (cw_read((uint8_t)(CW_REG_PROFILE + i), &val, 1) != 0) return -1;
        if (val != s_battery_profile[i]) {
            ESP_LOGE(TAG, "profile 校验失败:index=%u expected=0x%02X actual=0x%02X",
                     (unsigned)i, s_battery_profile[i], val);
            return -1;
        }
    }

    if (cw_read(CW_REG_SOC_ALERT, &val, 1) != 0) return -1;
    if (cw_write(CW_REG_SOC_ALERT, val | CW_UPDATE_FLAG) != 0) return -1;
    return cw_enter_active();
}

// 首次计算期间 SOC 可能暂时大于 100、短暂为 0，或与电压同时读到 0——
// 供电中的板上 0 mV 物理不可能，低于 2500 mV 也带不动 3.3V 供电链路，
// 一律视为尚未就绪。1..100 且电压可信才立即放行；可信的 0 必须等满
// 整个窗口(5 秒)才放行，避免唤醒后把 transient 0 当成有效值锁存，
// 真正的 0% 电池持续返回 0 时窗口耗尽后仍可放行。
#define CW_MV_MIN_PLAUSIBLE 2500

// 原始电压读取(不查就绪标志)，供等待窗口使用:等待期间 s_ready 为假，
// 若走 bsp_battery_mv() 的门控将永远等不到可信电压。
static int cw_read_mv_raw(void) {
    uint8_t b[2] = { 0 };
    if (cw_read(CW_REG_VCELL_H, b, 2) != 0) return -1;
    uint32_t raw = ((uint32_t)b[0] << 8 | b[1]) & 0x3FFF;   // 14bit
    return (int)((raw * 3125) / 10000);                     // raw * 312.5uV → mV
}

static int cw_wait_soc_ready(void) {
    bool saw_plausible_zero = false;
    for (int retry = 0; retry < 50; retry++) {
        uint8_t soc = 0;
        vTaskDelay(pdMS_TO_TICKS(100));
        if (cw_read(CW_REG_SOC_H, &soc, 1) != 0) continue;
        if (soc == 0) {
            if (cw_read_mv_raw() >= CW_MV_MIN_PLAUSIBLE) saw_plausible_zero = true;
            continue;
        }
        if (soc <= 100 && cw_read_mv_raw() >= CW_MV_MIN_PLAUSIBLE) return 0;
    }
    return saw_plausible_zero ? 0 : -1;
}

esp_err_t bsp_battery_init(void) {
    // s_dev 与 s_ready 同时成立才代表已完整初始化:模拟冷启动的测试
    // 会单独清 s_ready,此时不能靠残留的 s_init_ok 短路返回。
    if (s_dev && s_ready && s_init_ok) return ESP_OK;
    s_ready = false;
    s_init_ok = false;

    // 一次性探测(总线/句柄/VERSION)只在无句柄时执行;软降级后的重试
    // 直接进入 profile 校验与就绪等待。
    esp_err_t e = ESP_OK;
    if (!s_dev) {
        e = bsp_i2c_init();
        if (e != ESP_OK) return e;

        i2c_device_config_t dc = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = BSP_I2C_CW2017_ADDR,
            .scl_speed_hz    = 100000,
        };
        e = i2c_master_bus_add_device(bsp_i2c_bus(), &dc, &s_dev);
        if (e != ESP_OK) { ESP_LOGE(TAG, "添加 I2C 设备失败: %s", esp_err_to_name(e)); return e; }

        uint8_t ver = 0;
        if (cw_read(CW_REG_VERSION, &ver, 1) != 0) {
            ESP_LOGW(TAG, "CW2017 未应答 —— 用 bsp_i2c_scan() 确认 0x%02X 是否在线;"
                          "无电量计的板子可忽略本项", BSP_I2C_CW2017_ADDR);
            i2c_master_bus_rm_device(s_dev);
            s_dev = NULL;
            return ESP_ERR_NOT_FOUND;
        }
        ESP_LOGI(TAG, "检测到 CW2017 VERSION=0x%02X", ver);
    }  // !s_dev 探测段结束

    bool profile_matches = false;
    if (cw_profile_matches(&profile_matches) != 0) {
        ESP_LOGE(TAG, "读取电池 profile 失败");
        e = ESP_FAIL;
        goto fail;
    }

    if (!profile_matches) {
        ESP_LOGI(TAG, "写入万锂新能源 500mAh profile2 XIL40X 20261020");
        if (cw_update_profile() != 0) {
            ESP_LOGE(TAG, "自定义 profile 写入失败");
            e = ESP_FAIL;
            goto fail;
        }
    } else {
        uint8_t config = 0;
        if (cw_read(CW_REG_CONFIG, &config, 1) != 0) {
            e = ESP_FAIL;
            goto fail;
        }
        if (config != CW_CONFIG_ACTIVE && cw_enter_active() != 0) {
            e = ESP_FAIL;
            goto fail;
        }
        ESP_LOGI(TAG, "万锂新能源 500mAh profile2 XIL40X 20261020 已匹配");
    }

    if (cw_wait_soc_ready() != 0) {
        // 软降级:句柄保留。s_ready 置 true 放行 soc()/mv() 读芯片当前值
        // (插着 USB 唤醒时重算可能整段超时、读数被充电路径带偏是已知现象,
        // 应用层的周期刷新会在电量计追上来后自愈);s_init_ok 仍为假,重试
        // init 会重跑等待段而不是直接返回成功。
        s_ready = true;
        ESP_LOGE(TAG, "等待首次 SOC 计算超时(软降级,运行期读数继续可用)");
        return ESP_ERR_TIMEOUT;
    }
    s_ready = true;
    s_init_ok = true;
    ESP_LOGI(TAG, "CW2017 ready: SOC=%d%%, voltage=%d mV",
             bsp_battery_soc(), bsp_battery_mv());
    return ESP_OK;

fail:
    i2c_master_bus_rm_device(s_dev);
    s_dev = NULL;
    s_ready = false;
    s_init_ok = false;
    return e;
}

int bsp_battery_cached_soc(void) {
    if (s_rtc_magic == BATT_RTC_MAGIC && s_rtc_soc >= 0 && s_rtc_soc <= 100) {
        return s_rtc_soc;
    }
    return -1;
}

esp_err_t bsp_battery_sleep(void) {
    if (!s_dev) return ESP_OK;

    // Deep sleep 后 reboot，RAM 全丢。先把当前有效 SOC 存入 RTC，唤醒后
    // UI 可立即显示缓存值。只存完整初始化成功(s_init_ok)后的读数,软降级
    // 期间的偏置值不进 RTC。读失败不阻塞休眠：只是本次没有新缓存可用。
    {
        uint8_t b[2] = { 0 };
        if (s_init_ok && cw_read(CW_REG_SOC_H, b, 2) == 0 && b[0] <= 100) {
            s_rtc_soc = b[0];
            s_rtc_magic = BATT_RTC_MAGIC;
        }
    }

    for (unsigned attempt = 1; attempt <= 2; attempt++) {
        uint8_t actual = 0;
        esp_err_t write_error = cw_write(CW_REG_CONFIG, CW_CONFIG_SLEEP);
        vTaskDelay(pdMS_TO_TICKS(5));
        esp_err_t read_error = cw_read(CW_REG_CONFIG, &actual, 1);
        if (write_error == ESP_OK && read_error == ESP_OK &&
            actual == CW_CONFIG_SLEEP) {
            ESP_LOGI(TAG, "CW2017 已进入休眠并通过寄存器校验");
            s_ready = false;
            s_init_ok = false;
            return ESP_OK;
        }

        ESP_LOGW(TAG, "CW2017 休眠失败 attempt=%u write=%s(0x%x) "
                      "read=%s(0x%x) actual=0x%02X",
                 attempt, esp_err_to_name(write_error), (unsigned)write_error,
                 esp_err_to_name(read_error), (unsigned)read_error, actual);
        if (attempt < 2) vTaskDelay(pdMS_TO_TICKS(5));
    }

    ESP_LOGE(TAG, "CW2017 连续两次未能进入休眠");
    return ESP_FAIL;
}

int bsp_battery_soc(void) {
    if (!s_ready) return -1;
    uint8_t b[2] = { 0 };
    if (cw_read(CW_REG_SOC_H, b, 2) != 0) return -1;
    int soc = b[0];                       // 高字节即整数百分比
    if (soc > 100) return -1;             // 芯片未就绪时可能读到 0xFF
    return soc;
}

int bsp_battery_mv(void) {
    if (!s_ready) return -1;
    return cw_read_mv_raw();
}
