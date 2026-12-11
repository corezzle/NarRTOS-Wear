#pragma once
/* 2026-12-06: oyun simgeleri (launcher). Her oyun kendi simgesini kendi dosyasında tanımlar (ARGB8888 ya da A8). */
#include <lvgl.h>
#ifdef __cplusplus
extern "C" {
#endif
extern const lv_image_dsc_t game_icon_platform;
extern const lv_image_dsc_t game_icon_snake;
extern const lv_image_dsc_t game_icon_race;
#ifdef __cplusplus
}
#endif
