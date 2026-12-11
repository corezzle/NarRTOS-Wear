/**
 * @file kompozitor.h
 * @brief 2026-12-07 kompozitör: uygulama geçişi ve dikey kaydırmada LVGL'i atlayan hızlı gönderim.
 *
 * Sorun: geçiş karesi ~30-36 ms, Ayarlar kaydırması ~42-60 ms (LVGL her karede tam ekranı yazılımla PSRAM'e çiziyor).
 * Çözüm: hareketin başında içerik BİR KEZ RGB565 görüntüye çizilir (PSRAM); hareket boyunca LVGL çizmez (geçersiz
 * kılma kapalı), sürücü her bant satırını görüntülerden ofsetle birleştirip (satır başına en çok iki kopya + bayt
 * çevirme) doğrudan gönderir. Hareket bitince LVGL'e dönülür ve tam ekran bir kez geçersiz kılınır.
 *
 *  - Geçiş: app_manager load_screen (MOVE_LEFT / MOVE_RIGHT). LVGL'in ekran yükleme mantığı (scr_to_load, olaylar,
 *    on_pause/on_resume sırası) aynen çalışır; kompozitör yalnız çizimi üstlenir, LVGL geçişi bitirince (scr_to_load
 *    NULL) kendiliğinden durur.
 *  - Kaydırma: kompozitor_kaydirma_bagla ile bağlanan kaydırma kutusu (Ayarlar). SCROLL_BEGIN'de üst sabit bant +
 *    görünür içerik çizilir; içerik halka önbellekte (içerik koordinatında) tutulur, kaydırma yönünde her karede
 *    birkaç satır önden çizilir. SCROLL_END'de LVGL'e dönülür.
 *
 *  - Sahne (2026-12-07, menü): kompozitor_sahne_baslat ile çağıran (launcher) her karede hazır görüntü listesi verir
 *    (simge başına o anki çapa ait opak RGB565 görüntü); ekran = üst sabit bant + siyah zemin + liste. LVGL kaydırma
 *    girişini/ivmesini yürütür, kompozitör yalnız çizer; bitişte çağıranın bitti() işlevi nesneleri günceller.
 *  - Sahne (2026-12-07, kadran seçici): kaydırma kutusu yok; hareketi (sürükleme + yaylanma) watchface yürütür,
 *    'suruyor' ile bildirir. Kartlar hazır kadran görüntüleri (LVGL karışımıyla birebir karartma), kenarlıklar
 *    kapsama maskesiyle, başlık / Edit düğmesi hazır görüntüyle.
 *
 * Koşul tutmazsa (üst katmanda görünür nesne, döndürme, bellek yok, ekran kapalı) hiçbir şey yapılmaz: eski yol.
 * NAR_KOMPOZITOR=0 (include/lv_conf.h): bu dosyadaki işlevler hiç çağrılmaz, eski yol birebir.
 * Tüm işlevler UI görevinden, LVGL kilidi tutularak çağrılır.
 */
#pragma once

#include "lvgl.h"

/* 2026-12-07 menü (launcher) kaydırma sahnesi: 1 = kompozitörde (hazır simge görüntüleri), 0 = eski LVGL yolu */
#ifndef NAR_MENU_KOMP
#define NAR_MENU_KOMP 1
#endif

/* 2026-12-07 kadran seçici kayması (sürükleme + yaylanma) sahnesi: 1 = kompozitörde (hazır kadran görüntüleri),
 * 0 = eski LVGL yolu (watchface_app.cpp) */
#ifndef NAR_SECICI_KOMP
#define NAR_SECICI_KOMP 1
#endif

#ifndef NAR_KOMP_GECIS_MS
#define NAR_KOMP_GECIS_MS 180  /* 2026-12-08: 80 → 180 ms; kullanıcı "yan geçişte buğu / cam" istedi, 80 ms'de (~5 kare) görünmüyor */
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if NAR_KOMPOZITOR
/** Geçişe hazırlık: eski ve yeni ekranı PSRAM'e çizer. yon=+1 yeni ekran sağdan gelir (MOVE_LEFT), -1 soldan
 *  (MOVE_RIGHT). false: koşul yok, LVGL yolu kullanılmalı. lv_screen_load_anim'den ÖNCE çağrılır. */
bool kompozitor_gecis_hazirla(lv_obj_t* eski, lv_obj_t* yeni, int yon);
/** lv_screen_load_anim'den SONRA: LVGL yeni ekranı yüklemeye başladıysa (scr_to_load == yeni) kompozitör çizimi
 *  devralır; başlamadıysa hazırlık bırakılır. */
