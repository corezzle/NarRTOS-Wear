/**
 * @file face_modular.cpp — bkz. face_modular.h
 *
 * Dört kadran (2026-12-06, kullanıcının gönderdiği Apple Watch Ultra kadranlarının düzeni; içerik bizim gerçek
 * verimiz, nabız/rakım gibi sensörü olmayan alanlarda karşılığı olan veri):
 *   0 Modular      — sıcaklık, gün batımı, halkalar / büyük saat / saatlik adım grafiği / Sağlık, uyku, pil
 *   1 Ultra        — saniyeyle dolan mavi kenar, ince uzun mavi saat; pil, Sağlık, hedef %, alarm, hava, bildirim
 *   2 Golden Hour  — kenar cetvelleri (adım, pil), tarih, düşme algılama, gezegenler, güneş yayı, altın saat
 *   3 Readiness    — uykudan hazır olma puanı, uyku/hareket işaretçileri, adım, Sağlık, UV
 *   4 Location     — (2026-12-07) Apple Ultra "GPS" düzeni: üstte koyu panel (konum/oda + pil, büyük saat, tarih),
 *                    altta üç daire (aktivite halkaları, adım, hava). Ölçüler draw_v4 başında.
 * Ölçüler 410×502 (DISP_CORNER_R 80). Çizim tek nesnede (draw_cb); yalnız Ultra'nın saati (yatay sıkıştırılmış
 * görüntü) ve kavisli köşe yazıları (döndürülmüş harf etiketleri) ayrı nesne.
 */
#include "nar_draw_buf.h"   /* 2026-12-08: hizasız veri uyarısı olmadan */
#include "face_modular.h"
#include "../../core/app_manager.h"
#include "../../services/ui_service.h"
#include "../../core/os_config.h"
#include "../../services/activity_service.h"
#include "../../services/sleep_summary.h"
#include "../../services/weather_service.h"
#include "../../services/notification_store.h"
#include "../../services/notif_prefs.h"
#include "../../services/power_service.h"
#include "../../drivers/power/axp2101_driver.h"
#include "../../assets/app_icons.h"
#include "condensed_digits.h"
#include "../../services/location_service.h"
#include "src/core/lv_refr_private.h"   /* lv_refr_get_disp_refreshing: seçici küçük resmi yenileme dışında mı */
extern "C" void health_app_request_page(int page);
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS
#include "../../assets/ttf/ttf_fonts.h"
#endif
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "FaceMod";

#define FM_W 410
#define FM_H 502

#define STEP_GOAL     8000
#define ACTIVE_GOAL   30
#define MOVEH_GOAL    12

#define C_MOVE   lv_color_hex(0xFA114F)
#define C_EXER   lv_color_hex(0xA6FF00)
#define C_STAND  lv_color_hex(0x00F0FF)
#define C_RED    lv_color_hex(0xFF453A)
#define C_GRAY   lv_color_hex(0x8E8E93)
#define C_DARK   lv_color_hex(0x1C1C1E)
#define C_BLUE   lv_color_hex(0x7CC0FF)    /* Ultra mavi */
#define C_ORANGE lv_color_hex(0xFF6A2B)
#define C_CYAN   lv_color_hex(0x5AD8E6)
/* Readiness (Apple görseliyle yan yana ölçüldü): kart/daire zemini daha açık gri, kart vurgusu nane-turkuaz,
 * işaretçiler ve alt durum yazıları mavi */
#define C_RCARD  lv_color_hex(0x2A2A2C)
/* Panel köşe yarıçapı (Disen DS0198 datasheet s.6 çiziminden ölçüldü, 2026-12-06): AA 31,37 mm = 1002 px çizimde,
 * köşe yayı 273 px → 8,55 mm; piksel 0,0765 mm → 112 px. Köşe merkezi (112,112) ve aynaları; dışı panelde görünmez. */
#define PANEL_R  112.0f
#define C_RMINT  lv_color_hex(0x63E0CB)
#define C_RBLUE  lv_color_hex(0x3A9CFF)

typedef struct {
    char     time[8];
    uint32_t steps, active_min;
    uint8_t  move_hours;
    uint16_t bins[96];
    int      now_bin;
    bool     wx_ok;  int temp, tmin, tmax;
    bool     sun_ok; char sunset[8];
    bool     sleep_ok; uint16_t sleep_min;
    bool     bat_ok; uint8_t bat; bool charging;
    int      hour, min, sec, wday, mday, mon;
    int      humidity, wind_dir, wmo; float wind, uv; char city[24];
    bool     night;
    time_t   now, sunrise_t, sunset_t, golden_t, next_sunrise_t;
    uint16_t sleep_awake;
    uint16_t notif;
    bool     notif_dot;   /* 2026-12-07: Apple kırmızı nokta = okunmamış var VE Notifications Indicator açık */
    int      precip, cloud;   /* %, -1 bilinmiyor */
    /* 2026-12-07 Location kadranı */
    bool     loc_en; int8_t loc_room; char loc_name[LOC_NAME_MAX + 1];
    weather_condition_t wx_cond;
} fm_data_t;

static lv_obj_t*  s_layer = NULL;
static int        s_variant = 0;
static fm_data_t  s_d;
static const lv_font_t* s_f_time = NULL;   /* Poppins Medium 124 (2026-12-06: bir tık kalın) */
static const lv_font_t* s_f_num  = NULL;   /* Poppins SemiBold 30 */
static const lv_font_t* s_f_med  = NULL;   /* Poppins SemiBold 21 */
static const lv_font_t* s_f_sm   = NULL;   /* Poppins SemiBold 16 */
static const lv_font_t* s_f_rtime = NULL;  /* Readiness saati: Poppins Medium 106 (Apple oranı, kart sığsın) */
static const lv_font_t* s_f_big  = NULL;   /* Readiness puanı: Poppins SemiBold 40 */
static const lv_font_t* s_f_lclk = NULL;   /* Location saati: Poppins SemiBold 156 (yatayda %84 sıkıştırılıp basılır) */
static const lv_font_t* s_f_l24  = NULL;   /* Location durum satırı: Poppins SemiBold 24 */
static const lv_font_t* s_f_ldate = NULL;  /* Location tarihi: Poppins Medium 30 */

/* Kavisli köşe yazıları */
#define CURVE_MAX 48
static float s_corner_span[4] = {0, 0, 0, 0};       /* curve_text: köşe yazısının açısal genişliği (derece) */
static float s_corner_mid[4]  = {225, 315, 45, 135}; /* ve orta açısı */
static float s_curve_shift    = 0;                   /* (eski) köşe yazısı kaydırması */
static float s_corner_amin[4] = {0, 0, 0, 0};       /* Readiness: köşe yazısının çentik merkezinden görülen açı aralığı */
static float s_corner_amax[4] = {0, 0, 0, 0};
typedef struct { char ch; lv_color_t col; int16_t x, y, w, h, rot; } fm_curve_t;   /* rot: 0,1° */
static fm_curve_t s_curve[CURVE_MAX];
static int       s_curve_n = 0;
static int       s_curve_sig = -1;
static lv_timer_t* s_tick = NULL;
static int       s_last_sec = -1, s_last_min = -1;

static void fonts_init(void)
{
    if (s_f_time) return;
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS && LV_USE_TINY_TTF
    s_f_time = lv_tiny_ttf_create_data_ex(ttf_poppins_medium, ttf_poppins_medium_size, 124, LV_FONT_KERNING_NORMAL, 16);
    s_f_num  = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 30, LV_FONT_KERNING_NORMAL, 24);
    s_f_med  = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 21, LV_FONT_KERNING_NORMAL, 64);
    s_f_sm   = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 16, LV_FONT_KERNING_NORMAL, 64);
    s_f_rtime = lv_tiny_ttf_create_data_ex(ttf_poppins_medium, ttf_poppins_medium_size, 106, LV_FONT_KERNING_NORMAL, 12);
    s_f_big  = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 40, LV_FONT_KERNING_NORMAL, 12);
    s_f_lclk = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 128, LV_FONT_KERNING_NORMAL, 6);   /* dakikada bir tampona yazılır; 6 glif yeter (~11 KB/glif) */
    s_f_l24  = lv_tiny_ttf_create_data_ex(ttf_poppins_semibold, ttf_poppins_semibold_size, 24, LV_FONT_KERNING_NORMAL, 48);
    s_f_ldate = lv_tiny_ttf_create_data_ex(ttf_poppins_medium, ttf_poppins_medium_size, 30, LV_FONT_KERNING_NORMAL, 32);
#endif
    if (!s_f_lclk)  s_f_lclk  = &lv_font_montserrat_48;
    if (!s_f_l24)   s_f_l24   = &lv_font_montserrat_24;
    if (!s_f_ldate) s_f_ldate = &lv_font_montserrat_28;
    if (!s_f_rtime) s_f_rtime = &lv_font_montserrat_48;
    if (!s_f_big)   s_f_big   = &lv_font_montserrat_36;
    if (!s_f_time) s_f_time = &lv_font_montserrat_48;
    if (!s_f_num)  s_f_num  = &lv_font_montserrat_28;
    if (!s_f_med)  s_f_med  = &lv_font_montserrat_20;
    if (!s_f_sm)   s_f_sm   = &lv_font_montserrat_16;
}

/* ── Güneş olayları (NOAA sadeleştirilmiş, ±2 dk). h0: ufuk açısı (gün batımı -0,833°, altın saat +6°) ── */
static time_t solar_event(time_t day, float lat, float lon, double h0, bool rising)
{
    struct tm lt; localtime_r(&day, &lt);
    lt.tm_hour = 12; lt.tm_min = 0; lt.tm_sec = 0;
    const time_t noon = mktime(&lt);
    const time_t utc0 = noon - (noon % 86400);
    const int N = lt.tm_yday + 1;
    const double rad = M_PI / 180.0;
    const double decl = 23.44 * sin(2 * M_PI * (284 + N) / 365.0);
    const double cosH = (sin(h0 * rad) - sin(lat * rad) * sin(decl * rad)) / (cos(lat * rad) * cos(decl * rad));
    if (cosH < -1 || cosH > 1) return 0;
    const double H = acos(cosH) / rad;
    const double B = 2 * M_PI * (N - 81) / 364.0;
    const double eot = 9.87 * sin(2 * B) - 7.53 * cos(B) - 1.5 * sin(B);
    const double m = 720 - 4 * lon - eot + (rising ? -4 * H : 4 * H);
    return utc0 + (time_t)(m * 60);
}

/* Konum (Location kadranı): açık mı, kararlı oda ve adı. Hepsi RAM kopyası (location_service kilitli kopyalar). */
static void collect_loc(fm_data_t* d)
{
    loc_status_t st = {};
    location_get_status(&st);
    d->loc_en = st.enabled; d->loc_room = st.enabled ? st.room : -1; d->loc_name[0] = 0;
    if (d->loc_room >= 0 && !location_place_name(d->loc_room, d->loc_name, sizeof d->loc_name)) d->loc_name[0] = 0;
}

static void collect(const struct tm* ti)
{
    memset(&s_d, 0, sizeof s_d);
    s_d.hour = ti->tm_hour; s_d.min = ti->tm_min; s_d.sec = ti->tm_sec;
    s_d.wday = ti->tm_wday; s_d.mday = ti->tm_mday; s_d.mon = ti->tm_mon;
    snprintf(s_d.time, sizeof s_d.time, "%02d:%02d", ti->tm_hour, ti->tm_min);
    activity_service_today(&s_d.steps, &s_d.active_min);
    sleep_summary_steps_today(s_d.bins);
    s_d.move_hours = sleep_summary_move_hours_today();
    s_d.now_bin = (ti->tm_hour * 60 + ti->tm_min) / 15;

    const time_t now = time(NULL);
    s_d.now = now;
    weather_data_t wd = {};
    if (weather_service_get(&wd) && wd.valid && now > 1700000000 && (int64_t)now - wd.updated_at_s < 3 * 3600) {
        s_d.wx_ok = true;
        s_d.temp = (int)lroundf(wd.temperature); s_d.tmin = (int)lroundf(wd.temp_min); s_d.tmax = (int)lroundf(wd.temp_max);
        s_d.humidity = wd.humidity; s_d.wind = wd.wind_speed; s_d.wind_dir = wd.wind_dir; s_d.uv = wd.uv_index;
        s_d.wmo = wd.wmo_code; s_d.night = wd.is_night;
        s_d.precip = wd.precip_prob; s_d.cloud = wd.cloud_cover;
        strncpy(s_d.city, wd.city, sizeof s_d.city - 1);
        s_d.wx_cond = weather_icon_from_wmo(wd.wmo_code, wd.is_night);
    }
    collect_loc(&s_d);
    float lat = 41.01f, lon = 28.98f;          /* konum bilinmiyorsa İstanbul */
    weather_service_get_location(&lat, &lon);
    if (now > 1700000000) {
        s_d.sunset_t = solar_event(now, lat, lon, -0.833, false);
        s_d.sunrise_t = solar_event(now, lat, lon, -0.833, true);
        s_d.golden_t = solar_event(now, lat, lon, 6.0, false);
        s_d.next_sunrise_t = solar_event(now + 86400, lat, lon, -0.833, true);
        if (s_d.sunset_t) {
            struct tm st; localtime_r(&s_d.sunset_t, &st);
            snprintf(s_d.sunset, sizeof s_d.sunset, "%d:%02d", st.tm_hour, st.tm_min);
            s_d.sun_ok = true;
        }
    }

    sleep_night_t sn;
    if (sleep_summary_last_night(&sn)) { s_d.sleep_ok = true; s_d.sleep_min = sn.asleep_min; s_d.sleep_awake = sn.awake_min; }

    axp2101_bat_status_t b = {};
    if (axp2101_get_bat_status(&b) == ESP_OK && b.bat_present) {
        s_d.bat_ok = true; s_d.bat = b.percent; s_d.charging = (b.charge_state == AXP_CHARGE_CHARGING);
    }
    s_d.notif = (uint16_t)notification_store_count();
    s_d.notif_dot = notif_prefs_indicator() && notification_store_unread_count() > 0;
}

/* ── Çizim yardımcıları ──────────────────────────────────────────────────── */
/* pass: 0 = her şey, 1 = önbellek (Ultra saniye çizgileri hariç), 2 = yalnız Ultra saniye çizgileri */
typedef struct { lv_layer_t* L; int32_t ox, oy; float s; bool thumb; int8_t pass; } fm_ctx_t;
#define SX(v) (c->ox + (int32_t)lroundf((v) * c->s))
#define SY(v) (c->oy + (int32_t)lroundf((v) * c->s))
#define SS(v) ((int32_t)lroundf((v) * c->s))

