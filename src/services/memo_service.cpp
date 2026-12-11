/**
 * @file memo_service.cpp
 * @brief Sesli not kaydı ve telefona sunma. Bkz. memo_service.h.
 *
 * Kaynaklar (2026-12-09 araştırma):
 *  - IMA ADPCM: IMA "Recommended Practices for Enhancing Digital Audio Compatibility" (1992) adım/indeks tabloları;
 *    WAV kabı Microsoft "Multimedia Standards Update" (1994) WAVE_FORMAT_IMA_ADPCM 0x0011, blok başlığı 4 B.
 *  - Captive portal + Wi-Fi QR: card_paste_service (ESP-IDF examples/protocols/http_server/captive_portal kalıbı,
 *    ZXing "WIFI:T:WPA;S:..;P:..;;" biçimi).
 */
#include "memo_service.h"
#include "mic_service.h"
#include "face_upload_service.h"
#include "shine.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_pm.h>
#include <esp_spiffs.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <nvs.h>

static const char* TAG = "Memo";

#define MEMO_FS        48000            /* 2026-12-09 kullanıcı: 48 kHz MP3 96 kbps */
#define MEMO_KBPS      96
#define MEMO_WBUF      4096
/* eski (ilk sürüm) 16 kHz IMA ADPCM .wav kayıtları: yalnız listeleme / sunma */
#define ADPCM_FS       16000
#define ADPCM_BLOCK    256
#define ADPCM_SPB      505
#define ADPCM_HDR      60
static int s_quality = 1;                /* Shine: 1 = psikoakustik model açık (yavaş), 0 = kapalı */

/* ── ayarlar ─────────────────────────────────────────────────────────────── */
static int s_ch = -1, s_gain = -1;
static void ayar_yukle(void)
{
    if (s_ch > 0) return;
    s_ch = 3; s_gain = 8;
    nvs_handle_t h; uint8_t v;
    if (nvs_open("memo", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, "kanal", &v) == ESP_OK && v >= 1 && v <= 4) s_ch = v;
        if (nvs_get_u8(h, "kazanc", &v) == ESP_OK && v >= 1 && v <= 64) s_gain = v;
        nvs_close(h);
    }
}
static void ayar_yaz(const char* k, uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open("memo", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, k, v); nvs_commit(h); nvs_close(h); }
}
void memo_set_channel(int ch) { ayar_yukle(); if (ch >= 1 && ch <= 4) { s_ch = ch; ayar_yaz("kanal", (uint8_t)ch); } }
int  memo_get_channel(void) { ayar_yukle(); return s_ch; }
void memo_set_gain(int g) { ayar_yukle(); if (g >= 1 && g <= 64) { s_gain = g; ayar_yaz("kazanc", (uint8_t)g); } }
int  memo_get_gain(void) { ayar_yukle(); return s_gain; }
void memo_set_quality(int q) { s_quality = q ? 1 : 0; }
int  memo_get_quality(void) { return s_quality; }

/* Depo hazır mı? İlk kullanımda biçimlendirme 20-40 sn sürebilir: arayüz görevini bloklamamak için arka planda. */
static volatile bool s_hazirlaniyor = false;
static bool depo_hazir(void)
{
    if (esp_spiffs_mounted("assets")) return true;
    if (!s_hazirlaniyor) {
        s_hazirlaniyor = true;
        xTaskCreatePinnedToCore([](void*) { face_upload_prepare_store(); s_hazirlaniyor = false; vTaskDelete(NULL); }, "memo_fs", 4096, NULL, 2, NULL, 1);
    }
    return false;
}