void kompozitor_gecis_baslat(lv_obj_t* yeni, uint32_t sure_ms);
/** 2026-12-08: büyüyerek açılışın kaynağı (menüde dokunulan simge). Bir sonraki geçiş için; NULL = temizle. */
void kompozitor_gecis_kaynak(const lv_area_t* a);
/** Hazırlanan geçişin süresi (ms): açılış 300, kapanış 250, kayma NAR_KOMP_GECIS_MS. */
uint32_t kompozitor_gecis_ms(void);
/** Etkin geçiş/kaydırma varsa bitir: LVGL çizimine dön, tam ekran geçersiz kıl. Boştayken hiçbir şey yapmaz. */
void kompozitor_durdur(void);
/** 2026-12-10: kompozitor_durdur + kismi yenileme yerine tam ekran (ayni ekranda gorunum degisirken). */
void kompozitor_durdur_tam(void);
/** 2026-12-10: ayni ekrandaki iki tam ekran gorunum arasinda kayma (yon 1: yeni sagdan, -1: soldan). true: kompozitor
 *  ustlendi, nesneler son durumda (eski gizli, yeni x=0). false: cagiran LVGL animasyonunu kullanir. */
bool kompozitor_gorunum_gecis(lv_obj_t* eski, lv_obj_t* yeni, int yon, uint32_t sure_ms);
/** 2026-12-08 teşhis: kompozitörü kapat/aç (kapalıyken her şey LVGL yolu). */
void kompozitor_etkin(bool acik);
bool kompozitor_etkin_mi(void);
bool kompozitor_aktif(void);
/** Dikey kaydırma kutusunu kaydırma önbelleğine bağla. sabit_ust_px: ekranın üstünde kaydırmayla hareket etmeyen
 *  bant (başlık), en çok 128 px. Kutu tam genişlikte olmalı; uygunluk her SCROLL_BEGIN'de yeniden denetlenir. */
/* Ekrandaki bütün dikey kaydırma kutularını bağlar (uygunluk kaydırma başında denetlenir). */
void kompozitor_ekrana_bagla(lv_obj_t* scr);
void kompozitor_olc(void (*yaz)(const char*));
void kompozitor_kaydirma_bagla(lv_obj_t* kaydirma, int32_t sabit_ust_px);
/** 2026-12-08: yatay, 2 sayfalı (her biri tam ekran) kaydırma kutusu (Workout canlı ekranı). sabit_alt_px: altta
 *  sayfayla kaymayan bant (sayfa noktaları). Uygunluk her SCROLL_BEGIN'de denetlenir. */
void kompozitor_yatay_bagla(lv_obj_t* sayfalar, int32_t sabit_alt_px);
/** 2026-12-07 sahne (menü kaydırması): LVGL çizmez; her karede çağıranın verdiği hazır görüntü listesi doğrudan
 *  bantlara yazılır. Ekran = üst sabit bant (kaydırma başında bir kez ekrandan yakalanır) + altında siyah zemin + liste
 *  (sırayla, sonraki üstte). Görüntüler opak RGB565 (LVGL yerel sırası), siyah zemine önceden karışık; sp satır başına
 *  görünür [x0, x1) aralığını verir (aralık dışı saydam sayılır), NULL = tüm satır opak. */
typedef struct {
    const uint16_t* px;     /* w x h piksel, satır = w piksel */
    const uint16_t* sp;     /* 2 x h: satır başına [x0, x1); NULL = tüm satır */
    /* 2026-12-07 seçici: KOMP_SPR_ALFA için kapsama (w x h, A8); diğer kiplerde NULL */
    const uint8_t*  al;
    int16_t  x, y;          /* ekran konumu (sol üst) */
    uint16_t w, h;
    uint8_t  opa;           /* 255: düz kopya; 3..254: siyaha solma (renk ölçeği); ≤ LV_OPA_MIN: çizilmez */
    uint8_t  kip;           /* KOMP_SPR_* (0 = eski davranış) */
    uint16_t renk;          /* KOMP_SPR_ALFA: tek renk (RGB565, LVGL yerel sırası) */
    uint16_t yaricap;       /* KOMP_SPR_ALFA: köşe karesi kenarı (kenarlığın dış yarıçapı), px */
    uint16_t kw;            /* 2026-12-08 KOMP_SPR_OLCEK: kaynak boyu (px/sp kaynakta; w x h ekrandaki boy) */
    uint16_t kh;
    uint16_t _bos;          /* dolgu yok: kareler memcmp ile karşılaştırılır */
} kompozitor_sprite_t;

