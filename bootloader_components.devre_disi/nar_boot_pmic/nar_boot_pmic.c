/*
 * nar_boot_pmic.c: ikinci asama onyukleyici kancasi (2026-11-20, Emin).
 *
 * Sorun: NAR kartlarindaki AXP2101 (kimlik 0x47) fabrika (EFUSE) degerleriyle aciliyor:
 *   REG 0x15 VINDPM = 0x09 (4,60 V), REG 0x16 giris akim limiti = 0x01 (500 mA).
 * Datasheet varsayilani 0x06 (4,36 V) ve 0x04 (1500 mA). Pilsiz kartta USB gerilimi acilis yukunde
 * 4,6 V'un altina iniyor, PMIC akimi kisiyor, VSYS cokuyor; kart acilamiyor. Uygulama bu degerleri ancak
 * ~1,6 sn'de yazabiliyordu. Bu kanca ayni iki degeri ESP'nin ilk ~50-100 ms'sinde yazar.
 *
 * Yontem uygulamadaki "kor yazma" ile ayni (src/hal/i2c_bus.cpp): LDO'lar kapaliyken hat beslemesiz
 * yongalarca ~2 V'a kelepcelenir, ESP lojik-1 okuyamaz; AXP2101 ise 2 V'u 1 sayar. Bu yuzden pinler
 * PUSH-PULL ve EN DUSUK akimla (~5 mA, GPIO_DRIVE_CAP_0) surulur, ACK beklenmez. 40 mA'ya CIKILMAZ.
 * Yalniz iki register yazilir; LDO'lar acilmaz (yuk artmasin). Islem sonunda pinler girise birakilir.
 */
#include <stdint.h>
#include "esp_rom_sys.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#include "soc/io_mux_reg.h"
#include "soc/gpio_sig_map.h"

void bootloader_hooks_include(void) {}

void bootloader_before_init(void) {}

#ifdef NAR_BOOT_PMIC
#define SDA 15
#define SCL 14
#define PMIC_ADR 0x34

static void lvl(int pin, int v) { gpio_ll_set_level(&GPIO, pin, v); }

static void cikis_kur(int pin)
{
    gpio_ll_func_sel(&GPIO, pin, PIN_FUNC_GPIO);
    REG_WRITE(GPIO_FUNC0_OUT_SEL_CFG_REG + 4 * pin, SIG_GPIO_OUT_IDX);   /* basit GPIO cikisi */
    gpio_ll_od_disable(&GPIO, pin);
    gpio_ll_set_drive_capability(&GPIO, pin, GPIO_DRIVE_CAP_0);          /* ~5 mA, bkz. ust not */
    gpio_ll_input_enable(&GPIO, pin);
    lvl(pin, 1);
    gpio_ll_output_enable(&GPIO, pin);
}

static void bit_yaz(int b)
{
    lvl(SDA, b);   esp_rom_delay_us(100);
    lvl(SCL, 1);   esp_rom_delay_us(200);
    lvl(SCL, 0);   esp_rom_delay_us(100);
}

static int bayt_yaz(uint8_t b)
{
    for (int i = 7; i >= 0; i--) bit_yaz((b >> i) & 1);
    gpio_ll_output_disable(&GPIO, SDA);                    /* ACK yuvasi: SDA birakilir */
    esp_rom_delay_us(100);
    lvl(SCL, 1); esp_rom_delay_us(150);
    int ack = !gpio_ll_get_level(&GPIO, SDA);              /* kelepcede guvenilmez, yalniz bilgi */
    esp_rom_delay_us(50);
    lvl(SCL, 0); esp_rom_delay_us(50);
    lvl(SDA, 1); gpio_ll_output_enable(&GPIO, SDA); esp_rom_delay_us(50);
    return ack;
}

static int kor_yaz(uint8_t reg, uint8_t val)
{
    lvl(SDA, 0); esp_rom_delay_us(200); lvl(SCL, 0); esp_rom_delay_us(100);      /* START */
    int a = bayt_yaz(PMIC_ADR << 1) + bayt_yaz(reg) + bayt_yaz(val);
    lvl(SDA, 0); esp_rom_delay_us(100); lvl(SCL, 1); esp_rom_delay_us(200);
    lvl(SDA, 1); esp_rom_delay_us(2000);                                          /* STOP */
    return a;
}

static void birak(int pin)
{
    gpio_ll_output_disable(&GPIO, pin);
    gpio_ll_input_enable(&GPIO, pin);
}
#endif

void bootloader_after_init(void)
{
#ifdef NAR_BOOT_PMIC
    cikis_kur(SDA); cikis_kur(SCL);
    esp_rom_delay_us(20000);                                       /* on sarj */
    for (int i = 0; i < 9; i++) { lvl(SCL, 0); esp_rom_delay_us(100); lvl(SCL, 1); esp_rom_delay_us(100); }
    lvl(SDA, 0); esp_rom_delay_us(100); lvl(SDA, 1); esp_rom_delay_us(500);       /* STOP */
    int a = 0;
    for (int d = 0; d < 2; d++) {                                  /* iki kez: kelepcede biri kacarsa */
        a += kor_yaz(0x16, 0x04);                                  /* giris akim limiti 1500 mA */
        a += kor_yaz(0x15, 0x06);                                  /* VINDPM 4,36 V */
    }
    birak(SDA); birak(SCL);
    esp_rom_printf("[nar-boot] PMIC 0x16=0x04 (1500 mA), 0x15=0x06 (4,36 V) yazildi, ACK %d/12\n", a);
#endif
}
