#pragma once

#include "apps/portal/cyberdeck_portal_input_fence.h"

#include <stdint.h>

/* Entrada INTERNA do fence de input do portal (NEG-INPUT-FENCE-01..06).
 *
 * `cyberdeck_portal::input_fence::k_arm_allowed` e true: o lifecycle do portal
 * (`apps/portal/cyberdeck_portal_lifecycle.cpp`) e o unico consumidor e chama da
 * propria task, fora da LVGL, depois do pedido fisico e antes de `begin_close`.
 * A pausa dos cliques sinteticos cobre o canal serial, e o teclado remoto e
 * drenado no mesmo orcamento.  Falha em qualquer um mantem as duas admissoes
 * fechadas (fail-closed) ate o dono restaurar os owners e chamar
 * `resume_after_restore`; nenhum caminho de UI chama esta funcao.
 *
 * A funcao so pode rodar de um worker FORA do lock do display: pausa os
 * cliques sinteticos e espera o drain com o saldo do deadline, tomando o lock
 * LVGL boundedmente apenas no adapter de cliques. Nao para o dispatcher, nao
 * usa `poweroff_freeze`/`wifi_mgr_stop`; num timeout conserva as duas admissoes
 * fechadas (fail-closed). O stop serial posterior deve emitir a prova final
 * de retomada depois de juntar a task. */
#ifdef __cplusplus
extern "C" {
#endif

bool cyberdeck_ui_portal_input_fence(uint32_t timeout_ms);

#ifdef __cplusplus
namespace cyberdeck_portal::input_fence {
/* MESMA instancia app-lifetime usada pela UI (nao criar segunda gate). */
policy &cyberdeck_ui_portal_input_policy();
} // namespace cyberdeck_portal::input_fence
#endif

#ifdef __cplusplus
}
#endif