/* kompozitor_sprite_t.kip */
enum {
    KOMP_SPR_SOLGUN   = 0,  /* opa < 255: renk ölçeği (o/255, yuvarlamalı) — menü */
    /* 2026-12-07 seçici: LVGL'in RGB565 görüntü karışımının siyah zemindeki birebir karşılığı
     * (lv_color_16_16_mix(kaynak, 0, opa): 5 bit karışım payı (opa+4)>>3; opa ≥ LV_OPA_MAX düz kopya) */
    KOMP_SPR_LVKARART = 1,
    /* 2026-12-07 seçici: px yok; 'renk' altındaki satıra 'al' kapsamasıyla karıştırılır (LVGL kenarlık çiziminin
     * birebir karşılığı: köşe karelerinde (yaricap) kapsama x opa (LV_OPA_MIX2), düz kenarlarda doğrudan opa;
     * opa ≥ LV_OPA_MAX'ta maske değeri / düz renk). Köşe kareleri 'yaricap' alanından. */
    KOMP_SPR_ALFA     = 2,
    /* 2026-12-07 seçici: KOMP_SPR_LVKARART'ın altındakiyle karışan hâli (lv_color_16_16_mix(kaynak, alt, opa));
     * altı siyah olan piksellerde LVKARART ile aynı (ve aynı hızda). Üst üste binen kartlar için. */
    KOMP_SPR_LVKARISIM = 3,
    /* 2026-12-08 menü (Apple: simge her karede tam boyuna akıcı ölçeklenir): px/sp kw x kh kaynak, ekranda w x h;
     * çift doğrusal örnekleme, siyah zemine opak; sp dışındaki kaynak pikselleri siyah sayılır (kenar yumuşar). */
    KOMP_SPR_OLCEK    = 4,
};

/* kompozitor_sahne_t.tur: [perf] satırında ayrı sayaçlar */
enum { KOMP_SAHNE_MENU = 0, KOMP_SAHNE_SECICI = 1, KOMP_SAHNE_TUR_N = 2 };

typedef struct {
    lv_obj_t* kaydirma;     /* ekranın doğrudan çocuğu olan kaydırma kutusu (SCROLL_END / sürüyor denetimi).
                             * 2026-12-07 seçici: NULL olabilir → 'ekran' + 'suruyor' kullanılır (kaydırma kutusu yok;
                             * hareketi çağıran yürütür, ekrandaki nesnelerin uygunluğunu çağıran denetler). */
    int32_t   ust;          /* üst sabit bant yüksekliği (≤ 128 px), kutunun üst kenarına eşit ya da küçük */
    /* UI görevi, her kare: listeyi doldurur, kirp'e çizim alanını (ekran koordinatı) yazar. Dönüş: öğe sayısı;
     * < 0 → sahne biter, LVGL'e dönülür (eksik görüntü / bellek yok). */
    int  (*kare)(void* ctx, kompozitor_sprite_t* liste, int azami, lv_area_t* kirp);
    /* Sahne bittiğinde (her nedenle), LVGL çizimi açılmadan hemen önce: nesneleri gerçek duruma getir. */
    void (*bitti)(void* ctx);
    void* ctx;
    /* 2026-12-07 seçici (kaydirma == NULL iken zorunlu): */
    lv_obj_t* ekran;        /* sahnenin ekranı (etkin ekran olmalı; zemin opak siyah) */
    bool (*suruyor)(void* ctx);   /* her kare: hareket sürüyor mu (3 ardışık false → sahne biter) */
    uint8_t tur;            /* KOMP_SAHNE_* */
} kompozitor_sahne_t;

/** SCROLL_BEGIN içinden (seçici: kaydirma NULL, hareket başında). Koşullar (genel_kosul, kutunun üstünde/altında içerik bölgesine binen görünür kardeş yok,
 *  ekran zemini opak siyah) tutmazsa false: eski yol. */
bool kompozitor_sahne_baslat(const kompozitor_sahne_t* s);

/** 5 sn [perf] raporu: "[perf] kompozitor ..." satırı (yalnız iş olduysa), sayaçlar sıfırlanır. */
void kompozitor_perf_yaz(void);
#endif

