#pragma once
/* Test-only fake mbedtls_md API used to compile the real ESP digest branch of
 * cyberdeck_portal_fat.cpp on the host. Never linked into firmware. */
#include <cstddef>

extern "C" {

typedef struct {
    int token;
} mbedtls_md_context_t;

typedef struct {
    int kind;
} mbedtls_md_info_t;

enum { MBEDTLS_MD_SHA256 = 6 };

int mbedtls_md_init(mbedtls_md_context_t *context);
void mbedtls_md_free(mbedtls_md_context_t *context);
int mbedtls_md_setup(mbedtls_md_context_t *context, const mbedtls_md_info_t *info, int hmac);
int mbedtls_md_starts(mbedtls_md_context_t *context);
int mbedtls_md_update(mbedtls_md_context_t *context, const unsigned char *data, std::size_t length);
int mbedtls_md_finish(mbedtls_md_context_t *context, unsigned char *out);
const mbedtls_md_info_t *mbedtls_md_info_from_type(int type);
}
