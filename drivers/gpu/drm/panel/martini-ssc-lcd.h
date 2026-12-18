/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MARTINI_SSC_LCD_H
#define MARTINI_SSC_LCD_H

#include <linux/types.h>

struct device;

/* Only the built-in Martini panel provides the early ColorOS sensor node. */
#if IS_BUILTIN(CONFIG_DRM_PANEL_SAMSUNG_AMS662ZS01)
void martini_lcd_brightness_changed(u16 value);
void martini_lcd_power_status(int status);
void martini_lcd_register(struct device *dev);
#else
static inline void martini_lcd_brightness_changed(u16 value) {}
static inline void martini_lcd_power_status(int status) {}
static inline void martini_lcd_register(struct device *dev) {}
#endif

#endif
