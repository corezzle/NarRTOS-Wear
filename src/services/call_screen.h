/** @file call_screen.h — gelen arama ekranı (bkz. call_screen.cpp) */
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void call_screen_init(void);
bool call_screen_is_showing(void);
void call_screen_simulate(const char* name);   /* geliştirme: sahte gelen arama */

#ifdef __cplusplus
}
#endif