/* ─── 2026-12-07 perde kipi (bildirim bandı, Bildirim Merkezi, Kontrol Merkezi) ────────────────────────────────────
 * Perde (lv_layer_top'un doğrudan çocuğu, dikey kayan nesne) hareket ederken LVGL çizmez: hareketin başında arka plan
 * (perde ekranda değilse panelin aynası co5300_ayna(), değilse etkin ekranın bir kez çizimi) ve perdenin kendisi bir
 * kez RGB565 görüntüye çizilir (PSRAM, kompozitörün mevcut alanı: satır 0..501 arka plan, 502.. perde). Her karede
 * perdenin GERÇEK konumu nesneden okunur (LVGL animasyonu / parmak sürüklemesi nesneyi taşımaya devam eder, isabet
 * testi doğru kalır), satırlar arka plan + perde (köşe yarıçapı satır aralığıyla) olarak birleştirilip beklemesiz
 * gönderilir. Arka plan perdenin açıklığıyla orantılı karartılır (RGB565 kaydırmalarla, 1/16 adım). Hareket bitince
 * çağıran kompozitor_perde_bitir() der: LVGL'e dönülür, tam ekran bir kez çizilir.
 * NAR_PERDE_KOMP=0 → işlevler boş (perde hareketleri eskisi gibi LVGL'de çizilir). */
#ifndef NAR_PERDE_KOMP
#define NAR_PERDE_KOMP 1
#endif

typedef struct {
    lv_obj_t* obj;          /* perde: lv_layer_top'un doğrudan çocuğu, ekran içinde tam yatay (x ≥ 0, x + w ≤ 410) */
    lv_obj_t* izinli;       /* üst katmanda görünmesine izin verilen ikinci nesne (CC karartma zemini; çizilmez), NULL */
    int16_t   yaricap;      /* perdenin köşe yarıçapı (dört köşe), 0..64 */
    int16_t   y_acik;       /* karartma ilerlemesi: perde y'si bu değerdeyken tam karartma */
    int16_t   y_kapali;     /* bu değerdeyken karartma yok */
    uint8_t   karartma;     /* tam açıkken arka plan karartması (opaklık 0..255), 0 = yok */
    bool      cam;          /* 2026-12-08 Apple cam görünümü: perdenin siyah pikselleri saydam, altta buğulu arka plan;
                             * beyaz %18 (opa 46) kartlar cam kart (NC_CAM_OPA) */
} kompozitor_perde_t;

#if NAR_KOMPOZITOR && NAR_PERDE_KOMP
/** Hareket başında (UI görevi, LVGL kilidi). Aynı perde için zaten etkinse hiçbir şey yapmaz, true. Koşul tutmazsa
 *  (ekran kapalı, ekran geçişi / kaydırma sürüyor, üst katmanda başka görünür nesne, başka kompozitör işi) false:
 *  hareket LVGL'de çizilir. */
bool kompozitor_perde_baslat(const kompozitor_perde_t* p);
/** obj için etkinse (obj NULL: hangi perde olursa) LVGL çizimine dön. Perde silinmeden / gizlenmeden ÖNCE çağrılır. */
void kompozitor_perde_bitir(lv_obj_t* obj);
/** 2026-12-08 cam: perde açık konumda oturunca (LVGL çizecek) buğulu arka planı perdenin zemin resmi yapar
 *  (tam çözünürlük, PSRAM ~411 KB). Buğu hazır değilse false (zemin siyah kalır). */
bool kompozitor_cam_zemin(lv_obj_t* obj);
/** Perde kapanırken: zemin resmini kaldırır, belleği bırakır. */
void kompozitor_cam_birak(lv_obj_t* obj);
bool kompozitor_perde_etkin(const lv_obj_t* obj);
/** Üst katmandan bir nesne az önce kaldırıldı / gizlendi (panel aynası onu hâlâ içerebilir): sonraki perde başlangıcı
 *  arka planı aynadan almaz, çizer. */
void kompozitor_perde_ayna_eskidi(void);
#else
static inline bool kompozitor_perde_baslat(const kompozitor_perde_t* p) { (void)p; return false; }
static inline void kompozitor_perde_bitir(lv_obj_t* obj) { (void)obj; }
static inline bool kompozitor_cam_zemin(lv_obj_t* obj) { (void)obj; return false; }
static inline void kompozitor_cam_birak(lv_obj_t* obj) { (void)obj; }
static inline bool kompozitor_perde_etkin(const lv_obj_t* obj) { (void)obj; return false; }
static inline void kompozitor_perde_ayna_eskidi(void) {}
#endif

#ifdef __cplusplus
}
#endif
