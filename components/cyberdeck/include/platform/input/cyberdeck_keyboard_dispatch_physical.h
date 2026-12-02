#pragma once

#include <cstddef>
#include <cstdint>

#include "platform/input/cyberdeck_keyboard_dispatch.h"

/* Header PRIVADO da origem fisica (NEG-INPUT-FENCE-01..06).
 *
 * `submit_physical` e o unico caminho que produz `event_origin::physical`.
 * Ele existe somente para o wrapper fisico `cyberdeck_keyboard_input` em
 * `cyberdeck_ui.cpp` (chamado por `app_main`/tab5_keyboard). Nenhum outro TU de
 * producao pode incluir este header ou chamar esta funcao: serial, /control,
 * HTTP, apps e testes de integracao usam `submit_reporting` (origem `remote`).
 *
 * A restricao e de caller/arquivo e e verificada estruturalmente por
 * `test_keyboard_input_contract.py`; a origem em si nunca e parametro da API
 * publica, entao nao ha como um chamador remoto forjar `physical` pela entrada
 * publica. */
namespace cyberdeck_keyboard_dispatch {

bool submit_physical(const char *text, std::size_t length, std::uint8_t modifier, std::uint32_t special_key);

} // namespace cyberdeck_keyboard_dispatch
