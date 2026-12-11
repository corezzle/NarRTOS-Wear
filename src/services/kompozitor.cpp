/**
 * @file kompozitor.cpp
 * @brief 2026-12-07 kompozitör (açıklama kompozitor.h'de; araştırma docs/arastirma/ui-hiz-2026-12-07.md madde 2).
 *
 * Bellek: PSRAM'de tek alan, ilk kullanımda bir kez ayrılır ve tutulur: 1536 satır x 820 B = 1,26 MB.
 *   geçiş   : satır 0..501 eski ekran, 502..1003 yeni ekran
 *   kaydırma: satır 0..127 üst sabit bant, 128..1535 halka önbellek (1408 satır, içerik koordinatında)
 * İç RAM'e ekleme yok: gönderim sürücünün mevcut 2 x 8 KB ping-pong tamponlarıyla yapılır.
 *
 * LVGL'in durdurulması: lv_display_enable_invalidation(false) + bekleyen geçersiz alanlar atılır + yenileme
 * zamanlayıcısı duraklatılır. Hareket boyunca nesneler değişse de (ekran x konumu, kaydırma) LVGL çizmez; bitişte
 * tam ekran geçersiz kılınır, ilk LVGL karesi gerçek durumu çizer. Giriş (indev), animasyonlar, olaylar ve yerleşim
 * mantığı hiç değişmez.
 *
 * Görüntüler LVGL yerel sırasında (küçük uç RGB565) çizilir; panelin istediği büyük uca kopyada çevrilir
 * (NAR_SWAP_IN_FLUSH=1 yolu ile aynı). Kopyalar 4 bayt hizalı tutulur (ofsetler çift piksel).
 */
#include "nar_draw_buf.h"   /* 2026-12-08: hizasız veri uyarısı olmadan */
#include "kompozitor.h"

#if NAR_KOMPOZITOR

#include "power_service.h"
#include "../drivers/display/co5300_driver.h"
#include "../core/os_config.h"   /* PIN_DISP_TE */
#include "src/display/lv_display_private.h"
#include "src/core/lv_refr_private.h"
#include "src/core/lv_obj_private.h"
#include "src/draw/lv_draw_private.h"
#include "src/misc/lv_area_private.h"

#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <string.h>
#include <limits.h>

static const char* TAG = "kompozitor";

#ifndef NAR_KOMP_KARE_MS
#define NAR_KOMP_KARE_MS 15          /* kare zamanlayıcısı; gönderim ~12 ms + UI döngüsü en az 3 ms bekler → ~60 kare/sn */
#endif

#define KW          CO5300_H_RES
#define KH          CO5300_V_RES
#define SATIR_B     (KW * 2)
#define ALAN_SATIR  1536
#define UST_AZAMI   128              /* 4'ün katı: halka satırları 16 bayt hizalı başlasın (128 x 820 = 16 x 6560) */
#define HALKA       (ALAN_SATIR - UST_AZAMI)   /* 1408, 4'ün katı */
#define ON_AZ       16               /* kaydırma yönünde kare başına önden çizilecek satır (alt / üst sınır) */
#define ON_COK      64

typedef enum { KIP_BOS = 0, KIP_GECIS, KIP_KAYDIRMA, KIP_SAHNE, KIP_PERDE, KIP_YATAY, KIP_GORUNUM } kip_t;   /* KIP_PERDE: dosya sonundaki bölüm */

static uint8_t*      s_alan       = NULL;
static bool          s_alan_hata  = false;
static kip_t         s_kip        = KIP_BOS;
static lv_timer_t*   s_tmr        = NULL;
static lv_display_t* s_disp       = NULL;
static bool          s_lvgl_durdu = false;
static int64_t       s_son_tik_us = 0;

/* geçiş */
static bool       s_hazir   = false;
static int        s_yon     = 1;
static lv_obj_t*  s_yeni    = NULL;      /* yalnız scr_to_load ile karşılaştırılır (işaretçi okunmaz) */
static int64_t    s_t0_us   = 0;
static uint32_t   s_sure_ms = NAR_KOMP_GECIS_MS;
static int        s_son_p   = 0;
/* 2026-12-08 kullanıcı: "Apple Watch'taki geçiş animasyonu, buğulama harika; Samsung ve Apple karışımı yapalım".
 * Geçiş biçimi: 0 kayma (eski), 1 büyüyerek açılış, 2 küçülerek kapanış. */
#ifndef NAR_KOMP_ZOOM
#define NAR_KOMP_ZOOM 0   /* 2026-12-08 kullanıcı: "büyüme animasyonunu hiç beğenmedim, kalitesiz, donuyor hissi veriyor" → kayma */
#endif
#define ZOOM_AC_MS   300
#define ZOOM_KAPA_MS 250
static int        s_gecis_stil = 0;
static lv_area_t  s_zoom_kaynak;
static bool       s_zoom_kaynak_var = false;
static lv_area_t  s_zoom_rect;              /* bu geçişin simge / dokunuş dikdörtgeni */
static bool       s_bulanik = false;        /* s_alan üçüncü ekranında eski ekranın buğulu kopyası var */
/* 2026-12-08 kullanıcı: "performansı Apple düzeyine getir". Açılışta yeni ekranın çizimi (~45 ms) ve buğu (~58 ms)
 * hareket başlamadan yapılıyordu (dokunuştan sonra ~100 ms bekleme). Artık hareket hemen başlar: önce menüdeki simge
 * büyür (eski ekrandan kırpılır), yeni ekran ve buğu karelerin arasında dilim dilim hazırlanır; hazır olunca büyüyen
 * görüntü uygulamanın kendisine geçer (Apple: simge genişler, sonra uygulama içeriği görünür). */
#ifndef NAR_KOMP_ILERLEMELI
#define NAR_KOMP_ILERLEMELI 1
#endif
static int        s_yeni_satir = KH;        /* yeni ekranın çizilmiş satır sayısı (KH = hazır) */
/* Geri dönüş önbelleği: açılışta bırakılan ekranın (kadran / menü) görüntüsü ayrı PSRAM alanında saklanır; geri
 * dönüşte (kapanış) o ekran yeniden çizilmez (~45 ms). Ekran silinirse önbellek düşer. Bu arada değişen (saat) kapanış
 * bitince LVGL'in tam ekran çiziminde düzelir. */
static uint8_t*       s_onb      = NULL;
static lv_obj_t*      s_onb_scr  = NULL;
static int            s_onb_satir = 0;      /* kopyalanan satır (KH = tam) */
static lv_obj_t*      s_onb_hedef = NULL;   /* kopyalanacak ekran (açılışın eski ekranı) */
static const uint8_t* s_kapanis_arka = NULL;
static void zoom_tik(int64_t now);
static inline uint32_t karart32(uint32_t w, int k);
static void bulaniklastir(const uint16_t* src, uint16_t* dst);

/* kaydırma */
static lv_obj_t*  s_kay       = NULL;
static int32_t    s_ust       = 0;
static bool       s_yakalandi = false;
static int32_t    s_hv0 = 0, s_hv1 = 0;  /* halkada geçerli içerik satırları [s_hv0, s_hv1) */
static int32_t    s_son_sy    = INT32_MIN;
static int        s_son_yon   = 0;
static lv_obj_t*   s_yatay          = NULL;   /* 2026-12-08 yatay sayfa kutusu (KIP_YATAY) */
static int64_t    s_son_hareket_us = 0;
/* 2026-12-08: s_alan'ın perde dışı kiplerce yazılma sayacı (perde kapanışında arka plan görüntüsü yeniden kullanılır) */
static uint32_t   s_alan_nesil = 0;   /* bekleme: son kaydırma / basılı an */
static int        s_bos_tik   = 0;       /* kaydırma sürmüyor görünen ardışık kare */

/* sahne (menü): görüntü listesi PSRAM'de, iki kopya (şimdiki / önceki kare: değişmediyse gönderilmez) */
#define SAHNE_AZAMI 64
static kompozitor_sahne_t   s_sahne;
static kompozitor_sprite_t* s_liste     = NULL;     /* 2 x SAHNE_AZAMI */
static int                  s_liste_i   = 0;        /* önceki karenin listesi */
static int                  s_liste_n[2];
static lv_area_t            s_kirp[2];
static bool                 s_sahne_ilk = false;    /* ilk kare: karşılaştırmadan gönder */
static int64_t              s_sahne_son_us = 0;     /* son gönderimin başı (kare aralığı ölçümü) */

/* [perf] kompozitor sayaçları (5 sn penceresi). Sahne sayaçları türe göre (KOMP_SAHNE_MENU / _SECICI).
 * 2026-12-07: seçici sayaçlarıyla büyüdü → PSRAM'de (EXT_RAM_BSS_ATTR; yalnız UI görevi, kare başına birkaç erişim). */
typedef struct {
    uint32_t kez, kare, us, max_us, hazir_us, hazir_max_us, hazir_n, red;
    uint32_t ara_us, ara_n;              /* ardışık iki gönderimin başlangıçları arası (kare aralığı) */
} sahne_pf_t;
EXT_RAM_BSS_ATTR static struct {
    uint32_t gecis, gecis_kare, gecis_us, gecis_max_us, hazir_us;
    uint32_t kay, kay_kare, kay_us, kay_max_us, cizim_us, cizim_satir, yakala_us;
    sahne_pf_t sh[KOMP_SAHNE_TUR_N];
    uint32_t red;                       /* koşul tutmadı → LVGL yolu */
} s_pf;
static lv_obj_t* s_sahne_ekran = NULL;  /* sahnenin ekranı (kutulu sahnede kutunun ekranı) */

// ─── yardımcılar ─────────────────────────────────────────────────────────────

static inline int32_t mod_halka(int32_t c)
{
    int32_t m = c % HALKA;
    return m < 0 ? m + HALKA : m;
}
static inline int32_t asagi4(int32_t v) { return v >= 0 ? (v & ~3) : -(((-v) + 3) & ~3); }
static inline int32_t yukari4(int32_t v) { return asagi4(v + 3); }

/* npx pikseli kopyala + RGB565 bayt çevir (küçük uç → panelin büyük ucu). Hizalıysa iki piksel birden. */
static inline void cevir_kopya(uint8_t* __restrict d, const uint8_t* __restrict s, int npx)
{
    if (((((uintptr_t)d) | ((uintptr_t)s)) & 3) == 0) {
        const uint32_t* s32 = (const uint32_t*)s;
        uint32_t*       d32 = (uint32_t*)d;
        const int nw = npx >> 1;
        int i = 0;
        for (; i + 4 <= nw; i += 4) {
            uint32_t a = s32[i], b = s32[i + 1], c = s32[i + 2], e = s32[i + 3];
            d32[i]     = ((a & 0x00FF00FFu) << 8) | ((a >> 8) & 0x00FF00FFu);
            d32[i + 1] = ((b & 0x00FF00FFu) << 8) | ((b >> 8) & 0x00FF00FFu);
            d32[i + 2] = ((c & 0x00FF00FFu) << 8) | ((c >> 8) & 0x00FF00FFu);
            d32[i + 3] = ((e & 0x00FF00FFu) << 8) | ((e >> 8) & 0x00FF00FFu);
        }
        for (; i < nw; i++) {
            uint32_t a = s32[i];
            d32[i] = ((a & 0x00FF00FFu) << 8) | ((a >> 8) & 0x00FF00FFu);
        }
        if (npx & 1) {
            const uint16_t v = ((const uint16_t*)s)[npx - 1];
            ((uint16_t*)d)[npx - 1] = (uint16_t)((v << 8) | (v >> 8));
        }
        return;
    }
    /* 2026-12-08: hizasız yol (kadran seçicide kart tek piksel konumundayken her satır buraya düşüyordu):
     * hedefi 4 bayta hizala; kaynak da hizalandıysa hızlı yol, değilse iki 16 bit okuma → tek 32 bit yazma */
    const uint16_t* s16 = (const uint16_t*)s;
    uint16_t*       d16 = (uint16_t*)d;
    int i = 0;
    if (npx > 0 && (((uintptr_t)d16) & 2)) { d16[0] = (uint16_t)((s16[0] << 8) | (s16[0] >> 8)); i = 1; }
    if (((((uintptr_t)(s16 + i)) & 3) == 0)) { cevir_kopya((uint8_t*)(d16 + i), (const uint8_t*)(s16 + i), npx - i); return; }
    uint32_t* d32 = (uint32_t*)(d16 + i);
    for (; i + 2 <= npx; i += 2) {
        const uint32_t w = (uint32_t)s16[i] | ((uint32_t)s16[i + 1] << 16);
        *d32++ = ((w & 0x00FF00FFu) << 8) | ((w >> 8) & 0x00FF00FFu);
    }
    if (i < npx) d16[i] = (uint16_t)((s16[i] << 8) | (s16[i] >> 8));
}

static bool alan_hazir(void)
{
    if (s_alan) return true;
    if (s_alan_hata) return false;
    s_alan = (uint8_t*)heap_caps_aligned_alloc(64, (size_t)ALAN_SATIR * SATIR_B, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_alan) {
        s_alan_hata = true;                       /* bir kez dene; olmazsa hep LVGL yolu */
        ESP_LOGW(TAG, "[perf] kompozitor: PSRAM alani (%u B) ayrilamadi, LVGL yolu", (unsigned)(ALAN_SATIR * SATIR_B));
        return false;
    }
    ESP_LOGI(TAG, "[perf] kompozitor: PSRAM alani %u B (gecis 2 ekran / kaydirma ust %d + halka %d satir)",
             (unsigned)(ALAN_SATIR * SATIR_B), UST_AZAMI, HALKA);
    return true;
}

/* Üst / sistem katmanında görünür nesne var mı (bildirim şeridi, kontrol merkezi, uyanma çerçevesi...). Varsa
 * görüntüye girmezler: kompozitör kullanılmaz / durur. */
static bool katman_bos(const lv_obj_t* k)
{
    if (!k) return true;
    const uint32_t n = lv_obj_get_child_count(k);
    const lv_area_t ekran = {0, 0, KW - 1, KH - 1};
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* c = lv_obj_get_child(k, i);
        if (lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_area_t a, x;
        lv_obj_get_coords(c, &a);
        if (lv_area_intersect(&x, &a, &ekran)) return false;   /* ekran dışına çekilmiş perde sayılmaz */
    }
    return true;
}
static bool ust_katmanlar_bos(lv_display_t* d)
{
    return katman_bos(d->top_layer) && katman_bos(d->sys_layer);
}

/* alan_gerek: PSRAM alanı (1,26 MB) bu iş için gerekli mi. 2026-12-07: üst bandı olmayan sahne (seçici) alanı
 * kullanmaz → alan henüz ayrılmadıysa yalnız bunun için ayrılmaz. */
/* 2026-12-08: teşhis anahtarı (komp kapat / komp ac): kapalıyken her şey LVGL'le çizilir (hata kaynağını ayırmak için) */
static bool s_komp_kapali = false;
void kompozitor_etkin(bool acik) { s_komp_kapali = !acik; if (!acik) kompozitor_durdur(); }
bool kompozitor_etkin_mi(void) { return !s_komp_kapali; }
static bool genel_kosul(bool alan_gerek = true)
{
    if (s_komp_kapali) return false;
    if (!s_disp) s_disp = lv_display_get_default();
    if (!s_disp) return false;
    if (power_service_get_state() == POWER_STATE_DISPLAY_OFF) return false;   /* ekran kapalıyken iş yok */
    if (!co5300_rows_ok()) return false;
    if (!ust_katmanlar_bos(s_disp)) return false;
    return alan_gerek ? alan_hazir() : true;
}

/* obj'yi (ve çocuklarını) 'a' alanına (ekran koordinatı, tam genişlik KW) buf'a çiz. lv_snapshot_take_to_draw_buf
 * ile aynı yöntem; alan nesneden bağımsız seçilebilsin diye burada. buf önceden siyaha boyanır. */
static void ciz(lv_obj_t* obj, const lv_area_t* a, uint8_t* buf)
{
    const int32_t w = lv_area_get_width(a), h = lv_area_get_height(a);
    memset(buf, 0, (size_t)w * h * 2);
    lv_draw_buf_t db;
    if (nar_draw_buf_init(&db, (uint32_t)w, (uint32_t)h, LV_COLOR_FORMAT_RGB565, (uint32_t)w * 2, buf,
                         (uint32_t)w * h * 2) != LV_RESULT_OK) return;
    lv_layer_t layer;
    lv_memzero(&layer, sizeof(layer));
    layer.draw_buf      = &db;
    layer.buf_area      = *a;
    layer.color_format  = LV_COLOR_FORMAT_RGB565;
    layer._clip_area    = *a;
    layer.phy_clip_area = *a;
#if LV_DRAW_TRANSFORM_USE_MATRIX
    lv_matrix_identity(&layer.matrix);
#endif
    lv_display_t* d      = lv_obj_get_display(obj);
    lv_display_t* d_eski = lv_refr_get_disp_refreshing();
    lv_layer_t*   l_eski = d->layer_head;
    d->layer_head = &layer;
    lv_refr_set_disp_refreshing(d);
    lv_obj_redraw(&layer, obj);
    while (layer.draw_task_head) {
        lv_draw_dispatch_wait_for_request();
        lv_draw_dispatch();
    }
    d->layer_head = l_eski;
    lv_refr_set_disp_refreshing(d_eski);
}

/* LVGL çizimini durdur: geçersiz kılma kapalı, bekleyen alanlar atılır (bitişte tam ekran zaten çizilecek),
 * yenileme zamanlayıcısı duraklar. */
static void lvgl_durdur(void)
{
    if (s_lvgl_durdu) return;
    lv_display_enable_invalidation(s_disp, false);
    s_disp->inv_p = 0;
    lv_timer_t* rt = lv_display_get_refr_timer(s_disp);
    if (rt) lv_timer_pause(rt);
    s_lvgl_durdu = true;
}

/* 2026-12-08: kaydırma / yatay sayfa bitince panel zaten son konumun doğru görüntüsünü gösteriyor (önbellek LVGL'in
 * kendi çizimi). Tam ekran yeniden çizim (35-50 ms) ilk dokunuşu geciktiriyordu; yalnız sabit üst bant (saat vb.)
 * yenilenir. Kaydırma sırasında değişen bir değer bir sonraki güncellemesinde çizilir. */
#ifndef NAR_KOMP_KISMI_YENILEME
#define NAR_KOMP_KISMI_YENILEME 1
#endif
static int32_t s_devam_satir = KH;   /* lvgl_devam: yenilenecek üst satır sayısı (KH = tam ekran) */
static void lvgl_devam(void)
{
    if (!s_lvgl_durdu) return;
    s_lvgl_durdu = false;
    lv_display_enable_invalidation(s_disp, true);
    const int32_t n = s_devam_satir;
    s_devam_satir = KH;
    lv_area_t a = {0, 0, KW - 1, (n > 0 ? n : 1) - 1};
    lv_inv_area(s_disp, &a);                      /* REFR_REQUEST → yenileme zamanlayıcısı devam eder */
    /* 2026-12-07 cihaz: kompozitör açıkken LVGL çizimi 2-3 kat yavaşladı / takıldı → zamanlayıcıyı açıkça geri aç */
    lv_timer_t* rt = lv_display_get_refr_timer(s_disp);
    if (rt) { lv_timer_resume(rt); lv_timer_ready(rt); }
}