static void d_arc(const fm_ctx_t* c, float cx, float cy, float r, float w, int a0, int a1, lv_color_t col, bool round)
{
    lv_draw_arc_dsc_t a; lv_draw_arc_dsc_init(&a);
    a.center.x = SX(cx); a.center.y = SY(cy); a.radius = (uint16_t)LV_MAX(1, SS(r)); a.width = (uint16_t)LV_MAX(1, SS(w));
    a.start_angle = (lv_value_precise_t)a0; a.end_angle = (lv_value_precise_t)a1; a.color = col; a.rounded = round;
    lv_draw_arc(c->L, &a);
}

static void d_circle(const fm_ctx_t* c, float cx, float cy, float r, lv_color_t col)
{
    lv_draw_rect_dsc_t d; lv_draw_rect_dsc_init(&d);
    d.bg_color = col; d.bg_opa = LV_OPA_COVER; d.radius = LV_RADIUS_CIRCLE;
    lv_area_t a = {SX(cx - r), SY(cy - r), SX(cx + r) - 1, SY(cy + r) - 1};
    lv_draw_rect(c->L, &d, &a);
}

static void d_rrect(const fm_ctx_t* c, float x, float y, float w, float h, float r, lv_color_t col, lv_opa_t opa,
                    float bw, lv_color_t bcol)
{
    lv_draw_rect_dsc_t d; lv_draw_rect_dsc_init(&d);
    d.bg_color = col; d.bg_opa = opa; d.radius = SS(r);
    if (bw > 0) { d.border_width = LV_MAX(1, SS(bw)); d.border_color = bcol; d.border_opa = LV_OPA_COVER; }
    lv_area_t a = {SX(x), SY(y), SX(x + w) - 1, SY(y + h) - 1};
    lv_draw_rect(c->L, &d, &a);
}

static void d_line(const fm_ctx_t* c, float x0, float y0, float x1, float y1, float w, lv_color_t col)
{
    lv_draw_line_dsc_t l; lv_draw_line_dsc_init(&l);
    l.p1.x = SX(x0); l.p1.y = SY(y0); l.p2.x = SX(x1); l.p2.y = SY(y1);
    l.width = LV_MAX(1, SS(w)); l.color = col; l.round_start = l.round_end = 1;
    lv_draw_line(c->L, &l);
}

static const lv_font_t* thumb_font(const fm_ctx_t* c, const lv_font_t* f)
{
    if (!c->thumb) return f;
    const int32_t h = lv_font_get_line_height(f);
    if (h > 80) return c->s < 0.5f ? &lv_font_montserrat_24 : &lv_font_montserrat_48;
    return h > 26 ? &lv_font_montserrat_14 : &lv_font_montserrat_12;
}

/* Metin: (x,y) = kutunun sol-üst; w genişliğinde hizalı */
static void d_text(const fm_ctx_t* c, const char* txt, const lv_font_t* f, lv_color_t col, float x, float y, float w,
                   lv_text_align_t al)
{
    f = thumb_font(c, f);
    lv_draw_label_dsc_t d; lv_draw_label_dsc_init(&d);
    d.text = txt; d.font = f; d.color = col; d.align = al;
    d.text_local = 1;   /* çizim ertelenir: yığındaki tamponu kopyala */
    const int32_t lh = lv_font_get_line_height(f);
    lv_area_t a = {SX(x), SY(y), SX(x + w) - 1, SY(y) + lh};
    lv_draw_label(c->L, &d, &a);
}

static void d_icon(const fm_ctx_t* c, const lv_image_dsc_t* img, float cx, float cy, float size, lv_color_t col)
{
    lv_draw_image_dsc_t d; lv_draw_image_dsc_init(&d);
    d.src = img; d.recolor = col; d.recolor_opa = LV_OPA_COVER;
    d.scale_x = d.scale_y = (int32_t)(256.0f * size * c->s / img->header.w);
    d.pivot.x = img->header.w / 2; d.pivot.y = img->header.h / 2;
    lv_area_t a = {SX(cx) - img->header.w / 2, SY(cy) - img->header.h / 2,
                   SX(cx) - img->header.w / 2 + img->header.w - 1, SY(cy) - img->header.h / 2 + img->header.h - 1};
    lv_draw_image(c->L, &d, &a);
}

static void fmt_k(char* b, size_t n, uint32_t v)
{
    if (v >= 10000) snprintf(b, n, "%luk", (unsigned long)(v / 1000));
    else if (v >= 1000) snprintf(b, n, "%lu.%luk", (unsigned long)(v / 1000), (unsigned long)((v % 1000) / 100));
    else snprintf(b, n, "%lu", (unsigned long)v);
}

static const char* const DAY_EN[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
static const char* const MON_EN[12] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};

/* ── Kenar: yuvarlak köşeli dikdörtgen çevresi ───────────────────────────── */
static float s_perim_len = 0;
static void perim_point(float t, float* x, float* y, float* nx, float* ny)
{
    /* İç dikdörtgen: inset 9, köşe r 71. t ∈ [0,1) çevre boyunca, üst ortadan saat yönünde. */
    const float in = 9, r = PANEL_R - in, W = FM_W - 2 * in, H = FM_H - 2 * in;   /* panel köşesiyle eş merkezli */
    const float sw = W - 2 * r, sh = H - 2 * r, q = (float)M_PI * r / 2;
    const float P = 2 * sw + 2 * sh + 4 * q;
    s_perim_len = P;
    float d = fmodf(t * P + sw / 2, P);
    const float L[8] = {sw, q, sh, q, sw, q, sh, q};
    int seg = 0;
    while (seg < 7 && d > L[seg]) { d -= L[seg]; seg++; }
    const float x0 = in + r, x1 = in + r + sw, y0 = in + r, y1 = in + r + sh;
    float a;
    switch (seg) {
        case 0: *x = x0 + d; *y = in; *nx = 0; *ny = 1; return;
        case 1: a = -90 + d / q * 90; break;
        case 2: *x = FM_W - in; *y = y0 + d; *nx = -1; *ny = 0; return;
        case 3: a = d / q * 90; break;
        case 4: *x = x1 - d; *y = FM_H - in; *nx = 0; *ny = -1; return;
        case 5: a = 90 + d / q * 90; break;
        case 6: *x = in; *y = y1 - d; *nx = 1; *ny = 0; return;
        default: a = 180 + d / q * 90; break;
    }
    const float cx = (seg == 1 || seg == 3) ? x1 : x0, cy = (seg == 1 || seg == 7) ? y0 : y1;
    const float ar = a * (float)M_PI / 180;
    *x = cx + r * cosf(ar); *y = cy + r * sinf(ar); *nx = -cosf(ar); *ny = -sinf(ar);
}

static void draw_ticks(const fm_ctx_t* c)
{
    for (int i = 0; i < 120; i++) {
        float x, y, nx, ny;
        perim_point(i / 120.0f, &x, &y, &nx, &ny);
        const bool major = (i % 10) == 0;
        const float len = major ? 16 : 9;
        d_line(c, x, y, x + nx * len, y + ny * len, major ? 3 : 2, major ? lv_color_white() : lv_color_hex(0x5A5A5E));
    }
}

/* ── Ortak göstergeler ───────────────────────────────────────────────────── */
static void gauge270(const fm_ctx_t* c, float cx, float cy, float r, float w, const uint32_t* stops, int nst, float f,
                     bool ok)
{
    const int segs = 14;
    for (int i = 0; i < segs; i++) {
        const float g = (float)i / (segs - 1) * (nst - 1);
        const int k = (int)g > nst - 2 ? nst - 2 : (int)g;
        const lv_color_t col = lv_color_mix(lv_color_hex(stops[k + 1]), lv_color_hex(stops[k]), (uint8_t)((g - k) * 255));
        const int a0 = 135 + 270 * i / segs, a1 = 135 + 270 * (i + 1) / segs + (i < segs - 1 ? 1 : 0);
        d_arc(c, cx, cy, r, w, a0, a1, ok ? col : lv_color_hex(0x3A3A3C), i == 0 || i == segs - 1);
    }
    if (!ok) return;
    f = f < 0 ? 0 : (f > 1 ? 1 : f);
    const float ar = (135 + 270 * f) * (float)M_PI / 180;
    d_circle(c, cx + r * cosf(ar), cy + r * sinf(ar), w + 1, lv_color_black());
    d_circle(c, cx + r * cosf(ar), cy + r * sinf(ar), w * 0.75f, lv_color_white());
}

static void draw_temp(const fm_ctx_t* c, float cx, float cy)
{
    static const uint32_t stops[4] = {0x30D158, 0xFFD60A, 0xFF9F0A, 0xFF453A};
    const int span = s_d.tmax - s_d.tmin;
    gauge270(c, cx, cy, 40, 6, stops, 4, span > 0 ? (float)(s_d.temp - s_d.tmin) / span : 0.5f, s_d.wx_ok);
    char b[12];
    if (!s_d.wx_ok) { d_text(c, "--", s_f_num, lv_color_white(), cx - 40, cy - 22, 80, LV_TEXT_ALIGN_CENTER); return; }
    snprintf(b, sizeof b, "%d", s_d.temp);
    d_text(c, b, s_f_num, lv_color_white(), cx - 40, cy - 24, 80, LV_TEXT_ALIGN_CENTER);
    snprintf(b, sizeof b, "%d", s_d.tmin);
    d_text(c, b, s_f_sm, lv_color_hex(0x30D158), cx - 32, cy + 14, 30, LV_TEXT_ALIGN_CENTER);
    snprintf(b, sizeof b, "%d", s_d.tmax);
    d_text(c, b, s_f_sm, lv_color_hex(0xFF9F0A), cx + 2, cy + 14, 30, LV_TEXT_ALIGN_CENTER);
}

/* Apple gün batımı simgesi: ufuk çizgisi, yarım güneş, ışınlar, üstte aşağı ok. k = ölçek (1 ≈ 30 px) */
static void glyph_sunset(const fm_ctx_t* c, float cx, float cy, float k, lv_color_t col)
{
    d_arc(c, cx, cy, 7 * k, 7 * k, 180, 360, col, false);
    d_line(c, cx - 15 * k, cy + 1 * k, cx + 15 * k, cy + 1 * k, 2.2f * k, col);
    for (int i = 0; i < 5; i++) {
        const float a = (float)M_PI * (180 + 22.5f + i * 33.75f) / 180;
        if (i == 2) continue;   /* tepede ok var */
        d_line(c, cx + 10 * k * cosf(a), cy + 10 * k * sinf(a), cx + 13.5f * k * cosf(a), cy + 13.5f * k * sinf(a), 1.8f * k, col);
    }
    d_line(c, cx, cy - 19 * k, cx, cy - 11 * k, 1.8f * k, col);
    d_line(c, cx - 3 * k, cy - 14 * k, cx, cy - 11 * k, 1.8f * k, col);
    d_line(c, cx + 3 * k, cy - 14 * k, cx, cy - 11 * k, 1.8f * k, col);
}

/* Yağmur simgesi: üç eğik kısa çizgi (Apple yağış olasılığı) */
static void glyph_rain(const fm_ctx_t* c, float x, float cy, lv_color_t col)
{
    for (int i = 0; i < 3; i++) d_line(c, x + i * 8 + 4, cy - 7, x + i * 8, cy + 7, 2.6f, col);
}

static void draw_sunset(const fm_ctx_t* c, float cx, float cy)
{
    d_circle(c, cx, cy, 44, C_DARK);
    glyph_sunset(c, cx, cy - 8, 1.15f, lv_color_hex(0xFFD60A));
    d_text(c, s_d.sun_ok ? s_d.sunset : "--", s_f_med, lv_color_white(), cx - 44, cy + 4, 88, LV_TEXT_ALIGN_CENTER);
}

static void ring(const fm_ctx_t* c, float cx, float cy, float r, float w, float frac, lv_color_t col)
{
    d_arc(c, cx, cy, r, w, 0, 360, lv_color_mix(col, lv_color_black(), 60), false);
    if (frac <= 0.005f) return;
    if (frac > 1) frac = 1;
    d_arc(c, cx, cy, r, w, 270, 270 + (int)(360 * frac), col, true);
}

static void draw_rings(const fm_ctx_t* c, float cx, float cy, float k)
{
    ring(c, cx, cy, 42 * k, 10 * k, (float)s_d.steps / STEP_GOAL, C_MOVE);
    ring(c, cx, cy, 30 * k, 10 * k, (float)s_d.active_min / ACTIVE_GOAL, C_EXER);
    ring(c, cx, cy, 18 * k, 10 * k, (float)s_d.move_hours / MOVEH_GOAL, C_STAND);
}

static void draw_battery(const fm_ctx_t* c, float cx, float cy, lv_color_t col_ok)
{
    const lv_color_t col = !s_d.bat_ok ? C_GRAY : (s_d.bat <= 20 && !s_d.charging ? C_RED : col_ok);
    ring(c, cx, cy, 38, 8, s_d.bat_ok ? s_d.bat / 100.0f : 0, col);
    char b[8];
    if (s_d.bat_ok) snprintf(b, sizeof b, "%u", s_d.bat); else snprintf(b, sizeof b, "--");
    d_text(c, b, s_f_num, lv_color_white(), cx - 44, cy - 22, 88, LV_TEXT_ALIGN_CENTER);
    if (s_d.charging) {
        lv_draw_label_dsc_t d; lv_draw_label_dsc_init(&d);
        d.text = LV_SYMBOL_CHARGE; d.font = &lv_font_montserrat_14; d.color = lv_color_hex(0x30D158);
        d.align = LV_TEXT_ALIGN_CENTER;
        lv_area_t a = {SX(cx - 18), SY(cy + 14), SX(cx + 18), SY(cy + 30)};
        lv_draw_label(c->L, &d, &a);
    }
}

