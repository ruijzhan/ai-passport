// components/bsp/include/bsp_battery.h
// CellWise CW2017 电量计:I2C 0x63,与 ES8311 共用总线。
// BSP 写入自定义电池 profile,芯片直接给 SOC%,无需外部分压电阻与查表。
#pragma once

#include "esp_err.h"

// 初始化。内部会调 bsp_i2c_init()(幂等)。
// 芯片不应答时返回 ESP_ERR_NOT_FOUND —— 上层可据此在 UI 上标记该项不可用。
esp_err_t bsp_battery_init(void);

// 将 CW2017 CONFIG 写为睡眠值并回读确认，失败时重试一次。这是 deep
// sleep 前的终端操作；芯片未初始化时视为无需处理并返回成功。
esp_err_t bsp_battery_sleep(void);

// 剩余电量百分比 0..100;读失败返回 -1。
// 初始化进行中(profile 重写/首次计算等待期间)返回 -1，上层应保留
// 缓存值而不是显示 0%。等待超时软降级后返回芯片当前读数,运行期
// 周期刷新可自愈;深睡休眠成功后再次返回 -1,直到重新初始化。
int bsp_battery_soc(void);

// Deep sleep 前 bsp_battery_sleep() 已把最后一次有效 SOC 存入 RTC。
// 返回缓存值 0..100，无缓存时返回 -1。UI 启动时用它做初始值，芯片
// 就绪前保持显示缓存而不是 0% 或 "--"。
int bsp_battery_cached_soc(void);

// 电池电压 mV;读失败或初始化进行中返回 -1(门控同 bsp_battery_soc)。
int bsp_battery_mv(void);