static void kare_cb(lv_timer_t* t);

static void zamanlayici_calistir(void)
{
    /* 2026-12-08: TE penceresini yakalamak için sık döner; kare yalnız pencerede istenir (kare_cb) */
    if (!s_tmr) s_tmr = lv_timer_create(kare_cb, PIN_DISP_TE >= 0 ? 4 : NAR_KOMP_KARE_MS, NULL);
    if (!s_tmr) return;
    s_son_tik_us = 0;
    s_son_hareket_us = esp_timer_get_time();
    s_alan_nesil++;
    co5300_te_kullan(true);
    lv_timer_resume(s_tmr);
    lv_timer_ready(s_tmr);
}

/* 2026-12-10 (25:74, Ayarlar > Battery karisik goruntu): kaydirma bittikten sonraki NAR_KOMP_BEKLE_MS penceresinde
 * ayni ekranda gorunum degisirse (Ayarlar alt sayfasi) LVGL cizimi kapali kaliyordu; kapaniste de yalniz ust bant
 * yenilendigi icin yeni sayfa panele hic gitmiyordu. Tam durdurma: kismi yenileme atlanir, tum ekran cizilir. */
static bool s_tam_iste = false;
void kompozitor_durdur_tam(void)
{
    if (s_kip == KIP_BOS) { s_hazir = false; return; }
    s_tam_iste = true;
    kompozitor_durdur();
}

void kompozitor_durdur(void)
{
    s_hazir = false;
    if (s_kip == KIP_BOS) { s_tam_iste = false; return; }
    co5300_push_rows_bekle(1000);   /* uçuştaki beklemesiz kare bitsin (kaynak bellek / LVGL dönüşü) */
    co5300_komp_buyuk_birak();      /* geçici 16 KB bantlar iç RAM'e geri */
    co5300_te_kullan(false);
    const kip_t eski = s_kip;
#if NAR_KOMP_KISMI_YENILEME
    if (s_tam_iste) s_devam_satir = KH;
    else if (eski == KIP_KAYDIRMA && s_yakalandi) s_devam_satir = s_ust > 0 ? s_ust : 2;
    else if (eski == KIP_YATAY && s_yakalandi) s_devam_satir = 2;
#endif
    s_tam_iste = false;
    s_kip  = KIP_BOS;
    s_yeni = NULL;
    s_kay  = NULL;
    s_sahne_ekran = NULL;
    s_yatay = NULL;
    if (s_tmr) lv_timer_pause(s_tmr);
    /* sahne: nesneler gerçek duruma (geçersiz kılma hâlâ kapalı → ucuz), sonra LVGL tam ekranı bir kez çizer */
    if (eski == KIP_SAHNE && s_sahne.bitti) {
        void (*b)(void*) = s_sahne.bitti;
        s_sahne.bitti = NULL;
        b(s_sahne.ctx);
    }
    lvgl_devam();
}

bool kompozitor_aktif(void) { return s_kip != KIP_BOS; }

static void perf_kare(uint32_t us, bool gecis)
{
    if (gecis) { s_pf.gecis_kare++; s_pf.gecis_us += us; if (us > s_pf.gecis_max_us) s_pf.gecis_max_us = us; }
    else       { s_pf.kay_kare++;   s_pf.kay_us   += us; if (us > s_pf.kay_max_us)   s_pf.kay_max_us   = us; }
}

// ─── geçiş ───────────────────────────────────────────────────────────────────

typedef struct { const uint8_t* a; int ax; const uint8_t* b; int bx;
                 const uint16_t* ab; int abb, ak;   /* 2026-12-08: giden ekranın buğusu (yarım çöz.), karışım 0..32, karartma 0..15 */
} yatay_t;
static void arka_bugu_kopya(uint8_t* __restrict d, const uint8_t* __restrict s, const uint16_t* __restrict bh, int x0,
                            int npx, int k, int b);
static bool s_gecis_bugu = false;   /* giden ekranın buğulu kopyası hazır */
static bool bugu_baslat(const uint16_t* src, uint16_t* dst, bool yarim = false, int karart = 0);
static bool bugu_adim(int64_t butce_us);
static bool bugu_suruyor(void);
static void bugu_dur(void);

static inline void parca(uint8_t* d, const uint8_t* srow, int o)
{
    const int x0 = o < 0 ? 0 : o;
    const int x1 = o + KW > KW ? KW : o + KW;
    if (x1 > x0) cevir_kopya(d + (size_t)x0 * 2, srow + (size_t)(x0 - o) * 2, x1 - x0);
}

static void yatay_satirlar(uint8_t* dst, int y, int n, void* ctx)
{
    const yatay_t* c = (const yatay_t*)ctx;
    for (int k = 0; k < n; k++) {
        uint8_t* d = dst + (size_t)k * SATIR_B;
        const size_t off = (size_t)(y + k) * SATIR_B;
        if (c->ab && (c->abb > 0 || c->ak > 0)) {
            /* 2026-12-08 kullanıcı: "yan geçişlerde buğulu olsa, cam gibi" — giden ekran kayarken buğulanır, kararır */
            const int o = c->ax, x0 = o < 0 ? 0 : o, x1 = o + KW > KW ? KW : o + KW;
            if (x1 > x0) arka_bugu_kopya(d + (size_t)x0 * 2, c->a + off + (size_t)(x0 - o) * 2,
                                         c->ab + (size_t)((y + k) >> 1) * ((KW + 1) / 2), x0 - o, x1 - x0, c->ak, c->abb);
        } else parca(d, c->a + off, c->ax);
        parca(d, c->b + off, c->bx);
    }
}

bool kompozitor_gecis_hazirla(lv_obj_t* eski, lv_obj_t* yeni, int yon)
{
    s_hazir = false;
    /* bekleme süresindeki kaydırma / menü sahnesi geçişi engellemesin (ikonuna dokunup uygulama açınca) */
    if (s_kip == KIP_SAHNE || s_kip == KIP_KAYDIRMA || s_kip == KIP_YATAY) kompozitor_durdur();
    if (!eski || !yeni || eski == yeni || s_kip != KIP_BOS) return false;
    if (!genel_kosul()) { s_pf.red++; return false; }
    lv_obj_update_layout(eski);
    lv_obj_update_layout(yeni);
    lv_area_t ae, ay;
    lv_obj_get_coords(eski, &ae);
    lv_obj_get_coords(yeni, &ay);
    if (lv_area_get_width(&ae) != KW || lv_area_get_height(&ae) != KH ||
        lv_area_get_width(&ay) != KW || lv_area_get_height(&ay) != KH) { s_pf.red++; return false; }
    s_alan_nesil++;
    const int64_t t0 = esp_timer_get_time();
    /* 2026-12-07: eski ekran panelin aynasından (çizim yok); ayna geçersizse eski yol */
    const uint8_t* ayna = co5300_ayna(true);
    if (ayna && lv_area_get_width(&ae) == KW) memcpy(s_alan, ayna, (size_t)KH * SATIR_B);
    else ciz(eski, &ae, s_alan);                             /* ekran kendi koordinatında: konumu ne olursa olsun */
    s_gecis_stil = 0;
    s_bulanik    = false;
    s_yeni_satir = KH;
    s_kapanis_arka = s_alan + (size_t)KH * SATIR_B;
#if NAR_KOMP_ZOOM && NAR_KOMP_ILERLEMELI
    if (yon >= 0) { s_yeni_satir = 0; s_onb_hedef = eski; }  /* açılış: yeni ekran karelerin arasında çizilir */
    else if (s_onb && s_onb_scr == yeni && s_onb_satir >= KH) s_kapanis_arka = s_onb;   /* kapanış: önbellekten */
    else
#endif
    ciz(yeni, &ay, s_alan + (size_t)KH * SATIR_B);
#if NAR_KOMP_ZOOM
    s_gecis_stil = yon >= 0 ? 1 : 2;
    /* kaynak dikdörtgen: menüdeki simge (launcher bildirir) ya da son dokunuş noktası; yoksa ekran ortası */
    if (s_zoom_kaynak_var) s_zoom_rect = s_zoom_kaynak;
    else {
        lv_point_t pt = {KW / 2, KH / 2};
        for (lv_indev_t* i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
            if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER) { lv_indev_get_point(i, &pt); break; }
        if (pt.x <= 0 && pt.y <= 0) { pt.x = KW / 2; pt.y = KH / 2; }
        s_zoom_rect = {pt.x - 48, pt.y - 48, pt.x + 47, pt.y + 47};
    }
    s_zoom_kaynak_var = false;
    if (s_gecis_stil == 1 && s_yeni_satir >= KH) {   /* açılış (ilerlemeli değilse): eski ekranın buğulu kopyası */
        const int64_t b0 = esp_timer_get_time();
        bulaniklastir((const uint16_t*)s_alan, (uint16_t*)(s_alan + (size_t)2 * KH * SATIR_B));
        s_bulanik = true;
        ESP_LOGI(TAG, "[perf] bugulama %lld us", (long long)(esp_timer_get_time() - b0));
    }
#endif
    s_pf.hazir_us += (uint32_t)(esp_timer_get_time() - t0);
    s_yon   = yon >= 0 ? 1 : -1;
    s_hazir = true;
    return true;
}

void kompozitor_gecis_baslat(lv_obj_t* yeni, uint32_t sure_ms)
{
    if (!s_hazir || !s_disp) return;
    s_hazir = false;
    if (s_disp->scr_to_load != yeni) return;                 /* LVGL yüklemeyi başlatmadı (anında yükleme vb.) */
    s_kip     = KIP_GECIS;
    s_yeni    = yeni;
    s_t0_us   = esp_timer_get_time();
    s_sure_ms = sure_ms ? sure_ms : 1;
    s_son_p   = 0;                                           /* p = 0: panelde zaten eski ekran var */
    s_gecis_bugu = false;
    if (s_gecis_stil == 0) (void)bugu_baslat((const uint16_t*)s_alan, (uint16_t*)(s_alan + (size_t)2 * KH * SATIR_B), true);
    s_pf.gecis++;
    lvgl_durdur();
    zamanlayici_calistir();
}

static void gecis_tik(int64_t now);
/* 2026-12-10 kullanici: "menulere tiklayinca giris yavas hissettiriyor". Ayarlar alt sayfa kaymasi LVGL'de iki tam
 * ekran gorunumu her karede ciziyordu (kare 30-70 ms, 180 ms'de 4-5 kare). Ayni ekran icindeki tam ekran gorunum
 * gecisi: eski goruntu panel aynasindan, yeni goruntu bir kez cizilir, kayma kompozitorde (ekran gecisiyle ayni yol).
 * Nesneler hemen son durumuna alinir (eski gizli, yeni x=0 ustte); dokunma testi dogru kalir. */
