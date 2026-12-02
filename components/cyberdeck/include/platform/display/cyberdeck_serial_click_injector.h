#pragma once

#include <cstdint>

#include "apps/portal/cyberdeck_portal_click_gate.h"

/* Injetor de clique SINTETICO do serial (D2a), ownership do platform/display.
 *
 * O serial passa SOMENTE coordenadas/texto; o display adquire o lock, resolve o
 * alvo LVGL, agenda o job com ticket/geracao, recheca o fence e envia o evento.
 * Nenhum ponteiro/ownership de widget cruza para o app serial.  Resultado
 * tipado: scheduled (unico caso de sucesso), fenced, backpressure, internal e
 * not_found.  Em host o TU e vazio (chamadas vivem em blocos ESP). */
namespace cyberdeck_display_click {

enum class result { scheduled, fenced, backpressure, internal, not_found };

/* D2b-2a prep: status tipado do teardown do injector (chamado pelo lifecycle da
 * UI).  `drained` = registry vazio e nenhum callback in-flight; `ambiguous` =
 * job retido/rodando (quarentena, nada liberado); `lock_failed` = nao foi
 * possivel obter o display lock no orcamento. */
enum class teardown_result : std::uint8_t { drained, ambiguous, lock_failed };

result click_at(std::int32_t x, std::int32_t y);
result tap_target(const char *text);

/* D2b-1: fecha a admissao de clique de forma STICKY (nao reabre). */
void close_admission();
/* A0: versao 0-wait (sem std::mutex do gate), segura sob display lock. */
void close_admission_nowait();
/* Pausa REVERSIVEL usada pelo stop normal do servico serial (nao publica
 * fence).  Chamada antes do join, sem lock de display. */
void pause_admission();
/* DRAIN (A1, NAO destrutivo): publica `fence_nowait` e espera bounded, FORA do
 * display lock, ate pending_jobs==0 && in_flight==0 && active_tickets==0.
 * Nao cancela/invalida/libera jobs nem toca alvos/teardown.  `timeout` retem
 * tudo e aceita retry com budget novo; `invalid` nao e usado hoje. */
enum class drain_result : std::uint8_t { ack, timeout, invalid };
drain_result drain_pending(std::uint32_t budget_ms);
/* Quiesce do clique sintetico para o stop serial: admissao fechada, espera
 * bounded de callbacks in-flight FORA do display lock, cancela jobs ainda na
 * fila sob bsp_display_lock bounded e so retorna true com drain provado
 * (registry vazio e in_flight==0).  Callback ambiguo/rodando e retido e marca
 * quarentena (nunca liberado); lock/cancel incerto => false. */
/* STOP NORMAL (service restart): pausa, espera in-flight fora do lock, cancela
 * sob lock bounded, e sob o MESMO lock confere registry vazio + in_flight==0
 * imediatamente antes de emitir o proof.  Emite `proof_out` somente com drain
 * provado; nunca publica fence/quarentena.  O `bridge_start` so reabre com
 * `resume_after_serial_start(proof)` apos start bem-sucedido. */
void set_lifecycle_generation(std::uint64_t generation);
bool pause_for_serial_stop(std::uint32_t remaining_ms);
bool pause_for_serial_stop(std::uint32_t remaining_ms, std::uint64_t lifecycle_generation);
/* SHUTDOWN/poweroff (futuro portal): fecha admissao sticky e drena; ambiguo
 * retido/quarentena, nunca free.  Sucesso so com drain provado. */
bool quiesce_for_shutdown(std::uint32_t remaining_ms);
teardown_result teardown_click_jobs_status();
/* Reabre apos o start normal; exige registry vazio + in_flight==0 sob o lock
 * imediatamente antes de `resume`.  Falha mantem pausado (fail closed). */
bool resume_after_serial_start();
bool resume_after_serial_start(std::uint64_t lifecycle_generation);
/* Ha um stop normal concluido aguardando resume? */
bool normal_stop_pending();
/* Geracao de lifecycle com a qual o proof pendente esta vinculado. */
std::uint64_t pending_generation();
/* Consome/descarta qualquer proof pendente (start falho, shutdown, novo stop). */
void discard_resume_proof();
/* Gate continua pausado (sem proof): start deve falhar fechado. */
bool admission_paused();
/* Legado: shutdown sticky (mesmo que quiesce_for_shutdown). */
bool quiesce_for_serial_stop(std::uint32_t remaining_ms);

} // namespace cyberdeck_display_click
