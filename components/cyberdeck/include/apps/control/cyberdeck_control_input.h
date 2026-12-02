#pragma once

#include <cstddef>
#include <cstdint>

#include "apps/serial/cyberdeck_serial_keyboard.h"

namespace cyberdeck_control_input {

/* Injecao do worker HTTP (`ctl_input`): MESMA semantica token/resultado por
 * evento do serial, mas com sessao propria do control server (nunca o
 * singleton serial) — backlog/reaper de tokens de timeout independentes.
 * Retorna `delivered` somente quando o evento foi entregue; never reenvia no
 * timeout (o token fica retido no backlog bounded da sessao) e qualquer
 * cancelled/denied_fenced/invalid/unavailable falha o segmento para o worker
 * parar preservando o prefixo ja entregue. */
cyberdeck_serial_keyboard::status inject(cyberdeck_serial_keyboard::session &session, const char *text,
                                         std::size_t length, std::uint32_t special_key);

} // namespace cyberdeck_control_input