bool kompozitor_gorunum_gecis(lv_obj_t* eski, lv_obj_t* yeni, int yon, uint32_t sure_ms)
{
    if (s_kip == KIP_SAHNE || s_kip == KIP_KAYDIRMA || s_kip == KIP_YATAY || s_kip == KIP_GORUNUM) kompozitor_durdur_tam();
    if (!eski || !yeni || eski == yeni || s_kip != KIP_BOS) return false;
    if (!genel_kosul()) { s_pf.red++; return false; }
    if (s_disp->scr_to_load || s_disp->prev_scr) return false;
    lv_obj_t* scr = lv_obj_get_screen(yeni);
    if (scr != s_disp->act_scr || lv_obj_get_screen(eski) != scr) return false;
    const int64_t t0 = esp_timer_get_time();
    const lv_area_t tam = {0, 0, KW - 1, KH - 1};
    lv_obj_update_layout(scr);
    const uint8_t* ayna = co5300_ayna(true);
    if (ayna) memcpy(s_alan, ayna, (size_t)KH * SATIR_B);
    else ciz(scr, &tam, s_alan);
    lv_obj_add_flag(eski, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_x(eski, 0);
    lv_obj_set_x(yeni, 0);
    lv_obj_clear_flag(yeni, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(yeni);
    lv_obj_update_layout(scr);
    ciz(scr, &tam, s_alan + (size_t)KH * SATIR_B);
    s_pf.hazir_us += (uint32_t)(esp_timer_get_time() - t0);
    s_alan_nesil++;
    s_gecis_stil = 0;
    s_gecis_bugu = false;
    s_bulanik    = false;
    s_yon        = yon >= 0 ? 1 : -1;
    s_yeni       = NULL;
    s_kip        = KIP_GORUNUM;
    s_t0_us      = esp_timer_get_time();
    s_sure_ms    = sure_ms ? sure_ms : 1;
    s_son_p      = 0;
    s_pf.gecis++;
    lvgl_durdur();
    zamanlayici_calistir();
    return true;
}

static void gecis_tik(int64_t now)
{
    if (s_kip == KIP_GECIS && s_disp->scr_to_load != s_yeni) { kompozitor_durdur(); return; }   /* LVGL bitirdi / iptal: LVGL çizer */
    if (s_gecis_stil) { zoom_tik(now); return; }
    float t = (float)(now - s_t0_us) / (1000.0f * (float)s_sure_ms);
    if (t > 1.0f) t = 1.0f;
    const float u = 1.0f - t;
    const float e = 1.0f - u * u * u;                        /* ease-out (kübik) */
    int p = (int)(e * (float)KW + 0.5f) & ~1;                /* çift ofset: kopyalar 4 bayt hizalı */
    if (p > KW) p = KW;
    if (p == s_son_p) {                                      /* değişiklik yok: gönderme */
        if (s_kip == KIP_GORUNUM && p >= KW) kompozitor_durdur_tam();   /* son kare gitti: LVGL'e tam ekranla dön */
        return;
    }
    static yatay_t cc[2]; static int ci = 0;
    ci ^= 1;
    yatay_t& c = cc[ci];
    c.a = s_alan;
    c.b = s_alan + (size_t)KH * SATIR_B;
    if (s_yon > 0) { c.bx = KW - p; c.ax = -p; }             /* MOVE_LEFT: yeni sağdan girer, eski sola çıkar */
    else           { c.bx = p - KW; c.ax = p;  }             /* MOVE_RIGHT: yeni soldan girer, eski sağa çıkar */
    c.ab  = s_gecis_bugu ? (const uint16_t*)(s_alan + (size_t)2 * KH * SATIR_B) : NULL;
    c.abb = s_gecis_bugu ? (int)(32.0f * e + 0.5f) : 0;
    c.ak  = (int)(5.0f * e + 0.5f);                          /* giden ekran ~%30 kararır (derinlik) */
    const int64_t t0 = esp_timer_get_time();
    if (co5300_push_rows_async(yatay_satirlar, &c) != ESP_OK) { kompozitor_durdur(); return; }
    perf_kare((uint32_t)(esp_timer_get_time() - t0), true);
    s_son_p = p;
    /* kare gönderilirken UI boşta: giden ekranın buğusu (yarım çözünürlük) dilim dilim */
    if (!s_gecis_bugu && bugu_suruyor()) {
        if (bugu_adim(6000)) {
            s_gecis_bugu = true; bugu_dur();
            ESP_LOGI(TAG, "[perf] gecis bugusu hazir: gecisin %lld. ms'si", (long long)((esp_timer_get_time() - s_t0_us) / 1000));
        }
    }
}

// ─── kaydırma ────────────────────────────────────────────────────────────────

/* Kaydırma kutusunun çocuklarını ekran alanı 'a'ya çiz. Kutu kendi alanı dışını kırptığı için (ekran dışı satırlar
 * hiç çizilmezdi) çizim boyunca kutunun koordinatı geçici olarak bu alana genişletilir: kutunun kendisi saydam,
 * kenarlıksız, kaydırma çubuğu kapalı (kaydirma_uygun denetler), yani yalnız çocukların kırpma alanı değişir.
 * Çocuklar LVGL'in kendi yoluyla (refr_obj: gizli, opaklık, katman) çizilir. */
static void kutu_ici_ciz(const lv_area_t* a, uint8_t* buf)
{
    const lv_area_t eski = s_kay->coords;
    s_kay->coords.y1 = a->y1;
    s_kay->coords.y2 = a->y2;
    ciz(s_kay, a, buf);
    s_kay->coords = eski;
}

/* İçerik satırları [c0, c1) halkaya (sy: şu anki kaydırma, ekran y = içerik y - sy). Halka sınırında bölünür. */
static void halka_ciz(int32_t c0, int32_t c1, int32_t sy)
{
    if (c1 <= c0) return;
    const int64_t t0 = esp_timer_get_time();
    s_pf.cizim_satir += (uint32_t)(c1 - c0);
    uint8_t* taban = s_alan + (size_t)UST_AZAMI * SATIR_B;
    while (c0 < c1) {
        const int32_t i = mod_halka(c0);
        int32_t n = c1 - c0;
        if (n > HALKA - i) n = HALKA - i;
        lv_area_t a = {0, c0 - sy, KW - 1, c0 - sy + n - 1};
        kutu_ici_ciz(&a, taban + (size_t)i * SATIR_B);
        c0 += n;
    }
    s_pf.cizim_us += (uint32_t)(esp_timer_get_time() - t0);
}

/* Halka [a0, a1)'i kapsasın (a1 - a0 ≤ HALKA). Geçerli aralık bitişik kalır; taşan uç atılır. */
static void halka_kapsa(int32_t a0, int32_t a1, int32_t sy)
{
    if (a1 - a0 > HALKA) a1 = a0 + HALKA;
    if (s_hv1 <= s_hv0 || a1 <= s_hv0 || a0 >= s_hv1) {      /* boş ya da kopuk: baştan */
        halka_ciz(a0, a1, sy);
        s_hv0 = a0; s_hv1 = a1;
        return;
    }
    if (a0 < s_hv0) {
        halka_ciz(a0, s_hv0, sy);
        s_hv0 = a0;
        if (s_hv1 - s_hv0 > HALKA) s_hv1 = s_hv0 + HALKA;
    }
    if (a1 > s_hv1) {
        halka_ciz(s_hv1, a1, sy);
        s_hv1 = a1;
        if (s_hv1 - s_hv0 > HALKA) s_hv0 = s_hv1 - HALKA;
    }
}

typedef struct { int32_t sy; } dikey_t;

static void dikey_satirlar(uint8_t* dst, int y, int n, void* ctx)
{
    const int32_t sy = ((const dikey_t*)ctx)->sy;
    const uint8_t* ust   = s_alan;
    const uint8_t* taban = s_alan + (size_t)UST_AZAMI * SATIR_B;
    for (int k = 0; k < n; k++) {
        const int r = y + k;
        const uint8_t* src = r < s_ust ? ust + (size_t)r * SATIR_B
                                       : taban + (size_t)mod_halka(r + sy) * SATIR_B;
        cevir_kopya(dst + (size_t)k * SATIR_B, src, KW);
    }
}

/* Nesne ekranın içerik bölgesiyle (satır ust..KH-1) kesişiyor ve görünür mü. */
static bool icerige_biniyor(lv_obj_t* o, int32_t ust)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return false;
    lv_area_t a, b = {0, ust, KW - 1, KH - 1}, k;
    lv_obj_get_coords(o, &a);
    return lv_area_intersect(&k, &a, &b);
}

/* Önbellek ekrandaki görüntüyü doğru verebilir mi: kutu tam genişlik, saydam, yalnız dikey; altında opak siyah tam
 * ekran ebeveyn; içerik bölgesinin üstünde (z sırasında sonra gelen) görünür kardeş yok. */
/* 2026-12-07: hangi koşul tutmadı (red nedeni; günlüğe 1 satır) */
static int s_red_son = 0;
static bool red_neden(int n) { s_red_son = n; return false; }
static bool kaydirma_uygun(lv_obj_t* k, int32_t ust)
{
    if (!genel_kosul()) return red_neden(1);
    lv_display_t* d = s_disp;
    if (d->scr_to_load || d->prev_scr) return red_neden(2);          /* ekran geçişi sürüyor */
    lv_obj_t* scr = lv_obj_get_screen(k);
    if (scr != d->act_scr) return red_neden(3);
    lv_obj_update_layout(scr);
    if (lv_obj_get_scroll_dir(k) & LV_DIR_HOR) return red_neden(4);
    if (lv_obj_get_scrollbar_mode(k) != LV_SCROLLBAR_MODE_OFF) return red_neden(5);
    if (lv_obj_get_style_bg_opa(k, LV_PART_MAIN) != LV_OPA_TRANSP &&
        !(lv_obj_get_style_bg_opa(k, LV_PART_MAIN) == LV_OPA_COVER &&
          lv_color_to_u16(lv_obj_get_style_bg_color(k, LV_PART_MAIN)) == 0)) return red_neden(6);   /* saydam ya da opak siyah */
    if (lv_obj_get_style_border_width(k, LV_PART_MAIN) != 0) return red_neden(7);
    if (lv_obj_get_style_opa(k, LV_PART_MAIN) != LV_OPA_COVER) return red_neden(8);
    lv_area_t a;
    lv_obj_get_coords(k, &a);
    if (a.x1 != 0 || a.x2 != KW - 1 || a.y1 > ust || a.y2 < KH - 1) return red_neden(9);

    lv_obj_t* p = lv_obj_get_parent(k);
    if (!p) return red_neden(10);
    lv_obj_get_coords(p, &a);
    if (a.x1 > 0 || a.y1 > 0 || a.x2 < KW - 1 || a.y2 < KH - 1) return red_neden(11);
    if (lv_obj_get_style_bg_opa(p, LV_PART_MAIN) != LV_OPA_COVER) return red_neden(12);
    if (lv_color_to_u16(lv_obj_get_style_bg_color(p, LV_PART_MAIN)) != 0) return red_neden(13);   /* halka siyaha boyanır */
    if (lv_obj_get_style_opa(p, LV_PART_MAIN) != LV_OPA_COVER) return red_neden(14);
    /* kutunun altında (ebeveynde önce gelen) içerik bölgesine binen kardeş: önbellekte olmaz */
    const int32_t ki = lv_obj_get_index(k);
    for (int32_t i = 0; i < ki; i++)
        if (icerige_biniyor(lv_obj_get_child(p, i), ust)) return red_neden(15);
    /* kutudan ekrana kadar her düzeyde üstte kalan (sonra gelen) görünür kardeş içerik bölgesine binmesin */
    for (lv_obj_t* o = k; o && o != scr; o = lv_obj_get_parent(o)) {
        lv_obj_t* par = lv_obj_get_parent(o);
        if (!par) return red_neden(16);
        const uint32_t n  = lv_obj_get_child_count(par);
        for (uint32_t i = (uint32_t)lv_obj_get_index(o) + 1; i < n; i++)
            if (icerige_biniyor(lv_obj_get_child(par, i), ust)) {
                lv_area_t ca; lv_obj_get_coords(lv_obj_get_child(par, i), &ca);
                ESP_LOGI(TAG, "kaydirma red 17: ustteki kardes %ld,%ld-%ld,%ld (duzey ebeveyn cocuk %lu/%lu)",
                         (long)ca.x1, (long)ca.y1, (long)ca.x2, (long)ca.y2, (unsigned long)i, (unsigned long)n);
                return red_neden(17);
            }
    }
    return true;
}

/* Kaydırma hâlâ sürüyor mu: bir işaretçi bu kutuyu kaydırıyor (sürükleme ya da atalet) ya da kutuda kaydırma
 * animasyonu var (lv_obj_scroll_to ... LV_ANIM_ON). SCROLL_END kaçarsa (indev sıfırlama) güvenlik ağı. */
/* 2026-12-08 kullanıcı: menüde yön değiştirince (yukarı-aşağı) takılıyor — kaydırma bir an "bitti" sayılıp kompozitör
 * kapanıyor, LVGL tam ekranı ağır yoldan çiziyor, sonra yeniden yakalama. Artık hareket durunca hemen kapanmaz:
 * parmak ekrandayken ya da son hareketten sonra NAR_KOMP_BEKLE_MS boyunca açık kalır (değişiklik yoksa kare
 * gönderilmez, maliyet yok); yeni kaydırma aynı sahneden sürer. */
#ifndef NAR_KOMP_BEKLE_MS
#define NAR_KOMP_BEKLE_MS 450
#endif
static bool parmak_basili(void)
{
    for (lv_indev_t* i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER && lv_indev_get_state(i) == LV_INDEV_STATE_PRESSED) return true;
    return false;
}
/* true: kompozitörü kapat (hareket yok ve bekleme süresi doldu) */
static bool bekleme_bitti(bool suruyor)
{
    const int64_t now = esp_timer_get_time();
    if (suruyor || parmak_basili()) { s_son_hareket_us = now; return false; }
    if (!s_son_hareket_us) s_son_hareket_us = now;
    return now - s_son_hareket_us >= (int64_t)NAR_KOMP_BEKLE_MS * 1000;
}

static bool kaydirma_suruyor(void)
{
    for (lv_indev_t* i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if (lv_indev_get_scroll_obj(i) == s_kay) return true;
    return lv_anim_get(s_kay, NULL) != NULL;
}

static void kaydirma_tik(void)
{
    lv_display_t* d = s_disp;
    if (d->scr_to_load || lv_obj_get_screen(s_kay) != d->act_scr) { kompozitor_durdur(); return; }
    /* 2026-12-10: kutu (ya da bir atasi) gizlendiyse ya da ustune yeni gorunum geldiyse onbellek artik ekrani temsil
     * etmez: tam yenilemeyle kapat */
    for (lv_obj_t* o = s_kay; o; o = lv_obj_get_parent(o))
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) { kompozitor_durdur_tam(); return; }
    if (!kaydirma_suruyor()) {
        if (bekleme_bitti(false)) { kompozitor_durdur(); return; }
    } else s_bos_tik = 0;

    const int32_t sy = lv_obj_get_scroll_y(s_kay);
    if (!s_yakalandi) {
        /* ilk kare: sabit üst bant (ekranın kendisi, başlık kaydırılan içeriği örter) */
        const int64_t t0 = esp_timer_get_time();
        if (s_ust > 0) {
            lv_area_t a = {0, 0, KW - 1, s_ust - 1};
            ciz(lv_obj_get_screen(s_kay), &a, s_alan);
        }
        s_hv0 = s_hv1 = 0;
        s_yakalandi = true;
        s_pf.yakala_us += (uint32_t)(esp_timer_get_time() - t0);
    }
    /* görünür içerik (gerekirse eşzamanlı çizilir) */
    const int32_t n0 = asagi4(s_ust + sy), n1 = yukari4(KH + sy);
    halka_kapsa(n0, n1, sy);

    if (sy != s_son_sy) {
        static dikey_t dc[2]; static int di = 0;
        di ^= 1;
        dikey_t& c = dc[di]; c = dikey_t{ sy };
        const int64_t t0 = esp_timer_get_time();
        /* 2026-12-07 beklemesiz: uçuştaki kare halkanın [sy, sy+KH) satırlarını okur; önden çizim bu pencerenin dışını
         * yazar ve halka 1408 satır olduğu için aynı yuvaya denk gelmez */
        if (co5300_push_rows_async(dikey_satirlar, &c) != ESP_OK) { kompozitor_durdur(); return; }
        perf_kare((uint32_t)(esp_timer_get_time() - t0), false);
        const int32_t dy = s_son_sy == INT32_MIN ? 0 : sy - s_son_sy;
        if (dy) s_son_yon = dy > 0 ? 1 : -1;
        int32_t on = yukari4((dy < 0 ? -dy : dy) * 2);
        if (on < ON_AZ) on = ON_AZ;
        if (on > ON_COK) on = ON_COK;
        /* kaydırma yönünde önden çiz (halkanın yarısı kadar pay hedeflenir); sonraki karede hazır olsun */
        const int32_t pay = (HALKA - (n1 - n0)) / 2;
        /* istek boyu ≤ HALKA tutulur: görünür satırlar hiçbir zaman ezilmez */
        if (s_son_yon > 0 && s_hv1 - n1 < pay)
            halka_kapsa(n0, LV_MIN(s_hv1 + on, n0 + HALKA), sy);
        else if (s_son_yon < 0 && n0 - s_hv0 < pay)
            halka_kapsa(LV_MAX(s_hv0 - on, n1 - HALKA), n1, sy);
        s_son_sy = sy;
    }
}

static void kaydirma_olay_cb(lv_event_t* e)
{
    lv_obj_t* k = lv_event_get_current_target_obj(e);
    if (lv_event_get_target_obj(e) != k) return;              /* iç içe kaydırıcıdan kabarcıklanan olay */
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_SCROLL_BEGIN) {
        if (s_kip != KIP_BOS) return;
        const int32_t ust = (int32_t)(intptr_t)lv_event_get_user_data(e);
        if (!kaydirma_uygun(k, ust)) {
            s_pf.red++;
            lv_area_t a; lv_obj_get_coords(k, &a);
            ESP_LOGI(TAG, "kaydirma red: neden %d (kutu %ld,%ld-%ld,%ld ust %ld)", s_red_son, (long)a.x1, (long)a.y1,
                     (long)a.x2, (long)a.y2, (long)ust);
            return;
        }
        s_kip       = KIP_KAYDIRMA;
        s_kay       = k;
        s_ust       = ust;
        s_yakalandi = false;
        s_hv0 = s_hv1 = 0;
        s_son_sy    = INT32_MIN;
        s_son_yon   = 0;
        s_bos_tik   = 0;
        s_pf.kay++;
        /* basılı görünüm: LVGL kaydırma başlarken PRESSED durumunu SCROLL_BEGIN'den ÖNCE kaldırır; yakalama ilk
         * karede (aynı lv_timer_handler turu) yapıldığı için satır basılmamış hâliyle çizilir. */
        lvgl_durdur();
        zamanlayici_calistir();
    } else if (code == LV_EVENT_DELETE) {
        if (s_kip == KIP_KAYDIRMA && s_kay == k) kompozitor_durdur();
    }
    /* 2026-12-08: SCROLL_END'de kapatılmaz — parmak kalkınca LVGL kendi atılmasını bitirip END yollar, ama süzülme
     * (ui_service, lv_anim) sürer; kapanınca süzülme LVGL'de 40 ms karelerle çiziliyordu ("akış gibi değil").
     * Kapanış kaydirma_tik'te: hareket / animasyon yoksa NAR_KOMP_BEKLE_MS sonra. */
}

void kompozitor_kaydirma_bagla(lv_obj_t* kaydirma, int32_t sabit_ust_px)
{
    if (!kaydirma || sabit_ust_px < 0 || sabit_ust_px > UST_AZAMI) return;
    if (lv_obj_has_flag(kaydirma, LV_OBJ_FLAG_USER_1)) return;   /* zaten bağlı */
    lv_obj_add_flag(kaydirma, LV_OBJ_FLAG_USER_1);
    sabit_ust_px = (sabit_ust_px + 1) & ~1;
    void* ud = (void*)(intptr_t)sabit_ust_px;
    lv_obj_add_event_cb(kaydirma, kaydirma_olay_cb, LV_EVENT_SCROLL_BEGIN, ud);
    lv_obj_add_event_cb(kaydirma, kaydirma_olay_cb, LV_EVENT_SCROLL_END, ud);
    lv_obj_add_event_cb(kaydirma, kaydirma_olay_cb, LV_EVENT_DELETE, ud);
}

// ─── sahne (menü kaydırması) ─────────────────────────────────────────────────

/* npx piksel: siyaha solma (renk ölçeği o/255) + bayt çevirme. Yalnız solan öğede (basılı simge, liste adı). */
static void solgun_kopya(uint8_t* __restrict d, const uint8_t* __restrict s, int npx, uint32_t o)
{
    const uint16_t* s16 = (const uint16_t*)s;
    uint16_t*       d16 = (uint16_t*)d;
    for (int i = 0; i < npx; i++) {
        const uint32_t v = s16[i];
        if (!v) { d16[i] = 0; continue; }
        const uint32_t r = ((((v >> 11) & 0x1F) * o + 128) * 257) >> 16;
        const uint32_t g = ((((v >> 5) & 0x3F) * o + 128) * 257) >> 16;
        const uint32_t b = (((v & 0x1F) * o + 128) * 257) >> 16;
        const uint32_t w = (r << 11) | (g << 5) | b;
        d16[i] = (uint16_t)((w << 8) | (w >> 8));
    }
}

/* 2026-12-07 seçici: lv_color_16_16_mix'in (lv_color.c) aynısı — kenarlık karışımı birebir olsun. */
static inline uint16_t lv_karisim16(uint16_t c1, uint16_t c2, uint32_t mix)
{
    if (mix >= 255) return c1;
    if (mix == 0) return c2;
    if (c1 == c2) return c1;
    mix = (mix + 4) >> 3;
    const uint32_t bg = (uint32_t)(c2 | ((uint32_t)c2 << 16)) & 0x7E0F81Fu;
    const uint32_t fg = (uint32_t)(c1 | ((uint32_t)c1 << 16)) & 0x7E0F81Fu;
    const uint32_t r  = ((((fg - bg) * mix) >> 5) + bg) & 0x7E0F81Fu;
    return (uint16_t)((r >> 16) | r);
}

/* Siyah zemine LVGL görüntü karışımı (lv_color_16_16_mix(kaynak, 0, opa)): kanal başına (k x m) >> 5,
 * m = (opa + 4) >> 3. İki piksel bir 32 bit sözcükte, kanallar birbirine taşmadan (B 0..9 / 16..25,
 * G 5..15 / 21..31, R ayrı kaydırmayla) çarpılır; sonuç tek piksel formülüyle bit bit aynı. Bayt çevirme dahil. */
static inline uint32_t karart2(uint32_t p, uint32_t m)
{
    if (!p) return 0;
    const uint32_t b = (((p & 0x001F001Fu) * m) >> 5) & 0x001F001Fu;
    const uint32_t g = (((p & 0x07E007E0u) * m) >> 5) & 0x07E007E0u;
    const uint32_t r = (((((p >> 11) & 0x001F001Fu) * m) >> 5) & 0x001F001Fu) << 11;
    const uint32_t o = r | g | b;
    return ((o & 0x00FF00FFu) << 8) | ((o >> 8) & 0x00FF00FFu);
}
static inline uint16_t karart1(uint16_t v, uint32_t m)
{
    if (!v) return 0;
    const uint32_t f = ((uint32_t)v | ((uint32_t)v << 16)) & 0x7E0F81Fu;
    const uint32_t r = ((f * m) >> 5) & 0x7E0F81Fu;
    const uint16_t w = (uint16_t)((r >> 16) | r);
    return (uint16_t)((w << 8) | (w >> 8));
}
static void lv_karart_kopya(uint8_t* __restrict d, const uint8_t* __restrict s, int npx, uint32_t opa)
{
    if (opa >= LV_OPA_MAX) { cevir_kopya(d, s, npx); return; }   /* LVGL: opa ≥ LV_OPA_MAX düz kopya */
    const uint32_t m = (opa + 4) >> 3;
    const uint16_t* s16 = (const uint16_t*)s;
    uint16_t*       d16 = (uint16_t*)d;
    int i = 0;
    if (npx > 0 && (((uintptr_t)d16) & 2)) { d16[0] = karart1(s16[0], m); i = 1; }
    uint32_t* d32 = (uint32_t*)(d16 + i);                          /* hedef artık 4 bayt hizalı */
    if ((((uintptr_t)(s16 + i)) & 3) == 0) {
        const uint32_t* s32 = (const uint32_t*)(s16 + i);
        for (; i + 2 <= npx; i += 2) *d32++ = karart2(*s32++, m);
    } else {                                                       /* kaynak 2 bayt kaymış: iki 16 bit okuma */
        for (; i + 2 <= npx; i += 2) *d32++ = karart2((uint32_t)s16[i] | ((uint32_t)s16[i + 1] << 16), m);
    }
    if (i < npx) d16[i] = karart1(s16[i], m);
}

// ─── büyüyerek açılış / küçülerek kapanış (2026-12-08) ─────────────────────────
void kompozitor_gecis_kaynak(const lv_area_t* a)
{
    if (!a) { s_zoom_kaynak_var = false; return; }
    s_zoom_kaynak = *a;
    s_zoom_kaynak_var = true;
}
uint32_t kompozitor_gecis_ms(void)
{
    return s_gecis_stil == 1 ? ZOOM_AC_MS : s_gecis_stil == 2 ? ZOOM_KAPA_MS : NAR_KOMP_GECIS_MS;
}

/* Buğulama: 8x küçült (8x8 ortalama, 52 x 63 — önbelleğe sığar), iki kez 5'li kutu bulanıklığı (≈ 16 px yarıçaplı
 * Gauss, Apple'ın arka plan buğusuna yakın), doğrusal büyütmeyle tam çözünürlüğe. Bir kez, geçiş hazırlığında.
 * 2026-12-08: 4x sürüm 120 ms sürdü (PSRAM'deki küçük düzlemlerde sütun geçişi önbellek kaçırıyordu). */
#define BF  8
#define BBW ((KW + BF - 1) / BF)
#define BBH ((KH + BF - 1) / BF)
static void kutu_bulanik(uint16_t* p, int adim_x, int adim_y, int n_hat, int uzunluk)
{
    static uint16_t tmp[(BBH > BBW ? BBH : BBW) + 4];
    for (int hat = 0; hat < n_hat; hat++) {
        uint16_t* q = p + (size_t)hat * adim_y;
        tmp[0] = tmp[1] = q[0];
        for (int i = 0; i < uzunluk; i++) tmp[i + 2] = q[(size_t)i * adim_x];
        tmp[uzunluk + 2] = tmp[uzunluk + 3] = tmp[uzunluk + 1];
        int s = tmp[0] + tmp[1] + tmp[2] + tmp[3] + tmp[4];
        for (int i = 0; i < uzunluk; i++) {
            q[(size_t)i * adim_x] = (uint16_t)((s * 13107) >> 16);   /* /5 */
            s += tmp[i + 5 < uzunluk + 4 ? i + 5 : uzunluk + 3] - tmp[i];
        }
    }
}
/* Parça parça çalışan buğulama işi (2026-12-08): perde açılırken kareler arasında ~3 ms'lik dilimlerle; geçişte
 * tek seferde. Aşamalar: 1 küçültme (8 satırlık şeritler), 2 kutu bulanıklığı, 3 büyütme (satır dilimleri). */
