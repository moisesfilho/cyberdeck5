#pragma once

#include <stddef.h>
#include <stdint.h>

/* Entrada com token/resultado por evento do teclado sintetico (D1-08).
 *
 * C++-only e restrita ao ingress serial nesta sub-slice (HTTP/control ainda usam
 * o caminho legado booleano).  Cada submissao devolve token monotono; o
 * chamador DEVE consumir o resultado (wait) e chamar release(token) em todo
 * terminal, ou retomar depois de um timeout quando o resultado ficar final.
 * Nao usa LVGL nem bloqueia alem do deadline do wait. */
#ifdef __cplusplus
extern "C" {
#endif

bool cyberdeck_keyboard_submit_token(const char *text, size_t length, uint8_t modifier, uint32_t special_key,
                                     uint32_t *token_out);
/* Tipado: 0=queued, 1=rejected_fenced, 2=rejected_invalid, 3=unavailable. */
int cyberdeck_keyboard_submit_token_ex(const char *text, size_t length, uint8_t modifier, uint32_t special_key,
                                       uint32_t *token_out);
/* 0=delivered, 1=cancelled, 2=denied_fenced, 3=timeout, 4=invalid/busy. */
int cyberdeck_keyboard_wait_token(uint32_t token, uint32_t timeout_ms);
bool cyberdeck_keyboard_release_token(uint32_t token);

#ifdef __cplusplus
}
#endif
