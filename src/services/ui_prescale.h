#pragma once
/**
 * @brief Önceden ölçeklenmiş görüntü önbelleği (2026-12-07, akıcılık).
 *
 * LVGL 9.2 yazılım çiziminde lv_image_set_scale(≠256) her çizimde dönüşüm demektir (piksel başına çift doğrusal
 * örnekleme + geçici tampon, lv_draw_sw_transform.c). Ölçeği hiç değişmeyen simgeler için görüntü BİR KEZ LVGL'in
 * kendi dönüşümüyle (lv_snapshot_take, aynı pivot / antialias) ölçeklenir ve sonra ölçeksiz (256) çizilir.
 * LVGL 9.2 belgesi, "Overview > Image" / "Optimization": dönüşüm pahalıdır, mümkünse önceden işlenmiş görüntü.
 *
 * - Yalnız A8 ve ARGB8888 kaynak. A8'de yalnız alfa saklanır: renk yine image_recolor'dan gelir (çıktı aynı).
 * - Dönen görüntünün boyutu, dönüşmüş görüntünün kapladığı alan kadardır (büyütmede kaynaktan büyük, küçültmede
 *   kaynakla aynı); merkez korunur → nesne CENTER hizalıysa konum aynı kalır.
 * - Önbellek (kaynak, ölçek) anahtarlı, PSRAM'de, hiç boşaltılmaz (simgeler sabit). En çok 32 girdi.
 * - Yalnız LVGL görevinden (ui_service kilidi altında) çağrılır. Hata / yer yoksa NULL: çağıran eski yola döner.
 */
#include <lvgl.h>

const lv_image_dsc_t* ui_prescaled_image(const lv_image_dsc_t* src, int32_t scale);
/* Yalnız önbellekte varsa döndürür, üretmez (kaydırma sırasında snapshot maliyeti olmasın). */
const lv_image_dsc_t* ui_prescaled_cached(const lv_image_dsc_t* src, int32_t scale);