typedef struct {
    const uint16_t* src; uint16_t* dst;
    uint16_t *R, *G, *B;
    int faz, satir;
    bool yarim;          /* 2026-12-08: sonuç yarım çözünürlükte (205 x 251; perde arka planı, okuma 1/4) */
    int  karart;         /* sonuca önceden uygulanan karartma (0..15; perdenin tam açık karartması) */
} bugu_is_t;
static bugu_is_t s_bugu = {};
static void bugu_iptal(void)
{
    if (s_bugu.R) heap_caps_free(s_bugu.R);
    s_bugu = {};
}
#define BHW ((KW + 1) / 2)
#define BHH ((KH + 1) / 2)
static bool bugu_baslat(const uint16_t* src, uint16_t* dst, bool yarim, int karart)
{
    bugu_iptal();
    /* 3 x 6,4 KB geçici PSRAM (iç RAM'de yer yok; ~20 KB veri önbelleğine sığar) */
    s_bugu.R = (uint16_t*)heap_caps_malloc((size_t)BBW * BBH * 3 * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_bugu.R) return false;
    s_bugu.G = s_bugu.R + (size_t)BBW * BBH;
    s_bugu.B = s_bugu.G + (size_t)BBW * BBH;
    s_bugu.src = src; s_bugu.dst = dst; s_bugu.faz = 1; s_bugu.satir = 0; s_bugu.yarim = yarim; s_bugu.karart = karart;
    return true;
}
static void bugu_kucult_serit(int by)
{
    uint16_t *R = s_bugu.R, *G = s_bugu.G, *B = s_bugu.B;
    static uint32_t sr[BBW], sg[BBW], sb[BBW];
    memset(sr, 0, sizeof sr); memset(sg, 0, sizeof sg); memset(sb, 0, sizeof sb);
    /* 2026-12-08: blok başına 4 satır x 4 sütun örnek (her ikinci piksel): okuma ve hesap ~4 kat az; sonraki kutu
     * bulanıklığı örnekleme kaybını örter (yan geçişte buğu 150-170. ms'de hazır oluyordu → geç) */
    int ny = 0;
    for (int j = 1; j < BF; j += 2) {
        const int y = by * BF + j;
        if (y >= KH) break;
        ny++;
        const uint16_t* row = s_bugu.src + (size_t)y * KW;
        for (int x = 1; x < KW; x += 2) {
            const uint16_t v = row[x];
            const int bx = x >> 3;
            sr[bx] += v >> 11; sg[bx] += (v >> 5) & 63; sb[bx] += v & 31;
        }
    }
    if (!ny) {   /* son blok satırı tek örnek satırından kısa: bir üst satır */
        const uint16_t* row = s_bugu.src + (size_t)(KH - 1) * KW;
        for (int x = 1; x < KW; x += 2) { const uint16_t v = row[x]; const int bx = x >> 3;
            sr[bx] += v >> 11; sg[bx] += (v >> 5) & 63; sb[bx] += v & 31; }
        ny = 1;
    }
    for (int bx = 0; bx < BBW; bx++) {
        const int nx = (bx == BBW - 1) ? (KW - bx * BF) / 2 : BF / 2;
        const uint32_t n = (uint32_t)((nx ? nx : 1) * ny);
        const size_t o = (size_t)by * BBW + bx;
        R[o] = (uint16_t)((sr[bx] << 4) / n); G[o] = (uint16_t)((sg[bx] << 4) / n); B[o] = (uint16_t)((sb[bx] << 4) / n);
    }
}
static void bugu_buyut_satir(int y)
{
    /* F: çıkış pikseli başına küçük görüntü oranı (tam çözünürlük 8, yarım 4). Örnek merkezleri F*i + (F-1)/2. */
    const int F  = s_bugu.yarim ? BF / 2 : BF;
    const int SH = s_bugu.yarim ? 3 : 4;          /* log2(2F) */
    const int OW = s_bugu.yarim ? BHW : KW;
    uint16_t *R = s_bugu.R, *G = s_bugu.G, *B = s_bugu.B;
    static int32_t tr[BBW + 1], tg[BBW + 1], tb[BBW + 1];
    int f = (y * 2 - (F - 1)) * (128 / F);
    if (f < 0) f = 0;
    int j0 = f >> 8; int w = f & 255;
    if (j0 >= BBH - 1) { j0 = BBH - 1; w = 0; }
    const int j1 = j0 + (w ? 1 : 0);
    const uint16_t *r0 = R + (size_t)j0 * BBW, *r1 = R + (size_t)j1 * BBW;
    const uint16_t *g0 = G + (size_t)j0 * BBW, *g1 = G + (size_t)j1 * BBW;
    const uint16_t *b0 = B + (size_t)j0 * BBW, *b1 = B + (size_t)j1 * BBW;
    for (int i = 0; i < BBW; i++) {          /* ölçek 2^4 x 2^8 = 2^12 */
        tr[i] = r0[i] * (256 - w) + r1[i] * w;
        tg[i] = g0[i] * (256 - w) + g1[i] * w;
        tb[i] = b0[i] * (256 - w) + b1[i] * w;
    }
    tr[BBW] = tr[BBW - 1]; tg[BBW] = tg[BBW - 1]; tb[BBW] = tb[BBW - 1];
    uint16_t* o = s_bugu.dst + (size_t)y * OW;
#define BL_PAK(r, g, b) (uint16_t)((((r) >> 12 > 31 ? 31 : (r) >> 12) << 11) | (((g) >> 12 > 63 ? 63 : (g) >> 12) << 5) | ((b) >> 12 > 31 ? 31 : (b) >> 12))
    const uint16_t ilk = BL_PAK(tr[0], tg[0], tb[0]);
    int x = 0;
    for (; x < F / 2; x++) o[x] = ilk;
    for (int i = 0; i < BBW && x < OW; i++) {
        int32_t ar = tr[i] << SH, ag = tg[i] << SH, ab = tb[i] << SH;
        const int32_t dr = tr[i + 1] - tr[i], dg = tg[i + 1] - tg[i], db = tb[i + 1] - tb[i];
        ar += dr; ag += dg; ab += db;
        for (int k = 0; k < F && x < OW; k++, x++) {
            o[x] = BL_PAK(ar >> SH, ag >> SH, ab >> SH);
            ar += 2 * dr; ag += 2 * dg; ab += 2 * db;
        }
    }
#undef BL_PAK
    if (s_bugu.karart) for (int i = 0; i < OW; i++) o[i] = (uint16_t)karart32(o[i], s_bugu.karart);
}
/* bütçe (us) dolana dek ilerle; true: bitti (sonuç dst'de) */
static bool bugu_adim(int64_t butce_us)
{
    if (s_bugu.faz == 0) return false;
    if (s_bugu.faz == 4) return true;
    const int64_t bit = esp_timer_get_time() + butce_us;
    while (esp_timer_get_time() < bit) {
        if (s_bugu.faz == 1) {
            bugu_kucult_serit(s_bugu.satir++);
            if (s_bugu.satir >= BBH) { s_bugu.faz = 2; s_bugu.satir = 0; }
        } else if (s_bugu.faz == 2) {
            for (int g = 0; g < 2; g++) {
                uint16_t* ch[3] = {s_bugu.R, s_bugu.G, s_bugu.B};
                for (int c = 0; c < 3; c++) {
                    kutu_bulanik(ch[c], 1, BBW, BBH, BBW);    /* satırlar */
                    kutu_bulanik(ch[c], BBW, 1, BBW, BBH);    /* sütunlar */
                }
            }
            s_bugu.faz = 3; s_bugu.satir = 0;
        } else if (s_bugu.faz == 3) {
            const int OH = s_bugu.yarim ? BHH : KH;
            for (int k = 0; k < 8 && s_bugu.satir < OH; k++) bugu_buyut_satir(s_bugu.satir++);
            if (s_bugu.satir >= OH) {
                heap_caps_free(s_bugu.R); s_bugu.R = s_bugu.G = s_bugu.B = NULL;
                s_bugu.faz = 4;
                return true;
            }
        }
    }
    return false;
}
static bool bugu_suruyor(void) { return s_bugu.faz != 0; }
static void bugu_dur(void) { s_bugu.faz = 0; }
static void bulaniklastir(const uint16_t* src, uint16_t* dst)
{
    if (!bugu_baslat(src, dst)) { memcpy(dst, src, (size_t)KH * SATIR_B); return; }
    while (!bugu_adim(1000000)) {}
    s_bugu.faz = 0;
}

typedef struct {
    const uint8_t* bg;   uint32_t bg_opa;     /* arka plan ve parlaklığı (255 = olduğu gibi) */
    const uint8_t* fg;   uint32_t fg_m;       /* ön görüntü ve parlaklığı (0..32; 0 = çizilmez) */
    int rx, ry, rw, rh;                       /* ön görüntünün ekrandaki dikdörtgeni */
    int vx0, vx1;                             /* görünür sütunlar [vx0, vx1) */
    const uint16_t* xt;                       /* görünür sütun -> kaynak sütun */
    int sy0, sh;                              /* ön görüntünün kaynak satır aralığı (simge kırpması ya da tam ekran) */
} zoom_t;

static void zoom_satirlar(uint8_t* dst, int y, int n, void* ctx)
{
    const zoom_t* c = (const zoom_t*)ctx;
    for (int k = 0; k < n; k++) {
        const int Y = y + k;
        uint8_t* d = dst + (size_t)k * SATIR_B;
        const uint8_t* b = c->bg + (size_t)Y * SATIR_B;
        const bool on = c->fg_m && Y >= c->ry && Y < c->ry + c->rh && c->vx1 > c->vx0;
        if (!on) { lv_karart_kopya(d, b, KW, c->bg_opa); continue; }
        if (c->vx0 > 0)  lv_karart_kopya(d, b, c->vx0, c->bg_opa);
        if (c->vx1 < KW) lv_karart_kopya(d + (size_t)c->vx1 * 2, b + (size_t)c->vx1 * 2, KW - c->vx1, c->bg_opa);
        int sy = c->sy0 + (int)(((int64_t)(Y - c->ry) * c->sh) / c->rh);
        if (sy >= KH) sy = KH - 1;
        const uint16_t* s = (const uint16_t*)(c->fg + (size_t)sy * SATIR_B);
        uint16_t* d16 = (uint16_t*)d + c->vx0;
        const int nn = c->vx1 - c->vx0;
        if (c->fg_m >= 32) for (int i = 0; i < nn; i++) { const uint16_t v = s[c->xt[i]]; d16[i] = (uint16_t)((v << 8) | (v >> 8)); }
        else               for (int i = 0; i < nn; i++) d16[i] = karart1(s[c->xt[i]], c->fg_m);
    }
}

static void onb_sil_cb(lv_event_t* e)
{
    if (lv_event_get_target_obj(e) == s_onb_scr) { s_onb_scr = NULL; s_onb_satir = 0; }
    if (lv_event_get_target_obj(e) == s_onb_hedef) s_onb_hedef = NULL;
}
/* açılışın eski ekranını (s_alan ilk ekran) önbelleğe kopyala; dilim dilim (bütçe bitene dek) */
static void onb_ilerle(int64_t bit)
{
    if (!s_onb_hedef) return;
    if (!s_onb) {
        if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < (size_t)KH * SATIR_B + 1536 * 1024) { s_onb_hedef = NULL; return; }
        s_onb = (uint8_t*)heap_caps_aligned_alloc(16, (size_t)KH * SATIR_B, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_onb) { s_onb_hedef = NULL; return; }
    }
    if (s_onb_scr != s_onb_hedef) {
        if (s_onb_scr) lv_obj_remove_event_cb(s_onb_scr, onb_sil_cb);
        s_onb_scr = s_onb_hedef; s_onb_satir = 0;
        lv_obj_add_event_cb(s_onb_scr, onb_sil_cb, LV_EVENT_DELETE, NULL);
    }
    while (s_onb_satir < KH && esp_timer_get_time() < bit) {
        const int n = KH - s_onb_satir < 64 ? KH - s_onb_satir : 64;
        memcpy(s_onb + (size_t)s_onb_satir * SATIR_B, s_alan + (size_t)s_onb_satir * SATIR_B, (size_t)n * SATIR_B);
        s_onb_satir += n;
    }
    if (s_onb_satir >= KH) s_onb_hedef = NULL;
}

/* Kare gönderilirken (ekran_tx) UI boşta: yeni ekranın şeritleri, sonra buğu (bütçe ~7 ms). son: kalan hepsi. */
static void zoom_ilerle(bool son)
{
    if (s_gecis_stil != 1) return;
    const int64_t bit = esp_timer_get_time() + (son ? 1000000 : 7000);
    if (s_yeni_satir >= KH && s_bulanik && !s_onb_hedef) return;
    while (s_yeni_satir < KH && esp_timer_get_time() < bit) {
        lv_area_t ay; lv_obj_get_coords(s_yeni, &ay);   /* LVGL'in yükleme animasyonu ekranı kaydırıyor olabilir */
        const int n = KH - s_yeni_satir < 48 ? KH - s_yeni_satir : 48;
        const lv_area_t a = {ay.x1, ay.y1 + s_yeni_satir, ay.x1 + KW - 1, ay.y1 + s_yeni_satir + n - 1};
        ciz(s_yeni, &a, s_alan + (size_t)(KH + s_yeni_satir) * SATIR_B);
        s_yeni_satir += n;
    }
    if (s_yeni_satir < KH || son) return;              /* son karede yalnız uygulamanın kendisi; buğu/önbellek değil */
    onb_ilerle(bit);                                      /* önce geri dönüş önbelleği (~8 ms), sonra buğu */
    if (s_onb_hedef || s_bulanik) return;
    if (s_bugu.faz == 0 && !bugu_baslat((const uint16_t*)s_alan, (uint16_t*)(s_alan + (size_t)2 * KH * SATIR_B))) {
        s_bulanik = false; return;
    }
    if (bugu_adim(bit - esp_timer_get_time() > 0 ? bit - esp_timer_get_time() : 0)) { s_bulanik = true; s_bugu.faz = 0; }
}

static void zoom_tik(int64_t now)
{
    if (s_disp->scr_to_load != s_yeni) { kompozitor_durdur(); return; }
    float t = (float)(now - s_t0_us) / (1000.0f * (float)s_sure_ms);
    if (t > 1.0f) t = 1.0f;
    if (t >= 1.0f && s_yeni_satir < KH) zoom_ilerle(true);  /* son kare uygulamanın kendisi olmalı */
    const float u = 1.0f - t;
    const float e = 1.0f - u * u * u * u;                     /* ease-out (dördüncü derece): hızlı başlar, yumuşak oturur */
    const int p = (int)(e * 4096.0f);
    if (p == s_son_p) return;
    static zoom_t   cc[2];
    static uint16_t xt[2][KW];
    static int ci = 0;
    ci ^= 1;
    zoom_t& c = cc[ci];
    const uint8_t* eski = s_alan;
    const uint8_t* yeni = s_alan + (size_t)KH * SATIR_B;
    /* simge dikdörtgeni → ekran oranında başlangıç/bitiş dikdörtgeni (merkez simgede) */
    const int scx = (s_zoom_rect.x1 + s_zoom_rect.x2) / 2, scy = (s_zoom_rect.y1 + s_zoom_rect.y2) / 2;
    int sw = lv_area_get_width(&s_zoom_rect); if (sw < 60) sw = 60; if (sw > KW) sw = KW;
    const int sh = sw * KH / KW;
    float g;                                                   /* ön görüntünün boyu: 0 = simge, 1 = tam ekran */
    /* ön görüntünün kaynağı: tam ekran; ilerlemeli açılışta yeni ekran hazır olana dek menüdeki simge (eski ekrandan,
     * uygulama oranında ortadan kırpılır) */
    int sx0 = 0, sw0 = KW; c.sy0 = 0; c.sh = KH;
    const bool simge = s_gecis_stil == 1 && s_yeni_satir < KH;
    if (simge) {
        int d = lv_area_get_height(&s_zoom_rect); if (lv_area_get_width(&s_zoom_rect) < d) d = lv_area_get_width(&s_zoom_rect);
        if (d < 8) d = 8;
        int kw = d * KW / KH; if (kw < 2) kw = 2;
        const int cx = (s_zoom_rect.x1 + s_zoom_rect.x2) / 2, cy = (s_zoom_rect.y1 + s_zoom_rect.y2) / 2;
        sx0 = cx - kw / 2; c.sy0 = cy - d / 2; sw0 = kw; c.sh = d;
        if (sx0 < 0) sx0 = 0;
        if (sx0 + sw0 > KW) sx0 = KW - sw0;
        if (c.sy0 < 0) c.sy0 = 0;
        if (c.sy0 + c.sh > KH) c.sy0 = KH - c.sh;
    }
    if (s_gecis_stil == 1) {
        g = e;
        c.bg = s_bulanik ? s_alan + (size_t)2 * KH * SATIR_B : eski;
        c.bg_opa = (uint32_t)(255.0f * (1.0f - 0.55f * e));    /* arka plan buğulu, yarıya kadar kararır */
        float m = 0.30f + 1.2f * e; if (m > 1.0f) m = 1.0f;   /* Samsung: uygulama solgun başlar, çabuk netleşir */
        c.fg = simge ? eski : yeni; c.fg_m = (uint32_t)(32.0f * m + 0.5f);
        if (simge) c.fg_m = 32;                                /* simge kendi parlaklığında büyür */
    } else {
        g = 1.0f - 0.62f * e;                                  /* uygulama %38'e küçülür */
        c.bg = s_kapanis_arka ? s_kapanis_arka : yeni;
        c.bg_opa = (uint32_t)(255.0f * (0.45f + 0.55f * e));   /* gidilen ekran karanlıktan aydınlanır */
        float m = 1.0f - e / 0.8f; if (m < 0.0f) m = 0.0f;    /* uygulama küçülürken söner */
        c.fg = eski; c.fg_m = (uint32_t)(32.0f * m + 0.5f);
        if (t >= 1.0f) c.fg_m = 0;
    }
    if (t >= 1.0f && s_gecis_stil == 1) { c.bg_opa = 0; c.fg_m = 32; g = 1.0f; }
    /* dikdörtgen: başlangıç (simge merkezli sw x sh) ile tam ekran arası */
    const float bx = (float)(scx - sw / 2), by = (float)(scy - sh / 2);
    const float tcx = s_gecis_stil == 1 ? 0.0f : (float)(KW / 2 - (int)(KW * g) / 2);
    const float tcy = s_gecis_stil == 1 ? 0.0f : (float)(KH / 2 - (int)(KH * g) / 2);
    if (s_gecis_stil == 1) {
        c.rx = (int)(bx + (0.0f - bx) * g);
        c.ry = (int)(by + (0.0f - by) * g);
        c.rw = (int)((float)sw + (float)(KW - sw) * g);
    } else {
        c.rx = (int)tcx; c.ry = (int)tcy; c.rw = (int)(KW * g);
    }
    c.rw &= ~1; if (c.rw < 2) c.rw = 2;
    c.rh = c.rw * KH / KW; if (c.rh < 2) c.rh = 2;
    if (g >= 0.999f) { c.rx = 0; c.ry = 0; c.rw = KW; c.rh = KH; }
    c.rx &= ~1;
    c.vx0 = c.rx < 0 ? 0 : c.rx;
    c.vx1 = c.rx + c.rw > KW ? KW : c.rx + c.rw;
    for (int x = c.vx0; x < c.vx1; x++) {
        int sx = sx0 + (int)(((int64_t)(x - c.rx) * sw0) / c.rw);
        xt[ci][x - c.vx0] = (uint16_t)(sx >= KW ? KW - 1 : sx);
    }
    c.xt = xt[ci];
    const int64_t t0 = esp_timer_get_time();
    if (co5300_push_rows_async(zoom_satirlar, &c) != ESP_OK) { kompozitor_durdur(); return; }
    perf_kare((uint32_t)(esp_timer_get_time() - t0), true);
    s_son_p = p;
    zoom_ilerle(t >= 1.0f);
}

