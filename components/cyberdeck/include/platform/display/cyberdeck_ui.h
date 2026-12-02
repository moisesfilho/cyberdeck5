#pragma once
#include "platform/storage/cyberdeck_sd_io_coordinator.h"

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
void cyberdeck_ui_bind_sd_io(cyberdeck_sd_io::coordinator &coordinator);
extern "C" {
#endif

esp_err_t cyberdeck_ui_init(void);

/* PRES (A1, somente leitura): presenca por recurso no momento da falha de init.
 * Tri-state — `absent` so quando nao houve tentativa/prova limpa; falha de
 * start/registro que pode ter alocado parcialmente fica `unknown`. */
enum class ui_resource_presence : std::uint8_t { absent, present, unknown };
struct ui_resource_presence_snapshot {
    ui_resource_presence wifi_listener;
    ui_resource_presence keyboard_dispatcher;
    ui_resource_presence cat_worker;
    ui_resource_presence completion_worker;
    bool wifi_listener_attempted;
    bool keyboard_dispatcher_attempted;
    bool cat_worker_attempted;
    bool completion_worker_attempted;
};
/* Copia o snapshot congelado na falha de init.  CONTRATO: so pode ser chamado
 * pela MESMA task que executou `cyberdeck_ui_init` (app_main) e SOMENTE depois
 * de ela retornar erro; cross-task NAO e suportado (o struct e publicado por
 * escrita simples, sem atomicidade).  Retorna false sem copiar nada se o init
 * ainda nao falhou (fail-closed) ou se `out` for nulo.  Read-only, sem lock/
 * espera e sem chamar o coordenador A1; se um dia outra task precisar ler,
 * usar publicacao atomica em vez deste getter. */
bool cyberdeck_ui_resource_presence(ui_resource_presence_snapshot *out);

/* A1 (adapters do binding, mesma task do init apos erro): W remove bounded do
 * proprio listener e K stop TIPADO do dispatcher.  Nao recebem display lock,
 * nao fazem free/teardown; devolvem step tipado (ack/timeout/invalid). */
enum class cyberdeck_ui_ack_step : std::uint8_t { ack, timeout, invalid };
cyberdeck_ui_ack_step cyberdeck_ui_remove_wifi_listener(std::uint32_t timeout_ms);
cyberdeck_ui_ack_step cyberdeck_ui_stop_keyboard_dispatcher(std::uint32_t timeout_ms);
void cyberdeck_ui_deinit(void);
/* Submete um evento e espera o LVGL consumi-lo antes de retornar. Serializa
 * texto e Enter: o LVGL 9.6 agenda cada lv_async_call em um timer proprio, e
 * submissoes concorrentes podem inverter a ordem. */
bool cyberdeck_keyboard_wait_delivered(uint32_t timeout_ms);
/* Submete um evento com confirmacao de consumo, descartando um sinal residual
 * de um evento anterior que tenha expirado. */
bool cyberdeck_keyboard_submit_reporting(const char *text, size_t length, uint8_t modifier, uint32_t special_key);
esp_err_t cyberdeck_ui_term_dump(char *buffer, size_t capacity, size_t *out_bytes, int *out_truncated);
bool cyberdeck_ui_poweroff_freeze(uint32_t timeout_ms);
bool cyberdeck_ui_audit_quiesce(uint32_t timeout_ms);
/* Drena o resultado de `wifi audit save` antes do quiesce.  Um export em voo
 * faria o quiesce armar persistencia falha; aqui o ACK pendente e publicado ou
 * retido sem abrir o SD.  Nao usa LVGL e nunca espera o worker indefinidamente. */
bool cyberdeck_ui_audit_save_drain(uint32_t timeout_ms);
/* Quiesce do owner survey export (NEG-SURVEY-QUIESCE-01..11).  Fecha a
 * admissao, resolve o job gated sem persistir, acorda o receive e o start gate e
 * espera a confirmacao de saida do worker com o orcamento restante de um unico
 * deadline absoluto.  Nao usa LVGL/lock de display, nao para o radio, nao fecha
 * o SD, nao deleta a task e nao reabre a admissao.  Retorna false em
 * timeout/falha (quarentena sticky, recursos retidos).  Chamar de task fora da
 * LVGL, depois do fence de input e antes de `begin_close`. */
bool cyberdeck_ui_survey_export_quiesce(uint32_t timeout_ms);
void cyberdeck_ui_poweroff_message(const char *message);

#ifdef __cplusplus
}
#endif