/* ══ 0 · Modular ═══════════════════════════════════════════════════════════ */
static void draw_graph(const fm_ctx_t* c)
{
    char b[32];
    const uint32_t st = s_d.steps;
    if (st >= 1000) snprintf(b, sizeof b, "%lu,%03lu STEPS", (unsigned long)(st / 1000), (unsigned long)(st % 1000));
    else snprintf(b, sizeof b, "%lu STEPS", (unsigned long)st);
    d_text(c, b, s_f_med, lv_color_white(), 52, 244, 220, LV_TEXT_ALIGN_LEFT);
    d_text(c, "TODAY", s_f_med, C_RED, 230, 244, 130, LV_TEXT_ALIGN_RIGHT);

    const float gx = 86, gy = 276, gw = 272, gh = 66;
    uint16_t mx = 0;
    for (int i = 0; i < 96; i++) if (s_d.bins[i] > mx) mx = s_d.bins[i];
    snprintf(b, sizeof b, "%u", (unsigned)mx);
    d_text(c, b, s_f_sm, C_GRAY, 36, gy - 6, 46, LV_TEXT_ALIGN_RIGHT);
    d_text(c, "0", s_f_sm, C_GRAY, 36, gy + gh - 16, 46, LV_TEXT_ALIGN_RIGHT);
    static const char* const xl[4] = {"00", "06", "12", "18"};
    for (int k = 0; k < 4; k++) {
        const float x = gx + gw * k / 4.0f;
        for (float yy = gy - 4; yy < gy + gh + 4; yy += 6) d_line(c, x, yy, x, yy + 2, 1.5f, lv_color_hex(0x48484A));
        d_text(c, xl[k], s_f_sm, C_GRAY, x + 3, gy + gh + 4, 40, LV_TEXT_ALIGN_LEFT);
    }
    const float pitch = gw / 96.0f;
    for (int i = 0; i < 96 && i <= s_d.now_bin; i++) {
        const float x = gx + i * pitch + pitch / 2;
        if (!s_d.bins[i] || !mx) { d_line(c, x, gy + gh - 1, x, gy + gh, 2, lv_color_hex(0x48484A)); continue; }
        float h = gh * s_d.bins[i] / (float)mx;
        if (h < 3) h = 3;
        d_line(c, x, gy + gh - h, x, gy + gh, 2, i == s_d.now_bin ? C_RED : lv_color_white());
    }
}

static void draw_v0(fm_ctx_t* c)
{
    draw_ticks(c);
    draw_temp(c, 102, 92);
    draw_sunset(c, 205, 92);
    draw_rings(c, 308, 92, 1.0f);
    d_text(c, s_d.time, s_f_time, lv_color_white(), 0, 110, FM_W, LV_TEXT_ALIGN_CENTER);
    draw_graph(c);
    const float cy = 424;
    d_circle(c, 102, cy, 44, C_DARK);
    d_icon(c, &app_icon_walk, 102, cy, 50, C_EXER);
    d_circle(c, 205, cy, 44, C_DARK);
    d_icon(c, &app_icon_moon, 205, cy - 16, 28, lv_color_hex(0x8E8CFF));
    char b[12];
    if (s_d.sleep_ok) snprintf(b, sizeof b, "%u:%02u", s_d.sleep_min / 60, s_d.sleep_min % 60); else snprintf(b, sizeof b, "--");
    d_text(c, b, s_f_med, lv_color_white(), 161, cy + 2, 88, LV_TEXT_ALIGN_CENTER);
    draw_battery(c, 308, cy, lv_color_hex(0x30D158));
}

/* Ultra saati: Poppins Medium, yatayda %50 daraltılmış (condensed_digits.c) */
#define U_DIGIT_H 200
static void draw_condensed_time(fm_ctx_t* c, int hh, int mm, float cy, lv_color_t col)
{
#if defined(NAR_TTF_FONTS) && NAR_TTF_FONTS
    cdig_init(ttf_poppins_medium, U_DIGIT_H, 0.50f);
#endif
    char t[8]; snprintf(t, sizeof t, "%d:%02d", hh, mm);
    const int track = 6;   /* rakamlar arası ek boşluk */
    int total = 0;
    for (const char* p = t; *p; p++) { const cdig_glyph_t* g = cdig_get(*p); if (g) total += g->adv + track; }
    if (!total) { d_text(c, t, s_f_time, col, 0, cy - 70, FM_W, LV_TEXT_ALIGN_CENTER); return; }
    total -= track;
    float x = (FM_W - total) / 2.0f;
    const float base = cy + U_DIGIT_H / 2.0f;
    for (const char* p = t; *p; p++) {
        const cdig_glyph_t* g = cdig_get(*p);
        if (!g) continue;
        if (g->buf) {
            lv_draw_image_dsc_t d; lv_draw_image_dsc_init(&d);
            d.src = &g->img; d.recolor = col; d.recolor_opa = LV_OPA_COVER;
            const int32_t w = (int32_t)g->img.header.w, h = (int32_t)g->img.header.h;
            lv_area_t a;
            if (c->thumb) {
                d.scale_x = d.scale_y = (int32_t)(256 * c->s);
                d.pivot.x = 0; d.pivot.y = 0;
            }
            a.x1 = SX(x + g->ofs_x); a.y1 = SY(base + g->ofs_y); a.x2 = a.x1 + w - 1; a.y2 = a.y1 + h - 1;
            lv_draw_image(c->L, &d, &a);
        }
        x += g->adv + track;
    }
}
/* ══ 1 · Ultra (mavi, büyük saat) ══════════════════════════════════════════ */
#define U_TICKS 60
static void u_tick_geom(int i, float* x0, float* y0, float* x1, float* y1)
{
    float x, y, nx, ny;
    perim_point((float)i / U_TICKS, &x, &y, &nx, &ny);
    *x0 = x + nx * 2; *y0 = y + ny * 2; *x1 = x + nx * 22; *y1 = y + ny * 22;
}

static void draw_v1(fm_ctx_t* c)
{
    /* kenar: geçen saniyeler parlak mavi, kalanlar sönük (Apple: saniye göstergesi) */
    if (c->pass != 1) {
        for (int i = 0; i < U_TICKS; i++) {
            float x0, y0, x1, y1;
            u_tick_geom(i, &x0, &y0, &x1, &y1);
            const bool lit = c->thumb || i <= s_d.sec;
            d_line(c, x0, y0, x1, y1, 5, lit ? C_BLUE : lv_color_hex(0x2B3542));
        }
    }
    if (c->pass == 2) return;
    /* üst: pil, Sağlık, günlük hedef yüzdesi */
    d_circle(c, 112, 100, 44, C_DARK);
    draw_battery(c, 112, 100, lv_color_hex(0x30E0B0));
    d_circle(c, 205, 92, 40, C_DARK);
    d_icon(c, &app_icon_walk, 205, 92, 46, lv_color_hex(0x30D158));
    d_circle(c, 298, 100, 44, C_DARK);
    {
        const float fs = fminf((float)s_d.steps / STEP_GOAL, 1), fa = fminf((float)s_d.active_min / ACTIVE_GOAL, 1),
                    fm = fminf((float)s_d.move_hours / MOVEH_GOAL, 1);
        const int pct = (int)lroundf((fs + fa + fm) * 100 / 3);
        d_arc(c, 298, 100, 36, 12, 0, 360, lv_color_hex(0x1F2A44), false);
        int a = 270;
        const int s1 = (int)(120 * fs), s2 = (int)(120 * fa), s3 = (int)(120 * fm);
        if (s1 > 2) d_arc(c, 298, 100, 36, 12, a, a + s1 - 2, lv_color_hex(0x2F9BFF), false);
        a += 120;
        if (s2 > 2) d_arc(c, 298, 100, 36, 12, a, a + s2 - 2, lv_color_hex(0x1450E0), false);
        a += 120;
        if (s3 > 2) d_arc(c, 298, 100, 36, 12, a, a + s3 - 2, lv_color_hex(0xFF8FD0), false);
        char b[8]; snprintf(b, sizeof b, "%d", pct);
        d_text(c, b, s_f_num, lv_color_white(), 254, 78, 88, LV_TEXT_ALIGN_CENTER);
    }
    /* saat: ince uzun rakamlar */
    draw_condensed_time(c, s_d.hour, s_d.min, 256, C_BLUE);
    /* alt: alarm, hava, bildirim */
    const float cy = 410;
    d_circle(c, 112, cy, 44, C_DARK);
    d_icon(c, &app_icon_alarm, 112, cy, 46, lv_color_hex(0xFFB38A));
    d_circle(c, 205, cy + 8, 44, C_DARK);
    d_icon(c, s_d.wx_ok && s_d.wmo <= 1 ? &app_icon_sun : &app_icon_cloud, 205, cy - 18, 22, C_BLUE);
    char b[16];
    if (s_d.wx_ok) snprintf(b, sizeof b, "%d°", s_d.temp); else snprintf(b, sizeof b, "--");
    d_text(c, b, s_f_num, lv_color_white(), 161, cy - 8, 92, LV_TEXT_ALIGN_CENTER);
    if (s_d.wx_ok) { snprintf(b, sizeof b, "L:%d°", s_d.tmin); d_text(c, b, s_f_sm, lv_color_white(), 161, cy + 22, 88, LV_TEXT_ALIGN_CENTER); }
    d_circle(c, 298, cy, 44, C_DARK);
    {   /* mesaj balonu: elips + kuyruk; okunmamış sayısı içinde */
        lv_draw_rect_dsc_t d; lv_draw_rect_dsc_init(&d);
        d.bg_color = lv_color_hex(0x1ED760); d.bg_opa = LV_OPA_COVER; d.radius = LV_RADIUS_CIRCLE;
        lv_area_t a = {SX(298 - 30), SY(cy - 22), SX(298 + 30), SY(cy + 20)};
        lv_draw_rect(c->L, &d, &a);
        d_line(c, 278, cy + 12, 270, cy + 26, 7, lv_color_hex(0x1ED760));
        if (s_d.notif) {
            snprintf(b, sizeof b, "%u", s_d.notif > 99 ? 99 : s_d.notif);
            d_text(c, b, s_f_med, lv_color_hex(0x05391A), 268, cy - 14, 60, LV_TEXT_ALIGN_CENTER);
        }
    }
}

/* ══ 2 · Golden Hour ═══════════════════════════════════════════════════════ */
static void golden_rulers(fm_ctx_t* c)
{
    /* Kenar cetvelleri: sol = adım (hedef 8000), sağ = pil. Dolu kısım turuncu, imleç kalın turuncu çizgi. */
    const float fl = fminf((float)s_d.steps / STEP_GOAL, 1.0f), fr = s_d.bat_ok ? s_d.bat / 100.0f : 0;
    for (int side = 0; side < 2; side++) {
        const float x = side ? FM_W - 12 : 12, dir = side ? -1 : 1, f = side ? fr : fl;
        const float ytop = PANEL_R, ybot = FM_H - PANEL_R;   /* düz kenar; köşede kavisli çentikler devam eder */
        const float ym = ybot - (ybot - ytop) * f;
        for (int k = 0; k <= 46; k++) {
            const float y = ytop + (ybot - ytop) * k / 46.0f;
            const bool major = (k % 5) == 0;
            const lv_color_t col = y >= ym ? C_ORANGE : lv_color_hex(0x8E8E93);
            d_line(c, x, y, x + dir * (major ? 18 : 10), y, major ? 3 : 2, col);
        }
        d_line(c, x - dir * 2, ym, x + dir * 26, ym, 7, C_ORANGE);
        /* köşe yayı: kısa çizgiler */
        static const int ks[5] = {1, 2, 8, 9, 10};   /* ortası köşe yazısına ayrılır */
        for (int kk = 0; kk < 5; kk++) {
            const int k = ks[kk];
            const float a = (float)M_PI * (side ? (-90 + k * 8) : (180 + k * 8)) / 180;
            const float cx = side ? FM_W - PANEL_R : PANEL_R, cy = PANEL_R;   /* panel köşesiyle eş merkezli */
            const float r0 = PANEL_R - 10, r1 = r0 - ((k % 5 == 0) ? 16 : 9);
            d_line(c, cx + r0 * cosf(a), cy + r0 * sinf(a), cx + r1 * cosf(a), cy + r1 * sinf(a), 2, lv_color_hex(0x8E8E93));
        }
    }
}

static void draw_orrery(fm_ctx_t* c, float cx, float cy)
{
    d_circle(c, cx, cy, 44, lv_color_black());
    static const float R[4] = {12, 20, 29, 39};
    static const float L0[4] = {252.25f, 181.98f, 100.46f, 355.43f}, N[4] = {4.09233f, 1.60213f, 0.98560f, 0.52403f};
    static const uint32_t COL[4] = {0xB0B0B0, 0xF5D58A, 0x4DA3FF, 0xFF6040};
    const double days = s_d.now > 946728000 ? (s_d.now - 946728000) / 86400.0 : 0;
    for (int i = 0; i < 4; i++) d_arc(c, cx, cy, R[i], 1.2f, 0, 360, lv_color_hex(0x48484A), false);
    d_circle(c, cx, cy, 6, lv_color_hex(0xFFC93C));
    for (int i = 0; i < 4; i++) {
        const double L = fmod(L0[i] + N[i] * days, 360.0) * M_PI / 180;
        d_circle(c, cx + R[i] * (float)cos(L), cy - R[i] * (float)sin(L), i == 2 ? 4 : 3.2f, lv_color_hex(COL[i]));
    }
}

static void draw_wind(fm_ctx_t* c, float cx, float cy)
{
    d_circle(c, cx, cy, 44, lv_color_black());
    for (int k = 0; k < 36; k++) {
        const float a = k * 10 * (float)M_PI / 180;
        const float r1 = (k % 9 == 0) ? 32 : 37;
        d_line(c, cx + 42 * cosf(a), cy + 42 * sinf(a), cx + r1 * cosf(a), cy + r1 * sinf(a), 1.5f, lv_color_hex(0x8E8E93));
    }
    d_text(c, "W", s_f_sm, lv_color_white(), cx - 41, cy - 10, 16, LV_TEXT_ALIGN_CENTER);
    d_text(c, "E", s_f_sm, lv_color_white(), cx + 25, cy - 10, 16, LV_TEXT_ALIGN_CENTER);
    char b[8];
    if (s_d.wx_ok) {
        /* ok rüzgârın gittiği yönü gösterir (gelen yön + 180) */
        const float a = ((s_d.wind_dir + 180) % 360 - 90) * (float)M_PI / 180;
        const lv_color_t bl = lv_color_hex(0x64B5FF);
        d_line(c, cx - 40 * cosf(a), cy - 40 * sinf(a), cx - 30 * cosf(a), cy - 30 * sinf(a), 3, bl);
        d_line(c, cx + 30 * cosf(a), cy + 30 * sinf(a), cx + 42 * cosf(a), cy + 42 * sinf(a), 4, bl);
        snprintf(b, sizeof b, "%d", (int)lroundf(s_d.wind));
    } else snprintf(b, sizeof b, "--");
    d_text(c, b, s_f_num, lv_color_white(), cx - 30, cy - 26, 60, LV_TEXT_ALIGN_CENTER);
    d_text(c, "KM/H", s_f_sm, lv_color_white(), cx - 30, cy + 6, 60, LV_TEXT_ALIGN_CENTER);
}