/* Altındakiyle LVGL görüntü karışımı (lv_color_16_16_mix(kaynak, alt, opa)); alt siyahsa karart1 ile aynı. d bant satırı
 * (panel bayt sırası), alt = d'deki o anki değer. Siyah alt çiftlerde iki piksel birden. */
static inline uint16_t karisim1(uint16_t src, uint16_t d_sw, uint32_t m)
{
    if (!d_sw) return karart1(src, m);
    const uint16_t alt = (uint16_t)((d_sw << 8) | (d_sw >> 8));
    if (src == alt) return d_sw;
    const uint32_t bg = ((uint32_t)alt | ((uint32_t)alt << 16)) & 0x7E0F81Fu;
    const uint32_t fg = ((uint32_t)src | ((uint32_t)src << 16)) & 0x7E0F81Fu;
    const uint32_t r  = ((((fg - bg) * m) >> 5) + bg) & 0x7E0F81Fu;
    const uint16_t w  = (uint16_t)((r >> 16) | r);
    return (uint16_t)((w << 8) | (w >> 8));
}
static void lv_karisim_kopya(uint8_t* __restrict d, const uint8_t* __restrict s, int npx, uint32_t opa)
{
    if (opa >= LV_OPA_MAX) { cevir_kopya(d, s, npx); return; }
    const uint32_t m = (opa + 4) >> 3;
    const uint16_t* s16 = (const uint16_t*)s;
    uint16_t*       d16 = (uint16_t*)d;
    int i = 0;
    if (npx > 0 && (((uintptr_t)d16) & 2)) { d16[0] = karisim1(s16[0], d16[0], m); i = 1; }
    const bool s_hizali = (((uintptr_t)(s16 + i)) & 3) == 0;
    for (; i + 2 <= npx; i += 2) {
        uint32_t* dw = (uint32_t*)(d16 + i);
        const uint32_t sw = s_hizali ? *(const uint32_t*)(s16 + i)
                                     : ((uint32_t)s16[i] | ((uint32_t)s16[i + 1] << 16));
        if (!*dw) { *dw = karart2(sw, m); continue; }
        d16[i]     = karisim1((uint16_t)sw, d16[i], m);
        d16[i + 1] = karisim1((uint16_t)(sw >> 16), d16[i + 1], m);
    }
    if (i < npx) d16[i] = karisim1(s16[i], d16[i], m);
}

/* 2026-12-08: ölçekli görüntü satırı (KOMP_SPR_OLCEK). Kaynak RGB565 (LVGL yerel sırası), kanallar 0x07E0F81F
 * açılımında 5 bit ağırlıkla karışır (kanallar birbirine taşmaz); sonuç panel bayt sırasında. Kaynak satır aralığı
 * (sp) dışı siyah sayılır. [X0, X1) ekran sütunları kırpılmış hâlde gelir. */
static inline uint32_t ac565(uint16_t c) { return ((uint32_t)c | ((uint32_t)c << 16)) & 0x07E0F81Fu; }
static void olcek_satir(uint8_t* d, const kompozitor_sprite_t* o, int sat, int X0, int X1)
{
    const int SW = o->kw, SH = o->kh, DW = o->w, DH = o->h;
    if (SW < 2 || SH < 2 || DW < 1 || DH < 1) return;
    /* kaynak y (8 bit kesirli, piksel merkezleri eşlenir) */
    int fy = (int)(((2 * sat + 1) * SH * 128) / DH) - 128;
    if (fy < 0) fy = 0;
    if (fy > (SH - 1) * 256) fy = (SH - 1) * 256;
    int y0 = fy >> 8, y1 = y0 + 1; if (y1 >= SH) y1 = SH - 1;
    const uint32_t wy = (uint32_t)((fy & 255) >> 3);           /* 0..31 */
    const uint16_t* r0 = o->px + (size_t)y0 * SW;
    const uint16_t* r1 = o->px + (size_t)y1 * SW;
    int s0a = 0, s0b = SW, s1a = 0, s1b = SW;
    if (o->sp) { s0a = o->sp[2 * y0]; s0b = o->sp[2 * y0 + 1]; s1a = o->sp[2 * y1]; s1b = o->sp[2 * y1 + 1]; }
    if (s0b <= s0a && s1b <= s1a) return;
    /* görünür ekran aralığı: iki kaynak satırın birleşik aralığı ölçekli (1 px yumuşama payı) */
    int ka = s0b > s0a ? s0a : s1a, kb = s0b > s0a ? s0b : s1b;
    if (s1b > s1a) { if (s1a < ka) ka = s1a; if (s1b > kb) kb = s1b; }
    int ea = o->x + (ka * DW) / SW - 1, eb = o->x + (kb * DW + SW - 1) / SW + 1;
    if (X0 < ea) X0 = ea;
    if (X1 > eb) X1 = eb;
    if (X1 <= X0) return;
    uint16_t* d16 = (uint16_t*)d;
    const uint32_t m = o->opa >= LV_OPA_MAX ? 32u : (uint32_t)((o->opa + 4) >> 3);
    const int adim = (SW * 256) / DW;                           /* kaynak x artışı (8 bit kesirli) */
    int fx = ((2 * (X0 - o->x) + 1) * SW * 128) / DW - 128;
    for (int X = X0; X < X1; X++, fx += adim) {
        int f = fx; if (f < 0) f = 0; if (f > (SW - 1) * 256) f = (SW - 1) * 256;
        const int x0 = f >> 8, x1 = x0 + 1 < SW ? x0 + 1 : SW - 1;
        const uint32_t wx = (uint32_t)((f & 255) >> 3);
        const uint32_t a = (x0 >= s0a && x0 < s0b) ? ac565(r0[x0]) : 0, b = (x1 >= s0a && x1 < s0b) ? ac565(r0[x1]) : 0;
        const uint32_t c = (x0 >= s1a && x0 < s1b) ? ac565(r1[x0]) : 0, e = (x1 >= s1a && x1 < s1b) ? ac565(r1[x1]) : 0;
        const uint32_t ust = ((a * (32 - wx) + b * wx) >> 5) & 0x07E0F81Fu;
        const uint32_t alt = ((c * (32 - wx) + e * wx) >> 5) & 0x07E0F81Fu;
        uint32_t v = ((ust * (32 - wy) + alt * wy) >> 5) & 0x07E0F81Fu;
        if (m < 32) v = ((v * m) >> 5) & 0x07E0F81Fu;
        const uint16_t p = (uint16_t)((v >> 16) | v);
        d16[X] = (uint16_t)((p << 8) | (p >> 8));
    }
}

/* Kenarlık (KOMP_SPR_ALFA) satırı: [X0, X1) ekran sütunları, d = bant satırı (panel bayt sırası). */
static void alfa_satir(uint8_t* d, const kompozitor_sprite_t* o, int sat, int X0, int X1)
{
    const uint8_t* al = o->al + (size_t)sat * o->w;
    uint16_t* d16 = (uint16_t*)d;
    const int R = o->yaricap, W = o->w;
    const bool kose_y = sat < R || sat >= (int)o->h - R;
    const uint32_t opa = o->opa;
    /* 2026-12-08: köşe bandı dışında kenarlık yalnız sol/sağ uçta (≤ 8 px): iç kısım taranmaz (seçicide 3 kart x
     * 341 satır x 279 px boş tarama kare başına birkaç ms'ydi) */
    enum { KENAR_AZAMI = 8 };
    if (!kose_y && sat >= KENAR_AZAMI && sat < (int)o->h - KENAR_AZAMI && W > 2 * KENAR_AZAMI) {
        const int ic0 = o->x + KENAR_AZAMI, ic1 = o->x + W - KENAR_AZAMI;
        if (X0 < ic0 && X1 > ic1) {                         /* iki uç ayrı ayrı */
            alfa_satir(d, o, sat, X0, ic0);
            alfa_satir(d, o, sat, ic1, X1);
            return;
        }
        if (X0 >= ic0 && X1 <= ic1) return;                 /* tamamen iç */
        if (X0 < ic0 && X1 > ic0) X1 = ic0;
        else if (X1 > ic1 && X0 < ic1) X0 = ic1;
    }
    for (int X = X0; X < X1; X++) {
        const int lx = X - o->x;
        const uint32_t c = al[lx];
        if (!c) continue;
        const bool kose = kose_y && (lx < R || lx >= W - R);
        uint32_t a;
        if (kose) a = opa >= LV_OPA_MAX ? c : LV_OPA_MIX2(c, opa);     /* maskeli köşe */
        else      a = opa >= LV_OPA_MAX ? 255 : opa;                   /* düz kenar: maskesiz dolgu */
        const uint16_t alt = (uint16_t)((d16[X] << 8) | (d16[X] >> 8));
        const uint16_t v   = lv_karisim16(o->renk, alt, a);
        d16[X] = (uint16_t)((v << 8) | (v >> 8));
    }
}

typedef struct { const kompozitor_sprite_t* l; int n; lv_area_t k; } sahne_ctx_t;

/* ekran_tx görevinde (0. çekirdek) çalışır: yalnız hazır listeyi ve görüntüleri okur, LVGL'e dokunmaz. */
static void sahne_satirlar(uint8_t* dst, int y, int n, void* ctx)
{
    const sahne_ctx_t* c = (const sahne_ctx_t*)ctx;
    for (int k = 0; k < n; k++) {
        const int r = y + k;
        uint8_t* d = dst + (size_t)k * SATIR_B;
        if (r < s_ust) { cevir_kopya(d, s_alan + (size_t)r * SATIR_B, KW); continue; }
        memset(d, 0, SATIR_B);                                /* siyah zemin (bayt çevrilmiş hâli de 0) */
        if (r < c->k.y1 || r > c->k.y2) continue;
        /* 2026-12-08 örtme: sonra çizilen OPAK bir kare (düz kopya, opa ≥ LV_OPA_MAX) altındakini bu satırda tamamen
         * örter; altta kalan aralık hiç işlenmez (kadran seçicide yan kartların ~2/3'ü ortadaki kartın altında).
         * cov[i] = i'den SONRA çizilen opak karelerin bu satırdaki birleşik aralığı (tek aralık; ayrık ise en geniş). */
        enum { ORT_AZ = 48 };
        int16_t cov0[ORT_AZ], cov1[ORT_AZ];
        const bool ort = c->n <= ORT_AZ;
        if (ort) {
            int a0 = 0, a1 = 0;
            for (int i = c->n - 1; i >= 0; i--) {
                cov0[i] = (int16_t)a0; cov1[i] = (int16_t)a1;
                const kompozitor_sprite_t* o = &c->l[i];
                if (r < o->y || r >= o->y + (int)o->h || o->opa < LV_OPA_MAX) continue;
                if (o->kip == KOMP_SPR_ALFA || o->kip == KOMP_SPR_LVKARISIM || o->kip == KOMP_SPR_OLCEK) continue;
                const int sat = r - o->y;
                int x0 = 0, x1 = o->w;
                if (o->sp) { x0 = o->sp[2 * sat]; x1 = o->sp[2 * sat + 1]; }
                const int b0 = o->x + x0, b1 = o->x + x1;
                if (b1 <= b0) continue;
                if (a1 <= a0) { a0 = b0; a1 = b1; }
                else if (b0 <= a1 && b1 >= a0) { if (b0 < a0) a0 = b0; if (b1 > a1) a1 = b1; }
                else if (b1 - b0 > a1 - a0) { a0 = b0; a1 = b1; }
            }
        }
        for (int i = 0; i < c->n; i++) {
            const kompozitor_sprite_t* o = &c->l[i];
            if (r < o->y || r >= o->y + (int)o->h || o->opa <= LV_OPA_MIN) continue;
            const int sat = r - o->y;
            if (o->kip == KOMP_SPR_OLCEK) {                       /* örtme kırpması yok (simgeler üst üste binmez) */
                int A = o->x, B = o->x + o->w;
                if (A < c->k.x1) A = c->k.x1;
                if (B > c->k.x2 + 1) B = c->k.x2 + 1;
                if (B > A) olcek_satir(d, o, sat, A, B);
                continue;
            }
            int x0 = 0, x1 = o->w;
            if (o->sp) { x0 = o->sp[2 * sat]; x1 = o->sp[2 * sat + 1]; }
            int X0 = o->x + x0, X1 = o->x + x1;
            if (X0 < c->k.x1) X0 = c->k.x1;
            if (X1 > c->k.x2 + 1) X1 = c->k.x2 + 1;
            if (ort && cov1[i] > cov0[i]) {                     /* örtülen uçları kırp (ortası örtülürse iki parça) */
                const int C0 = cov0[i], C1 = cov1[i];
                if (C0 <= X0 && C1 >= X1) continue;              /* tamamen örtülü */
                if (C0 <= X0 && C1 > X0) X0 = C1;
                else if (C1 >= X1 && C0 < X1) X1 = C0;
                else if (C0 > X0 && C1 < X1) {                   /* ortası örtülü: sol parçayı şimdi, sağı aşağıda */
                    const int R0 = C1, R1 = X1;
                    X1 = C0;
                    if (R1 > R0) {
                        const uint8_t* srcR = (const uint8_t*)(o->px + (size_t)sat * o->w + (R0 - o->x));
                        if (o->kip == KOMP_SPR_ALFA) { if (o->al) alfa_satir(d, o, sat, R0, R1); }
                        else if (o->kip == KOMP_SPR_LVKARART) lv_karart_kopya(d + (size_t)R0 * 2, srcR, R1 - R0, o->opa);
                        else if (o->kip == KOMP_SPR_LVKARISIM) lv_karisim_kopya(d + (size_t)R0 * 2, srcR, R1 - R0, o->opa);
                        else if (o->opa >= LV_OPA_COVER) cevir_kopya(d + (size_t)R0 * 2, srcR, R1 - R0);
                        else solgun_kopya(d + (size_t)R0 * 2, srcR, R1 - R0, o->opa);
                    }
                }
            }
            if (X1 <= X0) continue;
            if (o->kip == KOMP_SPR_ALFA) { if (o->al) alfa_satir(d, o, sat, X0, X1); continue; }
            const uint8_t* src = (const uint8_t*)(o->px + (size_t)sat * o->w + (X0 - o->x));
            if (o->kip == KOMP_SPR_LVKARART)       lv_karart_kopya(d + (size_t)X0 * 2, src, X1 - X0, o->opa);
            else if (o->kip == KOMP_SPR_LVKARISIM) lv_karisim_kopya(d + (size_t)X0 * 2, src, X1 - X0, o->opa);
            else if (o->opa >= LV_OPA_COVER) cevir_kopya(d + (size_t)X0 * 2, src, X1 - X0);
            else                             solgun_kopya(d + (size_t)X0 * 2, src, X1 - X0, o->opa);
        }
    }
}

/* Sahne doğru görüntüyü verebilir mi: kutu ekranın doğrudan çocuğu, saydam, kenarlıksız, kaydırma çubuğu kapalı;
 * ekran zemini opak siyah; kutu dışındaki hiçbir görünür çocuk içerik bölgesine (satır ust..KH-1) binmiyor. */
static bool sahne_uygun(lv_obj_t* k, int32_t ust)
{
    if (!genel_kosul()) return false;
    lv_display_t* d = s_disp;
    if (d->scr_to_load || d->prev_scr) return false;
    lv_obj_t* scr = lv_obj_get_screen(k);
    if (scr != d->act_scr || lv_obj_get_parent(k) != scr) return false;
    lv_obj_update_layout(scr);
    if (lv_obj_get_scrollbar_mode(k) != LV_SCROLLBAR_MODE_OFF) return false;
    if (lv_obj_get_style_bg_opa(k, LV_PART_MAIN) != LV_OPA_TRANSP) return false;
    if (lv_obj_get_style_border_width(k, LV_PART_MAIN) != 0) return false;
    if (lv_obj_get_style_opa(k, LV_PART_MAIN) != LV_OPA_COVER) return false;
    lv_area_t a;
    lv_obj_get_coords(k, &a);
    if (a.y1 < ust) return false;                             /* kutu üst bandın içine girmesin (bant donuk) */
    lv_obj_get_coords(scr, &a);
    if (a.x1 > 0 || a.y1 > 0 || a.x2 < KW - 1 || a.y2 < KH - 1) return false;
    if (lv_obj_get_style_bg_opa(scr, LV_PART_MAIN) != LV_OPA_COVER) return false;
    if (lv_color_to_u16(lv_obj_get_style_bg_color(scr, LV_PART_MAIN)) != 0) return false;
    if (lv_obj_get_style_opa(scr, LV_PART_MAIN) != LV_OPA_COVER) return false;
    if (lv_obj_get_style_bg_image_src(scr, LV_PART_MAIN)) return false;
    const uint32_t n = lv_obj_get_child_count(scr);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* c = lv_obj_get_child(scr, i);
        if (c != k && icerige_biniyor(c, ust)) return false;
    }
    return true;
}

/* 2026-12-07 seçici: kaydırma kutusu olmayan sahne. Kompozitör yalnız genel koşulları ve ekran zeminini denetler;
 * ekrandaki nesnelerin sahneyle birebir örtüşmesi (görünür başka nesne yok) çağıranın sorumluluğunda. */
