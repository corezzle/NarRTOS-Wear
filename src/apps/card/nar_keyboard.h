#pragma once
/**
 * @file nar_keyboard.h
 * @brief Apple Watch boyutlarında QWERTY klavye + küçük tuş düzeltmesi (2026-12-06).
 *
 * Boyut: 410×502 ekranda tuş 39×52 px ≈ 19,5×26 pt (1 pt ≈ 2 px; 45 mm Apple Watch 396×484 px). Apple HIG en küçük
 * dokunma hedefi 28 pt; watchOS QWERTY klavyesi bu sınırın altında küçük tuş kullanır ve olasılıkla düzeltir.
 * Düzeltme (bırakma anında): skor(tuş) = log P(dokunuş | tuş) + λ·log P(tuş | önceki karakter);
 *  - P(dokunuş | tuş): tuş merkezli 2B Gauss, σ = tuş boyutunun yarısı (dokunma modeli; Goodman ve ark. 2002,
 *    "Language modeling for soft keyboards", AAAI — kaynak bellekten, doğrulanacak);
 *  - P(tuş | bağlam): İngilizce harf sıklığı + URL kalıpları (http, www., .com, //) küçük modeli;
 *  - "çapa" kuralı: dokunuş bir tuşun iç %60'ındaysa dil modeli devreye girmez, o tuş seçilir (anchored key-target
 *    resizing; Gunawardana, Paek, Meek 2010, IUI — kaynak bellekten, doğrulanacak). Böylece doğru basılan tuş asla
 *    başka harfe dönmez; yalnız iki tuş arasındaki belirsiz dokunuşlar düzeltilir.
 * Ayar katsayıları (λ, σ) ölçülecek: dokunma testleriyle.
 */
#include <lvgl.h>

typedef void (*nar_kb_done_cb_t)(const char* text, bool ok);

/* parent üzerinde tam ekran klavye + metin alanı açar; Done/Cancel'da cb çağrılır (klavye kendini siler). */
void nar_kb_open(lv_obj_t* parent, const char* title, const char* initial, size_t max_len, nar_kb_done_cb_t cb);
bool nar_kb_is_open(void);
