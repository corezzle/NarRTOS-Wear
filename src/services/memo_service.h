#pragma once
/**
 * @file memo_service.h
 * @brief Sesli not (Voice Memos) kaydı ve telefona sunma (2026-12-09).
 *
 * Kayıt: ES7210 → mic_service_stream (48 kHz mono) → MP3 96 kbps (Shine, LGPL, lib/shine; ~12 KB/sn, ~0,7 MB/dk)
 * → iç hafıza SPIFFS "assets" (/spiffs, galeriyle ortak) dosyası /spiffs/rNNNNN_TTTTTTTT.mp3. İlk sürümün 16 kHz
 * IMA ADPCM .wav kayıtları da listelenir / sunulur.
 * Yer azalınca (boş < MEMO_MIN_FREE) en eski kayıt silinir (kullanıcı kararı 2026-12-09); fotoğraflara dokunulmaz.
 * Telefona sunma: card_paste_service'in Wi-Fi erişim noktası + /memos sayfası; sayfa ADPCM'i telefonda çözüp
 * MP3'ü doğrudan çalar / indirir (eski ADPCM .wav'ı telefonda çözer).
 * Güç: mikrofon ve Wi-Fi yalnız kayıt / paylaşım sırasında; beklemede ek tüketim yok.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>
#include <esp_http_server.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEMO_MAX_S     600              /* tek kayıt en çok 10 dk */
#define MEMO_MIN_FREE  (96 * 1024)      /* bu kadar boş yer kalmazsa en eski kayıt silinir */

typedef struct {
    char     name[24];   /* "r00012_6756f2a1.wav" */
    uint32_t bytes;
    uint32_t secs;
    uint32_t mtime;      /* unix sn (saat ayarlı değilse küçük) */
} memo_info_t;

esp_err_t memo_record_start(void);
void      memo_record_stop(void);
bool      memo_recording(void);
uint32_t  memo_record_ms(void);
int       memo_level(void);             /* 0-100, son 100 ms tepe düzeyi */
const char* memo_last_error(void);      /* boş = yok */
bool      memo_take_saved(void);        /* kayıt kaydedildiyse bir kez true */

int       memo_list(memo_info_t* out, int max);   /* en yeni önce; dönüş: sayı */
bool      memo_delete(const char* name);
uint32_t  memo_free_secs(void);         /* boş yer + silinebilir eski kayıtlar değil; yalnız boş yer, saniye */

void      memo_set_channel(int ch);     /* 1-4, NVS */
int       memo_get_channel(void);
void      memo_set_gain(int g);         /* 1-64, NVS */
int       memo_get_gain(void);
void      memo_set_quality(int q);      /* Shine 0|1 (1 = psikoakustik model), RAM'de */
int       memo_get_quality(void);

/** /memos (sayfa), /memo/list, /memo/f/<ad>, POST /memo/del rotaları; "/<her şey>" yakalayıcıdan ÖNCE çağrılmalı. */
void      memo_register_routes(httpd_handle_t h);

#ifdef __cplusplus
}
#endif