/* ── dosya listesi ───────────────────────────────────────────────────────── */
/* Ad: r<5 rakam no>_<8 onaltılık unix sn>.mp3 (.wav = ilk sürümün ADPCM kayıtları). SPIFFS dosya saati tutmuyor (st_mtime -1). */
static bool mp3_mi(const char* n) { return strcmp(n + 15, ".mp3") == 0; }
static bool ad_gecerli(const char* n)
{
    if (!n || strlen(n) != 19 || n[0] != 'r' || n[6] != '_' || (strcmp(n + 15, ".wav") != 0 && strcmp(n + 15, ".mp3") != 0)) return false;
    for (int i = 1; i < 6; i++) if (n[i] < '0' || n[i] > '9') return false;
    for (int i = 7; i < 15; i++) if (!((n[i] >= '0' && n[i] <= '9') || (n[i] >= 'a' && n[i] <= 'f'))) return false;
    return true;
}
static uint32_t ad_zamani(const char* n) { return (uint32_t)strtoul(n + 7, NULL, 16); }
static uint32_t sure_sn(const char* n, uint32_t bytes)
{
    if (mp3_mi(n)) return (uint32_t)((uint64_t)bytes * 8 / (MEMO_KBPS * 1000));
    return bytes <= ADPCM_HDR ? 0 : (uint32_t)((uint64_t)(bytes - ADPCM_HDR) / ADPCM_BLOCK * ADPCM_SPB / ADPCM_FS);
}

static volatile bool s_rec = false;
static char s_cur[24] = "";

int memo_list(memo_info_t* out, int max)
{
    if (!depo_hazir()) return 0;
    DIR* d = opendir("/spiffs");
    if (!d) return 0;
    int n = 0; struct dirent* e;
    while ((e = readdir(d)) && n < max) {
        if (!ad_gecerli(e->d_name)) continue;
        if (s_rec && strcmp(e->d_name, s_cur) == 0) continue;   /* yazılmakta olan kayıt listelenmez */
        char p[48]; snprintf(p, sizeof p, "/spiffs/%.31s", e->d_name);
        struct stat st; if (stat(p, &st) != 0) continue;
        memo_info_t* m = &out[n++];
        strlcpy(m->name, e->d_name, sizeof m->name);
        m->bytes = (uint32_t)st.st_size; m->secs = sure_sn(e->d_name, m->bytes); m->mtime = ad_zamani(e->d_name);
    }
    closedir(d);
    /* en yeni önce: numara büyükten küçüğe */
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && atoi(out[j].name + 1) > atoi(out[j - 1].name + 1); j--) {
        memo_info_t t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
    }
    return n;
}

bool memo_delete(const char* name)
{
    if (!name || !ad_gecerli(name) || (s_rec && strcmp(name, s_cur) == 0)) return false;
    char p[48]; snprintf(p, sizeof p, "/spiffs/%.31s", name);
    const bool ok = unlink(p) == 0;
    ESP_LOGI(TAG, "sil %s: %s", name, ok ? "ok" : strerror(errno));
    return ok;
}

static size_t bos_yer(void)
{
    size_t tot = 0, used = 0;
    if (esp_spiffs_info("assets", &tot, &used) != ESP_OK || used > tot) return 0;
    return tot - used;
}
uint32_t memo_free_secs(void)
{
    if (!depo_hazir()) return 0;
    const size_t f = bos_yer();
    return f <= MEMO_MIN_FREE ? 0 : (uint32_t)((uint64_t)(f - MEMO_MIN_FREE) * 8 / (MEMO_KBPS * 1000));
}

/* En eski (en küçük numaralı) kaydı sil; yazılmakta olan hariç. */
static bool en_eskiyi_sil(void)
{
    DIR* d = opendir("/spiffs");
    if (!d) return false;
    int en = -1; char ad[24] = ""; struct dirent* e;
    while ((e = readdir(d))) {
        if (!ad_gecerli(e->d_name) || strcmp(e->d_name, s_cur) == 0) continue;
        const int k = atoi(e->d_name + 1);
        if (en < 0 || k < en) { en = k; strlcpy(ad, e->d_name, sizeof ad); }
    }
    closedir(d);
    if (en < 0) return false;
    char p[48]; snprintf(p, sizeof p, "/spiffs/%.31s", ad);
    ESP_LOGW(TAG, "yer az: en eski kayit siliniyor %s", ad);
    return unlink(p) == 0;
}

static int sonraki_no(void)
{
    DIR* d = opendir("/spiffs");
    int mx = 0; struct dirent* e;
    if (d) { while ((e = readdir(d))) if (ad_gecerli(e->d_name)) { const int k = atoi(e->d_name + 1); if (k > mx) mx = k; } closedir(d); }
    return mx + 1;
}

