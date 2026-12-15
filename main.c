/*
  Smart Weather - Disease Monitor System (Team 19)
  Measure -> Validate -> Warn        Board: ESP32 DevKit V1, ESP-IDF (pure C)

  Inputs  (left side of the board) : 2x DHT22, 2x wetness sensor (FC-37 / YL-83, AO pin)
  Outputs (right side of the board): OLED (I2C), green LED, red LED, active buzzer

  ALL THRESHOLDS ARE PROVISIONAL starting values from published research.
  Calibrate in the field before trusting them.
*/
#include <stdio.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_adc/adc_oneshot.h"
#include "dht22.h"
#include "ssd1306.h"
#include "monitor_logic.h"

/* ---------------- MODE ---------------- */
#define DEMO_MODE 1            /* 1 = 1 "hour" lasts 10 s (demo). 0 = real time. */

/* ---------------- PINS ---------------- */
#define PIN_DHT1     GPIO_NUM_32
#define PIN_DHT2     GPIO_NUM_33
#define PIN_SDA      GPIO_NUM_21
#define PIN_SCL      GPIO_NUM_22
#define PIN_GREEN    GPIO_NUM_19
#define PIN_RED      GPIO_NUM_18
#define PIN_BUZZER   GPIO_NUM_4
#define CH_WET_A     ADC_CHANNEL_6      /* GPIO34 (ADC1) */
#define CH_WET_B     ADC_CHANNEL_7      /* GPIO35 (ADC1) */

/* ---------------- SETTINGS ---------------- */
#define SAMPLE_MS    2000               /* DHT22 needs at least 2 s between reads */
#define ADC_DRY      4095               /* CALIBRATE: raw reading in dry air       */
#define ADC_WET      1000               /* CALIBRATE: raw reading with water drops */

#if DEMO_MODE
#define HOUR_MS      10000u
#else
#define HOUR_MS      3600000u
#endif

static adc_oneshot_unit_handle_t s_adc;
static volatile int s_led_mode = ST_NORMAL;

