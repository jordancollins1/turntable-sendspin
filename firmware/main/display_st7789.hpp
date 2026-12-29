#pragma once

#include <cstdint>

void display_st7789_init();
void display_st7789_set_brightness(uint8_t percent);
void display_st7789_wake(uint32_t hold_ms = 15000);
void display_st7789_apply_settings(uint8_t brightness, bool flip, bool invert, bool sleep_when_idle, int16_t gap_x, int16_t gap_y);
