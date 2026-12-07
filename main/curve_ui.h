/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 The Fool
 *
 * MDPS 衍生修改：电压 / 电流历史曲线页
 * 放入 MDPS/main/ 目录下即可（文件名保持英文，便于 #include 与 CMake GLOB）。
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 进入曲线页（从充电页底部中间的 "~" 按钮调用）
 */
void curve_ui_create(void);

/**
 * @brief 周期采样并推进曲线。
 *        必须在 main.c 主循环的 lvgl_port_lock(0) / unlock() 之间调用，
 *        且与当前停在哪个界面无关 —— 这样切到别的页面时历史数据不中断。
 */
void curve_ui_tick(void);

/**
 * @brief 曲线页是否为当前活动屏
 */
bool curve_ui_is_active(void);

#ifdef __cplusplus
}
#endif
