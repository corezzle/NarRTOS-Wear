# NarRTOS Wear

[English](README.md) | **Türkçe**

> 📖 **Başlamadan önce:** kurulum, derleme, karta yükleme, mimari, uygulama geliştirme ve sorun giderme adımlarının tamamı
> **[NarRTOS Wear Wiki](https://www.corezzle.com/document-content/narrtos-wear-6)** sayfasında adım adım anlatılıyor.
> Projeyi ilk kez kullanacaksanız oradan ilerleyin; bu README yalnız kısa bir özettir.

**ESP32-S3 için açık kaynak gömülü işletim sistemi.** FreeRTOS çekirdeği üzerinde,
LVGL 9 grafik kütüphanesiyle dokunmatik ekranlı akıllı cihazlar (giyilebilir cihazlar,
izleme cihazları, kontrol panelleri) için eksiksiz bir çalışma ortamı.

Kardeş proje: [NarRTOS Drive](https://github.com/corezzle/NarRTOS-Drive) (ekransız araç takip cihazı).

## Nereden alınır

NarRTOS için kartlar ve kitler **[Corezzle Shop](https://shop.corezzle.com)** üzerinden satın alınabilir.

## Ne sunar?

| | |
|---|---|
| **Çift çekirdekli görev mimarisi** | Arayüz çizimi ve sensör/servis işleri ayrı çekirdeklerde |
| **Modüler uygulama çatısı** | Uygulamalar bir yaşam döngüsü arayüzüyle kaydolur (launcher, kadran, ayarlar, alarm, galeri, adım sayar, hava durumu, bildirimler, mağaza) |
| **Olay tabanlı iletişim** | Hafif yayınla/abone ol veriyolu; servisler birbirini doğrudan çağırmaz |
| **Hazır servisler** | Güç (AXP2101), zaman (RTC+NTP), WiFi, BLE (ANCS bildirim aynalama), ses, IMU (ICM-42670 APEX), OTA, telemetri |
| **Kablosuz güncelleme** | A/B partisyonlu OTA; manifest tabanlı sürüm yönetimi |
| **Telemetri + konumlandırma** | GPS olmadan WiFi tabanlı konum; MQTT ile sunucuya bildirim |
| **Komut arayüzü** | USB seri veya BLE üzerinden aynı metin komutları (`help`) |

## Desteklenen kartlar

| PlatformIO ortamı | Donanım |
|---|---|
| `nar_esp32s3_saat` | NAR-ESP32S3R16: ESP32-S3R16V, 32 MB flash, 2.06" AMOLED 410×502 (CO5300), dokunmatik, AXP2101 PMIC |

v0.3.0'dan itibaren yalnız bu kart desteklenir. Eski deneme kartları (2.06" AMOLED geliştirme
kartı, 1.8" AMOLED, 1.28" yuvarlak LCD) için son sürüm **v0.2.0**'dır.

Pin haritaları `src/core/os_config.h` ve `pin.md` içinde; yeni bir karta taşıma
`docs/panel-content/06-hardware-and-board-variants.md` sayfasında anlatılıyor.

## Hızlı başlangıç

PlatformIO kuruluysa ve kart USB ile bağlıysa:

```bash
git clone https://github.com/corezzle/NarRTOS-Wear.git
cd NarRTOS-Wear
pio run -e nar_esp32s3_saat -t upload
pio device monitor
```

İlk kez kuruyorsanız `docs/panel-content/03-getting-started.md` (Python, PlatformIO ve VS Code
kurulumundan ilk açılışa kadar adım adım). Tarayıcıdan, hiçbir program kurmadan yükleme
için `docs/web-install/`.

OTA ve telemetri için bir sunucu adresi gerekir; `platformio.ini` içindeki
`OTA_BACKEND_HOST` örnek bir yerel adres taşır, kendi sunucunuza göre değiştirin ya da
cihazda `set backend http://<ip>:3001` komutuyla kalıcı olarak ayarlayın.

## Belgeler

Wiki'nin kaynak dosyaları depoda:

- `docs/panel-content/` — tam belge seti (TR), `docs/panel-content/en/` (EN)
- `docs/wiki/` — aynı içeriğin wiki biçimi; `docs/wiki-html/` tek dosya HTML sürüm
- `docs/video/` — tanıtım ve eğitim videolarının kaynakları
- `pin.md`, `esp32s3_power_map.md` — donanım referansı

Başlıca konular: mimari, çekirdek ve servisler, uygulama geliştirme, kullanıcı arayüzü,
komut arayüzü, telemetri ve konumlandırma, OTA, sunucu kurulumu, sorun giderme.

## Dizin yapısı

```
src/core/       app manager, event bus, OS tick, yapılandırma ve pin haritaları
src/services/   güç, zaman, WiFi, BLE, OTA, telemetri, sensör, ses, komut, CAN, ...
src/drivers/    ekran, dokunmatik, PMIC, IMU, RTC, ses kodek, CAN (TWAI)
src/apps/       yerleşik uygulamalar
src/assets/     fontlar, simgeler, logolar
tools/          seri/BLE yardımcıları, ölçüm ve test betikleri
scripts/        sürüm paketleyici (release.py), yardımcı betikler
docs/           belgeler
```

## Sürüm paketleme

`scripts/release.py` her ortam için OTA imajı, tek dosya tam flash imajı ve tarayıcıdan
yükleme manifestlerini üretir; `--upload` ile OTA sunucusuna gönderir
(`OTA_ADMIN_TOKEN` ortam değişkeni gerekir).

## Üçüncü taraf bileşenler

- [ESP-IDF](https://github.com/espressif/esp-idf) (Apache-2.0)
- [LVGL 9](https://github.com/lvgl/lvgl) (MIT)
- Nunito ve Rubik yazı tipleri (SIL Open Font License)
- Ekran sürücülerindeki başlatma dizileri panel üreticilerinin referans örneklerinden alınmıştır.

## Lisans

Apache License 2.0. Ayrıntı için `LICENSE` ve `NOTICE` dosyalarına bakın.
Kodu kullanırken, değiştirirken ve dağıtırken telif satırını ve lisans metnini korumanız yeterlidir.

---

Corezzle Electronics
