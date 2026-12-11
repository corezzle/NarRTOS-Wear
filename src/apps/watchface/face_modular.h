/**
 * @file face_modular.h
 * @brief "Modular" kadran (2026-12-06): Apple Watch Ultra Modular düzeni, içerik gerçek veri.
 *
 * Üst: sıcaklık göstergesi (günlük en düşük/en yüksek), gün batımı, üç halka (adım / aktif dk / hareketli saat).
 * Orta: büyük saat, bugünün 15 dk'lık adım grafiği. Alt: Sağlık, dün gece uyku, pil.
 * Tek nesneye çizilir (dakikada bir yenilenir; saniye yok → pil dostu).
 */
#pragma once
#include <lvgl.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Gizli tam ekran katman kurar (parent = kadran ekranı). */
lv_obj_t* face_modular_build(lv_obj_t* parent);
/** Verileri tazeler ve yeniden çizdirir (dakikada bir ve kadran görünür olunca). */
void      face_modular_update(const struct tm* ti);
#define FACE_MODULAR_VARIANTS 5   /* 0 Modular, 1 Ultra, 2 Golden Hour, 3 Readiness, 4 Location */
/** Görünen çeşidi seç (kadran seçicideki sıraya göre). */
void      face_modular_set_variant(int v);
/** Seçici küçük resmi (ölçekli). */
void      face_modular_draw_thumb(lv_layer_t* layer, int v, int32_t ox, int32_t oy, int32_t ow, int32_t oh, float scl);
/** Kadran arka plana geçince / öne gelince (2026-12-07): 250 ms tick zamanlayıcısını durdurur / sürdürür. */
void      face_modular_pause(void);
void      face_modular_resume(void);
/** 2026-12-07 teşhis ([beat]): son okumadan beri en uzun tick_cb süresi (µs); okuyunca sıfırlanır. */
uint32_t  face_modular_take_tick_max_us(void);
/** Ekran silinince işaretçileri bırak. */
void      face_modular_forget(void);

#ifdef __cplusplus
}
#endif
