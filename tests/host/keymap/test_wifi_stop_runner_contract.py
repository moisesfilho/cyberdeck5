#!/usr/bin/env python3
"""NEG-WIFI-RUNNER-02/19/20/21/22 + A5: contrato ESTRUTURAL do stop binding.

Nao substitui o harness (que roda o TU real). Aqui garante que:
  * `wifi_mgr_stop` monta as portas UMA vez e chama o runner UMA vez;
  * a sequencia antiga nao sobreviveu no manager (sem segundo begin_stop/join/
    quiesce/teardown/delete) e nao existe caminho alternativo por `if`;
  * o runner de stop nao tem segunda maquina de fases (nenhum enum/phase/armed local);
  * a LIMITACAO DECLARADA (B5) esta presente no header do runner e nos docs,
    junto da definicao de `stopped`, e as frases proibidas NAO aparecem no TU do
    runner, no adapter (`wifi_mgr.cpp`) nem nos docs citados;
  * o caminho de stop nao tem `(void)` em teardown, nem `portMAX_DELAY`, nem o
    lock de scan fixo de 100 ms."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
RUNNER_CPP = ROOT / "components/cyberdeck/src/apps/wifi/cyberdeck_wifi_stop_runner.cpp"
RUNNER_H = ROOT / "components/cyberdeck/include/apps/wifi/cyberdeck_wifi_stop_runner.h"
MGR = ROOT / "components/cyberdeck/src/apps/wifi/wifi_mgr.cpp"
WIFI_DOC = ROOT / "docs/WIFI.md"
ARCH_DOC = ROOT / "docs/ARCHITECTURE.pt-BR.md"

LIMITATION = (
    "O deadline do stop limita apenas as esperas controladas pelo runner/adapters (lock de scan, "
    "quiesce de listeners, quiesce/join dos workers, wipe com mutex e delete de timers). Ele NAO "
    "limita a execucao de `esp_wifi_stop`, `esp_wifi_deinit`, `esp_netif_destroy`, "
    "`esp_event_loop_delete_default` nem o chaveamento de energia do radio, porque essas APIs nao "
    "expoem timeout nem ACK verificavel. Portanto `stopped` significa: todas as esperas do runner "
    "concluidas dentro do orcamento E todas as chamadas de teardown retornaram "
    "`confirmed`/`benign_absent`; nao e prova end-to-end de que driver/netif/event loop terminaram "
    "em tempo limitado."
)
STOPPED_CLAUSE = "Portanto `stopped` significa"
FORBIDDEN = (
    "deadline global garantido",
    "teardown confirmado end-to-end",
    "Wi-Fi parado comprovadamente",
    "ACK completo do radio",
    "bounded end-to-end",
)

failures = []


def require(cond, message):
    if not cond:
        failures.append(message)


def body(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for i in range(opening, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1 : i]
    raise AssertionError(signature)


def squash(text):
    """Normaliza whitespace E o prefixo `*` de comentarios de bloco, para comparar
    a redacao exigida em codigo e em markdown."""
    lines = []
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("*"):
            stripped = stripped.lstrip("*").strip()
        lines.append(stripped)
    return " ".join(" ".join(lines).split())


runner_cpp = RUNNER_CPP.read_text(encoding="utf-8")
runner_h = RUNNER_H.read_text(encoding="utf-8")
mgr = MGR.read_text(encoding="utf-8")
wifi_doc = WIFI_DOC.read_text(encoding="utf-8")
arch_doc = ARCH_DOC.read_text(encoding="utf-8")

# --- RUNNER-22: um unico chamador, uma unica chamada, sem sequencia duplicada.
stop = body(mgr, "esp_err_t wifi_mgr_stop(uint32_t timeout_ms) {")
require(
    stop.count("cyberdeck_wifi_runner::run(") == 1,
    "RUNNER-22: wifi_mgr_stop must call the runner exactly once",
)
require(
    mgr.count("cyberdeck_wifi_runner::run(") == 1,
    "RUNNER-22: the runner must have exactly one call site in the manager",
)
for duplicated in (
    "begin_stop(",
    "on_join(",
    "on_quiesce(",
    "on_scan_lock(",
    "finish_stop(",
):
    require(
        duplicated not in stop,
        f"RUNNER-22: the manager stop body must not duplicate the seam sequence ({duplicated})",
    )
for duplicated in (
    "xTimerDelete(",
    "esp_wifi_deinit(",
    "esp_netif_destroy(",
    "esp_event_loop_delete_default(",
):
    require(
        duplicated not in stop,
        f"RUNNER-22: the manager stop body must not keep the old teardown ({duplicated})",
    )
require(
    "if (" not in stop.split("cyberdeck_wifi_runner::run(", 1)[0],
    "RUNNER-22: no alternate `if` path may replace the runner call",
)

# --- Start has its own focused binding contract in test_wifi_start_runner_contract.py.
require(
    "xQueueReset" not in stop, "RUNNER-21: the stop must not reset the coalesced queue"
)

# --- RUNNER-02: o seam continua a UNICA maquina de fases.
require(
    "enum class phase" not in (runner_h + runner_cpp),
    "RUNNER-02: no second phase enum in the runner",
)
require(
    "phase::" not in runner_cpp,
    "RUNNER-02: the runner must not interpret seam phases itself",
)
require(
    "seam.begin_stop(" in runner_cpp
    and "seam.on_join(" in runner_cpp
    and "seam.on_quiesce(" in runner_cpp
    and "seam.on_scan_lock(" in runner_cpp
    and "seam.finish_stop(" in runner_cpp,
    "RUNNER-02: every stop transition must go through the seam",
)

# --- RUNNER-20/21: portas tipadas, sem espera ilimitada no caminho de stop.
for needle, why in (
    ("portMAX_DELAY", "RUNNER-21/A1/A2/A4: portMAX_DELAY is forbidden in the runner"),
    ("(void)esp_wifi_stop(", "RUNNER-13/A3: teardown must not be discarded"),
    ("(void)esp_wifi_deinit(", "RUNNER-13/A3: teardown must not be discarded"),
    ("(void)esp_netif_destroy(", "RUNNER-13/A3: teardown must not be discarded"),
    (
        "(void)esp_event_loop_delete_default(",
        "RUNNER-13/A3: teardown must not be discarded",
    ),
):
    require(needle not in runner_cpp, why)

adapter = mgr[
    mgr.index("cyberdeck_wifi_runner::ports make_stop_ports() {") : mgr.index(
        "esp_err_t wifi_mgr_stop(uint32_t"
    )
]
for needle, why in (
    ("portMAX_DELAY", "A1/A2/A4: the stop adapter must not use portMAX_DELAY"),
    ("pdMS_TO_TICKS(100)", "A1: the stop path must not use the fixed 100 ms scan lock"),
    (
        "(void)esp_wifi_stop(",
        "A3: the stop adapter must not discard the radio stop result",
    ),
    (
        "(void)esp_wifi_deinit(",
        "A3: the stop adapter must not discard the deinit result",
    ),
    (
        "(void)esp_netif_destroy(",
        "A3: the stop adapter must not discard the netif result",
    ),
    (
        "(void)esp_event_loop_delete_default(",
        "A3: the stop adapter must not discard the loop result",
    ),
):
    require(needle not in adapter, why)
require(
    "scan_state_lock(pdMS_TO_TICKS(timeout_ms))" in adapter,
    "A1: the scan lock timeout must be derived from the remaining budget",
)
require(
    "wipe_sensitive_state_bounded(stop_remaining_ms())" in adapter,
    "A4: the wipe must receive the remaining budget",
)
require(
    "allowlist" in adapter.lower(),
    "A3: the benign error allowlist must be explicitly documented",
)
require(
    "k_scan_lock_cap_ms" in runner_h, "A1: the scan lock cap must be a named constant"
)

# --- A5: limitacao declarada presente (header + docs) e frases proibidas ausentes.
for name, text in (
    ("runner header", runner_h),
    ("docs/WIFI.md", wifi_doc),
    ("docs/ARCHITECTURE.pt-BR.md", arch_doc),
):
    require(
        squash(LIMITATION) in squash(text),
        f"A5: the declared limitation must appear verbatim in {name}",
    )
    require(
        STOPPED_CLAUSE in squash(text),
        f"A5: the `stopped` definition must accompany the limitation in {name}",
    )
for name, text in (
    ("runner TU", runner_cpp),
    ("adapter", mgr),
    ("docs/WIFI.md", wifi_doc),
    ("docs/ARCHITECTURE.pt-BR.md", arch_doc),
):
    for phrase in FORBIDDEN:
        require(
            phrase.lower() not in text.lower(),
            f"A5: forbidden phrase '{phrase}' found in {name}",
        )

# --- binding: todas as portas de producao preenchidas.
for needle in (
    "p.try_enter =",
    "p.leave =",
    "p.now_us =",
    "p.invalidate =",
    "p.scan_lock =",
    "p.invalidate_scan_state =",
    "p.stop_timers =",
    "p.scan_stop =",
    "p.unregister_handlers =",
    "p.join_event =",
    "p.join_net =",
    "p.quiesce_listeners =",
    "p.wipe_sensitive =",
    "p.stop_radio =",
    "p.deinit_radio =",
    "p.destroy_netif =",
    "p.delete_event_loop =",
    "p.disable_radio_power =",
    "p.delete_timers =",
    "p.release_queue_and_mutexes =",
    "p.teardown_coordinators =",
):
    require(needle in adapter, f"binding: production port missing ({needle})")

# --- Tester (19:45): A1/A2 gaps found in independent review.
# A1: o lock de estado de scan e ADQUIRIDO e nunca liberado no caminho do
# runner (o caminho antigo fazia `if (scan_locked) scan_state_unlock();` logo
# apos a invalidacao).  Sem release, o retry nao readquire (mutex nao recursivo)
# e o manager deleta um mutex ainda tomado.
scan_bind = adapter[adapter.index("p.scan_lock =") : adapter.index("p.stop_timers =")]
require(
    "scan_state_unlock" in scan_bind,
    "A1: o lock de scan deve ser LIBERADO no caminho de stop (scan_lock/invalidate_scan_state)",
)
# A2: um unico `ticks` reutilizado em ate 3 `xTimerDelete` permite ate 3x o
# saldo; cada delete deve usar o saldo do momento.
del_bind = adapter[
    adapter.index("p.delete_timers =") : adapter.index("p.release_queue_and_mutexes =")
]
require(
    "stop_remaining_ms()" in del_bind,
    "A2: delete_timers deve recalcular o saldo por handle (sem overshoot acumulado)",
)
require(
    del_bind.count("xTimerDelete(") <= del_bind.count("stop_remaining_ms()"),
    "A2: um saldo lido por delete de timer",
)
# A3/B5 - esp_netif_destroy e void nesta IDF: a regra de confirmacao (handle
# nao nulo => chamada emitida + ownership limpo) so e aceitavel porque esta
# amarrada explicitamente a limitacao declarada B5, nunca como ACK do driver.
netif_bind = adapter[
    adapter.index("p.destroy_netif =") : adapter.index("p.delete_event_loop =")
]
require(
    "void" in netif_bind and "B5" in netif_bind,
    "A3/B5: destroy_netif deve documentar 'void' e a limitacao B5 na regra de confirmacao",
)

if failures:
    for failure in failures:
        print(f"FAIL: {failure}")
    raise SystemExit(1)
print("PASS: wifi stop runner binding contract (RUNNER-02/16/19/20/21/22, A5)")