static void dur_text(char* b, size_t n, long s)
{
    if (s < 0) s = 0;
    const long h = s / 3600, m = (s % 3600) / 60;
    if (h) snprintf(b, n, "in %ldhr %ldmin", h, m); else snprintf(b, n, "in %ldmin", m);
}

static void draw_v2(fm_ctx_t* c)
{
    golden_rulers(c);
    /* üst: tarih, düşme algılama, gezegenler */
    char b[40];
    d_circle(c, 112, 84, 40, C_DARK);
    d_text(c, DAY_EN[s_d.wday % 7], s_f_sm, C_RED, 72, 56, 80, LV_TEXT_ALIGN_CENTER);
    snprintf(b, sizeof b, "%d", s_d.mday);
    d_text(c, b, s_f_num, lv_color_white(), 72, 72, 80, LV_TEXT_ALIGN_CENTER);
    d_circle(c, 205, 36, 7, C_RED);   /* üst orta kırmızı nokta (Apple: kayıt/konum göstergesi) */
    {
        const float cx = 205, cy = 84;
        for (int k = 0; k < 20; k++) {
            const int a0 = 120 + k * 15;
            if (a0 >= 420) break;
            d_arc(c, cx, cy, 36, 6, a0, a0 + 10, k < 4 ? lv_color_hex(0x30D158) : lv_color_hex(0x3A3A3C), false);
        }
        d_circle(c, cx, cy - 6, 15, lv_color_hex(0x30D158));
        d_line(c, cx - 7, cy - 6, cx - 2, cy - 1, 3, lv_color_black());
        d_line(c, cx - 2, cy - 1, cx + 7, cy - 11, 3, lv_color_black());
        d_text(c, "FALL", s_f_sm, lv_color_white(), cx - 30, cy + 18, 60, LV_TEXT_ALIGN_CENTER);
    }
    draw_orrery(c, 298, 84);

    /* saat: geniş rakam, gri iki nokta */
    {
        char hh[4], mm[4];
        snprintf(hh, sizeof hh, "%02d", s_d.hour); snprintf(mm, sizeof mm, "%02d", s_d.min);
        d_text(c, hh, s_f_time, lv_color_white(), 16, 118, 172, LV_TEXT_ALIGN_RIGHT);
        d_text(c, mm, s_f_time, lv_color_white(), 224, 118, 176, LV_TEXT_ALIGN_LEFT);
        d_circle(c, 205, 172, 7, lv_color_hex(0x8E8E93));
        d_circle(c, 205, 206, 7, lv_color_hex(0x8E8E93));
    }

    /* güneş yayı: gün doğumu → batımı arası konum (gece: yay sönük, güneş yok) */
    {
        const float ccx = 80, ccy = 640, r = 320;
        const int a0 = 270, a1 = 297;
        const bool day = s_d.sunrise_t && s_d.sunset_t && s_d.now >= s_d.sunrise_t && s_d.now <= s_d.sunset_t;
        for (int k = a0; k < a1; k += 1) {
            const uint8_t mix = (uint8_t)(255 * (k - a0) / (a1 - a0));
            lv_color_t col = lv_color_mix(lv_color_hex(0xFF9F0A), lv_color_hex(0x5E8BFF), mix);
            if (!day) col = lv_color_mix(col, lv_color_black(), 110);
            d_arc(c, ccx, ccy, r, 4, k, k + 2, col, k == a0 || k == a1 - 1);
        }
        /* güneş her zaman yayda: gündüz konumunda parlak; gece sönük (batımdan sonra sağ uçta, gece yarısından
         * sonra sol uçta doğmayı bekler) */
        float f = 0;
        if (day) f = (float)(s_d.now - s_d.sunrise_t) / (float)(s_d.sunset_t - s_d.sunrise_t);
        else if (s_d.sunset_t && s_d.now > s_d.sunset_t) f = 1;
        f = f < 0 ? 0 : (f > 1 ? 1 : f);
        const float a = (a0 + (a1 - a0) * f) * (float)M_PI / 180;
        const float sx = ccx + (r + 20) * cosf(a), sy = ccy + (r + 20) * sinf(a);
        const lv_color_t sc = day ? lv_color_hex(0xFFD60A) : lv_color_hex(0x7A6A3A);
        d_circle(c, sx, sy, 6, sc);
        for (int k = 0; k < 8; k++) {
            const float t = k * (float)M_PI / 4;
            d_line(c, sx + 10 * cosf(t), sy + 10 * sinf(t), sx + 14 * cosf(t), sy + 14 * sinf(t), 2, sc);
        }
    }
    /* altın saat metni */
    {
        const char* title = "Golden Hour";
        if (s_d.golden_t && s_d.now < s_d.golden_t) dur_text(b, sizeof b, (long)(s_d.golden_t - s_d.now));
        else if (s_d.sunset_t && s_d.now < s_d.sunset_t) { title = "Golden Hour"; snprintf(b, sizeof b, "now"); }
        else { title = "Sunrise"; dur_text(b, sizeof b, (long)(s_d.next_sunrise_t - s_d.now)); }
        d_text(c, title, s_f_num, lv_color_hex(0xF2E2C4), 140, 252, 222, LV_TEXT_ALIGN_RIGHT);
        d_text(c, b, s_f_med, lv_color_white(), 140, 290, 222, LV_TEXT_ALIGN_RIGHT);
        time_t ev = (title[0] == 'S') ? s_d.next_sunrise_t : s_d.sunset_t;
        if (ev) {
            struct tm st; localtime_r(&ev, &st);
            snprintf(b, sizeof b, "%02d:%02d", st.tm_hour, st.tm_min);
            d_text(c, b, s_f_med, lv_color_white(), 220, 318, 142, LV_TEXT_ALIGN_RIGHT);
            glyph_sunset(c, 280, 336, 0.9f, lv_color_hex(0xD8D8DC));
        }
        if (s_d.wx_ok) {   /* yağış olasılığı + bulutluluk (Apple düzeni); bilinmiyorsa nem */
            const lv_color_t bl = lv_color_hex(0x64B5FF);
            glyph_rain(c, 186, 364, bl);
            if (s_d.precip >= 0) snprintf(b, sizeof b, "%d %%", s_d.precip); else snprintf(b, sizeof b, "--");
            d_text(c, b, s_f_med, lv_color_white(), 212, 350, 62, LV_TEXT_ALIGN_LEFT);
            d_icon(c, &app_icon_cloud, 290, 362, 28, bl);
            if (s_d.cloud >= 0) snprintf(b, sizeof b, "%d %%", s_d.cloud); else snprintf(b, sizeof b, "%d %%", s_d.humidity);
            d_text(c, b, s_f_med, lv_color_white(), 310, 350, 60, LV_TEXT_ALIGN_LEFT);
        }
    }
    /* alt: halkalar, rüzgâr, sıcaklık; altında şehir */
    d_circle(c, 112, 420, 44, lv_color_black());
    draw_rings(c, 112, 420, 0.95f);
    draw_wind(c, 205, 420);
    draw_temp(c, 298, 420);
    if (s_d.city[0]) d_text(c, s_d.city, s_f_med, C_ORANGE, 105, 466, 200, LV_TEXT_ALIGN_CENTER);
}

/* ══ 3 · Readiness ═════════════════════════════════════════════════════════ */
static int readiness_score(void)
{
    if (!s_d.sleep_ok) return -1;
    float sc = 10.0f * fminf(s_d.sleep_min / 450.0f, 1.0f);
    if (s_d.sleep_awake > 60) sc -= (s_d.sleep_awake - 60) / 30.0f;
    int v = (int)lroundf(sc);
    return v < 1 ? 1 : (v > 10 ? 10 : v);
}

/* Readiness kenar ölçeği (Apple Ultra "Readiness" kadranı): çentikler yan kenar + köşe kavisleri boyunca;
 * köşe yazısının açısal aralığı boş bırakılır. Sol işaretçi zincir halkası, sağ işaretçi dolu çubuk + halka. */


static void ready_ticks(fm_ctx_t* c, bool right, float ym)
{
    /* 2026-12-06 (cihazda düzensiz görünüyordu): çentikler tam piksele oturur (yarım piksel → bulanık),
     * aralık her yerde ~8 px, köşe çentikleri yan kenardakilerle aynı hizada (aynı merkezden 69 px). */
    const float in = 9, r = PANEL_R - in, cxl = in + r, cxr = FM_W - in - r, cyt = in + r, cyb = FM_H - in - r;
    const lv_color_t g = lv_color_hex(0x6E6E73), gm = lv_color_hex(0xA1A1A6);
    const float x = right ? FM_W - in - 2 : in + 2, dir = right ? -1 : 1;
    const int n = (int)lroundf((cyb - cyt) / 8.0f);          /* aralık sayısı */
    const float step = (cyb - cyt) / n;                       /* ~8 px */
    for (int k = 0; k <= n; k++) {
        const float y = (float)lroundf(cyt + k * step);
        (void)ym;   /* Apple: çentikler işaretçinin yarı saydam gövdesinin içinden geçer */
        const bool major = (k % 5) == 0;
        d_line(c, x, y, x + dir * (major ? 15 : 9), y, 2, major ? gm : g);
    }
    /* köşe kavisi: yan kenardan köşe yazısına kadar, aynı hiza ve aralık */
    const float r0 = right ? x - cxr : cxl - x;               /* 69 */
    const float da = step / r0 * 180 / (float)M_PI;
    for (int corner = 0; corner < 2; corner++) {
        const bool bottom = corner == 1;
        const int ci = right ? (bottom ? 2 : 1) : (bottom ? 3 : 0);
        const float side_a = right ? (bottom ? 0 : 360) : 180;
        const float lab_a = (ci == 0 || ci == 2) ? s_corner_amin[ci] - 5 : s_corner_amax[ci] + 5;
        const float sgn = (side_a < lab_a) ? 1.0f : -1.0f;
        const float ccx = right ? cxr : cxl, ccy = bottom ? cyb : cyt;
        for (int k = 1;; k++) {
            const float a = side_a + sgn * k * da;
            if ((sgn > 0 && a > lab_a) || (sgn < 0 && a < lab_a)) break;
            const float ar = a * (float)M_PI / 180;
            d_line(c, ccx + r0 * cosf(ar), ccy + r0 * sinf(ar), ccx + (r0 - 9) * cosf(ar), ccy + (r0 - 9) * sinf(ar), 2, g);
        }
    }
}

static void side_scale(fm_ctx_t* c, bool right, float f, bool ok)
{
    const float ytop = PANEL_R + 34, ybot = FM_H - PANEL_R - 34;   /* düz kenar bandında (köşe kavisine taşmaz) */
    f = f < 0 ? 0 : (f > 1 ? 1 : f);
    const float ym = (float)lroundf(ok ? ybot - (ybot - ytop) * f : (ytop + ybot) / 2);
    ready_ticks(c, right, ym);
    /* Apple görselinden (büyütülmüş): gövde yarı saydam mavi, çentikler içinden görünür; halkalar kalın ve içi siyah */
    const lv_color_t col = ok ? C_RBLUE : lv_color_hex(0x2B4F7A);
    const float cx = right ? FM_W - 9 - 2 - 4.5f : 9 + 2 + 4.5f;   /* çentik bandının ortası */
    if (!right) {
        /* zincir: üstte yuvarlak halka, ortada yarı saydam bağ, altta uzun oval halka */
        d_rrect(c, cx - 6.5f, ym - 20, 13, 40, 6, col, LV_OPA_40, 0, col);
        d_circle(c, cx, ym - 19, 8.5f, col);
        d_circle(c, cx, ym - 19, 5, lv_color_black());
        d_rrect(c, cx - 8.5f, ym + 3, 17, 27, 8.5f, lv_color_black(), LV_OPA_COVER, 3.5f, col);
    } else {
        /* çubuk: üstte geniş yatay çizgi, yarı saydam gövde, altta kalın halka */
        d_rrect(c, cx - 6.5f, ym - 20, 13, 34, 5, col, LV_OPA_40, 0, col);
        d_line(c, cx - 12, ym - 20, cx + 12, ym - 20, 3.5f, col);
        d_circle(c, cx, ym + 16, 8.5f, col);
        d_circle(c, cx, ym + 16, 5, lv_color_black());
    }
}

