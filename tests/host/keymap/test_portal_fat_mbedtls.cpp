/* Focused behavioral harness for the ESP digest binding of the FAT upload
 * adapter. The real adapter TU is compiled with -DESP_PLATFORM (see the
 * Makefile target) against the minimal fake `mbedtls/md.h` shim in
 * mbedtls_shim/, so the production mbedtls lifecycle code runs unchanged on
 * the host. It checks the init/free balance for success, setup/starts failure,
 * missing info, update failure plus early release, double release and reuse
 * after an aborted transaction. No mock mbedtls is shipped to firmware. */
#include "mbedtls/md.h"

#include "apps/portal/cyberdeck_portal_fat.h"

#include <cstdio>
#include <cstring>

int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

namespace {
int init_calls = 0;
int free_calls = 0;
int setup_calls = 0;
int starts_calls = 0;
int update_calls = 0;
int finish_calls = 0;
int fail_setup = 0;
int fail_starts = 0;
int fail_update = 0;
int fail_info = 0;
mbedtls_md_info_t g_info{MBEDTLS_MD_SHA256};
} // namespace

extern "C" {

int mbedtls_md_init(mbedtls_md_context_t *context) {
    ++init_calls;
    if (context != nullptr)
        context->token = 0;
    return 0;
}

void mbedtls_md_free(mbedtls_md_context_t *context) {
    ++free_calls;
    if (context != nullptr)
        context->token = 0;
}

int mbedtls_md_setup(mbedtls_md_context_t *, const mbedtls_md_info_t *info, int) {
    ++setup_calls;
    return (fail_setup != 0 || info == nullptr) ? -1 : 0;
}

int mbedtls_md_starts(mbedtls_md_context_t *) {
    ++starts_calls;
    return fail_starts != 0 ? -1 : 0;
}

int mbedtls_md_update(mbedtls_md_context_t *, const unsigned char *, std::size_t) {
    ++update_calls;
    return fail_update != 0 ? -1 : 0;
}

int mbedtls_md_finish(mbedtls_md_context_t *, unsigned char *out) {
    ++finish_calls;
    if (out != nullptr)
        std::memset(out, 0x5a, 32);
    return 0;
}

const mbedtls_md_info_t *mbedtls_md_info_from_type(int) {
    return fail_info != 0 ? nullptr : &g_info;
}
}

/* Fake BSP boundary needed to link the adapter object. */
extern "C" void *bsp_sdcard_get_handle(void) {
    return nullptr;
}

namespace {

void reset_counters() {
    init_calls = free_calls = setup_calls = starts_calls = update_calls = finish_calls = 0;
    fail_setup = fail_starts = fail_update = fail_info = 0;
}

} // namespace

int main() {
    const auto ops = cyberdeck_portal::fat::platform_digest_ops();
    std::uint8_t digest[32] = {};

    /* Success: one init, one free by finish, balanced. */
    reset_counters();
    CHECK(ops.start(ops.context));
    CHECK(init_calls == 1 && setup_calls == 1 && starts_calls == 1);
    const std::uint8_t chunk[4] = {1, 2, 3, 4};
    CHECK(ops.update(ops.context, chunk, sizeof(chunk)));
    CHECK(update_calls == 1);
    CHECK(ops.finish(ops.context, digest));
    CHECK(finish_calls == 1);
    CHECK(free_calls == 1);
    CHECK(init_calls - free_calls == 0);
    /* A second release (adapters call it after every upload) must be a no-op. */
    cyberdeck_portal::fat::platform_digest_release();
    CHECK(free_calls == 1);

    /* setup failure: init happened and free is still reached (balance 0). */
    reset_counters();
    fail_setup = 1;
    CHECK(!ops.start(ops.context));
    CHECK(init_calls == 1);
    CHECK(free_calls == 1);
    CHECK(init_calls - free_calls == 0);

    /* starts failure: same invariant. */
    reset_counters();
    fail_starts = 1;
    CHECK(!ops.start(ops.context));
    CHECK(init_calls == 1 && free_calls == 1);
    CHECK(init_calls - free_calls == 0);

    /* info unavailable: nothing was initialized, nothing freed. */
    reset_counters();
    fail_info = 1;
    CHECK(!ops.start(ops.context));
    CHECK(init_calls == 0 && free_calls == 0);

    /* Early abort after a successful start: release (as the adapter does) frees
     * exactly once and a later release is a no-op. */
    reset_counters();
    CHECK(ops.start(ops.context));
    fail_update = 1;
    CHECK(!ops.update(ops.context, chunk, sizeof(chunk)));
    CHECK(free_calls == 0); /* still active until release */
    cyberdeck_portal::fat::platform_digest_release();
    CHECK(free_calls == 1);
    CHECK(init_calls - free_calls == 0);
    cyberdeck_portal::fat::platform_digest_release();
    CHECK(free_calls == 1);

    /* Aborted transaction followed by a new upload reuses the state safely. */
    reset_counters();
    CHECK(ops.start(ops.context));
    cyberdeck_portal::fat::platform_digest_release();
    CHECK(ops.start(ops.context));
    CHECK(ops.finish(ops.context, digest));
    CHECK(init_calls == 2 && free_calls == 2);
    CHECK(init_calls - free_calls == 0);

    if (failures)
        return 1;
    std::puts("PASS: esp mbedtls digest binding lifecycle");
    return 0;
}
