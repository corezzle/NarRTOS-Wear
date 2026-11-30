#pragma once
/**
 * @brief TWAI (CAN 2.0B) sürücüsü — ESP32-S3'ün dahili denetleyicisi. NarRTOS-Drive'dan taşındı.
 *
 * ⚠ Dışarıdan hat sürücüsü (transceiver) ŞART: SN65HVD230 / TJA1050 vb. ESP32-S3'te
 * denetleyici var ama fiziksel katman yok; çıplak bağlarsan ne hat çalışır ne pin sağ kalır.
 *
 * Sürücü kendiliğinden hiçbir şey GÖNDERMEZ; yalnız komutla tek frame yollar
 * (can_twai_send: `can obd`, `can send`). Gateway arkasındaki araçlarda (VW MQB) OBD
 * hattı sorgu gelmeden sessizdir; 0x7DF'e OBD-II isteği atılınca 0x7E8'den cevap gelir.
 * Alınan her frame can_service_ingest()'e verilir; çözüm yok.
 *
 * ENABLE_CAN=0 iken (varsayılan) bu dosya boş derlenir; can_service `can inject` ile
 * beslenir. ENABLE_CAN=1 için PIN_CAN_TX/RX build flag'leri verilmelidir.
 *
 * NAR tasması: padler GPIO4 (TX) / GPIO5 (RX) = ekran QSPI D0/D1. Kurulum ayrı bir
 * görevde ekran init'i bittikten sonra yapılır (can_twai_start hemen döner, `get can`
 * birkaç sn sonra twai=running gösterir).
 */
#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** TWAI'yi kur ve alıcı görevini başlat. @param kbps 125|250|500|1000
 *  @return ESP_ERR_NOT_SUPPORTED — ENABLE_CAN=0 ile derlendiyse */
esp_err_t can_twai_start(uint32_t kbps);
esp_err_t can_twai_stop(void);
bool      can_twai_running(void);
/** 0=stopped 1=running 2=bus-off 3=recovering, -1=sürücü yok */
int       can_twai_bus_state(void);
/** Gönderimi aç/kapat. Kapalı (varsayılan) = LISTEN_ONLY: ACK ve hata frame'i yok, hat bizi görmez.
 *  Açık = NORMAL. Sürücü çalışıyorsa yeniden kurulur. Kalıcı DEĞİL (her açılış listen-only). */
esp_err_t can_twai_set_tx(bool on);
bool      can_twai_tx_enabled(void);
/** Çalışırken hızı değiştirip listen-only olarak yeniden kur (hız taraması; NVS'e yazmaz). */
esp_err_t can_twai_restart(uint32_t kbps);
uint32_t  can_twai_bitrate(void);
/** Tek frame gönder (komutla; 11 bit için ext=false, id<=0x7FF). TEK ATIŞ: hat onaylamazsa tekrar yok.
 *  Gönderim sonucunu en çok 300 ms bekler.
 *  @return ESP_OK hat onayladı (ACK), ESP_ERR_NOT_ALLOWED TX kapalı, ESP_ERR_INVALID_RESPONSE TEC>=96 ya da
 *          bu frame onaylanmadı (ACK yok / bit hatası), ESP_ERR_TIMEOUT sonuç gelmedi,
 *          ESP_ERR_INVALID_STATE sürücü çalışmıyor, ESP_ERR_NOT_SUPPORTED ENABLE_CAN=0 */
esp_err_t can_twai_send(uint32_t id, bool ext, const uint8_t* data, uint8_t dlc);

typedef struct {
    uint32_t tx_err;      /**< TEC: gönderim hata sayacı (128+ = error passive; ACK alınmıyor demektir) */
    uint32_t rx_err;      /**< REC: alım hata sayacı */
    uint32_t tx_failed;   /**< gönderilemeyen frame sayısı */
    uint32_t rx_missed;   /**< alıcı kuyruğu doluyken kaçan frame */
    uint32_t bus_err;     /**< hat hatası sayısı (bit/stuff/CRC/form) */
    uint32_t arb_lost;    /**< arbitrasyon kaybı */
    uint32_t tx_queued;   /**< kuyrukta bekleyen gönderim */
} can_twai_counters_t;
/** Denetleyici hata sayaçları; sürücü yoksa ESP_ERR_INVALID_STATE. */
esp_err_t can_twai_counters(can_twai_counters_t* out);
/** TX korumasının (TEC>=128 / bus-off → listen-only) açılıştan beri kaç kez devreye girdiği. */
uint32_t  can_twai_koruma_sayisi(void);
/** Masa testi (araca BAĞLI DEĞİLKEN): NO_ACK + kendi frame'ini alma ile TX→alıcı-verici→RX yolunu sınar.
 *  Son 3 sn'de hatta frame görüldüyse ESP_ERR_NOT_ALLOWED. out'a insan okunur sonuç yazar.
 *  @return ESP_OK PASS, ESP_FAIL FAIL. Bitince önceki moda (listen-only / tx on) döner. */
esp_err_t can_twai_selftest(char* out, size_t cap);

#ifdef __cplusplus
}
#endif
