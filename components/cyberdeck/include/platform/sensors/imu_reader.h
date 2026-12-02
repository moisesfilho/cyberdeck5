#pragma once

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t imu_reader_start(lv_display_t *display);
void imu_reader_stop(void);
/* A0: fase 1 (chamar com o display lock JA detido): apaga SO o timer LVGL de
 * rotacao, sem tocar no sensor.  Nao bloqueia. */
void imu_reader_stop_lvgl(void);
/* A0: fase 2 (chamar FORA do display lock): para/desregistra/apaga o sensor,
 * pode aguardar `iot_sensor_delete`.  Nenhuma chamada LVGL aqui. */
void imu_reader_stop_sensor(void);

#ifdef __cplusplus
}
#endif