static bool sahne_uygun_ekran(lv_obj_t* scr, int32_t ust)
{
    if (!genel_kosul(ust > 0)) return false;
    lv_display_t* d = s_disp;
    if (d->scr_to_load || d->prev_scr) return false;
    if (!scr || scr != d->act_scr) return false;
    lv_area_t a;
    lv_obj_get_coords(scr, &a);
    if (a.x1 > 0 || a.y1 > 0 || a.x2 < KW - 1 || a.y2 < KH - 1) return false;
    if (lv_obj_get_style_bg_opa(scr, LV_PART_MAIN) != LV_OPA_COVER) return false;
    if (lv_color_to_u16(lv_obj_get_style_bg_color(scr, LV_PART_MAIN)) != 0) return false;
    if (lv_obj_get_style_opa(scr, LV_PART_MAIN) != LV_OPA_COVER) return false;
    if (lv_obj_get_style_bg_image_src(scr, LV_PART_MAIN)) return false;
    return true;
}

bool kompozitor_sahne_baslat(const kompozitor_sahne_t* s)
{
    if (!s || !s->kare || s_kip != KIP_BOS) return false;
    if (!s->kaydirma && (!s->ekran || !s->suruyor)) return false;
    if (s->ust < 0 || s->ust > UST_AZAMI) return false;
    const int tur = s->tur < (int)KOMP_SAHNE_TUR_N ? (int)s->tur : (int)KOMP_SAHNE_MENU;
    const bool uygun = s->kaydirma ? sahne_uygun(s->kaydirma, s->ust) : sahne_uygun_ekran(s->ekran, s->ust);
    if (!uygun) { s_pf.red++; return false; }
    if (!s_liste) {
        s_liste = (kompozitor_sprite_t*)heap_caps_calloc(2 * SAHNE_AZAMI, sizeof(kompozitor_sprite_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_liste) { s_pf.red++; return false; }
    }
    s_sahne     = *s;
    s_sahne.tur = (uint8_t)tur;
    s_kip       = KIP_SAHNE;
    s_kay       = s->kaydirma;
    s_sahne_ekran = s->kaydirma ? lv_obj_get_screen(s->kaydirma) : s->ekran;
    s_ust       = s->ust;
    s_yakalandi = false;
    s_bos_tik   = 0;
    s_liste_i   = 0;
    s_liste_n[0] = s_liste_n[1] = 0;
    s_sahne_ilk = true;
    s_sahne_son_us = 0;
    s_pf.sh[tur].kez++;
    lvgl_durdur();
    zamanlayici_calistir();
    return true;
}

static void sahne_tik(void)
{
    lv_display_t* d = s_disp;
    if (d->scr_to_load || s_sahne_ekran != d->act_scr) { kompozitor_durdur(); return; }
    const bool suruyor = s_sahne.suruyor ? s_sahne.suruyor(s_sahne.ctx) : kaydirma_suruyor();
    if (!suruyor) {
        if (bekleme_bitti(false)) { kompozitor_durdur(); return; }
    } else s_bos_tik = 0;
    sahne_pf_t& pf = s_pf.sh[s_sahne.tur];

    if (!s_yakalandi) {
        /* üst sabit bant (saat / pil şeridi): ekranın kendisi, bir kez */
        const int64_t t0 = esp_timer_get_time();
        if (s_ust > 0) {
            lv_area_t a = {0, 0, KW - 1, s_ust - 1};
            ciz(s_sahne_ekran, &a, s_alan);
        }
        s_yakalandi = true;
        s_pf.yakala_us += (uint32_t)(esp_timer_get_time() - t0);
    }

    const int yeni = s_liste_i ^ 1;
    kompozitor_sprite_t* L = s_liste + (size_t)yeni * SAHNE_AZAMI;
    lv_area_t kirp = {0, s_ust, KW - 1, KH - 1};
    const int64_t t0 = esp_timer_get_time();
    const int n = s_sahne.kare(s_sahne.ctx, L, SAHNE_AZAMI, &kirp);
    const uint32_t hz = (uint32_t)(esp_timer_get_time() - t0);
    pf.hazir_us += hz; pf.hazir_n++;
    if (hz > pf.hazir_max_us) pf.hazir_max_us = hz;
    if (n < 0 || n > SAHNE_AZAMI) { pf.red++; kompozitor_durdur(); return; }
    if (kirp.x1 < 0) kirp.x1 = 0;
    if (kirp.x2 > KW - 1) kirp.x2 = KW - 1;
    if (kirp.y1 < s_ust) kirp.y1 = s_ust;
    if (kirp.y2 > KH - 1) kirp.y2 = KH - 1;

    const int on = s_liste_i;
    const lv_area_t* ok = &s_kirp[on];
    if (!s_sahne_ilk && n == s_liste_n[on] && kirp.x1 == ok->x1 && kirp.y1 == ok->y1 && kirp.x2 == ok->x2 &&
        kirp.y2 == ok->y2 && memcmp(L, s_liste + (size_t)on * SAHNE_AZAMI, (size_t)n * sizeof(*L)) == 0)
        return;                                               /* ekranda değişen yok: gönderme */

    static sahne_ctx_t sc[2];
    sahne_ctx_t& c = sc[yeni];
    c = sahne_ctx_t{ L, n, kirp };
    const int64_t t1 = esp_timer_get_time();
    /* kare aralığı: yalnız art arda gelen karelerde (arada değişmeyen / bekleyen kare yoksa) */
    if (s_sahne_son_us && t1 - s_sahne_son_us < 100000) {
        pf.ara_us += (uint32_t)(t1 - s_sahne_son_us); pf.ara_n++;
    }
    s_sahne_son_us = t1;
    /* 2026-12-08: ilk kareden sonra yalnız içerik satırları gönderilir (bu ve önceki karenin kırpma birleşimi):
     * üst bant (s_alan) sahne boyunca donuk, kırpma dışı satırlar siyah ve panelde zaten siyah (önceki kare onları
     * ya siyah çizdi ya da birleşime girdi). Kadran seçicide 502 satırın ~341'i: aktarım 60 Hz'e sığar. */
    static int16_t s_ic_y0[2], s_ic_y1[2];                   /* listenin içerik satırları (kırpma içinde; boşsa y0 > y1) */
    int iy0 = KH, iy1 = -1;
    for (int i = 0; i < n; i++) {
        if (L[i].opa <= LV_OPA_MIN) continue;
        if (L[i].y < iy0) iy0 = L[i].y;
        if (L[i].y + (int)L[i].h - 1 > iy1) iy1 = L[i].y + (int)L[i].h - 1;
    }
    if (iy0 < kirp.y1) iy0 = kirp.y1;
    if (iy1 > kirp.y2) iy1 = kirp.y2;
    s_ic_y0[yeni] = (int16_t)iy0; s_ic_y1[yeni] = (int16_t)iy1;
    int ya = 0, yb = -1;
    if (!s_sahne_ilk) {
        ya = iy0 < s_ic_y0[on] ? iy0 : s_ic_y0[on];
        yb = iy1 > s_ic_y1[on] ? iy1 : s_ic_y1[on];
        if (yb < ya) { ya = s_ust; yb = s_ust; }             /* iki karede de içerik yok: tek satır (siyah) */
    }
    if (co5300_push_rows_async_aralik(sahne_satirlar, &c, ya, yb) != ESP_OK) { kompozitor_durdur(); return; }
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t1);
    pf.kare++; pf.us += us;
    if (us > pf.max_us) pf.max_us = us;
    s_liste_i = yeni; s_liste_n[yeni] = n; s_kirp[yeni] = kirp;
    s_sahne_ilk = false;
}

// ─── yatay sayfa kaydırma (2026-12-08) ───────────────────────────────────────
/* Kullanıcı: Workout canlı ekranında sağa-sola sayfa geçişi yavaş (LVGL 41 ms/kare). Yatay, sayfalı (her sayfa tam
 * ekran genişliğinde, en çok 2 sayfa) kaydırma kutusu: kaydırma başında iki sayfanın ekran görüntüsü PSRAM'e
 * (geçiş alanı; o anki sayfa panelin aynasından, çizimsiz), her karede kaydırma konumuna göre yan yana kopya.
 * sabit_alt_px: ekranın altında sayfayla kaymayan bant (sayfa noktaları); o bant yakın olan sayfanın görüntüsünden
 * kaymadan alınır. Kaydırma sırasında değişen değerler (canlı sayaç) LVGL'e dönünce çizilir. */
static int32_t   s_yatay_alt = 0;
static int32_t   s_yatay_son = INT32_MIN;
static int32_t   s_yatay_sx0 = 0;
typedef struct { const uint8_t* a; const uint8_t* b; int ax, bx; int alt_y; const uint8_t* alt; } yatay_sayfa_t;

static void yatay_sayfa_satirlar(uint8_t* dst, int y, int n, void* ctx)
{
    const yatay_sayfa_t* c = (const yatay_sayfa_t*)ctx;
    for (int k = 0; k < n; k++) {
        uint8_t* d = dst + (size_t)k * SATIR_B;
        const size_t off = (size_t)(y + k) * SATIR_B;
        if (y + k >= c->alt_y) { cevir_kopya(d, c->alt + off, KW); continue; }
        parca(d, c->a + off, c->ax);
        parca(d, c->b + off, c->bx);
    }
}

static bool yatay_suruyor(void)
{
    for (lv_indev_t* i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if (lv_indev_get_scroll_obj(i) == s_yatay) return true;
    return lv_anim_get(s_yatay, NULL) != NULL;
}

static void yatay_yakala(void)
{
    const int64_t t0 = esp_timer_get_time();
    lv_obj_t* k = s_yatay;
    const int32_t sx = lv_obj_get_scroll_x(k);
    lv_obj_t* scr = lv_obj_get_screen(k);
    const lv_area_t tam = {0, 0, KW - 1, KH - 1};
    uint8_t* sayfa[2] = { s_alan, s_alan + (size_t)KH * SATIR_B };
    const int simdi = s_yatay_sx0 == 0 ? 0 : 1;
    /* panel hâlâ kaydırma başındaki sayfayı gösteriyor (LVGL o andan beri çizmedi) */
    const uint8_t* ayna = co5300_ayna(true);
    if (ayna) memcpy(sayfa[simdi], ayna, (size_t)KH * SATIR_B);
    else { lv_obj_scroll_to_x(k, s_yatay_sx0, LV_ANIM_OFF); lv_obj_update_layout(scr); ciz(scr, &tam, sayfa[simdi]); }
    lv_obj_scroll_to_x(k, simdi ? 0 : KW, LV_ANIM_OFF);   /* öbür sayfa (noktalar da o sayfaya göre) */
    lv_obj_update_layout(scr);
    ciz(scr, &tam, sayfa[simdi ^ 1]);
    lv_obj_scroll_to_x(k, sx, LV_ANIM_OFF);
    lv_obj_update_layout(scr);
    s_disp->inv_p = 0;
    s_pf.yakala_us += (uint32_t)(esp_timer_get_time() - t0);
    s_yakalandi = true;
}

static void yatay_tik(void)
{
    if (!s_yatay) { kompozitor_durdur(); return; }
    if (!s_yakalandi) yatay_yakala();
    const bool sur = yatay_suruyor();
    int32_t sx = lv_obj_get_scroll_x(s_yatay);
    if (sx < 0) sx = 0;
    if (sx > KW) sx = KW;
    sx &= ~1;                                                 /* çift ofset: kopyalar 4 bayt hizalı */
    if (sx == s_yatay_son) { if (bekleme_bitti(sur)) kompozitor_durdur(); return; }
    (void)bekleme_bitti(true);
    static yatay_sayfa_t cc[2]; static int ci = 0;
    ci ^= 1;
    yatay_sayfa_t& c = cc[ci];
    c.a = s_alan; c.b = s_alan + (size_t)KH * SATIR_B;
    c.ax = -sx;   c.bx = KW - sx;
    c.alt_y = KH - s_yatay_alt;
    c.alt = sx < KW / 2 ? c.a : c.b;
    const int64_t t0 = esp_timer_get_time();
    if (co5300_push_rows_async(yatay_sayfa_satirlar, &c) != ESP_OK) { kompozitor_durdur(); return; }
    perf_kare((uint32_t)(esp_timer_get_time() - t0), false);
    s_yatay_son = sx;
}

static bool yatay_uygun(lv_obj_t* k)
{
    if (!genel_kosul()) return red_neden(1);
    lv_display_t* d = s_disp;
    if (d->scr_to_load || d->prev_scr) return red_neden(2);
    lv_obj_t* scr = lv_obj_get_screen(k);
    if (scr != d->act_scr) return red_neden(3);
    lv_obj_update_layout(scr);
    if (lv_obj_get_scroll_dir(k) != LV_DIR_HOR) return red_neden(20);
    lv_area_t a; lv_obj_get_coords(k, &a);
    if (a.x1 != 0 || a.y1 != 0 || a.x2 != KW - 1 || a.y2 != KH - 1) return red_neden(21);
    const int32_t sx = lv_obj_get_scroll_x(k);
    if (sx != 0 && sx != KW) return red_neden(22);            /* sayfa sınırında başlamalı (yapışma) */
    if (lv_obj_get_scroll_left(k) + lv_obj_get_scroll_right(k) != KW) return red_neden(23);   /* tam 2 sayfa */
    return true;
}

static void yatay_olay_cb(lv_event_t* e)
{
    lv_obj_t* k = lv_event_get_current_target_obj(e);
    if (lv_event_get_target_obj(e) != k) return;
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_SCROLL_BEGIN) {
        if (s_kip == KIP_SAHNE || s_kip == KIP_KAYDIRMA) kompozitor_durdur();   /* başka kutunun beklemesi */
        if (s_kip == KIP_YATAY && s_yatay == k) { (void)bekleme_bitti(true); return; }   /* bekleme sürerken yeni kaydırma */
        if (s_kip != KIP_BOS) return;
        if (!yatay_uygun(k)) {
            s_pf.red++;
            ESP_LOGI(TAG, "yatay red: neden %d", s_red_son);
            return;
        }
        /* yakalama ilk karede (zamanlayıcıda): olay geri çağrısının içinde tam ekran çizmek UI görevinin yığınını
         * taşırdı (2026-12-08 cihaz: görev listesi bozuldu, çekirdek 0 LoadProhibited) */
        s_yatay_sx0 = lv_obj_get_scroll_x(k);
        s_yakalandi = false;
        s_kip       = KIP_YATAY;
        s_yatay     = k;
        s_yatay_alt = (int32_t)(intptr_t)lv_event_get_user_data(e);
        s_yatay_son = s_yatay_sx0 & ~1;
        s_pf.kay++;
        lvgl_durdur();
        zamanlayici_calistir();
    } else if (code == LV_EVENT_DELETE) {
        if (s_kip == KIP_YATAY && s_yatay == k) kompozitor_durdur();
    }
}

void kompozitor_yatay_bagla(lv_obj_t* sayfalar, int32_t sabit_alt_px)
{
    if (!sayfalar || sabit_alt_px < 0 || sabit_alt_px > KH / 4) return;
    void* ud = (void*)(intptr_t)sabit_alt_px;
    lv_obj_add_event_cb(sayfalar, yatay_olay_cb, LV_EVENT_SCROLL_BEGIN, ud);
    lv_obj_add_event_cb(sayfalar, yatay_olay_cb, LV_EVENT_DELETE, ud);
}

// ─── kare zamanlayıcısı ──────────────────────────────────────────────────────

static void kare_cb(lv_timer_t* t)
{
    (void)t;
    if (s_kip == KIP_BOS) { if (s_tmr) lv_timer_pause(s_tmr); return; }
    const int64_t now = esp_timer_get_time();
    /* ekran kapandı / UI döngüsü uzun süre dönmedi (ekran kapalıydı): yarım iş bırakılır, LVGL'e dönülür */
    if (power_service_get_state() == POWER_STATE_DISPLAY_OFF || (s_son_tik_us && now - s_son_tik_us > 500000) ||
        !ust_katmanlar_bos(s_disp) || !co5300_rows_ok()) {
        kompozitor_durdur();
        return;
    }
    /* 2026-12-08 TE eşlemesi: kare yalnız panel darbesine yakın pencerede istenir (zamanlayıcı sık döner); son
     * kareden beri 20 ms geçtiyse pencere beklenmez (aç kalmasın) */
    if (!co5300_te_pencere() && s_son_tik_us && now - s_son_tik_us < 20000) return;
    s_son_tik_us = now;
    /* 2026-12-08 kullanıcı: "süzülme hızlı ama akış gibi değil" — süzülme (lv_anim) LVGL'in kendi ritminde ilerliyor,
     * kareler TE ritminde basılıyordu: adımlar düzensiz. Animasyonlar bu karenin zamanına getirilir (perde gibi). */
    if (s_kip != KIP_GECIS && s_kip != KIP_GORUNUM) lv_anim_refr_now();
    if (s_kip == KIP_BOS) return;                            /* animasyon bitişi kompozitörü durdurmuş olabilir */
    if (s_kip == KIP_GECIS || s_kip == KIP_GORUNUM) gecis_tik(now);
    else if (s_kip == KIP_SAHNE) sahne_tik();
    else if (s_kip == KIP_YATAY) yatay_tik();
    else                         kaydirma_tik();
}