/* ── MP3 kodlayıcı (Shine, LGPL; lib/shine) ─────────────────────────────────────────────────────────────
 * İki görev (2026-12-09): Shine kalite 1 (psikoakustik model) ~20 KB yığın ister (xtensa -fstack-usage: short_model
 * 9,3 KB + analyse_in 8,2 KB iç içe); 16 KB dahili yığını taşırıp yığını bozdu (kesme bekçisi, kilit bozuk).
 *  - kodlayıcı "memo_enc": yığın PSRAM'de 32 KB; mikrofon akışı + Shine, MP3 baytları PSRAM halkasına. Flaşa dokunmaz.
 *  - yazıcı "memo_yaz": yığın dahili 4 KB; halkayı SPIFFS'e yazar, yer yönetimi, dosyayı kapatır / siler. */
#define MEMO_RING      (96 * 1024)     /* ~8 sn tampon (12 KB/sn); SPIFFS çöp toplama duraklamalarını karşılar */
typedef struct {
    FILE*    f;
    shine_t  sh;
    int      spp;                      /* shine_samples_per_pass (1152) */
    int16_t* pcm; int npcm;
    uint8_t* ring; volatile uint32_t head, tail;
    uint8_t* wbuf;
    volatile bool enc_done, ok;
    uint32_t samples, bytes;
    uint32_t enc_us;                   /* toplam kodlama süresi (işlemci payı ölçümü) */
    TaskHandle_t enc_task;
} enc_t;

static volatile bool s_stop = false;
static char s_err[48] = "";

/* kodlayıcı tarafı: halkaya yaz (doluysa yazıcıyı en çok 3 sn bekle) */
static void cikti(enc_t* z, const uint8_t* d, int n)
{
    if (n <= 0 || !z->ok) return;
    for (int bek = 0; z->head - z->tail + (uint32_t)n > MEMO_RING; bek++) {
        if (bek > 300 || !z->ok) { if (z->ok) snprintf(s_err, sizeof s_err, "Storage too slow"); z->ok = false; return; }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    for (int i = 0; i < n; i++) z->ring[(z->head + (uint32_t)i) % MEMO_RING] = d[i];
    z->head = z->head + (uint32_t)n;
}

static void kodla_gecis(enc_t* z)
{
    int16_t* ch[1] = { z->pcm };
    int w = 0;
    const int64_t t0 = esp_timer_get_time();
    unsigned char* o = shine_encode_buffer(z->sh, ch, &w);
    z->enc_us += (uint32_t)(esp_timer_get_time() - t0);
    cikti(z, o, w);
    z->npcm = 0;
}

static enc_t* s_z = NULL;
static volatile int s_level = 0;
static int64_t s_t0 = 0;
static volatile uint32_t s_ms = 0;

static bool sink(const int16_t* pcm, int n, void* ctx)
{
    enc_t* z = (enc_t*)ctx;
    int pk = 0;
    for (int i = 0; i < n && z->ok; i++) {
        const int a = pcm[i] < 0 ? -pcm[i] : pcm[i]; if (a > pk) pk = a;
        z->pcm[z->npcm++] = pcm[i]; z->samples++;
        if (z->npcm == z->spp) kodla_gecis(z);
    }
    s_level = pk * 100 / 32768;
    s_ms = (uint32_t)((esp_timer_get_time() - s_t0) / 1000);
    return z->ok && !s_stop;
}

static volatile bool s_saved = false;
static esp_pm_lock_handle_t s_pm = NULL;
static shine_config_t s_cfg;

/* yazıcı tarafı: halkadan parça al, SPIFFS'e yaz; yer azalınca en eskiyi sil */
static bool parca_yaz(enc_t* z, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) z->wbuf[i] = z->ring[(z->tail + i) % MEMO_RING];
    if (fwrite(z->wbuf, 1, n, z->f) != n) {
        if (!en_eskiyi_sil() || fwrite(z->wbuf, 1, n, z->f) != n) { snprintf(s_err, sizeof s_err, "Storage full"); return false; }
    }
    z->tail = z->tail + n; z->bytes += n;
    while (bos_yer() < MEMO_MIN_FREE) {
        if (!en_eskiyi_sil()) { snprintf(s_err, sizeof s_err, "Storage full"); return false; }
    }
    return true;
}

