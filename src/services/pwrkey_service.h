/**
 * @file pwrkey_service.h
 * @brief Güç menüsü (2026-12-06, Apple Watch tarzı): yan tuş 1,2 sn / PMIC güç tuşu uzun basış.
 *
 * Üç kaydırıcı: Power Off (sona çekince axp2101_soft_power_off), Medical ID (NVS "medid"),
 * Emergency SOS (5 sn geri sayım, sonra telefona BLE "@SOS manual"). Cancel / yan tuş kısa / 20 sn hareketsizlik kapatır.
 * Açılıştan sonraki ilk 10 sn yok sayılır (güç hattı düşük kalan kartlarda kendiliğinden kapanmasın).
 * Saati yeniden açmak: güç tuşuna bas ya da USB'yi çıkarıp tak.
 */
#pragma once

/** LVGL hazır olduktan SONRA, UI görevinden çağrılır. */
void pwrkey_service_init(void);

/** Yan tuş (GPIO0) 1,2 sn basılı → güç menüsü. UI görevi döngüsünden çağrılır. */
void pwrkey_service_gpio_poll(void);

/** PMIC PWRON uzun basış yoklaması; güç görevinden (ekran kapalıyken de) çağrılır. */
void pwrkey_service_pmic_poll(void);

/** Geliştirme: güç menüsünü komutla aç ("guc"). */
void pwrkey_service_show_menu(void);
/* 2026-12-08: güç / SOS menüsü ekranda ya da SOS geri sayımı sürüyor (acil durum) */
bool pwrkey_service_acil_ekranda(void);