extern volatile uint32_t g_komp_tx_us, g_komp_tx_n, g_komp_tx_max, g_komp_fill_us;
extern volatile uint32_t g_te_bekle_us, g_te_n, g_te_zaman_asimi, g_te_atla;
void kompozitor_perf_yaz(void)
{
    if (g_komp_tx_n) {
        ESP_LOGI(TAG, "[perf] ekran_tx kompozitor kare=%lu ort=%lu us en uzun=%lu us doldurma ort=%lu us",
                 (unsigned long)g_komp_tx_n, (unsigned long)(g_komp_tx_us / g_komp_tx_n), (unsigned long)g_komp_tx_max,
                 (unsigned long)(g_komp_fill_us / g_komp_tx_n));
        g_komp_tx_us = g_komp_tx_n = g_komp_tx_max = g_komp_fill_us = 0;
    }
#if PIN_DISP_TE >= 0
    if (g_te_n) {
        ESP_LOGI(TAG, "[perf] te esleme kare=%lu bekleme ort=%lu us zaman asimi=%lu esitlenmeyen=%lu", (unsigned long)g_te_n,
                 (unsigned long)(g_te_bekle_us / g_te_n), (unsigned long)g_te_zaman_asimi, (unsigned long)g_te_atla);
        g_te_n = g_te_bekle_us = g_te_zaman_asimi = g_te_atla = 0;
    }
#endif
    const sahne_pf_t& mp = s_pf.sh[KOMP_SAHNE_MENU];
    const sahne_pf_t& sp = s_pf.sh[KOMP_SAHNE_SECICI];
    if (s_pf.gecis_kare || s_pf.kay_kare || s_pf.gecis || s_pf.kay || s_pf.red || mp.kez || sp.kez) {
        ESP_LOGI(TAG, "[perf] kompozitor gecis=%lu kare=%lu ort=%lu us en uzun=%lu us hazirlik=%lu ms/gecis | "
                      "kaydirma=%lu kare=%lu ort=%lu us en uzun=%lu us cizim=%lu satir %lu ms yakalama=%lu ms | "
                      /* 2026-12-07 menü sahnesi: kare = gönderim süresi; hazırlık = liste + eksik görüntü üretimi */
                      "menu=%lu kare=%lu ort=%lu us en uzun=%lu us aralik=%lu us hazirlik ort=%lu us en uzun=%lu us red=%lu | "
                      /* 2026-12-07 kadran seçici sahnesi: alanlar menü ile aynı anlamda */
                      "secici=%lu kare=%lu ort=%lu us en uzun=%lu us aralik=%lu us hazirlik ort=%lu us en uzun=%lu us red=%lu | "
                      "red=%lu",
                 (unsigned long)s_pf.gecis, (unsigned long)s_pf.gecis_kare,
                 (unsigned long)(s_pf.gecis_kare ? s_pf.gecis_us / s_pf.gecis_kare : 0), (unsigned long)s_pf.gecis_max_us,
                 (unsigned long)(s_pf.gecis ? s_pf.hazir_us / s_pf.gecis / 1000 : 0),
                 (unsigned long)s_pf.kay, (unsigned long)s_pf.kay_kare,
                 (unsigned long)(s_pf.kay_kare ? s_pf.kay_us / s_pf.kay_kare : 0), (unsigned long)s_pf.kay_max_us,
                 (unsigned long)s_pf.cizim_satir, (unsigned long)(s_pf.cizim_us / 1000),
                 (unsigned long)(s_pf.yakala_us / 1000),
                 (unsigned long)mp.kez, (unsigned long)mp.kare,
                 (unsigned long)(mp.kare ? mp.us / mp.kare : 0), (unsigned long)mp.max_us,
                 (unsigned long)(mp.ara_n ? mp.ara_us / mp.ara_n : 0),
                 (unsigned long)(mp.hazir_n ? mp.hazir_us / mp.hazir_n : 0),
                 (unsigned long)mp.hazir_max_us, (unsigned long)mp.red,
                 (unsigned long)sp.kez, (unsigned long)sp.kare,
                 (unsigned long)(sp.kare ? sp.us / sp.kare : 0), (unsigned long)sp.max_us,
                 (unsigned long)(sp.ara_n ? sp.ara_us / sp.ara_n : 0),
                 (unsigned long)(sp.hazir_n ? sp.hazir_us / sp.hazir_n : 0),
                 (unsigned long)sp.hazir_max_us, (unsigned long)sp.red, (unsigned long)s_pf.red);
    }
    memset(&s_pf, 0, sizeof(s_pf));
}

// ─── perde (2026-12-07: bildirim bandı, Bildirim Merkezi, Kontrol Merkezi) ────
/* Açıklama kompozitor.h'de. Bu bölüm yalnız ekler: mevcut kiplerin işlevlerine dokunmaz (kendi zamanlayıcısı var;
 * kompozitor_durdur / lvgl_durdur / ciz / cevir_kopya ortak). Bellek: mevcut s_alan (satır 0..KH-1 arka plan,
 * KH.. perde görüntüsü w x h bitişik; en çok ALAN_SATIR - KH = 1034 satır). Yeni PSRAM / iç RAM yok. */
#if NAR_PERDE_KOMP

#include <math.h>
#include <esp_attr.h>

/* İç RAM eklenmesin: perde durum değişkenleri PSRAM bss'te (EXT_RAM_BSS_ATTR; açılışta sıfırlanır) */
#define PERDE_R_AZAMI   64
#define PERDE_DURGUN_US 3000000      /* konum bu kadar değişmez ve animasyon yoksa (bırakılmış perde) güvenlik dönüşü */

EXT_RAM_BSS_ATTR static kompozitor_perde_t s_pd;
static lv_timer_t* s_pd_tmr      = NULL;
static int32_t     s_pd_x = 0, s_pd_w = 0, s_pd_h = 0;
static int32_t     s_pd_son_y    = INT32_MIN;
static int         s_pd_son_k    = -1;
static int         s_pd_k_azami  = 0;
static int64_t     s_pd_son_tik_us = 0, s_pd_degisim_us = 0;
static bool        s_pd_ayna_eski = false;
EXT_RAM_BSS_ATTR static uint8_t s_pd_girinti[PERDE_R_AZAMI];   /* köşe satırı i (0 = en dış) için yatay girinti */
static int         s_pd_r = 0;
/* 2026-12-08 kullanıcı: "bildirimleri yavaş çekersem alttan buğulamayı görebiliyorum" (Apple) — arka plan perdenin
 * açıklığıyla orantılı buğulanır. Buğulu görüntü perde açılırken kareler arasında parça parça hesaplanır. */
#ifndef NAR_PERDE_BUGU
#define NAR_PERDE_BUGU 1
#endif
static bool     s_pd_bugu_izin = false;   /* bu perdede buğu var (perde görüntüsü üçüncü ekrana taşmıyor) */
static bool     s_pd_bugu_tam  = false;   /* üçüncü ekrandaki buğulu görüntü tamam */
static uint32_t s_pd_bugu_nesil = 0xFFFFFFFFu;
static int64_t  s_pd_bugu_hazir_us = 0;
static int      s_pd_son_b = -1;
static bool     s_pd_cam = false;         /* 2026-12-08 cam perde */
/* cam kart: beyaz %18 (opa 46) — siyah üstünde s_cam_kart rengini verir; kompozitörde bu renkteki pikseller buğulu zeminle
 * aynı karışımla (LVGL'in zemin resmi üstüne çizdiği gibi) yeniden hesaplanır. Bildirim kartları / düğmeleri bunu kullanır. */
#define CAM_KART_OPA 46
static uint16_t s_cam_kart = 0;
static uint16_t* s_cam_buf = NULL;        /* LVGL zemin resmi (tam çözünürlük buğulu arka plan) */
static lv_image_dsc_t s_cam_dsc;
typedef struct {
    uint32_t kare, us, max_us, ara_us, ara_n, hazir_us;
    int64_t  son_us;
    bool     ayna;
} perde_perf_t;
EXT_RAM_BSS_ATTR static perde_perf_t s_pdf;

/* npx piksel: karartma (parlaklık (16-k)/16, RGB565 alan başına kaydırma; alanlar arası borç olmaz) + bayt çevirme.
 * k = 0 → düz cevir_kopya. Hizalı yolda iki piksel birden. */
static inline uint32_t karart32(uint32_t w, int k)
{
    uint32_t a = w;
    if (k & 8) a -= (w >> 1) & 0x7BEF7BEFu;
    if (k & 4) a -= (w >> 2) & 0x39E739E7u;
    if (k & 2) a -= (w >> 3) & 0x18E318E3u;
    if (k & 1) a -= (w >> 4) & 0x08610861u;
    return a;
}
static void arka_kopya(uint8_t* __restrict d, const uint8_t* __restrict s, int npx, int k)
{
    if (k <= 0) { cevir_kopya(d, s, npx); return; }
    if (((((uintptr_t)d) | ((uintptr_t)s)) & 3) == 0) {
        const uint32_t* s32 = (const uint32_t*)s;
        uint32_t*       d32 = (uint32_t*)d;
        const int nw = npx >> 1;
        for (int i = 0; i < nw; i++) {
            const uint32_t a = karart32(s32[i], k);
            d32[i] = ((a & 0x00FF00FFu) << 8) | ((a >> 8) & 0x00FF00FFu);
        }
        if (npx & 1) {
            const uint16_t v = (uint16_t)karart32(((const uint16_t*)s)[npx - 1], k);
            ((uint16_t*)d)[npx - 1] = (uint16_t)((v << 8) | (v >> 8));
        }
        return;
    }
    const uint16_t* s16 = (const uint16_t*)s;
    uint16_t*       d16 = (uint16_t*)d;
    for (int i = 0; i < npx; i++) {
        const uint16_t v = (uint16_t)karart32(s16[i], k);
        d16[i] = (uint16_t)((v << 8) | (v >> 8));
    }
}

typedef struct { int32_t py; int k; int b; } perde_ctx_t;   /* b: buğu karışımı 0..32 (2026-12-08) */

/* Arka plan: net (s) ile buğulu (sb) karışımı b/32, sonra karartma k, bayt çevirme. */
static void arka_bugu_kopya(uint8_t* __restrict d, const uint8_t* __restrict s, const uint16_t* __restrict bh, int x0,
                            int npx, int k, int b)
{
    /* bh: buğulu arka planın yarım çözünürlüklü satırı (x -> bh[x/2]); karışım = net x (16-kb)/16 + buğulu x kb/16,
     * alan başına kaydırmayla (karart32; iki piksel birden, borç yok) */
    const int kb = (b + 1) >> 1;
    if (kb <= 0) { arka_kopya(d, s, npx, k); return; }
    /* 2026-12-09: tek x'ten başlayan parça (perde içindeki zemin parçaları): ilk piksel ayrı, kalanı hızlı yoldan
     * (satır tabanları 4 bayt hizalı: x çift ⇔ d, s hizalı) */
    if ((x0 & 1) && npx > 1 && ((((uintptr_t)d) | ((uintptr_t)s)) & 3) == 2) {
        arka_bugu_kopya(d, s, bh, x0, 1, k, b);
        arka_bugu_kopya(d + 2, s + 2, bh, x0 + 1, npx - 1, k, b);
        return;
    }
    if (((((uintptr_t)d) | ((uintptr_t)s)) & 3) == 0 && !(x0 & 1)) {
        const uint32_t* a32 = (const uint32_t*)s;
        uint32_t*       d32 = (uint32_t*)d;
        const uint16_t* c   = bh + (x0 >> 1);
        const int nw = npx >> 1;
        if (kb >= 16) {
            for (int i = 0; i < nw; i++) {
                uint32_t w = (uint32_t)c[i] | ((uint32_t)c[i] << 16);
                if (k) w = karart32(w, k);
                d32[i] = ((w & 0x00FF00FFu) << 8) | ((w >> 8) & 0x00FF00FFu);
            }
        } else {
            /* iki piksel birden, alan başına çarpma (dallanmasız): (net x (32-b) + buğulu x b) / 32 */
            const uint32_t ma = (uint32_t)(32 - b), mc = (uint32_t)b;
            for (int i = 0; i < nw; i++) {
                const uint32_t a = a32[i];
                const uint32_t cc = (uint32_t)c[i] | ((uint32_t)c[i] << 16);
                const uint32_t bb = (((a & 0x001F001Fu) * ma + (cc & 0x001F001Fu) * mc) >> 5) & 0x001F001Fu;
                const uint32_t gg = (((a & 0x07E007E0u) * ma + (cc & 0x07E007E0u) * mc) >> 5) & 0x07E007E0u;
                const uint32_t rr = (((((a >> 11) & 0x001F001Fu) * ma + ((cc >> 11) & 0x001F001Fu) * mc) >> 5) & 0x001F001Fu) << 11;
                uint32_t w = rr | gg | bb;
                if (k) w = karart32(w, k);
                d32[i] = ((w & 0x00FF00FFu) << 8) | ((w >> 8) & 0x00FF00FFu);
            }
        }
        if (npx & 1) {
            const int i = npx - 1;
            uint16_t v = kb >= 16 ? bh[(x0 + i) >> 1]
                                  : (uint16_t)(karart32(((const uint16_t*)s)[i], kb) + karart32(bh[(x0 + i) >> 1], 16 - kb));
            if (k) v = (uint16_t)karart32(v, k);
            ((uint16_t*)d)[i] = (uint16_t)((v << 8) | (v >> 8));
        }
        return;
    }
    const uint16_t* a16 = (const uint16_t*)s;
    uint16_t*       d16 = (uint16_t*)d;
    for (int i = 0; i < npx; i++) {
        const uint16_t cv = bh[(x0 + i) >> 1];
        uint16_t v = kb >= 16 ? cv : (uint16_t)(karart32(a16[i], kb) + karart32(cv, 16 - kb));
        if (k) v = (uint16_t)karart32(v, k);
        d16[i] = (uint16_t)((v << 8) | (v >> 8));
    }
}

/* ekran_tx görevinde (0. çekirdek): yalnız s_alan'daki iki görüntüyü ve sabit perde ölçülerini okur. */
/* Cam perde satırı: perde pikseli siyahsa (zemin) arka plan (net/buğulu karışım + karartma), değilse perde. */
static void perde_cam_kopya(uint8_t* __restrict d, const uint8_t* __restrict src, const uint8_t* __restrict bg,
                            const uint16_t* __restrict bh, int x0, int n, int k, int b)
{
    /* 2026-12-09 (kullanıcı: "bildirim çok ağır", perde 25 kare/sn): zemin (0) ve cam kart (s_cam_kart) pikselleri ardışık
     * parçalar hâlinde arka_bugu_kopya'nın iki piksellik hızlı yolundan; kart parçası ardından beyazla karışır (önceki
     * piksel piksel yolla aynı sonuç). Perde pikseli (yazı, simge) düz kopya. */
    const uint16_t* s16 = (const uint16_t*)src;
    uint16_t*       d16 = (uint16_t*)d;
    const uint16_t  kart = s_cam_kart;
    int i = 0;
    while (i < n) {
        const uint16_t v0 = s16[i];
        int j = i + 1;
        if (!v0 || v0 == kart) {
            while (j < n && s16[j] == v0) j++;
            arka_bugu_kopya((uint8_t*)(d16 + i), bg + (size_t)i * 2, bh, x0 + i, j - i, k, b);
            if (v0) for (int q = i; q < j; q++) {
                const uint16_t a = (uint16_t)((d16[q] << 8) | (d16[q] >> 8));
                const uint16_t m = lv_color_16_16_mix(0xFFFF, a, CAM_KART_OPA);
                d16[q] = (uint16_t)((m << 8) | (m >> 8));
            }
        } else {
            while (j < n && s16[j] && s16[j] != kart) j++;
            cevir_kopya((uint8_t*)(d16 + i), (const uint8_t*)(s16 + i), j - i);
        }
        i = j;
    }
}

static void perde_satirlar(uint8_t* dst, int y, int n, void* ctx)
{
    const perde_ctx_t* c = (const perde_ctx_t*)ctx;
    const uint8_t* perde = s_alan + (size_t)KH * SATIR_B;
    const size_t   pst   = (size_t)s_pd_w * 2;
    for (int j = 0; j < n; j++) {
        const int r = y + j;
        uint8_t*       d  = dst + (size_t)j * SATIR_B;
        const uint8_t* bg = s_alan + (size_t)r * SATIR_B;
        const uint16_t* bb = (const uint16_t*)(s_alan + (size_t)2 * KH * SATIR_B) + (size_t)(r >> 1) * BHW;   /* buğulu, yarım çözünürlük */
        const int i = r - c->py;
        if (i < 0 || i >= s_pd_h) { arka_bugu_kopya(d, bg, bb, 0, KW, c->k, c->b); continue; }
        int g = 0;
        if (s_pd_r) {
            if (i < s_pd_r)              g = s_pd_girinti[i];
            else if (i >= s_pd_h - s_pd_r) g = s_pd_girinti[s_pd_h - 1 - i];
        }
        const int x0 = s_pd_x + g, x1 = s_pd_x + s_pd_w - g;
        if (x0 > 0)  arka_bugu_kopya(d, bg, bb, 0, x0, c->k, c->b);
        if (x1 > x0) {
            if (s_pd_cam) perde_cam_kopya(d + (size_t)x0 * 2, perde + (size_t)i * pst + (size_t)g * 2,
                                          bg + (size_t)x0 * 2, bb, x0, x1 - x0, c->k, c->b);
            else cevir_kopya(d + (size_t)x0 * 2, perde + (size_t)i * pst + (size_t)g * 2, x1 - x0);
        }
        if (x1 < KW) arka_bugu_kopya(d + (size_t)x1 * 2, bg + (size_t)x1 * 2, bb, x1, KW - x1, c->k, c->b);
    }
}

static bool ust_cocuk_mu(const lv_obj_t* o)
{
    lv_obj_t* top = s_disp ? s_disp->top_layer : NULL;
    if (!top || !o) return false;
    const uint32_t n = lv_obj_get_child_count(top);
    for (uint32_t i = 0; i < n; i++) if (lv_obj_get_child(top, (int32_t)i) == o) return true;
    return false;
}

/* Üst katmanda perde ve izinli dışında ekranda görünen nesne var mı; sistem katmanı boş mu. */
static bool perde_diger_gorunur(lv_obj_t* perde, lv_obj_t* izinli)
{
    lv_obj_t* top = s_disp->top_layer;
    const lv_area_t ekran = {0, 0, KW - 1, KH - 1};
    const uint32_t n = top ? lv_obj_get_child_count(top) : 0;
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* c = lv_obj_get_child(top, (int32_t)i);
        if (c == perde || c == izinli || lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_area_t a, x;
        lv_obj_get_coords(c, &a);
        if (lv_area_intersect(&x, &a, &ekran)) return true;
    }
    return !katman_bos(s_disp->sys_layer);
}

static int perde_k(int32_t y)
{
    if (!s_pd_k_azami || s_pd.y_acik == s_pd.y_kapali) return 0;
    float p = (float)(y - s_pd.y_kapali) / (float)(s_pd.y_acik - s_pd.y_kapali);
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    return (int)(p * (float)s_pd_k_azami + 0.5f);
}

/* perdenin açıklığı 0..1 (kapalı konum → açık konum) */
static float perde_p(int32_t y)
{
    if (s_pd.y_acik == s_pd.y_kapali) return 1.0f;
    float p = (float)(y - s_pd.y_kapali) / (float)(s_pd.y_acik - s_pd.y_kapali);
    return p < 0.0f ? 0.0f : (p > 1.0f ? 1.0f : p);
}
/* buğu karışımı: açıklıkla orantılı; görüntü yeni bittiyse 120 ms'de yumuşakça devreye girer */
static int perde_b(int32_t y, int64_t now)
{
    if (!s_pd_bugu_izin || !s_pd_bugu_tam) return 0;
    (void)now;
    return (int)(perde_p(y) * 32.0f + 0.5f);   /* buğulu görüntü tam karartmalı: karışım hem buğuyu hem karartmayı verir */
}
static void perde_bugu_ilerle(int64_t now)
{
    if (!s_pd_bugu_izin || s_pd_bugu_tam) return;
    if (bugu_adim(3000)) {
        s_pd_bugu_tam = true; s_pd_bugu_hazir_us = now; s_pd_bugu_nesil = s_alan_nesil;
        s_bugu.faz = 0;
    }
}

static void perde_ozet(const char* neden)
{
    if (!s_pd.obj) return;
    ESP_LOGI(TAG, "[perf] perde (%s): kare=%lu gonderim ort=%lu us en uzun=%lu us aralik=%lu us hazirlik=%lu ms arka=%s",
             neden, (unsigned long)s_pdf.kare, (unsigned long)(s_pdf.kare ? s_pdf.us / s_pdf.kare : 0),
             (unsigned long)s_pdf.max_us, (unsigned long)(s_pdf.ara_n ? s_pdf.ara_us / s_pdf.ara_n : 0),
             (unsigned long)(s_pdf.hazir_us / 1000), s_pdf.ayna ? "ayna" : "cizim");
    s_pd.obj = NULL;
}

