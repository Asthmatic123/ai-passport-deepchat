// main/demo_pixel.c —— kujira 像素待机: 分层组装, 原生素材零自画。
// 底图: livliv model.json 各层按原坐标合成, FS 抖动量化, 融 UI_SKY 底。
// 耳鳍: fin_ear_left/right 独立层, 绕模型 pivot 旋转(12Hz 衰减波, ~4s 一波, 左右反向)。
// 眨眼: 原生 eye_L/R_closed 闭眼层叠加显隐(wink 单眼)。
#include "demo.h"
#include "bsp_display.h"
#include "ui_pixel.h"
#include "lvgl.h"

extern const lv_image_dsc_t kuj_base, kuj_earL, kuj_earR, kuj_eyeL, kuj_eyeR;

static lv_obj_t *s_scr, *s_img, *s_earL, *s_earR, *s_lidR, *s_lidL, *s_info;
static lv_timer_t *s_anim;
static int s_tick, s_period = 80;      // wink 间隔节拍(80*33≈2.6s)

#define IMG_Y     30
// 各层屏坐标(源 model.json, 240 空间)
#define EAR_L_X   13
#define EAR_L_Y  111
#define EAR_L_PX  43   // pivot 相对耳件左上
#define EAR_L_PY  12
#define EAR_R_X  176
#define EAR_R_Y  103
#define EAR_R_PX  12
#define EAR_R_PY  11
#define LID_R_X  125
#define LID_R_Y   96
#define LID_L_X   78
#define LID_L_Y  102

// 耳抖: 衰减正弦近似 livliv flickCurve(±~6°, 600ms=18帧)
static const int8_t EAR_W[] = {0, 52, 90, 90, 52, 0, -37, -52, -37, 0, 16, 21, 16, 0, -7, -8, -4, 0};
static int ear_deg(int d) { return (d >= 0 && d < 18) ? EAR_W[d] : 0; }

static void anim_cb(lv_timer_t *tm) {
    if (!bsp_lvgl_lock(50)) return;
    s_tick++;

    // 耳抖: 每 ~4s 一波, 左右反向(左=a, 右=-a)
    int ep = s_tick % 120;
    int a = (ep < 18) ? ear_deg(ep) : 0;
    lv_image_set_rotation(s_earL, a * 10);            // LVGL 单位 0.1°
    lv_image_set_rotation(s_earR, -a * 10);

    // 呼吸摆 ±1px
    int bp = s_tick % 60;
    lv_obj_set_y(s_img, IMG_Y + ((bp < 30) ? 0 : 1));
    // 耳随头同摆
    lv_obj_set_y(s_earL, EAR_L_Y + ((bp < 30) ? 0 : 1));
    lv_obj_set_y(s_earR, EAR_R_Y + ((bp < 30) ? 0 : 1));

    // wink: 每 s_period 帧闭右眼 ~130ms (half 用 lid 层即时显隐即可)
    int wp = s_tick - s_period;
    bool blink = (wp > 0 && wp <= 4);                 // 4帧≈130ms
    lv_obj_remove_flag(s_lidR, LV_OBJ_FLAG_HIDDEN);
    if (!blink) lv_obj_add_flag(s_lidR, LV_OBJ_FLAG_HIDDEN);
    if (wp > 4) s_tick = 0;

    bsp_lvgl_unlock();
}

void demo_pixel_enter(void) {
    s_scr = ui_pixel_screen_create("PIXEL");
    s_img = lv_image_create(s_scr);
    lv_obj_set_pos(s_img, 0, IMG_Y);
    lv_image_set_src(s_img, &kuj_base);

    s_earL = lv_image_create(s_scr);
    lv_image_set_src(s_earL, &kuj_earL);
    lv_obj_set_pos(s_earL, EAR_L_X, EAR_L_Y);
    lv_image_set_pivot(s_earL, EAR_L_PX, EAR_L_PY);

    s_earR = lv_image_create(s_scr);
    lv_image_set_src(s_earR, &kuj_earR);
    lv_obj_set_pos(s_earR, EAR_R_X, EAR_R_Y);
    lv_image_set_pivot(s_earR, EAR_R_PX, EAR_R_PY);

    s_lidR = lv_image_create(s_scr);                  // 右眼闭合层, 常隐
    lv_image_set_src(s_lidR, &kuj_eyeR);
    lv_obj_set_pos(s_lidR, LID_R_X, LID_R_Y);
    lv_obj_add_flag(s_lidR, LV_OBJ_FLAG_HIDDEN);

    s_lidL = lv_image_create(s_scr);                  // 左眼闭合层备用(双眼闭)
    lv_image_set_src(s_lidL, &kuj_eyeL);
    lv_obj_set_pos(s_lidL, LID_L_X, LID_L_Y);
    lv_obj_add_flag(s_lidL, LV_OBJ_FLAG_HIDDEN);

    s_info = ui_pixel_label(s_scr, "", &lv_font_montserrat_14, UI_INK);
    lv_obj_set_pos(s_info, 6, 300);
    lv_label_set_text_fmt(s_info, "kujira idle\nOK:wink UP/DN:gap %d", s_period);

    s_tick = 0;
    s_anim = lv_timer_create(anim_cb, 33, NULL);
    lv_screen_load(s_scr);
}

void demo_pixel_exit(void) {
    if (s_anim) { lv_timer_delete(s_anim); s_anim = NULL; }
    if (s_scr) { lv_obj_delete(s_scr); s_scr = s_img = s_earL = s_earR = s_lidR = s_lidL = s_info = NULL; }
}

void demo_pixel_key(bsp_btn_t btn, bsp_btn_ev_t ev) {
    if (ev != BSP_BTN_CLICK || !bsp_lvgl_lock(250)) return;
    if (btn == BSP_BTN_OK) {
        s_tick = s_period;
    } else {
        s_period += (btn == BSP_BTN_UP) ? -10 : 10;
        if (s_period < 20) s_period = 20;
        if (s_period > 160) s_period = 160;
        lv_label_set_text_fmt(s_info, "kujira idle\nOK:wink UP/DN:gap %d", s_period);
    }
    bsp_lvgl_unlock();
}
