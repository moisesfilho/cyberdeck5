#!/usr/bin/env python3
"""Contrato estrutural do stop ACK do time_sync (W-retry dependency)."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SRC = (
    ROOT / "components/cyberdeck/src/apps/system/cyberdeck_time_sync.cpp"
).read_text()
SYSTEM = (
    ROOT / "components/cyberdeck/src/apps/system/cyberdeck_system_apps.cpp"
).read_text()
POWER = (
    ROOT / "components/cyberdeck/src/platform/power/cyberdeck_poweroff.cpp"
).read_text()


def body(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1 : index]
    raise AssertionError(signature)


def require(cond, message):
    if not cond:
        raise AssertionError(message)


def main():
    stop = body(
        SRC, 'extern "C" esp_err_t cyberdeck_time_sync_stop(uint32_t timeout_ms) {'
    )
    remove_at = stop.index(
        "wifi_mgr_remove_state_callback_bounded(wifi_callback, nullptr, timeout_ms)"
    )
    require(
        "(void)wifi_mgr_remove_state_callback(" not in stop,
        "the stop must not ignore the removal result (legacy void call)",
    )
    # R1: ESP_ERR_NOT_FOUND = listener ja ausente (add nunca ocorreu ou ACK
    # anterior) => sucesso idempotente; timeout/reentrante seguem falha.
    require(
        "remove_acked(esp_err_t result)" in SRC
        and "result == ESP_OK || result == ESP_ERR_NOT_FOUND" in SRC,
        "the owner ACK helper must accept OK and NOT_FOUND as idempotent success",
    )
    require(
        "!remove_acked(removed)" in stop and stop.index("return removed;") > remove_at,
        "removal timeout/reentrant must return the typed error before touching the context",
    )
    require(
        "removed != ESP_OK" not in stop,
        "the stop must treat NOT_FOUND as an idempotent ACK, not as failure",
    )
    rollback_sig = "const auto start_rollback = [&](esp_err_t failure) -> esp_err_t {"
    rollback = body(SRC, rollback_sig)
    require(
        "remove_acked(removed)" in rollback and "removed == ESP_OK" not in rollback,
        "the local start rollback must accept NOT_FOUND as an idempotent ACK too",
    )
    # R1 lazy init: UMA vez, bounded, publica o par so depois de valido e
    # permite retry quando a criacao falha (sem publicar par parcial).
    lazy = body(SRC, "esp_err_t ensure_lifecycle_locks(context &ctx) {")
    require(
        "compare_exchange_strong(expected, kInitBusy" in lazy,
        "the lazy init must claim the one-time state before creating",
    )
    require(
        lazy.index("compare_exchange_strong") < lazy.index("xSemaphoreCreateMutex()"),
        "the CAS must run BEFORE the create (a competing start never creates)",
    )
    require(
        lazy.index("ctx.mutex = mutex") < lazy.index("init_phase.store(kInitReady")
        and lazy.index("ctx.start_done = start_done")
        < lazy.index("init_phase.store(kInitReady"),
        "both handles must be published only after a valid pair (ready is last)",
    )
    require(
        "init_phase.store(kInitIdle" in lazy
        and "vSemaphoreDelete(mutex)" in lazy
        and "vSemaphoreDelete(start_done)" in lazy
        and "return ESP_ERR_NO_MEM;" in lazy,
        "a failed create must clean only locally-owned handles and allow retry",
    )
    require(
        "kLazyInitWaitMs" in lazy
        and "vTaskDelay(" in lazy
        and "return ESP_ERR_TIMEOUT;" in lazy,
        "competing initializers must wait bounded (fail-closed) for the owner",
    )
    start_body = body(SRC, 'extern "C" esp_err_t cyberdeck_time_sync_start(void) {')
    require(
        "ensure_lifecycle_locks(ctx)" in start_body
        and "xSemaphoreCreateMutex()" not in start_body,
        "the start must use the one-time lazy init instead of creating handles inline",
    )
    for marker in (
        "ctx.stop.store(true",
        "ctx.wake",
        "vSemaphoreDelete(ctx.wake)",
        "vSemaphoreDelete(ctx.quiesced)",
        "ctx.started.store(false",
    ):
        require(
            stop.index(marker) > stop.index("return removed;"),
            f"no context mutation/free may precede the removal ACK: {marker}",
        )
    require(
        "const TickType_t remaining" in stop
        and stop.index("const TickType_t remaining") > remove_at
        and "xSemaphoreTake(ctx.quiesced, remaining)" in stop,
        "the join must use the single deadline's remaining budget",
    )
    join_take = stop.index("xSemaphoreTake(ctx.quiesced, remaining)")
    require(
        "return ESP_ERR_TIMEOUT;" in stop[join_take:],
        "a join timeout must return ESP_ERR_TIMEOUT",
    )
    timeout_at = stop.index("return ESP_ERR_TIMEOUT;", join_take)
    require(
        "vSemaphoreDelete" not in stop[join_take:timeout_at]
        and "ctx.started.store(false" not in stop[join_take:timeout_at],
        "join timeout must retain task/wake and keep started (no free, no false success)",
    )
    require(
        stop.count("vSemaphoreDelete(ctx.wake)") == 1
        and stop.count("vSemaphoreDelete(ctx.quiesced)") == 1,
        "resources must be released exactly once, after the proven join",
    )
    require(
        "time_sync_stop(k_time_sync_lifecycle_timeout_ms) == ESP_OK" in SYSTEM,
        "the service caller must propagate a failed stop (no false success)",
    )
    require(
        "cyberdeck_time_sync_stop(cap(9000)) == ESP_OK" in POWER,
        "the poweroff stage must propagate a failed stop (no false success)",
    )
    require(
        "xTaskDelete" not in stop and "vTaskDelete" not in stop,
        "the stop must not force-delete the task; the owner joins via quiesced",
    )

    # AC/owner rollback: the start add-failure path must not ignore the stop
    # error and the start must not report OK while a stop is pending with the
    # callback already removed (join timeout retains started=true).
    start = body(SRC, 'extern "C" esp_err_t cyberdeck_time_sync_start(void) {')
    add_fail_at = start.index(
        "if (wifi_mgr_add_state_callback(wifi_callback, nullptr) != ESP_OK)"
    )
    add_fail_end = start.index("return ESP_ERR_NO_MEM;", add_fail_at)
    add_fail = start[add_fail_at:add_fail_end]
    require(
        "(void)cyberdeck_time_sync_stop" not in add_fail,
        "start add-failure rollback must not ignore the stop error",
    )
    require(
        "cyberdeck_time_sync_stop(kLifecycleTimeoutMs)" in add_fail
        and (
            "const esp_err_t" in add_fail or "if (cyberdeck_time_sync_stop" in add_fail
        ),
        "start add-failure rollback must consume/propagate the stop result",
    )
    require(
        "ctx.stopping" in SRC or "stopping" in start,
        "start must not report ESP_OK while a stop is pending/join-timeout "
        "with the callback already removed",
    )
    # Phase-machine audit (source-order, not a concurrency proof):
    start = body(SRC, 'extern "C" esp_err_t cyberdeck_time_sync_start(void) {')
    entry = start[: start.index("xSemaphoreTake(ctx.mutex")]
    require(
        "xSemaphoreTake(ctx.start_done, 0)" in entry or "start_done, 0" in entry,
        "start must drain a stale start_done token before entering a new "
        "phase (otherwise a waiting stop adopts starting spuriously)",
    )
    add_fail_at = start.index(
        "if (wifi_mgr_add_state_callback(wifi_callback, nullptr) != ESP_OK)"
    )
    add_fail_end = start.index("return ESP_ERR_NO_MEM;", add_fail_at)
    add_fail = start[add_fail_at:add_fail_end]
    require(
        "start_rollback(" in add_fail,
        "add-failure must use the local rollback; a public stop seeing "
        "phase=starting returns INVALID without remove/join, leaving the "
        "task/wake/started retained and no retry",
    )
    stop = body(
        SRC, 'extern "C" esp_err_t cyberdeck_time_sync_stop(uint32_t timeout_ms) {'
    )
    phase3_at = stop.index("if (phase == 3)")
    phase3 = stop[phase3_at : stop.index("if (phase != 2)", phase3_at)]
    require(
        "wifi_mgr_remove_state_callback_bounded" in phase3 or "quiesced" in phase3,
        "phase=stopping must allow a bounded retry (remove/join) after a "
        "failed stop, not an unconditional ESP_ERR_INVALID_STATE",
    )
    normal_give = start.rindex("xSemaphoreGive(ctx.start_done)")
    request_at = start.rindex("request_for_status(status)")
    require(
        normal_give > request_at,
        "the normal start must signal start_done only after its final "
        "request_for_status/wake use, otherwise a waiting stop can free "
        "ctx.wake while the start still reads/gives it",
    )

    # Coder-additive (no assertion above removed): one exclusive cleanup owner
    # and a start that never frees on a losing race.
    require(
        stop.index("cleanup_owner.compare_exchange_strong")
        < stop.index("ctx.phase.store(3"),
        "the exclusive cleanup owner must be claimed before the stopping "
        "phase is published",
    )
    require(
        stop.count("release_owner();") >= 2,
        "every stop failure path (remove failure and join timeout) must "
        "release the cleanup owner so a later bounded retry can proceed",
    )
    require(
        "released ? ESP_OK : ESP_ERR_INVALID_STATE" in stop,
        "the stop must report success only after the phase returned to "
        "stopped under the mutex",
    )
    stop_intent_at = start.index("if (stop_intent) {")
    intent = start[stop_intent_at : start.index("ctx.phase.store(2", stop_intent_at)]
    require(
        "vSemaphoreDelete" not in intent and "start_rollback(" not in intent,
        "a start that lost the race to a stop must not free or roll back "
        "the shared task/wake: the stop owns the single cleanup",
    )
    require(
        start.index("removed = wifi_mgr_remove_state_callback_bounded")
        < start.index("ctx.ready.store(false"),
        "the local start rollback must remove the Wi-Fi callback before "
        "mutating the context it protects",
    )

    print("PASS: time sync stop ACK contract")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, ValueError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
