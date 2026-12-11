#pragma once
/**
 * @file race_game.h
 * @brief Race oyununun mantığı ve piksel sanatı çizimi (2026-12-06). LVGL nesnesi, IMU, NVS ve zamanlayıcı bilmez:
 *        kabuk (race_app.cpp) girişi verir, dönen olayları (titreşim, rekor kaydı, kaydırma kilidi, çıkış) uygular.
 *        Bu ayrım oyunun bilgisayarda (masaüstü) önizleme görüntüsüyle denetlenebilmesi için.
 */
#include "../games/game_kit.h"

typedef enum { RG_ST_READY = 0, RG_ST_RUN, RG_ST_CRASH, RG_ST_OVER, RG_ST_PAUSE } rg_state_t;

/* rg_tick dönüş bitleri */
#define RG_EV_FRAME    (1u << 0)   /* tam kare çizildi (kare süresi ölçümü için) */
#define RG_EV_CRASH    (1u << 1)   /* çarpma: kısa titreşim */
#define RG_EV_NEWBEST  (1u << 2)   /* yeni rekor: NVS'e yaz (oyun başına en çok bir kez) */
#define RG_EV_EXIT     (1u << 3)   /* çıkış düğmesine dokunuldu */
#define RG_EV_PRESENT  (1u << 4)   /* tam kare hazır ama gösterilmedi: kabuk gk_present() çağırır (2026-12-07) */

typedef struct {
    bool       press;       /* bu turda parmak değdi (p0 geçerli) */
    lv_point_t p0;          /* ilk temas noktası */
    bool       down;        /* parmak ekranda */
    int        x;           /* parmağın şimdiki x'i */
    bool       tap;         /* yerinde kısa dokunuş bitti */
    bool       release;     /* parmak kalktı */
    bool       have_tilt;   /* tilt_x geçerli (yalnız rg_wants_tilt() iken okunur: karede en çok bir IMU okuması) */
    float      tilt_x;      /* gk_tilt x (g): ekranda sağa + */
} rg_input_t;

bool       rg_init(gk_fb_t* fb, uint32_t best);   /* halka tamponu + karakterler; başlangıç ekranını çizer */
void       rg_free(void);
uint32_t   rg_tick(const rg_input_t* in, uint32_t dt_ms);
void       rg_pause(void);                         /* yarış sürüyorsa duraklat; çizim bir sonraki turda */
rg_state_t rg_state(void);
bool       rg_wants_tilt(void);                    /* yalnız yarış sürerken */
bool       rg_animating(void);                     /* yarış ya da çarpma animasyonu: 30 kare/sn gerekir */
uint32_t   rg_best(void);