static void perde_tik(lv_timer_t* t)
{
    (void)t;
    if (s_kip != KIP_PERDE) {                          /* dışarıdan durduruldu (ör. ekran geçişi kompozitor_durdur) */
        if (s_pd_tmr) lv_timer_pause(s_pd_tmr);
        perde_ozet("dis");
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (power_service_get_state() == POWER_STATE_DISPLAY_OFF || !co5300_rows_ok() ||
        (s_pd_son_tik_us && now - s_pd_son_tik_us > 500000) || !ust_cocuk_mu(s_pd.obj) ||
        perde_diger_gorunur(s_pd.obj, s_pd.izinli)) {
        kompozitor_perde_bitir(NULL);
        return;
    }
    if (!co5300_te_pencere() && s_pd_son_tik_us && now - s_pd_son_tik_us < 20000) return;   /* 2026-12-08 TE penceresi */
    s_pd_son_tik_us = now;
    /* animasyonlar bu karenin zamanına (LVGL anim zamanlayıcısı 16 ms, bu zamanlayıcı 15 ms: vuruşma olmasın) */
    lv_anim_refr_now();
    if (s_kip != KIP_PERDE || !ust_cocuk_mu(s_pd.obj)) {   /* animasyon bitişi perdeyi bitirmiş / silmiş olabilir */
        if (s_kip == KIP_PERDE) kompozitor_perde_bitir(NULL);
        return;
    }
    lv_obj_t* o = s_pd.obj;
    lv_obj_update_layout(o);                           /* yenileme zamanlayıcısı duruk: koordinatlar burada güncellenir */
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (a.x1 != s_pd_x || lv_area_get_width(&a) != s_pd_w || lv_area_get_height(&a) != s_pd_h) {
        kompozitor_perde_bitir(NULL);                  /* boyut / yatay konum değişti: görüntü geçersiz */
        return;
    }
    const int32_t py = a.y1;
    const int     b  = perde_b(py, now);
    const int     k  = (s_pd_bugu_izin && s_pd_bugu_tam) ? 0 : perde_k(py);   /* buğu hazırsa karartma onun içinde */
    if (py == s_pd_son_y && k == s_pd_son_k && b == s_pd_son_b) {
        perde_bugu_ilerle(now);
        if (now - s_pd_degisim_us > PERDE_DURGUN_US && !lv_anim_get(o, NULL)) kompozitor_perde_bitir(NULL);
        return;
    }
    EXT_RAM_BSS_ATTR static perde_ctx_t cc[2]; static int ci = 0;
    ci ^= 1;
    cc[ci].py = py; cc[ci].k = k; cc[ci].b = b;
    const int64_t t0 = esp_timer_get_time();
    if (s_pdf.son_us && t0 - s_pdf.son_us < 100000) { s_pdf.ara_us += (uint32_t)(t0 - s_pdf.son_us); s_pdf.ara_n++; }
    s_pdf.son_us = t0;
    if (co5300_push_rows_async(perde_satirlar, &cc[ci]) != ESP_OK) { kompozitor_perde_bitir(NULL); return; }
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    s_pdf.kare++; s_pdf.us += us;
    if (us > s_pdf.max_us) s_pdf.max_us = us;
    s_pd_son_y = py; s_pd_son_k = k; s_pd_son_b = b;
    s_pd_degisim_us = now;
    perde_bugu_ilerle(esp_timer_get_time());   /* kare gönderilirken (ekran_tx) UI boşta: buğunun bir dilimi */
}

bool kompozitor_cam_zemin(lv_obj_t* obj)
{
    if (!obj || !s_pd_bugu_izin) return false;
    if (!s_pd_bugu_tam) {                                /* buğu yarımsa bitir (kalan dilimler, birkaç ms) */
        if (s_bugu.faz == 0) return false;
        while (!bugu_adim(1000000)) {}
        s_pd_bugu_tam = true; s_pd_bugu_hazir_us = esp_timer_get_time(); s_pd_bugu_nesil = s_alan_nesil;
        s_bugu.faz = 0;
    }
    if (!s_cam_buf) {
        /* 2026-12-08 gece: pay 1 MB → 512 KB (menü önbelleği + seçicinin 3 kartı + kaydırma alanıyla boş ~1,3 MB kalıyor) */
        if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < (size_t)KH * SATIR_B + 512 * 1024) return false;
        s_cam_buf = (uint16_t*)heap_caps_aligned_alloc(16, (size_t)KH * SATIR_B, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_cam_buf) return false;
    }
    /* yarım çözünürlüklü, tam karartmalı buğu → tam çözünürlük (kompozitörün en açık karesiyle birebir: 2x en yakın) */
    const uint16_t* bh = (const uint16_t*)(s_alan + (size_t)2 * KH * SATIR_B);
    for (int y = 0; y < KH; y++) {
        const uint16_t* r = bh + (size_t)(y >> 1) * BHW;
        uint16_t* o = s_cam_buf + (size_t)y * KW;
        for (int x = 0; x < KW; x++) o[x] = r[x >> 1];
    }
    s_cam_dsc = {};
    s_cam_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_cam_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    s_cam_dsc.header.w      = KW;
    s_cam_dsc.header.h      = KH;
    s_cam_dsc.header.stride = SATIR_B;
    s_cam_dsc.data_size     = (uint32_t)KH * SATIR_B;
    s_cam_dsc.data          = (const uint8_t*)s_cam_buf;
    lv_obj_set_style_bg_image_src(obj, &s_cam_dsc, 0);
    lv_obj_set_style_bg_image_opa(obj, LV_OPA_COVER, 0);
    return true;
}

void kompozitor_cam_birak(lv_obj_t* obj)
{
    if (obj) lv_obj_set_style_bg_image_src(obj, NULL, 0);
    if (s_cam_buf) { lv_image_cache_drop(&s_cam_dsc); heap_caps_free(s_cam_buf); s_cam_buf = NULL; }
}

bool kompozitor_perde_etkin(const lv_obj_t* obj)
{
    return s_kip == KIP_PERDE && s_pd.obj && s_pd.obj == obj;
}

void kompozitor_perde_ayna_eskidi(void) { s_pd_ayna_eski = true; }

void kompozitor_perde_bitir(lv_obj_t* obj)
{
    if (s_kip != KIP_PERDE || (obj && obj != s_pd.obj)) return;
    if (s_pd_tmr) lv_timer_pause(s_pd_tmr);
    kompozitor_durdur();                               /* uçuştaki kare biter, LVGL tam ekranı bir kez çizer */
    perde_ozet("bitti");
}

static lv_obj_t* s_pd_arka_scr = NULL;
static bool      s_pd_ekran_olay = false;
static void ekran_yuklendi_cb(lv_event_t* e) { (void)e; s_alan_nesil++; }   /* başka ekran: eski arka plan geçersiz */
static uint32_t  s_pd_arka_nesil = 0;
static int64_t   s_pd_arka_us = 0;

bool kompozitor_perde_baslat(const kompozitor_perde_t* p)
{
    if (!p || !p->obj || s_komp_kapali) return false;
    if (s_kip == KIP_PERDE) {
        if (s_pd.obj == p->obj) return true;            /* aynı perdenin yeni hareketi: görüntü geçerli */
        kompozitor_perde_bitir(NULL);
    }
    if (s_kip != KIP_BOS) { s_pf.red++; return false; }
    if (!s_disp) s_disp = lv_display_get_default();
    lv_display_t* d = s_disp;
    if (!d || !d->top_layer || !d->act_scr) return false;
    if (!s_pd_ekran_olay) {
        lv_display_add_event_cb(d, ekran_yuklendi_cb, LV_EVENT_SCREEN_LOADED, NULL);
        lv_display_add_event_cb(d, ekran_yuklendi_cb, LV_EVENT_SCREEN_UNLOAD_START, NULL);
        s_pd_ekran_olay = true;
    }
    if (power_service_get_state() == POWER_STATE_DISPLAY_OFF || !co5300_rows_ok()) return false;
    if (d->scr_to_load || d->prev_scr) { s_pf.red++; return false; }
    /* alttaki ekran parmakla kaydırılıyorsa donmasın (perde jestleri dokunuşu sıfırlar, bu dal yalnız bant için) */
    for (lv_indev_t* i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if (lv_indev_get_scroll_obj(i)) { s_pf.red++; return false; }
    if (lv_obj_get_parent(p->obj) != d->top_layer) return false;
    if (perde_diger_gorunur(p->obj, p->izinli)) { s_pf.red++; return false; }
    lv_obj_update_layout(p->obj);
    lv_area_t a;
    lv_obj_get_coords(p->obj, &a);
    const int32_t w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    if (a.x1 < 0 || a.x2 > KW - 1 || (w & 1) || h <= 0 || h > ALAN_SATIR - KH) { s_pf.red++; return false; }
    if (!alan_hazir()) return false;

    s_pdf = {};
    const int64_t t0 = esp_timer_get_time();
    /* arka plan: perde ekranda değilse ve karartma zemini görünmüyorsa panelde zaten yalnız etkin ekran var (ayna);
     * aksi hâlde (ya da üst katmandan az önce bir şey kalktıysa) etkin ekran bir kez çizilir */
    const lv_area_t ekran = {0, 0, KW - 1, KH - 1};
    lv_area_t kes;
    const bool perde_ekranda  = lv_area_intersect(&kes, &a, &ekran);
    const bool izinli_gorunur = p->izinli && !lv_obj_has_flag(p->izinli, LV_OBJ_FLAG_HIDDEN);
    const uint8_t* ayna = (!perde_ekranda && !izinli_gorunur && !s_pd_ayna_eski) ? co5300_ayna(false) : NULL;
    s_pd_ayna_eski = false;
    /* 2026-12-08: perde ekrandayken (kapanış) arka plan, açılışta alınan görüntüden (s_alan ilk ekran) — arada başka
     * kip s_alan'a yazmadıysa, etkin ekran aynıysa ve 60 sn geçmediyse. Kapanış hazırlığı 121-143 ms ölçüldü; arka
     * planın çizimi bunun ~yarısı. Arka planda bu arada değişen (saat) kapanış bitince LVGL'le çizilir. */
    const bool arka_eski_gecerli = perde_ekranda && !izinli_gorunur && s_pd_arka_scr == d->act_scr &&
                                   s_pd_arka_nesil == s_alan_nesil && t0 - s_pd_arka_us < 60000000;
    if (ayna) memcpy(s_alan, ayna, (size_t)KH * SATIR_B);
    else if (!arka_eski_gecerli) ciz(d->act_scr, &ekran, s_alan);
    s_pd_arka_scr   = d->act_scr;
    s_pd_arka_nesil = s_alan_nesil;
    if (!arka_eski_gecerli) s_pd_arka_us = t0;
    s_pdf.ayna = ayna != NULL || arka_eski_gecerli;
    /* cam: perde görüntüsü zemin resmi olmadan (siyah) alınır; siyah = saydam, buğulu zemin kompozitörde konumdan
     * bağımsız (perdeyle kaymaz) */
    s_pd_cam = p->cam;
    if (!s_cam_kart) s_cam_kart = lv_color_16_16_mix(0xFFFF, 0x0000, CAM_KART_OPA);
    if (s_pd_cam) lv_obj_set_style_bg_image_src(p->obj, NULL, 0);
    /* perde kendi koordinatında (ekran dışında olabilir); köşeler siyah kalır, satır aralığıyla kesilir */
    ciz(p->obj, &a, s_alan + (size_t)KH * SATIR_B);
    s_pdf.hazir_us = (uint32_t)(esp_timer_get_time() - t0);
#if NAR_PERDE_BUGU
    /* perde görüntüsü ikinci ekranı aşmıyor (üçüncü ekran boş) ve karartmalı perde (bildirim / kontrol merkezi; bant değil) */
    s_pd_bugu_izin = h <= KH && p->karartma > 0;
    if (s_pd_bugu_izin) {
        if (arka_eski_gecerli && s_pd_bugu_tam && s_pd_bugu_nesil == s_alan_nesil) {
            s_pd_bugu_hazir_us = t0 - 1000000;         /* kapanış: açılışta hesaplanan buğu geçerli */
        } else {
            s_pd_bugu_tam = false;
            if (!bugu_baslat((const uint16_t*)s_alan, (uint16_t*)(s_alan + (size_t)2 * KH * SATIR_B), true,
                             (p->karartma * 16 + 127) / 255 > 15 ? 15 : (p->karartma * 16 + 127) / 255)) s_pd_bugu_izin = false;
        }
    }
#endif
    s_pd_son_b = -1;

    s_pd    = *p;
    s_pd_x  = a.x1; s_pd_w = w; s_pd_h = h;
    s_pd_r  = p->yaricap < 0 ? 0 : (p->yaricap > PERDE_R_AZAMI ? PERDE_R_AZAMI : p->yaricap);
    if (s_pd_r > w / 2) s_pd_r = w / 2;
    if (s_pd_r > h / 2) s_pd_r = h / 2;
    for (int i = 0; i < s_pd_r; i++) {
        const float r = (float)s_pd_r, dy = r - (float)i - 0.5f;
        s_pd_girinti[i] = (uint8_t)(r - sqrtf(r * r - dy * dy) + 0.5f);
    }
    s_pd_k_azami = (p->karartma * 16 + 127) / 255;
    if (s_pd_k_azami > 15) s_pd_k_azami = 15;
    /* ayna kullanıldıysa panel şu an tam bu görüntüde (perde ekran dışında, karartma yok): ilk kare gereksiz */
    s_pd_son_y = ayna && perde_k(a.y1) == 0 ? a.y1 : INT32_MIN;
    s_pd_son_k = ayna ? 0 : -1;
    s_pd_son_tik_us = 0;
    s_pd_degisim_us = t0;
    s_kip = KIP_PERDE;
    lvgl_durdur();
    if (!s_pd_tmr) s_pd_tmr = lv_timer_create(perde_tik, PIN_DISP_TE >= 0 ? 4 : NAR_KOMP_KARE_MS, NULL);
    if (!s_pd_tmr) { kompozitor_perde_bitir(NULL); return false; }
    co5300_te_kullan(true);
    lv_timer_resume(s_pd_tmr);
    lv_timer_ready(s_pd_tmr);
    return true;
}

#endif /* NAR_PERDE_KOMP */

#endif /* NAR_KOMPOZITOR */

/* 2026-12-07 kullanıcı: "her yer aynı mantıkta" — ekranın bütün dikey kaydırma kutularını bağla. Uygunluk kaydırma
 * başında kaydirma_uygun() ile denetlenir (uygun değilse eski LVGL yolu), bu yüzden bağlamak güvenli. Bağlanan kutu
 * LV_OBJ_FLAG_USER_1 ile işaretlenir (iki kez bağlanmasın). Sabit üst bant = kutunun üst kenarı (en çok UST_AZAMI). */
static void bagla_r(lv_obj_t* o, int derin)
{
    if (!o || derin > 8) return;
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_SCROLLABLE) && !lv_obj_has_flag(o, LV_OBJ_FLAG_USER_1)) {
        const lv_dir_t d = lv_obj_get_scroll_dir(o);
        if ((d & LV_DIR_VER) && !(d & LV_DIR_HOR)) {
            lv_area_t a; lv_obj_get_coords(o, &a);
            const int32_t ust = a.y1 < 0 ? 0 : a.y1;
            if (ust <= UST_AZAMI && lv_area_get_width(&a) == KW) {
                /* kompozitörle kayan listede kaydırma çubuğu yok (Ayarlar gibi); çubuk her karede LVGL çizimi ister */
                lv_obj_set_scrollbar_mode(o, LV_SCROLLBAR_MODE_OFF);
                kompozitor_kaydirma_bagla(o, ust);
            }
        }
    }
    const uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) bagla_r(lv_obj_get_child(o, (int32_t)i), derin + 1);
}
void kompozitor_ekrana_bagla(lv_obj_t* scr)
{
    if (!scr) return;
    lv_obj_update_layout(scr);
    bagla_r(scr, 0);
}

/* 2026-12-08 teşhis: temel kopya hızları (komut `komp olc`; ekran açık, UI görevinde çalışır) */
void kompozitor_olc(void (*yaz)(const char*))
{
    char m[160];
    uint8_t* ps = (uint8_t*)heap_caps_malloc((size_t)KH * SATIR_B, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t* ic = (uint8_t*)heap_caps_aligned_alloc(16, 8 * SATIR_B, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!ps || !ic) { yaz("[komp] olc: bellek yok"); if (ps) heap_caps_free(ps); if (ic) heap_caps_free(ic); return; }
    memset(ps, 0x5a, (size_t)KH * SATIR_B);
    int64_t t0 = esp_timer_get_time();
    for (int r = 0; r < KH; r++) memset(ic + (r & 7) * SATIR_B, 0, SATIR_B);
    const int64_t a = esp_timer_get_time() - t0;
    t0 = esp_timer_get_time();
    for (int r = 0; r < KH; r++) memcpy(ic + (r & 7) * SATIR_B, ps + (size_t)r * SATIR_B, SATIR_B);
    const int64_t b = esp_timer_get_time() - t0;
    t0 = esp_timer_get_time();
    for (int r = 0; r < KH; r++) cevir_kopya(ic + (r & 7) * SATIR_B, ps + (size_t)r * SATIR_B, KW);
    const int64_t c = esp_timer_get_time() - t0;
    t0 = esp_timer_get_time();
    for (int r = 0; r < KH; r++) lv_karart_kopya(ic + (r & 7) * SATIR_B, ps + (size_t)r * SATIR_B, KW, 128);
    const int64_t d = esp_timer_get_time() - t0;
    t0 = esp_timer_get_time();
    for (int r = 0; r < KH; r++) cevir_kopya(ic + (r & 7) * SATIR_B, ic + ((r + 1) & 7) * SATIR_B, KW);
    const int64_t e = esp_timer_get_time() - t0;
    snprintf(m, sizeof m, "[komp] tam kare (502 satir): memset ic %lld us | memcpy psram->ic %lld us | cevir psram->ic %lld us | karart psram->ic %lld us | cevir ic->ic %lld us",
             (long long)a, (long long)b, (long long)c, (long long)d, (long long)e);
    yaz(m);
    heap_caps_free(ps); heap_caps_free(ic);
    /* 2026-12-08: saf aktarım (doldurma ~0: siyah satır) ve tam doldurma (psram kopya) gönderim süreleri */
    if (co5300_rows_ok()) {
        int64_t s0 = esp_timer_get_time();
        for (int i = 0; i < 5; i++) co5300_push_rows([](uint8_t* d, int y, int n, void*) { (void)y; memset(d, 0, (size_t)n * SATIR_B); }, NULL);
        const int64_t f = (esp_timer_get_time() - s0) / 5;
        extern uint32_t co5300_son_push_us(void);
        snprintf(m, sizeof m, "[komp] gonderim tam kare siyah: %lld us/kare (te dahil), son gonderim %lu us", (long long)f,
                 (unsigned long)co5300_son_push_us());
        yaz(m);
    }
}