static void draw_v3(fm_ctx_t* c)
{
    /* Yerleşim Apple Ultra "Readiness" görselinden ölçüldü (410x502'ye ölçekli):
     * nokta y20, tarih y65, saat 95-175, kart 192-326, alt daireler y390, köşe yazıları y~453. */
    side_scale(c, false, s_d.sleep_ok ? s_d.sleep_min / 600.0f : 0, s_d.sleep_ok);
    side_scale(c, true, (float)s_d.steps / (STEP_GOAL * 1.25f), true);
    char b[32];

    /* üst orta gösterge: okunmamış bildirim varsa kırmızı (Apple), yoksa gri. 2026-12-07: Ayarlar > Notifications >
     * Notifications Indicator kapalıysa kırmızı çıkmaz (Apple "Notifications Indicator"). */
    d_circle(c, 205, 22, 10, s_d.notif_dot ? C_RED : lv_color_hex(0x48484A));
    if (!s_d.notif_dot) d_circle(c, 205, 22, 3.5f, lv_color_hex(0x1C1C1E));

    snprintf(b, sizeof b, "%s %s %d", DAY_EN[s_d.wday % 7], MON_EN[s_d.mon % 12], s_d.mday);
    d_text(c, b, s_f_med, lv_color_white(), 0, 50, FM_W, LV_TEXT_ALIGN_CENTER);
    d_text(c, s_d.time, c->thumb ? s_f_time : s_f_rtime, lv_color_white(), 0, 64, FM_W, LV_TEXT_ALIGN_CENTER);

    /* kart: hazır olma puanı */
    const int sc = readiness_score();
    const float ky = 192, kh = 134, acx = 122, acy = ky + 92, ar0 = 44;
    d_rrect(c, 46, ky, 318, kh, 24, C_RCARD, LV_OPA_COVER, 0, C_RCARD);
    d_arc(c, acx, acy, ar0, 14, 180, 360, lv_color_hex(0x48484A), true);   /* Apple: gri kalın yay */
    if (sc > 0) {
        const float a = (180 + sc * 18) * (float)M_PI / 180;
        d_circle(c, acx + ar0 * cosf(a), acy + ar0 * sinf(a), 13, C_RCARD);
        d_circle(c, acx + ar0 * cosf(a), acy + ar0 * sinf(a), 11, C_RMINT);   /* değer: camgöbeği nokta */
        snprintf(b, sizeof b, "%d", sc);
    } else snprintf(b, sizeof b, "--");
    d_text(c, b, s_f_big, C_RMINT, acx - 40, acy - 40, 80, LV_TEXT_ALIGN_CENTER);
    d_text(c, "Readiness", s_f_num, lv_color_white(), 194, ky + 30, 166, LV_TEXT_ALIGN_LEFT);
    const char* msg = sc < 0 ? "Wear Tonight" : (sc >= 7 ? "Go For It" : (sc >= 4 ? "Take It Easy" : "Rest Up"));
    const bool long_msg = strlen(msg) > 10;
    d_text(c, msg, long_msg ? s_f_med : s_f_num, C_RMINT, 194, ky + (long_msg ? 74 : 66), 166, LV_TEXT_ALIGN_LEFT);

    /* alt: adım, koşu, hava */
    const float cy = 390, r = 46;
    d_circle(c, 103, cy, r, C_RCARD);
    d_icon(c, &app_icon_walk, 103, cy - 25, 20, C_MOVE);
    fmt_k(b, sizeof b, s_d.steps);
    d_text(c, b, s_f_num, lv_color_white(), 59, cy - 20, 88, LV_TEXT_ALIGN_CENTER);
    d_text(c, "STEPS", s_f_sm, C_MOVE, 59, cy + 13, 88, LV_TEXT_ALIGN_CENTER);

    d_circle(c, 206, cy, r, C_RCARD);
    d_icon(c, &app_icon_run, 206, cy, 50, lv_color_hex(0xA6FF00));

    /* hava (Apple: yeşil→sarı halka, ortada anlık, altta düşük / yüksek) */
    d_circle(c, 309, cy, r, C_RCARD);
    {
        static const uint32_t ty[2] = {0x30D158, 0xFFD60A};
        const int span = s_d.tmax - s_d.tmin;
        gauge270(c, 309, cy, 38, 6, ty, 2, span > 0 ? (float)(s_d.temp - s_d.tmin) / span : 0.5f, s_d.wx_ok);
        if (s_d.wx_ok) {
            const bool clear = s_d.wmo <= 1;
            d_icon(c, clear ? (s_d.night ? &app_icon_moon : &app_icon_sun) : &app_icon_cloud, 309, cy - 25, 16,
                   clear && !s_d.night ? lv_color_hex(0xFFD60A) : lv_color_white());
            snprintf(b, sizeof b, "%d°", s_d.temp);
            d_text(c, b, s_f_num, lv_color_white(), 265 + 4, cy - 16, 88, LV_TEXT_ALIGN_CENTER);
            snprintf(b, sizeof b, "%d", s_d.tmin);
            d_text(c, b, s_f_sm, lv_color_hex(0x30D158), 309 - 32, cy + 16, 30, LV_TEXT_ALIGN_CENTER);
            snprintf(b, sizeof b, "%d", s_d.tmax);
            d_text(c, b, s_f_sm, lv_color_hex(0xFFD60A), 309 + 2, cy + 16, 30, LV_TEXT_ALIGN_CENTER);
        } else d_text(c, "--", s_f_num, lv_color_white(), 265, cy - 22, 88, LV_TEXT_ALIGN_CENTER);
    }
}

/* ── Kavisli köşe yazıları (döndürülmüş harf etiketleri) ─────────────────── */
static void curve_clear(void)
{
    s_curve_n = 0;
}

/* corner: 0 sol-üst, 1 sağ-üst, 2 sağ-alt, 3 sol-alt */
/* Readiness köşe yazısı yolu (Apple: yazı ekran kenarına paralel): düz kenar → geniş köşe kavisi → düz kenar.
 * din: yazı ekseninin kenara uzaklığı, rc: yolun köşe yarıçapı (ekran camından geniş; harfler yavaş döner).
 * Okuma yönü: üstte soldan sağa, altta da soldan sağa (harflerin üstü ekranın içine bakar). s = kavis başından yay uzunluğu. */
/* 2026-12-06: yazı çentik halkasının üstünde (Apple: yazı halkanın parçası). Çentik bandı kenardan 11-20 px,
 * köşe merkezi (80,80) → yazı ekseni kenardan 16 px, köşe yarıçapı 64 (çentiklerle aynı merkez). */
#define RP_DIN 16.0f
#define RP_RC  (PANEL_R - RP_DIN)   /* 96: panel köşesiyle eş merkezli */
static void rpath_pt(int corner, float s, float* x, float* y)
{
    const float din = RP_DIN, rc = RP_RC, q = (float)M_PI * rc / 2;
    const float W = FM_W, H = FM_H;
    float cx, cy, th;
    switch (corner) {
        case 0: cx = din + rc; cy = din + rc;
            if (s < 0) { *x = din; *y = cy - s; return; }
            if (s > q) { *x = cx + (s - q); *y = din; return; }
            th = 180 + s / rc * 180 / (float)M_PI; break;
        case 1: cx = W - din - rc; cy = din + rc;
            if (s < 0) { *x = cx + s; *y = din; return; }
            if (s > q) { *x = W - din; *y = cy + (s - q); return; }
            th = 270 + s / rc * 180 / (float)M_PI; break;
        case 3: cx = din + rc; cy = H - din - rc;
            if (s < 0) { *x = din; *y = cy + s; return; }
            if (s > q) { *x = cx + (s - q); *y = H - din; return; }
            th = 180 - s / rc * 180 / (float)M_PI; break;
        default: cx = W - din - rc; cy = H - din - rc;
            if (s < 0) { *x = cx + s; *y = H - din; return; }
            if (s > q) { *x = W - din; *y = cy - (s - q); return; }
            th = 90 - s / rc * 180 / (float)M_PI; break;
    }
    *x = cx + rc * cosf(th * (float)M_PI / 180);
    *y = cy + rc * sinf(th * (float)M_PI / 180);
}