static void yazici_gorevi(void*)
{
    enc_t* z = s_z;
    while (true) {
        const uint32_t have = z->head - z->tail;
        if (have >= MEMO_WBUF || (z->enc_done && have > 0)) {
            if (z->ok || z->enc_done) {
                if (!parca_yaz(z, have < MEMO_WBUF ? have : MEMO_WBUF)) { z->ok = false; z->tail = z->head; }
            } else z->tail = z->head;
            continue;
        }
        if (z->enc_done) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    char p[48]; snprintf(p, sizeof p, "/spiffs/%.31s", s_cur);
    fclose(z->f);
    const uint32_t sn = z->samples / MEMO_FS;
    if (z->bytes >= 1024 && z->samples >= MEMO_FS / 2) {
        s_saved = true;
        ESP_LOGI(TAG, "kaydedildi %s: %lu sn, %lu KB, kodlama payi %%%lu%s", s_cur, (unsigned long)sn, (unsigned long)(z->bytes / 1024),
                 (unsigned long)(z->samples ? (uint64_t)z->enc_us * MEMO_FS / 10000 / z->samples : 0), s_err[0] ? " (hata, durdu)" : "");
    } else {
        unlink(p);
        ESP_LOGW(TAG, "kayit cok kisa/bos, silindi (%lu ornek)", (unsigned long)z->samples);
    }
    ESP_LOGI(TAG, "yigin bos: yazici %u B", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    heap_caps_free(z->pcm); heap_caps_free(z->wbuf); heap_caps_free(z->ring); heap_caps_free(z); s_z = NULL;
    if (s_pm) esp_pm_lock_release(s_pm);
    s_level = 0; s_cur[0] = 0; s_rec = false;
    vTaskDelete(NULL);
}

static void kodlayici_gorevi(void*)
{
    enc_t* z = s_z;
    ayar_yukle();
    z->sh = shine_initialise(&s_cfg);
    if (!z->sh) snprintf(s_err, sizeof s_err, "Encoder error");
    else {
        z->spp = shine_samples_per_pass(z->sh);
        if (z->spp > SHINE_MAX_SAMPLES) z->spp = SHINE_MAX_SAMPLES;
        const esp_err_t e = mic_service_stream(s_ch, s_gain, 1, MEMO_MAX_S, &s_stop, sink, z);
        if (e != ESP_OK && !s_err[0]) snprintf(s_err, sizeof s_err, "Microphone error");
        if (z->ok && z->npcm) { while (z->npcm < z->spp) z->pcm[z->npcm++] = 0; kodla_gecis(z); }
        if (z->ok) { int w = 0; unsigned char* o = shine_flush(z->sh, &w); cikti(z, o, w); }
        shine_close(z->sh);
    }
    ESP_LOGI(TAG, "yigin bos: kodlayici %u B", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    z->enc_done = true;
    vTaskDeleteWithCaps(NULL);
}

esp_err_t memo_record_start(void)
{
    if (s_rec) return ESP_OK;
    s_err[0] = 0;
    if (!depo_hazir()) { snprintf(s_err, sizeof s_err, "Preparing storage, try again"); return ESP_ERR_INVALID_STATE; }
    while (bos_yer() < MEMO_MIN_FREE + 96 * 1024) if (!en_eskiyi_sil()) break;
    if (bos_yer() < MEMO_MIN_FREE + 24 * 1024) { snprintf(s_err, sizeof s_err, "Storage full"); return ESP_ERR_NO_MEM; }
    shine_config_t cfg = {};
    cfg.wave.channels = 1; cfg.wave.samplerate = MEMO_FS;
    shine_set_config_mpeg_defaults(&cfg.mpeg);
    cfg.mpeg.mode = SHINE_MONO; cfg.mpeg.bitrate = MEMO_KBPS; cfg.mpeg.quality = s_quality;
    enc_t* z = (enc_t*)heap_caps_calloc(1, sizeof(enc_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t* wb = (uint8_t*)heap_caps_malloc(MEMO_WBUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t* rg = (uint8_t*)heap_caps_malloc(MEMO_RING, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t* pc = (int16_t*)heap_caps_malloc(SHINE_MAX_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!z || !wb || !rg || !pc || shine_check_config(MEMO_FS, MEMO_KBPS) < 0) {
        heap_caps_free(z); heap_caps_free(wb); heap_caps_free(rg); heap_caps_free(pc); snprintf(s_err, sizeof s_err, "No memory"); return ESP_ERR_NO_MEM;
    }
    s_cfg = cfg;
    const time_t now = time(NULL);
    snprintf(s_cur, sizeof s_cur, "r%05d_%08lx.mp3", sonraki_no() % 100000, (unsigned long)(now > 1700000000 ? (uint32_t)now : 0));
    char p[48]; snprintf(p, sizeof p, "/spiffs/%.31s", s_cur);
    z->f = fopen(p, "wb");
    if (!z->f) { heap_caps_free(z); heap_caps_free(wb); heap_caps_free(rg); heap_caps_free(pc); s_cur[0] = 0; snprintf(s_err, sizeof s_err, "Storage error"); return ESP_FAIL; }
    z->pcm = pc; z->wbuf = wb; z->ring = rg; z->ok = true;
    s_z = z; s_stop = false; s_saved = false; s_level = 0; s_ms = 0; s_t0 = esp_timer_get_time();
    if (!s_pm) esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "memo", &s_pm);
    if (s_pm) esp_pm_lock_acquire(s_pm);
    s_rec = true;
    TaskHandle_t enc = NULL;
    const bool ok1 = xTaskCreatePinnedToCoreWithCaps(kodlayici_gorevi, "memo_enc", 32768, NULL, 6, &enc, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    const bool ok2 = ok1 && xTaskCreatePinnedToCore(yazici_gorevi, "memo_yaz", 4096, NULL, 5, NULL, 0) == pdPASS;
    if (!ok2) {
        if (ok1) { s_stop = true; z->ok = false; while (!z->enc_done) vTaskDelay(pdMS_TO_TICKS(20)); }
        s_rec = false; fclose(z->f); unlink(p); heap_caps_free(pc); heap_caps_free(wb); heap_caps_free(rg); heap_caps_free(z); s_z = NULL; s_cur[0] = 0;
        if (s_pm) esp_pm_lock_release(s_pm);
        snprintf(s_err, sizeof s_err, "No memory");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "kayit basladi: %s, %d Hz %d kbps kalite %d (bos %u KB)", s_cur, MEMO_FS, MEMO_KBPS, s_quality, (unsigned)(bos_yer() / 1024));
    return ESP_OK;
}

void        memo_record_stop(void) { s_stop = true; }
bool        memo_recording(void) { return s_rec; }
uint32_t    memo_record_ms(void) { return s_ms; }
int         memo_level(void) { return s_level; }
const char* memo_last_error(void) { return s_err; }
bool        memo_take_saved(void) { const bool v = s_saved; s_saved = false; return v; }

/* ── telefon sayfası ─────────────────────────────────────────────────────── */
static const char k_memo_page[] =
    "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>NAR Voice Memos</title><style>body{font-family:-apple-system,sans-serif;margin:16px;background:#000;color:#fff}"
    "h1{margin:4px 0 14px}.c{background:#1c1c1e;border-radius:16px;padding:14px;margin-bottom:12px}"
    ".t{font-size:17px;font-weight:600}.s{color:#999;font-size:14px;margin-top:2px}.r{display:flex;gap:8px;margin-top:10px}"
    "button,a.b{flex:1;font-size:16px;padding:11px;border-radius:12px;border:0;text-align:center;text-decoration:none;color:#fff;background:#0a84ff}"
    "a.b{background:#3a3a3c}button.d{background:#3a3a3c;color:#ff453a;flex:0 0 84px}button.p{background:#ff375f}"
    "audio{width:100%;margin-top:10px}#e{color:#999}</style></head><body><h1>Voice Memos</h1><div id=l><p id=e>Loading...</p></div>"
    "<script>"
    "const ST=[7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,"
    "253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,"
    "3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767],"
    "IX=[-1,-1,-1,-1,2,4,6,8];"
    "function dec(buf){const d=new DataView(buf);let p=12,ba=256,spb=505,sr=16000,tot=0,ds=0,dl=0;"
    "while(p+8<=d.byteLength){const id=String.fromCharCode(d.getUint8(p),d.getUint8(p+1),d.getUint8(p+2),d.getUint8(p+3)),sz=d.getUint32(p+4,true);"
    "if(id=='fmt '){sr=d.getUint32(p+12,true);ba=d.getUint16(p+20,true);spb=d.getUint16(p+26,true)}else if(id=='fact'){tot=d.getUint32(p+8,true)}"
    "else if(id=='data'){ds=p+8;dl=Math.min(sz,d.byteLength-ds);break}p+=8+sz+(sz&1)}"
    "const nb=Math.floor(dl/ba);if(!tot||tot>nb*spb)tot=nb*spb;const o=new Int16Array(tot);let k=0;"
    "for(let b=0;b<nb&&k<tot;b++){let q=ds+b*ba,pr=d.getInt16(q,true),ix=d.getUint8(q+2);q+=4;o[k++]=pr;"
    "for(let i=0;i<ba-4&&k<tot;i++){const by=d.getUint8(q+i);for(const n of[by&15,by>>4]){if(k>=tot)break;const st=ST[ix];let df=st>>3;"
    "if(n&4)df+=st;if(n&2)df+=st>>1;if(n&1)df+=st>>2;pr+=(n&8)?-df:df;pr=pr>32767?32767:pr<-32768?-32768:pr;"
    "ix+=IX[n&7];ix=ix<0?0:ix>88?88:ix;o[k++]=pr}}}"
    "const w=new DataView(new ArrayBuffer(44+o.length*2)),s=(a,t)=>{for(let i=0;i<4;i++)w.setUint8(a+i,t.charCodeAt(i))};"
    "s(0,'RIFF');w.setUint32(4,36+o.length*2,true);s(8,'WAVE');s(12,'fmt ');w.setUint32(16,16,true);w.setUint16(20,1,true);"
    "w.setUint16(22,1,true);w.setUint32(24,sr,true);w.setUint32(28,sr*2,true);w.setUint16(32,2,true);w.setUint16(34,16,true);"
    "s(36,'data');w.setUint32(40,o.length*2,true);for(let i=0;i<o.length;i++)w.setInt16(44+i*2,o[i],true);"
    "return new Blob([w.buffer],{type:'audio/wav'})}"
    "const cache={};async function get(n){if(n.endsWith('.mp3'))return '/memo/f/'+n;if(!cache[n]){const r=await fetch('/memo/f/'+n);cache[n]=URL.createObjectURL(dec(await r.arrayBuffer()))}return cache[n]}"
    "function ts(m){const s=m.d;return Math.floor(s/60)+':'+String(s%60).padStart(2,'0')}"
    "function dt(m){return m.t>1600000000?new Date(m.t*1000).toLocaleString([], {month:'short',day:'numeric',hour:'2-digit',minute:'2-digit'}):''}"
    "async function load(){const L=document.getElementById('l');let a;try{a=await(await fetch('/memo/list')).json()}catch(e){L.innerHTML='<p id=e>Could not reach the watch.</p>';return}"
    "if(!a.length){L.innerHTML='<p id=e>No recordings yet.</p>';return}L.innerHTML='';"
    "for(const m of a){const c=document.createElement('div');c.className='c';const no=parseInt(m.n.slice(1));"
    "c.innerHTML='<div class=t>Recording '+no+'</div><div class=s>'+dt(m)+(dt(m)?' &middot; ':'')+ts(m)+'</div>'"
    "+'<div class=r><button class=p>Play</button><a class=b>Save</a><button class=d>Delete</button></div>';"
    "const [pb,sb,db]=c.querySelectorAll('button,a');"
    "pb.onclick=async()=>{pb.textContent='...';let au=c.querySelector('audio');if(!au){au=document.createElement('audio');au.controls=true;c.appendChild(au)}"
    "au.src=await get(m.n);au.play();pb.textContent='Play'};"
    "sb.onclick=async(e)=>{if(sb.href)return;e.preventDefault();sb.textContent='...';sb.href=await get(m.n);sb.download='NAR-Recording-'+no+(m.n.endsWith('.mp3')?'.mp3':'.wav');sb.textContent='Save';sb.click()};"
    "db.onclick=async()=>{if(db.textContent!='Sure?'){db.textContent='Sure?';setTimeout(()=>{db.textContent='Delete'},3000);return}"
    "db.textContent='...';let ok=false;try{ok=(await(await fetch('/memo/del',{method:'POST',body:'n='+m.n})).text())=='OK'}catch(e){}"
    "if(!ok){db.textContent='Failed';return}load()};"
    "L.appendChild(c)}}load()</script></body></html>";

static esp_err_t get_page(httpd_req_t* r)
{
    httpd_resp_set_type(r, "text/html");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, k_memo_page, sizeof k_memo_page - 1);
}

static esp_err_t get_list(httpd_req_t* r)
{
    const int MX = 64;
    memo_info_t* a = (memo_info_t*)heap_caps_malloc(sizeof(memo_info_t) * MX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!a) return httpd_resp_send_500(r);
    const int n = memo_list(a, MX);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_send_chunk(r, "[", 1);
    for (int i = 0; i < n; i++) {
        char l[96];
        const int k = snprintf(l, sizeof l, "%s{\"n\":\"%s\",\"s\":%lu,\"d\":%lu,\"t\":%lu}", i ? "," : "", a[i].name,
                               (unsigned long)a[i].bytes, (unsigned long)a[i].secs, (unsigned long)a[i].mtime);
        httpd_resp_send_chunk(r, l, k);
    }
    httpd_resp_send_chunk(r, "]", 1);
    heap_caps_free(a);
    return httpd_resp_send_chunk(r, NULL, 0);
}

static esp_err_t get_file(httpd_req_t* r)
{
    const char* n = r->uri + strlen("/memo/f/");
    char ad[24]; strlcpy(ad, n, sizeof ad);
    if (char* q = strchr(ad, '?')) *q = 0;
    if (!ad_gecerli(ad) || (s_rec && strcmp(ad, s_cur) == 0)) return httpd_resp_send_404(r);
    char p[48]; snprintf(p, sizeof p, "/spiffs/%.31s", ad);
    FILE* f = fopen(p, "rb");
    if (!f) return httpd_resp_send_404(r);
    uint8_t* b = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) { fclose(f); return httpd_resp_send_500(r); }
    httpd_resp_set_type(r, mp3_mi(ad) ? "audio/mpeg" : "audio/wav");
    size_t k; esp_err_t e = ESP_OK;
    while ((k = fread(b, 1, 4096, f)) > 0) if ((e = httpd_resp_send_chunk(r, (const char*)b, k)) != ESP_OK) break;
    fclose(f); heap_caps_free(b);
    if (e != ESP_OK) return e;
    return httpd_resp_send_chunk(r, NULL, 0);
}

static esp_err_t post_del(httpd_req_t* r)
{
    char body[48] = "";
    const int k = httpd_req_recv(r, body, sizeof body - 1);
    if (k <= 0) return httpd_resp_send_500(r);
    body[k] = 0;
    const char* n = strstr(body, "n=");
    const bool ok = n && memo_delete(n + 2);
    httpd_resp_set_type(r, "text/plain");
    return httpd_resp_sendstr(r, ok ? "OK" : "ERR");
}

void memo_register_routes(httpd_handle_t h)
{
    static const httpd_uri_t pg  = { .uri = "/memos",      .method = HTTP_GET,  .handler = get_page, .user_ctx = NULL };
    static const httpd_uri_t ls  = { .uri = "/memo/list",  .method = HTTP_GET,  .handler = get_list, .user_ctx = NULL };
    static const httpd_uri_t fl  = { .uri = "/memo/f/*",   .method = HTTP_GET,  .handler = get_file, .user_ctx = NULL };
    static const httpd_uri_t del = { .uri = "/memo/del",   .method = HTTP_POST, .handler = post_del, .user_ctx = NULL };
    httpd_register_uri_handler(h, &pg);
    httpd_register_uri_handler(h, &ls);
    httpd_register_uri_handler(h, &fl);
    httpd_register_uri_handler(h, &del);
}
