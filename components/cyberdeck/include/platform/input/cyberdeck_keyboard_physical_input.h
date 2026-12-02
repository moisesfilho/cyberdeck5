#pragma once

#include <stddef.h>
#include <stdint.h>

/* Header PRIVADO da entrada fisica de teclado (NEG-INPUT-FENCE-01/02/03).
 *
 * `cyberdeck_keyboard_input` e a porta da ORIGEM FISICA: ele entrega o evento ao
 * dispatcher pela entrada `submit_physical` (header privado do dispatcher), que e
 * a unica fonte de `event_origin::physical`.
 *
 * SOMENTE `main/app_main.cpp` (callback do teclado M5Stack/tab5_keyboard) pode
 * incluir este header e registrar o wrapper. Serial, `/control`, HTTP, apps,
 * testes e qualquer outro TU de producao NAO importam este header e usam
 * `cyberdeck_keyboard_submit_reporting` (origem `remote`); a restricao e
 * verificada estruturalmente por `test_keyboard_input_contract.py`. A funcao
 * mantem nome, assinatura e linkage `extern "C"` para nao quebrar o ABI do
 * firmware. */
#ifdef __cplusplus
extern "C" {
#endif

void cyberdeck_keyboard_input(const char *text, size_t length, uint8_t modifier, uint32_t special_key);

#ifdef __cplusplus
}
#endif