static void curve_text_path(const char* txt, int corner, lv_color_t col)
{
    const float q = (float)M_PI * RP_RC / 2;
    /* yazının ortası: üst/alt kenara doğru (TL ve BL'de kavisin sonuna, TR ve BR'de başına yakın) */
    const float frac = (corner == 0 || corner == 3) ? 0.78f : 0.22f;
    float total = 0;
    for (const char* p = txt; *p; p++) total += lv_font_get_glyph_width(s_f_sm, (uint32_t)*p, 0) + 1;
    float sp = frac * q - total / 2;
    /* çentik boşluğu için açı aralığı: çentik merkezine (80,80 ve aynaları) göre */
    const float tcx = (corner == 1 || corner == 2) ? FM_W - PANEL_R : PANEL_R, tcy = corner >= 2 ? FM_H - PANEL_R : PANEL_R;
    float amin = 999, amax = -999;
    for (const char* p = txt; *p && s_curve_n < CURVE_MAX; p++) {
        const float w = lv_font_get_glyph_width(s_f_sm, (uint32_t)*p, 0) + 1;
        const float sc = sp + w / 2;
        float x, y, x0, y0, x1, y1;
        rpath_pt(corner, sc, &x, &y);
        rpath_pt(corner, sc - 0.5f, &x0, &y0);
        rpath_pt(corner, sc + 0.5f, &x1, &y1);
        const float rot = atan2f(y1 - y0, x1 - x0) * 180 / (float)M_PI;
        char ch[2] = {*p, 0};
        lv_point_t sz; lv_text_get_size(&sz, ch, s_f_sm, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        fm_curve_t* k = &s_curve[s_curve_n++];
        k->ch = *p; k->col = col; k->w = (int16_t)sz.x; k->h = (int16_t)sz.y;
        k->x = (int16_t)(lroundf(x) - sz.x / 2);
        k->y = (int16_t)(lroundf(y) - sz.y / 2);
        k->rot = (int16_t)lroundf(rot * 10);
        float a = atan2f(y - tcy, x - tcx) * 180 / (float)M_PI;
        if (a < 0) a += 360;
        if (corner == 2 && a > 270) a -= 360;   /* sağ-alt: 0 civarı */
        amin = fminf(amin, a); amax = fmaxf(amax, a);
        sp += w;
    }
    s_corner_amin[corner & 3] = amin; s_corner_amax[corner & 3] = amax;
}

static void curve_text(const char* txt, int corner, lv_color_t col)
{
    if (s_variant == 3) { curve_text_path(txt, corner, col); return; }
    const float ccx = (corner == 1 || corner == 2) ? FM_W - PANEL_R : PANEL_R, ccy = corner >= 2 ? FM_H - PANEL_R : PANEL_R;
    /* Readiness (Apple): yazılar köşenin ortasında değil, üst/alt kenara doğru kaymış (s_curve_shift derece) */
    const float sh = s_curve_shift;
    const float mid = corner == 0 ? 225 + sh : (corner == 1 ? 315 - sh : (corner == 2 ? 45 + sh : 135 - sh));
    s_corner_mid[corner & 3] = mid;
    const bool bottom = corner >= 2;
    const float r = PANEL_R - (bottom ? 36 : 34);   /* panel kenarından 34-36 px içeride, eş merkezli */
    float total = 0;
    for (const char* p = txt; *p; p++) total += lv_font_get_glyph_width(s_f_sm, (uint32_t)*p, 0) + 1;
    const float span = total / r * 180 / (float)M_PI;
    s_corner_span[corner & 3] = span;
    float a = bottom ? mid + span / 2 : mid - span / 2;
    for (const char* p = txt; *p && s_curve_n < CURVE_MAX; p++) {
        const float w = lv_font_get_glyph_width(s_f_sm, (uint32_t)*p, 0) + 1;
        const float da = w / r * 180 / (float)M_PI;
        const float ac = bottom ? a - da / 2 : a + da / 2;
        const float ar = ac * (float)M_PI / 180;
        char ch[2] = {*p, 0};
        lv_point_t sz; lv_text_get_size(&sz, ch, s_f_sm, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        fm_curve_t* k = &s_curve[s_curve_n++];
        k->ch = *p; k->col = col; k->w = (int16_t)sz.x; k->h = (int16_t)sz.y;
        k->x = (int16_t)((int32_t)(ccx + r * cosf(ar)) - sz.x / 2);
        k->y = (int16_t)((int32_t)(ccy + r * sinf(ar)) - sz.y / 2);
        k->rot = (int16_t)((bottom ? ac - 90 : ac + 90) * 10);
        a = bottom ? a - da : a + da;
    }
}

static const char* sleep_word(void)
{
    if (!s_d.sleep_ok) return "NO DATA";
    return s_d.sleep_min < 360 ? "LOW" : (s_d.sleep_min > 570 ? "HIGH" : "TYPICAL");
}
static const char* act_word(void)
{
    return s_d.steps < STEP_GOAL / 4 ? "LOW" : (s_d.steps > STEP_GOAL ? "HIGH" : "STEADY");
}

static void curve_apply(void)
{
    /* yalnız içerik değişince yeniden kur */
    int sig = s_variant * 100;
    if (s_variant == 3) sig += (int)(sleep_word()[0]) + (int)(act_word()[0]) * 3;
    if (s_variant == 2) sig += 7;
    if (s_variant < 2) sig = -2;
    if (sig == s_curve_sig) return;
    s_curve_sig = sig;
    curve_clear();
    if (s_variant == 3) {
        curve_text("VITALS", 0, lv_color_hex(0xC7C7CC));
        curve_text("TRAINING", 1, lv_color_hex(0xC7C7CC));
        curve_text(sleep_word(), 3, C_RBLUE);
        curve_text(act_word(), 2, C_RBLUE);
    } else if (s_variant == 2) {
        curve_text("8000", 0, lv_color_hex(0xC7C7CC));
        curve_text("100", 1, lv_color_hex(0xC7C7CC));
        curve_text("STEPS", 3, lv_color_hex(0xC7C7CC));
        curve_text("BAT", 2, lv_color_hex(0xC7C7CC));
    }
}

/* Döndürülmüş harfler: her biri küçük bir ara katmana yazılıp döndürülerek basılır (yalnız önbellek çiziminde) */
static void curve_draw(fm_ctx_t* c)
{
    for (int i = 0; i < s_curve_n; i++) {
        const fm_curve_t* k = &s_curve[i];
        const lv_area_t a = {c->ox + k->x, c->oy + k->y, c->ox + k->x + k->w - 1, c->oy + k->y + k->h - 1};
        lv_layer_t* cl = lv_draw_layer_create(c->L, LV_COLOR_FORMAT_ARGB8888, &a);
        if (!cl) continue;
        lv_draw_label_dsc_t d; lv_draw_label_dsc_init(&d);
        char ch[2] = {k->ch, 0};
        d.text = ch; d.text_local = 1; d.font = s_f_sm; d.color = k->col;
        lv_draw_label(cl, &d, &a);
        lv_draw_image_dsc_t id; lv_draw_image_dsc_init(&id);
        id.src = cl; id.rotation = k->rot; id.pivot.x = k->w / 2; id.pivot.y = k->h / 2;
        lv_draw_layer(c->L, &id, &a);
    }
}

/* ══ 4 · Location (2026-12-07) ═════════════════════════════════════════════
 * Referans: kullanıcının gösterdiği Apple Watch Ultra "GPS" kadranı. Ölçüler (410×502, PANEL_R 112):
 *   panel       x 10-399, y 10-321 (#1C1C1E); üst köşeler R 102 (panel köşesiyle eş merkezli), alt köşeler R 30
 *   durum       orta y 90: iğne (50, 70-110), "Location" taban çizgisi y 84, oda / Active / Off taban y 113 (x 76);
 *               pil simgesi 44×22 (y 79-101) + "86%" sağ kenar x 376, taban y 101
 *   saat        rakam üstü y 136, yükseklik ~112 (Poppins SemiBold 156, yatayda ×0,84), x ortası 205
 *   tarih       "Sat, Apr 26" taban y 290 (Poppins Medium 30), ortalı
 *   daireler    r 60, merkez y 418 (alt kenar 478; ekran altına 24 px), x 73 / 205 / 337 (aralık 12 px)
 * Poppins ölçüleri TTF'ten okundu (upem 1000, ascender 1050, rakam yüksekliği ~717, ':' 0-563). */
#define C_LPANEL lv_color_hex(0x1C1C1E)
#define C_LCIRC  lv_color_hex(0x2C2C2E)
#define C_LGREEN lv_color_hex(0x30D158)
#define C_LSTEP  lv_color_hex(0x40E0D0)
#define C_LSUN   lv_color_hex(0xFFD60A)
#define L_SC     90.0f      /* durum satırı orta y */
#define L_CLK_TOP 150       /* saat rakamlarının üst kenarı */
#define L_CY     418.0f     /* alt daireler */
#define L_CR     54.0f   /* 2026-12-07 cihaz: 60 kenarlara çok yakındı */
static const float L_CX[3] = {83, 205, 327};

/* Saat görüntüsü: HH:MM bir kez (dakikada bir) PSRAM'deki RGB565 tampona panel renginde zeminle yazılır, sonra yatayda
 * ×0,84 ölçekle basılır. Poppins rakamları SF Pro Rounded'dan geniş; 110+ px yükseklikte ekranın ~%75'ine sığması için
 * gerekli. ':' rakamların dikey ortasına kaydırılır (Poppins'te x-yüksekliğinde durur). */
#define LT_W   420   /* ×0,92 → 386 px: panel içinde (x 10-399) kalır */
#define LT_H   126
#define LT_SX  0.92f   /* 2026-12-07 cihaz: 156/0,84 paneli dolduruyordu → 128/0,92 (referansta saat ~%60 genişlik) */
#define LT_TRACK (-2)
static lv_draw_buf_t s_lt_buf;
static uint8_t*      s_lt_mem = NULL;
static lv_obj_t*     s_lt_canvas = NULL;
static char          s_lt_txt[8] = "";
static int16_t       s_lt_dtop = 0;   /* tamponda rakam üstü (px) */

static int32_t glyph_mid(const lv_font_t* f, uint32_t ch)
{
    lv_font_glyph_dsc_t g;
    if (!lv_font_get_glyph_dsc(f, &g, ch, 0)) return 0;
    return g.ofs_y + g.box_h / 2;   /* taban çizgisinin üstünde (px) */
}

static bool loc_time_prepare(void)
{
    if (!s_d.time[0]) return false;
    if (s_lt_mem && s_lt_canvas && strcmp(s_lt_txt, s_d.time) == 0) return true;
    if (!s_layer) return false;
    const uint32_t stride = LT_W * 2, size = stride * LT_H;
    if (!s_lt_mem) {
        s_lt_mem = (uint8_t*)heap_caps_aligned_alloc(64, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_lt_mem) { ESP_LOGW(TAG, "saat tamponu ayrilamadi"); return false; }
        nar_draw_buf_init(&s_lt_buf, LT_W, LT_H, LV_COLOR_FORMAT_RGB565, stride, s_lt_mem, size);
    }
    if (!s_lt_canvas) {
        s_lt_canvas = lv_canvas_create(lv_obj_get_parent(s_layer));
        lv_obj_add_flag(s_lt_canvas, LV_OBJ_FLAG_HIDDEN);
        lv_canvas_set_draw_buf(s_lt_canvas, &s_lt_buf);
    }
    const uint16_t bg = lv_color_to_u16(C_LPANEL);
    uint16_t* px = (uint16_t*)s_lt_mem;
    for (uint32_t i = 0; i < (uint32_t)LT_W * LT_H; i++) px[i] = bg;

    const lv_font_t* f = s_f_lclk;
    const int32_t asc = lv_font_get_line_height(f) - f->base_line;      /* kutu üstünden taban çizgisine */
    lv_font_glyph_dsc_t g0; lv_font_get_glyph_dsc(f, &g0, '0', 0);
    const int32_t dh = g0.ofs_y + g0.box_h;                               /* rakam yüksekliği */
    const int32_t base = 4 + dh;                                          /* üstte 4 px pay */
    s_lt_dtop = (int16_t)(base - dh);
    const int32_t col_up = glyph_mid(f, '0') - glyph_mid(f, ':');         /* ':' kaç px yukarı */
    char hh[3] = {s_d.time[0], s_d.time[1], 0}, mm[3] = {s_d.time[3], s_d.time[4], 0};
    const int32_t wh = lv_text_get_width(hh, 2, f, LT_TRACK), wm = lv_text_get_width(mm, 2, f, LT_TRACK);
    const int32_t wc = lv_text_get_width(":", 1, f, 0);
    const int32_t tot = wh + LT_TRACK + wc + LT_TRACK + wm;
    int32_t x = (LT_W - tot) / 2;
    lv_layer_t L;
    lv_canvas_init_layer(s_lt_canvas, &L);
    const char* part[3] = {hh, ":", mm};
    const int32_t pw[3] = {wh, wc, wm};
    for (int i = 0; i < 3; i++) {
        lv_draw_label_dsc_t d; lv_draw_label_dsc_init(&d);
        d.text = part[i]; d.text_local = 1; d.font = f; d.color = lv_color_white(); d.letter_space = LT_TRACK;
        const int32_t top = base - asc - (i == 1 ? col_up : 0);
        lv_area_t a = {x, top, x + pw[i] + 8, top + lv_font_get_line_height(f)};
        lv_draw_label(&L, &d, &a);
        x += pw[i] + LT_TRACK;
    }
    lv_canvas_finish_layer(s_lt_canvas, &L);
    lv_image_cache_drop(&s_lt_buf);
    strncpy(s_lt_txt, s_d.time, sizeof s_lt_txt - 1);
    return true;
}

/* Metin, taban çizgisi y'de (tasarım koordinatı). Küçük resimde yazı tipi değişse de taban çizgisi yerinde kalır. */
static void d_text_bl(const fm_ctx_t* c, const char* txt, const lv_font_t* f, lv_color_t col, float x, float base,
                      float w, lv_text_align_t al)
{
    f = thumb_font(c, f);
    lv_draw_label_dsc_t d; lv_draw_label_dsc_init(&d);
    d.text = txt; d.font = f; d.color = col; d.align = al; d.text_local = 1;
    const int32_t lh = lv_font_get_line_height(f), top = SY(base) - (lh - f->base_line);
    lv_area_t a = {SX(x), top, SX(x + w) - 1, top + lh};
    lv_draw_label(c->L, &d, &a);
}

/* Genişliğe sığmayan metni "…" ile kes (tek satır). out en az 4 bayt. */
static void fit_text(const fm_ctx_t* c, const char* in, const lv_font_t* f, float maxw, char* out, size_t n)
{
    f = thumb_font(c, f);
    const int32_t mw = SS(maxw);
    strncpy(out, in, n - 1); out[n - 1] = 0;
    size_t len = strlen(out);
    if (lv_text_get_width(out, len, f, 0) <= mw) return;
    while (len > 0) {
        do { len--; } while (len > 0 && (out[len] & 0xC0) == 0x80);   /* UTF-8 karakter sınırı */
        while (len > 0 && out[len - 1] == ' ') len--;
        if (len + 4 > n) continue;
        memcpy(out + len, "\xE2\x80\xA6", 4);
        if (lv_text_get_width(out, len + 3, f, 0) <= mw) return;
    }
    memcpy(out, "\xE2\x80\xA6", 4);
}

static void d_tri(const fm_ctx_t* c, float x0, float y0, float x1, float y1, float x2, float y2, lv_color_t col)
{
    lv_draw_triangle_dsc_t t; lv_draw_triangle_dsc_init(&t);
    t.bg_color = col; t.bg_opa = LV_OPA_COVER;
    t.p[0].x = SX(x0); t.p[0].y = SY(y0); t.p[1].x = SX(x1); t.p[1].y = SY(y1); t.p[2].x = SX(x2); t.p[2].y = SY(y2);
    lv_draw_triangle(c->L, &t);
}

/* Dolu konum iğnesi: üstte daire (r 13), altta teğet üçgen uca (40 px), içinde panel renginde delik */
static void glyph_pin(const fm_ctx_t* c, float cx, float top, lv_color_t col)
{
    const float r = 13, cy = top + r, tip = top + 40;
    const float d = tip - cy, ca = r / d, sa = sqrtf(1 - ca * ca);   /* teğet noktaları */
    d_tri(c, cx - r * sa, cy + r * ca, cx + r * sa, cy + r * ca, cx, tip, col);
    d_circle(c, cx, cy, r, col);
    d_circle(c, cx, cy, 5, C_LPANEL);
}

/* Yatay pil: beyaz 2 px çerçeve 44×22, sağda uç; içi yüzdeye oranlı (≤ %20 ve şarjda değilse kırmızı) */
static void glyph_battery(const fm_ctx_t* c, float x, float cy)
{
    const float w = 44, h = 22, y = cy - h / 2;
    d_rrect(c, x, y, w, h, 7, C_LPANEL, LV_OPA_COVER, 2, lv_color_white());
    d_rrect(c, x + w + 1, cy - 4.5f, 3.5f, 9, 2, lv_color_white(), LV_OPA_60, 0, lv_color_white());
    if (!s_d.bat_ok) return;
    const lv_color_t col = (s_d.bat <= 20 && !s_d.charging) ? C_RED : C_LGREEN;
    const float iw = w - 8, fw = fmaxf(4, iw * (s_d.bat > 100 ? 100 : s_d.bat) / 100.0f);
    d_rrect(c, x + 4, y + 4, fw, h - 8, 3, col, LV_OPA_COVER, 0, col);
}

/* İki ayak izi (SF "shoeprints.fill" benzeri): taban + topuk; sağdaki 8 px yukarıda. (cx, cy) = orta, ~24×32 px */
static void glyph_steps(const fm_ctx_t* c, float cx, float cy, lv_color_t col)
{
    for (int k = 0; k < 2; k++) {
        const float x = k ? cx + 2 : cx - 12, top = k ? cy - 16 : cy - 8;
        d_rrect(c, x, top, 10, 15, 5, col, LV_OPA_COVER, 0, col);
        d_rrect(c, x + 1, top + 17, 8, 7, 3.5f, col, LV_OPA_COVER, 0, col);
    }
}

/* Işınlı güneş: disk r·0,5, 8 ışın */
static void glyph_sun(const fm_ctx_t* c, float cx, float cy, float r, lv_color_t col)
{
    d_circle(c, cx, cy, r * 0.5f, col);
    for (int i = 0; i < 8; i++) {
        const float a = (float)M_PI * i / 4;
        d_line(c, cx + r * 0.74f * cosf(a), cy + r * 0.74f * sinf(a), cx + r * cosf(a), cy + r * sinf(a), r * 0.17f, col);
    }
}

static void draw_wx_icon(const fm_ctx_t* c, float cx, float cy)
{
    if (!s_d.wx_ok) { d_icon(c, &app_icon_cloud, cx, cy, 40, C_GRAY); return; }
    const lv_color_t cl = lv_color_white();
    switch (s_d.wx_cond) {
        case WEATHER_CLEAR:        glyph_sun(c, cx, cy, 17, C_LSUN); break;
        case WEATHER_NIGHT_CLEAR:  d_icon(c, &app_icon_moon, cx, cy, 40, lv_color_hex(0xE5E5EA)); break;
        case WEATHER_PARTLY_CLOUDY:
            glyph_sun(c, cx + 7, cy - 6, 12, C_LSUN);
            d_icon(c, &app_icon_cloud, cx - 3, cy + 4, 36, cl);
            break;
        case WEATHER_NIGHT_CLOUDY:
            d_icon(c, &app_icon_moon, cx + 8, cy - 6, 26, lv_color_hex(0xE5E5EA));
            d_icon(c, &app_icon_cloud, cx - 3, cy + 4, 36, cl);
            break;
        case WEATHER_RAIN:
            d_icon(c, &app_icon_cloud, cx, cy - 5, 36, cl);
            for (int i = 0; i < 3; i++) d_line(c, cx - 8 + i * 8 + 2, cy + 9, cx - 8 + i * 8 - 1, cy + 16, 2.4f, lv_color_hex(0x64D2FF));
            break;
        case WEATHER_SNOW:
            d_icon(c, &app_icon_cloud, cx, cy - 5, 36, cl);
            for (int i = 0; i < 3; i++) d_circle(c, cx - 8 + i * 8, cy + 13 + (i & 1) * 3, 2, cl);
            break;
        case WEATHER_THUNDER:
            d_icon(c, &app_icon_cloud, cx, cy - 5, 36, cl);
            d_line(c, cx + 2, cy + 6, cx - 3, cy + 12, 2.6f, C_LSUN);
            d_line(c, cx - 3, cy + 12, cx + 3, cy + 12, 2.6f, C_LSUN);
            d_line(c, cx + 3, cy + 12, cx - 2, cy + 18, 2.6f, C_LSUN);
            break;
        case WEATHER_FOG:          d_icon(c, &app_icon_cloud, cx, cy, 40, lv_color_hex(0xD1D1D6)); break;
        default:                   d_icon(c, &app_icon_cloud, cx, cy, 40, cl); break;
    }
}

static void fmt_thousands(char* b, size_t n, uint32_t v)
{
    if (v >= 1000000) snprintf(b, n, "%lu,%03lu,%03lu", (unsigned long)(v / 1000000), (unsigned long)(v / 1000 % 1000), (unsigned long)(v % 1000));
    else if (v >= 1000) snprintf(b, n, "%lu,%03lu", (unsigned long)(v / 1000), (unsigned long)(v % 1000));
    else snprintf(b, n, "%lu", (unsigned long)v);
}

/* Halka açıları (derece): yeniden çizim yalnız görünen açı değişince */
static void loc_ring_deg(const fm_data_t* d, int16_t out[3])
{
    const float f[3] = {(float)d->steps / STEP_GOAL, (float)d->active_min / ACTIVE_GOAL, (float)d->move_hours / MOVEH_GOAL};
    for (int i = 0; i < 3; i++) out[i] = (int16_t)lroundf(360 * fminf(f[i], 1.0f));
}

static void loc_ring(const fm_ctx_t* c, float cx, float cy, float r, int deg, lv_color_t col)
{
    d_arc(c, cx, cy, r, 11, 0, 360, lv_color_mix(col, lv_color_black(), 64), false);   /* %25 iz */
    if (deg <= 1) return;
    d_arc(c, cx, cy, r, 11, 270, 270 + deg, col, true);   /* 12 yönünden saat yönünde */
}

/* Bölge bitleri (kısmi yeniden çizim) */
#define LZ_STATUS 1
#define LZ_RINGS  2
#define LZ_STEPS  4
#define LZ_WX     8
static const lv_area_t LZ_AREA[4] = {
    {10, 62, 399, 120},                       /* durum satırı (panel zemini dahil) */
    {12, 357, 134, 479}, {144, 357, 266, 479}, {276, 357, 398, 479},
};

static void draw_v4(fm_ctx_t* c)
{
    char b[48];
    /* panel: üst köşeler ekran köşesiyle eş merkezli (R 112 − 10), alt köşeler R 30 */
    d_rrect(c, 10, 10, 390, 220, PANEL_R - 10, C_LPANEL, LV_OPA_COVER, 0, C_LPANEL);
    d_rrect(c, 10, 110, 390, 212, 30, C_LPANEL, LV_OPA_COVER, 0, C_LPANEL);

    /* durum satırı: sağda pil (önce genişliği ölçülür), solda konum */
    if (s_d.bat_ok) snprintf(b, sizeof b, "%u%%", s_d.bat); else snprintf(b, sizeof b, "--");
    const lv_font_t* fb = thumb_font(c, s_f_num);
    const float tw = lv_text_get_width(b, strlen(b), fb, 0) / c->s;
    const float txr = 376, tx = txr - tw, bx = tx - 10 - 48;
    d_text_bl(c, b, s_f_num, lv_color_white(), tx - 8, L_SC + 11, tw + 8, LV_TEXT_ALIGN_RIGHT);
    glyph_battery(c, bx, L_SC);

    const lv_color_t lc = s_d.loc_en ? C_LGREEN : C_GRAY;
    glyph_pin(c, 50, L_SC - 20, lc);
    d_text_bl(c, "Location", s_f_l24, lv_color_white(), 76, L_SC - 6, bx - 12 - 76, LV_TEXT_ALIGN_LEFT);
    const char* st = !s_d.loc_en ? "Off" : (s_d.loc_name[0] ? s_d.loc_name : "Active");
    fit_text(c, st, s_f_l24, bx - 12 - 76, b, sizeof b);
    d_text_bl(c, b, s_f_l24, lc, 76, L_SC + 23, bx - 76, LV_TEXT_ALIGN_LEFT);

    /* saat */
    if (s_lt_mem && strcmp(s_lt_txt, s_d.time) == 0) {
        lv_draw_image_dsc_t id; lv_draw_image_dsc_init(&id);
        id.src = &s_lt_buf;
        id.scale_x = (int32_t)lroundf(256 * LT_SX * c->s); id.scale_y = (int32_t)lroundf(256 * c->s);
        id.pivot.x = LT_W / 2; id.pivot.y = 0;
        /* pivot üst-orta: ölçek sonrası rakam üstü SY(L_CLK_TOP)'ye, orta SX(205)'e düşer */
        const int32_t x1 = SX(205) - LT_W / 2, y1 = SY(L_CLK_TOP) - (int32_t)lroundf(s_lt_dtop * c->s);
        lv_area_t a = {x1, y1, x1 + LT_W - 1, y1 + LT_H - 1};
        lv_draw_image(c->L, &id, &a);
    } else {
        d_text_bl(c, s_d.time, s_f_lclk, lv_color_white(), 0, L_CLK_TOP + 112, FM_W, LV_TEXT_ALIGN_CENTER);
    }

    /* tarih */
    static const char* const DAY_T[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const MON_T[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    snprintf(b, sizeof b, "%s, %s %d", DAY_T[s_d.wday % 7], MON_T[s_d.mon % 12], s_d.mday);
    d_text_bl(c, b, s_f_ldate, lv_color_white(), 0, 290, FM_W, LV_TEXT_ALIGN_CENTER);

    /* alt daireler */
    int16_t deg[3]; loc_ring_deg(&s_d, deg);
    d_circle(c, L_CX[0], L_CY, L_CR, C_LPANEL);
    loc_ring(c, L_CX[0], L_CY, 49, deg[0], C_MOVE);
    loc_ring(c, L_CX[0], L_CY, 36, deg[1], C_EXER);
    loc_ring(c, L_CX[0], L_CY, 23, deg[2], C_STAND);

    d_circle(c, L_CX[1], L_CY, L_CR, C_LCIRC);
    glyph_steps(c, L_CX[1], L_CY - 18, C_LSTEP);
    fmt_thousands(b, sizeof b, s_d.steps);
    const lv_font_t* fs = (strlen(b) > 6) ? s_f_l24 : s_f_num;   /* "12,345" 30 px'de ~97 px, sığar */
    d_text_bl(c, b, fs, lv_color_white(), L_CX[1] - L_CR, L_CY + 32, 2 * L_CR, LV_TEXT_ALIGN_CENTER);

    d_circle(c, L_CX[2], L_CY, L_CR, C_LCIRC);
    draw_wx_icon(c, L_CX[2], L_CY - 18);
    if (s_d.wx_ok) snprintf(b, sizeof b, "%d\xC2\xB0", s_d.temp); else snprintf(b, sizeof b, "--");
    d_text_bl(c, b, s_f_num, lv_color_white(), L_CX[2] - L_CR, L_CY + 32, 2 * L_CR, LV_TEXT_ALIGN_CENTER);
}

/* ── Ana çizim ──────────────────────────────────────────────────────────── */
static void draw_variant(fm_ctx_t* c, int v)
{
    switch (v) {
        case 1: draw_v1(c); break;
        case 2: draw_v2(c); break;
        case 3: draw_v3(c); break;
        case 4: draw_v4(c); break;
        default: draw_v0(c); break;
    }
    if (!c->thumb && c->pass != 2) curve_draw(c);
}

/* ── Dokunma: yalnız göstergenin kendisi; basılı görünüm; kaydırma/uzun basışta iptal ───────────────── */
typedef struct { float x0, y0, x1, y1; bool circle; int app; } fm_hit_t;   /* daire: (x0,y0)=merkez, x1=yarıçap */
#define HC(cx, cy, app) {cx, cy, 46, 0, true, app}
#define HR(x0, y0, x1, y1, app) {x0, y0, x1, y1, false, app}
static const fm_hit_t HIT0[] = {HC(102, 92, APP_ID_WEATHER), HC(205, 92, APP_ID_WEATHER), HC(308, 92, APP_ID_HEALTH),
                                HR(40, 240, 370, 372, APP_ID_HEALTH), HC(102, 424, APP_ID_HEALTH), HC(205, 424, APP_ID_HEALTH)};
static const fm_hit_t HIT1[] = {HC(205, 92, APP_ID_HEALTH), HC(298, 100, APP_ID_HEALTH), HC(112, 410, APP_ID_ALARM),
                                HC(205, 418, APP_ID_WEATHER), HC(298, 410, APP_ID_NOTIFY)};
static const fm_hit_t HIT2[] = {HC(205, 84, APP_ID_HEALTH), HR(140, 248, 366, 376, APP_ID_WEATHER),
                                HC(112, 420, APP_ID_HEALTH), HC(205, 420, APP_ID_WEATHER), HC(298, 420, APP_ID_WEATHER)};
static const fm_hit_t HIT3[] = {HR(46, 192, 364, 326, APP_ID_HEALTH), HC(103, 390, APP_ID_HEALTH),
                                HC(206, 390, APP_ID_HEALTH), HC(309, 390, APP_ID_WEATHER)};
/* Location: durum satırı → Location; halkalar ve adım → Sağlık; hava → Weather (daire yarıçapı 60) */
static const fm_hit_t HIT4[] = {HR(10, 60, 262, 122, APP_ID_LOCATION), {83, 418, 54, 0, true, APP_ID_HEALTH},
                                {205, 418, 54, 0, true, APP_ID_HEALTH}, {327, 418, 54, 0, true, APP_ID_WEATHER}};
static const fm_hit_t* const HITS[FACE_MODULAR_VARIANTS] = {HIT0, HIT1, HIT2, HIT3, HIT4};
static const int HITN[FACE_MODULAR_VARIANTS] = {6, 5, 5, 4, 4};

static int        s_hit = -1;          /* basılı gösterge */
static lv_point_t s_hit_p0;
static int64_t    s_hit_t0 = 0;
#define TAP_SLOP_PX   14
#define TAP_MAX_MS    550

static int hit_find(lv_point_t p, const lv_area_t* co)
{
    const float x = p.x - co->x1, y = p.y - co->y1;
    for (int i = 0; i < HITN[s_variant]; i++) {
        const fm_hit_t* h = &HITS[s_variant][i];
        if (h->circle) { const float dx = x - h->x0, dy = y - h->y0; if (dx * dx + dy * dy <= h->x1 * h->x1) return i; }
        else if (x >= h->x0 && x <= h->x1 && y >= h->y0 && y <= h->y1) return i;
    }
    return -1;
}

static void hit_invalidate(int i)
{
    if (!s_layer || i < 0) return;
    const fm_hit_t* h = &HITS[s_variant][i];
    lv_area_t co; lv_obj_get_coords(s_layer, &co);
    lv_area_t a = h->circle ? (lv_area_t){co.x1 + (int32_t)(h->x0 - h->x1) - 2, co.y1 + (int32_t)(h->y0 - h->x1) - 2,
                                          co.x1 + (int32_t)(h->x0 + h->x1) + 2, co.y1 + (int32_t)(h->y0 + h->x1) + 2}
                            : (lv_area_t){co.x1 + (int32_t)h->x0, co.y1 + (int32_t)h->y0, co.x1 + (int32_t)h->x1, co.y1 + (int32_t)h->y1};
    lv_obj_invalidate_area(s_layer, &a);
}

static void hit_cancel(void) { const int i = s_hit; s_hit = -1; hit_invalidate(i); }

/* ── Önbellek: kadran dakikada bir kez PSRAM'deki RGB565 görüntüye çizilir, karede yalnız o basılır ─────────
 * Tüm yay/yazı/gösterge çizimi kare başına 170-350 ms tutuyordu (kaydırma animasyonu, basılı görünüm, Ultra
 * saniyesi her seferinde hepsini yeniden çiziyordu). Görüntüyü basmak birkaç ms. */
static lv_draw_buf_t s_cache_buf;
static uint8_t*      s_cache_mem    = NULL;
static lv_obj_t*     s_cache_canvas = NULL;
static bool          s_cache_valid  = false;
static int8_t        s_cache_var    = -1;
static int8_t        s_cache_min    = -1;   /* 2026-12-06: önbellekteki dakika (aynı dakikada yeniden çizme yok) */
/* 2026-12-07 (akıcılık): uyanışta / kadrana dönüşte ~300 ms'lik önbellek çizimi ilk kareden SONRAYA ertelenir.
 * Bu sürede tampondaki son görüntü basılır (s_cache_stale = görüntü var ama eski). Ekran kapalıyken eskiden
 * s_cache_valid=false yapılıyordu → uyanışın ilk tick'inde senkron çizim, ilk dokunuşlar kayboluyordu. */
#define FM_WAKE_DEFER_MS   300
#define FM_TICK_GAP_US     1000000   /* tick'ler arası > 1 sn: LVGL durmuştu (ekran kapalı) ya da kadran arka plandaydı */
static bool          s_cache_stale  = false;
static int64_t       s_defer_until_us = 0;
static int64_t       s_last_tick_us = 0;
static lv_timer_t*   s_defer_timer  = NULL;

static bool cache_render(void)
{
    if (!s_layer) return false;
    if (!s_cache_mem) {
        const uint32_t stride = FM_W * 2, size = stride * FM_H;
        s_cache_mem = (uint8_t*)heap_caps_aligned_alloc(64, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_cache_mem) { ESP_LOGW(TAG, "onbellek ayrilamadi"); return false; }
        nar_draw_buf_init(&s_cache_buf, FM_W, FM_H, LV_COLOR_FORMAT_RGB565, stride, s_cache_mem, size);
    }
    if (!s_cache_canvas) {
        s_cache_canvas = lv_canvas_create(lv_obj_get_parent(s_layer));
        lv_obj_add_flag(s_cache_canvas, LV_OBJ_FLAG_HIDDEN);
        lv_canvas_set_draw_buf(s_cache_canvas, &s_cache_buf);
    }
    const int64_t t0 = esp_timer_get_time();
    if (s_variant == 4) loc_time_prepare();   /* saat görüntüsü önbellek katmanından önce (iç içe çizim yok) */
    memset(s_cache_mem, 0, (size_t)FM_W * 2 * FM_H);
    lv_layer_t L;
    lv_canvas_init_layer(s_cache_canvas, &L);
    fm_ctx_t c = {&L, 0, 0, 1.0f, false, 1};
    draw_variant(&c, s_variant);
    lv_canvas_finish_layer(s_cache_canvas, &L);
    lv_image_cache_drop(&s_cache_buf);
    s_cache_valid = true; s_cache_var = (int8_t)s_variant; s_cache_min = (int8_t)s_last_min;
    s_cache_stale = false;
    ESP_LOGD(TAG, "onbellek cizildi: %d ms", (int)((esp_timer_get_time() - t0) / 1000));
    return true;
}

/* Location kadranı (2026-12-07): yalnız değişen bölgeler önbellekte yeniden çizilir (katman kırpma alanıyla) ve yalnız o
 * alan geçersiz kılınır. Adım değişince ~120×120, oda / pil değişince ~390×59 px; tam çizim yalnız dakikada bir. */
static bool render_deferred(void);

static void cache_render_zones(int z)
{
    if (!s_layer || !s_cache_canvas || !s_cache_mem) return;
    lv_area_t co; lv_obj_get_coords(s_layer, &co);
    for (int i = 0; i < 4; i++) {
        if (!(z & (1 << i))) continue;
        const lv_area_t a = LZ_AREA[i];
        for (int32_t y = a.y1; y <= a.y2; y++)
            memset(s_cache_mem + (size_t)y * FM_W * 2 + (size_t)a.x1 * 2, 0, (size_t)(a.x2 - a.x1 + 1) * 2);
        lv_layer_t L;
        lv_canvas_init_layer(s_cache_canvas, &L);
        L._clip_area = a; L.phy_clip_area = a;
        fm_ctx_t c = {&L, 0, 0, 1.0f, false, 1};
        draw_variant(&c, s_variant);
        lv_canvas_finish_layer(s_cache_canvas, &L);
        lv_area_t sa = {co.x1 + a.x1, co.y1 + a.y1, co.x1 + a.x2, co.y1 + a.y2};
        lv_obj_invalidate_area(s_layer, &sa);
    }
    lv_image_cache_drop(&s_cache_buf);
}

/* 5 sn'de bir (yalnız ekran açık ve kadran öndeyken; tick_body'den): Location kadranının verisi değişti mi.
 * Hepsi RAM okuması; pil (PMIC I²C) 30 sn'de bir. Değişen bölge kısmen yeniden çizilir. */
#define LOC_CHECK_US  5000000LL
#define LOC_BAT_US   30000000LL
static int64_t s_loc_chk_us = 0, s_loc_bat_us = 0;
static void loc_check(void)
{
    const int64_t now_us = esp_timer_get_time();
    if (now_us - s_loc_chk_us < LOC_CHECK_US) return;
    s_loc_chk_us = now_us;
    static fm_data_t n;   /* ~0,4 KB: UI görev yığınında değil */
    n = s_d;
    activity_service_today(&n.steps, &n.active_min);
    n.move_hours = sleep_summary_move_hours_today();
    collect_loc(&n);
    weather_data_t wd = {};
    const time_t t = time(NULL);
    n.wx_ok = false;
    if (weather_service_get(&wd) && wd.valid && t > 1700000000 && (int64_t)t - wd.updated_at_s < 3 * 3600) {
        n.wx_ok = true; n.temp = (int)lroundf(wd.temperature); n.wx_cond = weather_icon_from_wmo(wd.wmo_code, wd.is_night);
    }
    if (now_us - s_loc_bat_us >= LOC_BAT_US) {
        s_loc_bat_us = now_us;
        axp2101_bat_status_t bs = {};
        if (axp2101_get_bat_status(&bs) == ESP_OK && bs.bat_present) {
            n.bat_ok = true; n.bat = bs.percent; n.charging = (bs.charge_state == AXP_CHARGE_CHARGING);
        }
    }
    int z = 0;
    if (n.loc_en != s_d.loc_en || n.loc_room != s_d.loc_room || strcmp(n.loc_name, s_d.loc_name) != 0 ||
        n.bat_ok != s_d.bat_ok || n.bat != s_d.bat || n.charging != s_d.charging)
        z |= LZ_STATUS;
    int16_t d0[3], d1[3];
    loc_ring_deg(&s_d, d0); loc_ring_deg(&n, d1);
    if (memcmp(d0, d1, sizeof d0) != 0) z |= LZ_RINGS;
    if (n.steps != s_d.steps) z |= LZ_STEPS;
    if (n.wx_ok != s_d.wx_ok || (n.wx_ok && (n.temp != s_d.temp || n.wx_cond != s_d.wx_cond))) z |= LZ_WX;
    s_d = n;
    if (!z) return;
    if (!(s_cache_valid && s_cache_var == 4) || s_cache_stale || render_deferred() ||
        power_service_get_state() == POWER_STATE_DISPLAY_OFF) {
        s_cache_stale = s_cache_valid;   /* tam çizim tick_body / defer_cb'de */
        return;
    }
    cache_render_zones(z);
}

static void draw_cb(lv_event_t* e)
{
    lv_obj_t* o = (lv_obj_t*)lv_event_get_target(e);
    lv_area_t co; lv_obj_get_coords(o, &co);
    fm_ctx_t c = {lv_event_get_layer(e), co.x1, co.y1, 1.0f, false, 0};
    if (s_cache_valid && s_cache_var == s_variant) {
        lv_draw_image_dsc_t id; lv_draw_image_dsc_init(&id);
        id.src = &s_cache_buf;
        lv_area_t a = {co.x1, co.y1, co.x1 + FM_W - 1, co.y1 + FM_H - 1};
        lv_draw_image(c.L, &id, &a);
        if (s_variant == 1) { c.pass = 2; draw_variant(&c, s_variant); }
    } else {
        draw_variant(&c, s_variant);
    }
    if (s_hit >= 0) {   /* basılı görünüm: üstüne yarı saydam siyah (Apple: gösterge kararır) */
        const fm_hit_t* h = &HITS[s_variant][s_hit];
        lv_draw_rect_dsc_t d; lv_draw_rect_dsc_init(&d);
        d.bg_color = lv_color_black(); d.bg_opa = LV_OPA_40;
        d.radius = h->circle ? LV_RADIUS_CIRCLE : 26;
        const int32_t hr = (int32_t)h->x1 - 2;   /* daire yarıçapı (HC: 46 → 44) */
        lv_area_t a = h->circle ? (lv_area_t){co.x1 + (int32_t)h->x0 - hr, co.y1 + (int32_t)h->y0 - hr,
                                              co.x1 + (int32_t)h->x0 + hr, co.y1 + (int32_t)h->y0 + hr}
                                : (lv_area_t){co.x1 + (int32_t)h->x0, co.y1 + (int32_t)h->y0, co.x1 + (int32_t)h->x1, co.y1 + (int32_t)h->y1};
        lv_draw_rect(c.L, &d, &a);
    }
}

static void touch_cb(lv_event_t* e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t* in = lv_indev_active();
    lv_point_t p = {0, 0};
    if (in) lv_indev_get_point(in, &p);
    lv_area_t co; lv_obj_get_coords(s_layer, &co);
    if (code == LV_EVENT_PRESSED) {
        s_hit = hit_find(p, &co); s_hit_p0 = p; s_hit_t0 = esp_timer_get_time();
        hit_invalidate(s_hit);
    } else if (code == LV_EVENT_PRESSING) {
        if (s_hit >= 0 && (LV_ABS(p.x - s_hit_p0.x) > TAP_SLOP_PX || LV_ABS(p.y - s_hit_p0.y) > TAP_SLOP_PX)) hit_cancel();
    } else if (code == LV_EVENT_LONG_PRESSED || code == LV_EVENT_PRESS_LOST || code == LV_EVENT_SCROLL_BEGIN ||
               code == LV_EVENT_GESTURE) {
        if (s_hit >= 0) hit_cancel();
    } else if (code == LV_EVENT_RELEASED) {
        const int i = s_hit;
        const bool quick = (esp_timer_get_time() - s_hit_t0) < TAP_MAX_MS * 1000LL;
        const bool still = LV_ABS(p.x - s_hit_p0.x) <= TAP_SLOP_PX && LV_ABS(p.y - s_hit_p0.y) <= TAP_SLOP_PX;
        hit_cancel();
        if (i >= 0) ESP_LOGD("FaceMod", "birakma hit=%d quick=%d still=%d dx=%d kaydirma=%d", i, quick, still,
                             (int)(p.x - s_hit_p0.x), ui_service_swipe_in_gesture());
        if (i >= 0 && quick && still && hit_find(p, &co) == i && !ui_service_swipe_in_gesture()) {
            /* uyku ile ilgili göstergeler Sağlık'ı doğrudan Uyku sayfasında açar: Readiness kartı, Modular'ın ay göstergesi */
            if ((s_variant == 3 && i == 0) || (s_variant == 0 && i == 5)) health_app_request_page(1);
            app_manager_launch((app_id_t)HITS[s_variant][i].app);
        }
    }
}

/* Ertelenmiş önbellek çizimi şimdi yapılabilir mi: tampondaki görüntü aynı çeşide aitse ve erteleme süresi dolmadıysa
 * hayır (eski görüntü basılmaya devam eder). Görüntü yoksa / başka çeşitse ertelemek bir şey kazandırmaz. */
static bool render_deferred(void)
{
    return s_cache_valid && s_cache_var == s_variant && esp_timer_get_time() < s_defer_until_us;
}

static uint32_t s_tick_max_us = 0;   /* 2026-12-07 teşhis: tick_cb / defer_cb en uzun süre */
uint32_t face_modular_take_tick_max_us(void) { const uint32_t m = s_tick_max_us; s_tick_max_us = 0; return m; }
static void defer_body(void);

static void defer_cb(lv_timer_t* t)
{
    (void)t;
    s_defer_timer = NULL;   /* tek atımlık; LVGL kendisi siler */
    const int64_t t0 = esp_timer_get_time();
    defer_body();
    const uint32_t d = (uint32_t)(esp_timer_get_time() - t0);
    if (d > s_tick_max_us) s_tick_max_us = d;
}

static void defer_body(void)
{
    s_defer_until_us = 0;
    if (!s_layer || lv_obj_has_flag(s_layer, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_get_screen(s_layer) != lv_screen_active()) return;   /* tick_cb sonra halleder */
    if (s_cache_stale && power_service_get_state() != POWER_STATE_DISPLAY_OFF && cache_render()) lv_obj_invalidate(s_layer);
}

static void tick_body(void);

static void tick_cb(lv_timer_t* t)
{
    (void)t;
    const int64_t t0 = esp_timer_get_time();
    tick_body();
    const uint32_t d = (uint32_t)(esp_timer_get_time() - t0);
    if (d > s_tick_max_us) s_tick_max_us = d;
}

static void tick_body(void)
{
    if (!s_layer || lv_obj_has_flag(s_layer, LV_OBJ_FLAG_HIDDEN)) return;
    /* 2026-12-07 (akıcılık): kadran ekranı önde değilse (başka uygulama / geçiş) hiçbir iş yapılmaz */
    if (lv_obj_get_screen(s_layer) != lv_screen_active()) return;
    {   /* uzun tick boşluğu = uyanış ya da kadrana dönüş → önbellek çizimini ilk kareden sonraya ertele */
        const int64_t now_us = esp_timer_get_time();
        if (s_last_tick_us && now_us - s_last_tick_us > FM_TICK_GAP_US && !s_defer_timer) {
            s_defer_until_us = now_us + FM_WAKE_DEFER_MS * 1000LL;
            s_defer_timer = lv_timer_create(defer_cb, FM_WAKE_DEFER_MS, NULL);
            if (s_defer_timer) lv_timer_set_repeat_count(s_defer_timer, 1);
        }
        s_last_tick_us = now_us;
    }
    if ((!s_cache_valid || s_cache_stale) && power_service_get_state() != POWER_STATE_DISPLAY_OFF && !render_deferred() &&
        cache_render())
        lv_obj_invalidate(s_layer);
    time_t now; time(&now);
    struct tm ti; localtime_r(&now, &ti);
    if (ti.tm_min != s_last_min) {
        s_last_min = ti.tm_min; s_last_sec = ti.tm_sec;
        face_modular_update(&ti);
        return;
    }
    if (s_variant == 4) { loc_check(); return; }
    if (s_variant == 1 && ti.tm_sec != s_last_sec) {
        /* yalnız değişen kenar çizgileri */
        const int from = s_last_sec < 0 ? 0 : s_last_sec, to = ti.tm_sec;
        s_d.sec = ti.tm_sec; s_last_sec = ti.tm_sec;
        lv_area_t co; lv_obj_get_coords(s_layer, &co);
        for (int i = from; i <= to && i < U_TICKS; i++) {
            float x0, y0, x1, y1;
            u_tick_geom(i, &x0, &y0, &x1, &y1);
            lv_area_t a = {co.x1 + (int32_t)fminf(x0, x1) - 4, co.y1 + (int32_t)fminf(y0, y1) - 4,
                           co.x1 + (int32_t)fmaxf(x0, x1) + 4, co.y1 + (int32_t)fmaxf(y0, y1) + 4};
            lv_obj_invalidate_area(s_layer, &a);
        }
    }
}

lv_obj_t* face_modular_build(lv_obj_t* parent)
{
    fonts_init();
    s_layer = lv_obj_create(parent);
    lv_obj_remove_style_all(s_layer);
    lv_obj_set_size(s_layer, FM_W, FM_H);
    lv_obj_set_pos(s_layer, 0, 0);
    lv_obj_set_style_bg_color(s_layer, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_layer, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_layer, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(s_layer, LV_OBJ_FLAG_EVENT_BUBBLE);   /* uzun basış → kadran seçici */
    lv_obj_add_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_layer, draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(s_layer, touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_layer, touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_layer, touch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_layer, touch_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(s_layer, touch_cb, LV_EVENT_LONG_PRESSED, NULL);

    s_curve_n = 0; s_curve_sig = -1;

    if (!s_tick) s_tick = lv_timer_create(tick_cb, 250, NULL);
    time_t now; time(&now);
    struct tm ti; localtime_r(&now, &ti);
    collect(&ti);
    ESP_LOGI(TAG, "kuruldu");
    return s_layer;
}

void face_modular_set_variant(int v)
{
    if (v < 0 || v >= FACE_MODULAR_VARIANTS) v = 0;
    s_variant = v;
    s_hit = -1;
    if (!s_layer) return;
    time_t now; time(&now);
    struct tm ti; localtime_r(&now, &ti);
    face_modular_update(&ti);
}

void face_modular_update(const struct tm* ti)
{
    if (!s_layer || !ti) return;
    collect(ti);
    s_last_min = ti->tm_min; s_last_sec = ti->tm_sec;
    s_loc_chk_us = s_loc_bat_us = esp_timer_get_time();   /* Location: veri az önce tazelendi */
    curve_apply();
    /* 2026-12-06: kadrana dönüşte (aynı dakika, aynı çeşit) önbellek hâlâ geçerli → ~300 ms'lik yeniden çizim yok.
     * Bu takılma sırasında gelen kısa dokunuşlar kayboluyordu (dokunma testi: Ultra / Golden alt göstergeler). */
    if (!(s_cache_valid && s_cache_var == s_variant && s_cache_min == ti->tm_min)) {
        /* ekran kapalıyken önbellek boşuna çizilmez; uyanışta da ilk kareden sonraya ertelenir (tick_cb / defer_cb
         * çizer). 2026-12-07: eskiden s_cache_valid=false yapılıyordu → tampondaki son görüntü de kullanılamıyordu. */
        if (power_service_get_state() == POWER_STATE_DISPLAY_OFF || render_deferred()) s_cache_stale = true;
        else cache_render();
    }
    lv_obj_invalidate(s_layer);
}

void face_modular_draw_thumb(lv_layer_t* layer, int v, int32_t ox, int32_t oy, int32_t ow, int32_t oh, float scl)
{
    fonts_init();
    lv_draw_rect_dsc_t bg; lv_draw_rect_dsc_init(&bg);
    bg.bg_color = lv_color_black(); bg.bg_opa = LV_OPA_COVER;
    lv_area_t a = {ox, oy, ox + ow - 1, oy + oh - 1};
    lv_draw_rect(layer, &bg, &a);
    if (!s_d.time[0]) { time_t now; time(&now); struct tm ti; localtime_r(&now, &ti); collect(&ti); }
    /* Location: saat görüntüsü yoksa hazırla (yalnız ekran yenilemesi dışında: seçici anlık görüntüleri; yenileme
     * sırasında iç içe tuval çizimi yapılmaz, o zaman küçük yazıyla çizilir) */
    if (v == 4 && !lv_refr_get_disp_refreshing()) loc_time_prepare();
    fm_ctx_t c = {layer, ox, oy, scl, true, 0};
    draw_variant(&c, v);
}

void face_modular_pause(void)
{
    if (s_tick) lv_timer_pause(s_tick);
}

void face_modular_resume(void)
{
    if (s_tick) lv_timer_resume(s_tick);
}

void face_modular_forget(void)
{
    s_layer = NULL;
    s_cache_canvas = NULL;   /* üst nesneyle birlikte silindi; PSRAM tamponu kalır, yeniden kullanılır */
    s_lt_canvas = NULL;      /* Location saat görüntüsü: aynı; tampon kalır */
    /* 2026-12-06: tampondaki görüntü geçerli kalır (draw_cb tampondan basar); dakika değişince update yeniden çizer */
    s_curve_n = 0; s_curve_sig = -1;
    if (s_tick) { lv_timer_delete(s_tick); s_tick = NULL; }
    if (s_defer_timer) { lv_timer_delete(s_defer_timer); s_defer_timer = NULL; }
    s_defer_until_us = 0; s_last_tick_us = 0;
}