/* ---------- LED task: solid or blinking, independent of the 2 s sample ---------- */
static void led_task(void *arg)
{
    (void)arg;
    bool blink = false;
    for (;;) {
        blink = !blink;
        switch (s_led_mode) {
        case ST_LOWCONF:                     /* green blinks, warning suppressed */
            gpio_set_level(PIN_RED, 0);
            gpio_set_level(PIN_GREEN, blink);
            break;
        case ST_WATCH:                       /* red blinks */
            gpio_set_level(PIN_GREEN, 0);
            gpio_set_level(PIN_RED, blink);
            break;
        case ST_FAVORABLE:                   /* red solid */
            gpio_set_level(PIN_GREEN, 0);
            gpio_set_level(PIN_RED, 1);
            break;
        default:                             /* normal: green solid */
            gpio_set_level(PIN_RED, 0);
            gpio_set_level(PIN_GREEN, 1);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

static void gpio_out(gpio_num_t pin)
{
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, 0);
}

static float read_wet_percent(adc_channel_t ch)
{
    long sum = 0;
    for (int i = 0; i < 10; i++) {
        int raw = 0;
        adc_oneshot_read(s_adc, ch, &raw);
        sum += raw;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    float raw_avg = (float)sum / 10.0f;
    float pct = (ADC_DRY - raw_avg) * 100.0f / (float)(ADC_DRY - ADC_WET);   /* dry reads high */
    if (pct < 0.0f) pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    return pct;
}

void app_main(void)
{
    gpio_out(PIN_GREEN);
    gpio_out(PIN_RED);
    gpio_out(PIN_BUZZER);

    dht22_init(PIN_DHT1);
    dht22_init(PIN_DHT2);

    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = ADC_UNIT_1 };
    adc_oneshot_new_unit(&unit_cfg, &s_adc);
    adc_oneshot_chan_cfg_t ch_cfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    adc_oneshot_config_channel(s_adc, CH_WET_A, &ch_cfg);
    adc_oneshot_config_channel(s_adc, CH_WET_B, &ch_cfg);

    bool oled_ok = ssd1306_init(PIN_SDA, PIN_SCL);
    if (!oled_ok) printf("OLED not found (check wiring and address 0x3C)\n");
    ssd1306_clear();
    ssd1306_print(0, "Smart Weather");
    ssd1306_print(1, "Disease Monitor");
    ssd1306_print(3, "Measure. Validate.");
    ssd1306_print(4, "Then Warn.");
    ssd1306_flush();
    vTaskDelay(pdMS_TO_TICKS(2500));

    xTaskCreate(led_task, "led", 2048, NULL, 5, NULL);

    monitor_t mon;
    monitor_init(&mon, HOUR_MS);
    int64_t last_us = esp_timer_get_time() - (int64_t)SAMPLE_MS * 1000;   /* first step counts as one sample */

    for (;;) {
        /* 1) MEASURE */
        float t1 = NAN, h1 = NAN, t2 = NAN, h2 = NAN;
        if (!dht22_read(PIN_DHT1, &t1, &h1)) { t1 = NAN; h1 = NAN; }
        if (!dht22_read(PIN_DHT2, &t2, &h2)) { t2 = NAN; h2 = NAN; }
        float wet_a = read_wet_percent(CH_WET_A);
        float wet_b = read_wet_percent(CH_WET_B);

        /* 2-4) VALIDATE, INTERPRET, WARN (in monitor_logic.c) */
        int64_t now_us = esp_timer_get_time();
        uint32_t dt_ms = (uint32_t)((now_us - last_us) / 1000);   /* real time since last step */
        last_us = now_us;
        result_t r = monitor_step(&mon, t1, h1, t2, h2, wet_a, wet_b, dt_ms);
        s_led_mode = (int)r.status;

        /* buzzer: one beep per sample while FAVORABLE */
        if (r.status == ST_FAVORABLE) {
            gpio_set_level(PIN_BUZZER, 1);
            vTaskDelay(pdMS_TO_TICKS(200));
            gpio_set_level(PIN_BUZZER, 0);
        }

        /* OLED */
        char line[32];
        const char *title = (r.status == ST_LOWCONF)   ? "LOW CONFIDENCE" :
                            (r.status == ST_FAVORABLE) ? "FAVORABLE-INSPECT" :
                            (r.status == ST_WATCH)     ? "WATCH" : "NORMAL";
        ssd1306_print(0, title);
        ssd1306_print(1, (r.status == ST_LOWCONF || r.disease[0] == '\0') ? r.reason : r.disease);
        snprintf(line, sizeof(line), "T %.1f/%.1f C", t1, t2);          ssd1306_print(2, line);
        snprintf(line, sizeof(line), "RH %.0f/%.0f %%", h1, h2);        ssd1306_print(3, line);
        snprintf(line, sizeof(line), "Wet A:%c B:%c", mon.wet_a ? 'Y' : 'N', mon.wet_b ? 'Y' : 'N');
        ssd1306_print(4, line);
        snprintf(line, sizeof(line), "LB %.1fh LM %.1fh",
                 monitor_hours(&mon.late_blight, HOUR_MS), monitor_hours(&mon.leaf_mold, HOUR_MS));
        ssd1306_print(5, line);
        snprintf(line, sizeof(line), "PM %.1fh", monitor_hours(&mon.powdery_mildew, HOUR_MS));
        ssd1306_print(6, line);
#if DEMO_MODE
        ssd1306_print(7, "DEMO MODE x360");
#else
        ssd1306_print(7, "");
#endif
        if (oled_ok) ssd1306_flush();

        /* serial log (115200 baud) */
        printf("T1=%.1f T2=%.1f RH1=%.0f RH2=%.0f | wetA=%.0f%% wetB=%.0f%% | status=%d (%s) | "
               "LB=%.1fh LM=%.1fh PM=%.1fh\n",
               t1, t2, h1, h2, wet_a, wet_b, (int)r.status, r.reason,
               monitor_hours(&mon.late_blight, HOUR_MS), monitor_hours(&mon.leaf_mold, HOUR_MS),
               monitor_hours(&mon.powdery_mildew, HOUR_MS));

        vTaskDelay(pdMS_TO_TICKS(SAMPLE_MS));
    }
}
