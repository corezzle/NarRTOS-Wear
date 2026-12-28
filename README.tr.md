# NarRTOS Wear

[English](README.md) | **Türkçe**

> 📖 **Başlamadan önce:** kurulum, derleme, karta yükleme, mimari, uygulama geliştirme ve sorun giderme adımlarının tamamı
> **[NarRTOS Wear Wiki](https://www.corezzle.com/document-content/narrtos-wear-6)** sayfasında adım adım anlatılıyor.
> Projeyi ilk kez kullanacaksanız oradan ilerleyin; bu README yalnız kısa bir özettir.

> ⚠️ **Mühendislik örneği.** Burada anlatılan donanım mühendislik örneği (engineering sample) aşamasındadır.
> Seri üretimde yeni bir donanım sürümü kullanılacak; pin atamaları ve güç ayarları değişebilir.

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

Bu kartın pin haritası ve güç ayarları aşağıdaki [Donanım](#donanım) bölümünde ve `src/core/os_config.h`
içinde (`pin.md` önceki geliştirme kartını anlatır); yeni bir karta taşıma
`docs/panel-content/06-hardware-and-board-variants.md` sayfasında anlatılıyor.

## Donanım

### Güç (PMIC)

Kartta I2C üzerinde (adres `0x34`, SDA GPIO15, SCL GPIO14) **X-Powers AXP2101** güç yönetim çipi var.
Mühendislik örneklerinde çipin lineer şarjlı sürümü (Chip ID `0x47`) bulunur: LDO çıkışları kapalı başlar
ve kayıtları güç kesilince silinir; bu yüzden yazılım ihtiyaç duyduğu ayarları her açılışta yeniden yazar.

| Çıkış | Beslediği | Bu yazılımın ayarı |
|---|---|---|
| DCDC1 | VCC3V3: ESP32-S3, flash ve PSRAM | 3,3 V (hep açık) |
| ALDO1 | A3V3: dokunmatik denetleyici, RTC ve I2C pull-up dirençleri | 3,3 V |
| ALDO2 | Kart pinine çıkar (saatte ekran beslemesi) | 3,3 V, ekran sürücüsü açar |
| ALDO3 | Titreşim motoru | 3,0 V |
| ALDO4 | Hareket sensörünün I/O beslemesi (VDDIO) | 3,3 V, ALDO1'den önce açılır |
| DCDC2, DCDC3, DCDC4, BLDO1, BLDO2, DLDO1, DLDO2 | Bağlı değil | — |
| DCDC5 | Kullanılmaz: çıkışı VSYS düğümüne bağlı, kapalı kalmalı | — |

Açılışta yazılan diğer ayarlar (`src/drivers/power/axp2101_driver.cpp`):

- Şarj akımı: pil kapasitesinin 0,3 C'si (`src/core/os_config.h` içindeki `BATT_CAPACITY_MAH`).
- USB giriş akımı sınırı 1500 mA, en düşük USB giriş gerilimi 4,36 V.
- Pil yakıt göstergesi ile pil, USB, sistem gerilimi ve çip sıcaklığı ölçümleri açık. TS girişi şarjı
  durdurmayacak şekilde ayarlı.
- PMIC'in kendi uzun basışla kapatma özelliği (REG `0x22` bit 1) kapatılır. Mühendislik örneklerinde güç
  tuşu hattı düşük kalabiliyor; bu durumda PMIC kartın gücünü açılıştan 6 saniye sonra keserdi.
- Açılışta PMIC cevap vermezse (beslemesiz çipler I2C hattını aşağı çekebilir) `src/hal/i2c_bus.cpp`,
  LDO'ları tek seferlik yazılımsal (bit-bang) bir yazmayla açar, sonra normal I2C sürücüsünü başlatır.
- PMIC'in PWROK çıkışı ESP32-S3'ün reset hattını (CHIP_PU) sürer. PMIC kesme hattı bağlı değil; yazılım
  çipi düzenli aralıklarla okur.
- TS pininde 10 kΩ termistör var.

### Pin haritası

`nar_esp32s3_saat` derlemesinin kullandığı ESP32-S3 GPIO numaraları (kaynak: `src/core/os_config.h` ve sürücüler).

| GPIO | Bağlı olduğu yer |
|---|---|
| 0 | Üst tuş (BOOT), düşük seviyede etkin |
| 1 / 2 / 3 | microSD CMD / CLK / D0 (SDMMC, 1 bit) |
| 4 / 5 / 6 / 7 | Ekran QSPI D0 / D1 / D2 / D3 (CO5300) |
| 8 | Ekran reset |
| 9 | Dokunmatik reset |
| 10 | Yan tuş, düşük seviyede etkin |
| 11 | Ekran QSPI saat |
| 12 | Ekran chip select |
| 13 | Ekran TE (tearing effect) çıkışı |
| 14 / 15 | I2C SCL / SDA, 400 kHz, ortak hat (adres listesi aşağıda) |
| 16 | I2S MCLK (ses) |
| 17 | microSD DAT3, 1 bit kipinde yüksekte tutulur |
| 18 | Titreşim motoru (transistör üzerinden) |
| 19 / 20 | USB D− / D+ (USB Serial/JTAG: konsol ve yükleme) |
| 21 | Hareket sensörü INT1 (derin uykudan uyandırabilir) |
| 38 | Dokunmatik kesme |
| 39 | RTC kesme (henüz kullanılmıyor) |
| 40 | ES8311 hoparlör kodeğine I2S veri çıkışı |
| 41 | I2S bit saati |
| 42 | ES7210 mikrofon ADC'sinden I2S veri girişi |
| 43 / 44 | UART0 TX / RX, karttaki hücresel modeme (nRF9151) bağlı |
| 45 | I2S word select |
| 46 | Hoparlör yükselteci açma (NS4150B) |
| 47 | Hücresel modem güç anahtarı (yüksek = modem beslenir) |
| 48 | Hücresel modem enable |
| 33–37 | Octal PSRAM kullanır; boşta değil |

GPIO14/15 üzerindeki I2C cihazları:

| Adres | Cihaz |
|---|---|
| `0x15` | CST820 dokunmatik denetleyici |
| `0x18` | ES8311 hoparlör kodeği (bazı örneklerde `0x19`) |
| `0x34` | AXP2101 PMIC |
| `0x40` | ES7210 mikrofon ADC'si |
| `0x51` | PCF85063 gerçek zaman saati |
| `0x68` | ICM-42670-P hareket sensörü |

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
- `pin.md`, `esp32s3_power_map.md` — önceki geliştirme kartının donanım referansı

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
