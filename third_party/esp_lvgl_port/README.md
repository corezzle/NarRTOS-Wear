# esp_lvgl_port SIMD rutinleri (Espressif)

Kaynak: ESP Component Registry, `espressif/esp_lvgl_port` **2.9.2**
(https://components-file.espressif.com/components/espressif/esp_lvgl_port/2.9.2/espressif__esp_lvgl_port-v2.9.2.zip,
SHA-256 `540ce0410b4e7a8d823720888f982cc830ef4166336ddc777ae5b589896f15e5`, 2026-12-07 indirildi).
Bileşenin kendi bildirimine göre depo: github.com/espressif/esp-bsp, `components/esp_lvgl_port`, commit
`e36ac9bbc925a3bce5236d5db1ff1e56ccae1107`.

Lisans: Apache License 2.0 (`LICENSE`, paketteki `license.txt`in kopyası). Her dosyanın SPDX başlığı korundu.

Alınan dosyalar (yalnız ESP32-S3, LVGL 9 yazılım karıştırma):

| Projede | Pakette | Durum |
| --- | --- | --- |
| `src/drivers/display/simd/lv_color_blend_to_rgb565_esp32s3.S` | `src/lvgl9/simd/` | değiştirilmedi |
| `src/drivers/display/simd/lv_color_blend_to_argb8888_esp32s3.S` | `src/lvgl9/simd/` | değiştirilmedi |
| `src/drivers/display/simd/lv_rgb565_blend_normal_to_rgb565_esp32s3.S` | `src/lvgl9/simd/` | değiştirilmedi |
| `src/drivers/display/simd/lv_macro_memcpy.S` | `src/lvgl9/simd/` | değiştirilmedi |
| `include/nar_lv_blend_simd.h` | `include/esp_lvgl_port_lv_blend.h` | **değiştirildi** (LVGL 9.2 tür adları, NAR_LV_SIMD, RGB888 çıkarıldı; ayrıntı dosya başında) |

Not: esp_lvgl_port SIMD'i kendi CMake'inde yalnız LVGL 9.1.x için derliyor. LVGL 9.2.2'de karıştırma
makrolarının adı ve imzası aynı, alan adları aynı; değişen yalnız tanımlayıcı tür adları
(`_lv_draw_sw_blend_fill_dsc_t` → `lv_draw_sw_blend_fill_dsc_t`). Başlık buna göre uyarlandı.
Açma/kapama: `platformio.ini` → `-DNAR_LV_SIMD=1|0`.
