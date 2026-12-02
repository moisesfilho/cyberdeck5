#!/usr/bin/env python3
"""NEG-CLICK-DRAIN-DEADLINE-01/05/18/20: contrato estrutural do drain bounded.

Prova, sobre a fonte real (somente leitura), as propriedades que um teste
comportamental host nao consegue provar de forma deterministica:

- o drain publica o fence ANTES de qualquer leitura de contador/relogio;
- `budget == 0` retorna antes de ler contadores;
- o deadline e conferido ANTES e DEPOIS da leitura tripla;
- o corpo do drain nao adquire mutex/display lock e nao e destrutivo;
- `in_flight()`/`active_tickets()` sao loads sem mutex;
- `schedule()` publica a reserva antes da checagem final do fence sticky e
  desfaz quando ela nega; `enter()` publica o claim antes da decisao e desfaz
  quando nega (sem janela de falso ACK);
- o pre-check 0-wait de `enter` inclui paused/fenced (stop normal nao ve claim
  transitorio);
- `wait_in_flight_drained` nao e chamado pelo drain (risco adjacente isolado);
- o hook de mutex do teste nunca e definido em producao.

Raiz sobrescrevivel por CYBERDECK_DRAIN_CONTRACT_ROOT para provar sensibilidade
do proprio contrato contra copias mutadas (nunca usado no alvo do agregado).
"""

import os
import pathlib
import re
import sys

ROOT = pathlib.Path(
    os.environ.get(
        "CYBERDECK_DRAIN_CONTRACT_ROOT", pathlib.Path(__file__).resolve().parents[3]
    )
)
GATE_H = ROOT / "components/cyberdeck/include/apps/portal/cyberdeck_portal_click_gate.h"
GATE_CPP = ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_click_gate.cpp"
INJECTOR_CPP = (
    ROOT
    / "components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp"
)
INJECTOR_H = (
    ROOT
    / "components/cyberdeck/include/platform/display/cyberdeck_serial_click_injector.h"
)

failures = 0
checks = 0


def check(condition, message):
    global failures, checks
    checks += 1
    if not condition:
        failures += 1
        print(f"FAIL: {message}")


def strip_comments(text):
    """Remove // e /* */ preservando strings simples (suficiente para o TU)."""
    out = []
    i = 0
    n = len(text)
    in_line = False
    in_block = False
    in_string = False
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_line:
            if c == "\n":
                in_line = False
                out.append(c)
        elif in_block:
            if c == "*" and nxt == "/":
                in_block = False
                i += 1
            elif c == "\n":
                out.append(c)
        elif in_string:
            out.append(c)
            if c == "\\":
                if nxt:
                    out.append(nxt)
                    i += 1
            elif c == '"':
                in_string = False
        elif c == '"':
            in_string = True
            out.append(c)
        elif c == "/" and nxt == "/":
            in_line = True
            i += 1
        elif c == "/" and nxt == "*":
            in_block = True
            i += 1
        else:
            out.append(c)
        i += 1
    return "".join(out)


def body_of(source, signature_pattern, label):
    match = re.search(signature_pattern, source)
    check(match is not None, f"{label}: assinatura nao encontrada")
    if match is None:
        return ""
    start = source.find("{", match.end())
    check(start >= 0, f"{label}: corpo sem chave de abertura")
    if start < 0:
        return ""
    depth = 0
    for index in range(start, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start + 1 : index]
    check(False, f"{label}: corpo sem chave de fechamento")
    return ""


def index_of(body, needle, label):
    position = body.find(needle)
    check(position >= 0, f"{label}: `{needle}` ausente")
    return position


gate_h = GATE_H.read_text(encoding="utf-8")
gate_cpp = strip_comments(GATE_CPP.read_text(encoding="utf-8"))
injector_cpp = strip_comments(INJECTOR_CPP.read_text(encoding="utf-8"))
injector_h = strip_comments(INJECTOR_H.read_text(encoding="utf-8"))

# 1) Getters bounded: loads sem mutex (NEG-CLICK-DRAIN-DEADLINE-03/04/05).
for name in ("in_flight", "active_tickets"):
    body = body_of(gate_cpp, rf"std::size_t gate::{name}\(\) const", f"gate::{name}")
    check("load(" in body, f"gate::{name} deve ser um load atomico")
    check("lock" not in body, f"gate::{name} nao pode adquirir lock")
    check("mutex_" not in body, f"gate::{name} nao pode tocar no mutex do gate")

# 2) schedule: reserva publicada ANTES da checagem final do fence + rollback.
schedule_body = body_of(gate_cpp, r"std::uint32_t gate::schedule\(\)", "gate::schedule")
stores = [m.start() for m in re.finditer(r"active_\.store\(", schedule_body)]
checks_final = [m.start() for m in re.finditer(r"sticky_fence_\.load\(", schedule_body)]
check(
    len(stores) >= 2, "schedule deve publicar a reserva e desfaze-la no caminho negado"
)
check(
    len(checks_final) >= 2, "schedule deve rechecar o fence antes e depois da reserva"
)
if stores and checks_final:
    check(
        stores[0] < checks_final[-1],
        "schedule deve publicar a reserva ANTES da checagem final do fence",
    )

# 3) enter: claim publicado ANTES da decisao e devolvido no caminho negado
#    (NEG-CLICK-DRAIN-DEADLINE-17: sem janela de falso ACK).
enter_body = body_of(
    gate_cpp, r"bool gate::enter\(std::uint32_t ticket\)", "gate::enter"
)
claim = index_of(enter_body, "++in_flight_", "gate::enter")
decision = index_of(enter_body, "allowed =", "gate::enter")
check(
    claim < decision, "gate::enter deve publicar o claim ANTES da decisao de admissao"
)
check("--in_flight_" in enter_body, "gate::enter deve desfazer o claim quando nega")
check(
    "++in_flight_" in gate_cpp and "--in_flight_" in gate_cpp,
    "contador de in-flight deve ter +1/-1",
)

# 4) Pre-check 0-wait de paused/fenced antes do claim (stop normal sem claim
#    transitorio; NEG-CLICK-DRAIN-DEADLINE-20).
pre_check = enter_body[:claim]
check("paused_" in pre_check, "gate::enter deve pre-checar paused_ antes do claim")
check("fenced_" in pre_check, "gate::enter deve pre-checar fenced_ antes do claim")
check(
    "sticky_fence_" in pre_check,
    "gate::enter deve pre-checar o fence sticky antes do claim",
)

# 5) Drain: fence primeiro, budget 0 sem leitura, deadline antes e depois.
drain_body = body_of(
    injector_cpp,
    r"drain_result drain_pending\(std::uint32_t budget_ms\)",
    "drain_pending",
)
fence_first = index_of(drain_body, "fence_nowait()", "drain_pending")
first_counter = min(
    index_of(drain_body, "pending_jobs()", "drain_pending"),
    index_of(drain_body, "in_flight()", "drain_pending"),
    index_of(drain_body, "active_tickets()", "drain_pending"),
)
check(
    fence_first < first_counter,
    "drain_pending deve publicar o fence ANTES de ler contadores",
)
zero_guard = index_of(drain_body, "budget_ms == 0", "drain_pending")
check(
    zero_guard < first_counter,
    "drain_pending deve retornar em budget 0 sem ler contadores",
)
check(
    zero_guard < index_of(drain_body, "esp_timer_get_time(", "drain_pending"),
    "drain_pending deve retornar em budget 0 sem ler o relogio",
)
deadline_checks = [
    m.start() for m in re.finditer(r"drain_deadline_expired\(", drain_body)
]
check(
    len(deadline_checks) >= 2,
    "drain_pending deve conferir o deadline ANTES e DEPOIS da leitura tripla",
)
if deadline_checks:
    check(
        deadline_checks[0] < first_counter,
        "primeira checagem do deadline deve preceder os contadores",
    )

# 6) Drain nao bloqueia e nao e destrutivo (NEG-CLICK-DRAIN-DEADLINE-01/05/18).
for needle, label in (
    ("std::lock_guard", "lock_guard"),
    ("std::unique_lock", "unique_lock"),
    ("try_lock", "try_lock"),
    ("mutex_", "mutex do gate"),
    ("bsp_display_lock", "display lock"),
    ("click_gate().cancel(", "cancel"),
    ("click_gate().invalidate(", "invalidate"),
    ("click_gate().quarantine(", "quarantine"),
    ("click_gate().arm(", "arm"),
    ("click_gate().pause(", "pause"),
    ("click_gate().resume(", "resume"),
    ("quiesce", "quiesce/teardown"),
    ("teardown", "teardown"),
    ("lv_obj_", "LVGL"),
    ("std::free", "free"),
    ("job_reserved(", "escrita de pending"),
    ("job_freed(", "escrita de pending"),
    ("pending_jobs_.", "escrita de pending"),
    ("wait_in_flight_drained", "poll adjacente"),
):
    check(
        needle not in drain_body, f"drain_pending nao pode conter {label} (`{needle}`)"
    )

# 7) pending_jobs inalterado no gate (NEG-CLICK-DRAIN-DEADLINE-19).
reserved = body_of(gate_cpp, r"void gate::job_reserved\(\)", "gate::job_reserved")
freed = body_of(gate_cpp, r"void gate::job_freed\(\)", "gate::job_freed")
check("fetch_add(1" in reserved, "job_reserved deve ser +1 exato")
check("fetch_sub(1" in freed, "job_freed deve ser -1 exato")

# 8) API do drain/resultado preservada (o 4o estagio A1 mapeia isto depois).
check(
    "enum class drain_result : std::uint8_t { ack, timeout, invalid };" in injector_h,
    "drain_result deve manter { ack, timeout, invalid }",
)

# 9) Hook de teste nunca definido em producao.
production_hits = []
for base in ("components", "main"):
    for path in (ROOT / base).rglob("*"):
        if path.suffix not in (".h", ".hpp", ".c", ".cpp"):
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        if "#define CYBERDECK_PORTAL_CLICK_GATE_HOST_LOCK_HOOK" in text:
            production_hits.append(str(path.relative_to(ROOT)))
check(not production_hits, f"hook de mutex definido em producao: {production_hits}")
check(
    "#ifdef CYBERDECK_PORTAL_CLICK_GATE_HOST_LOCK_HOOK" in gate_h,
    "hook de mutex deve existir apenas atras de #ifdef no header",
)

# 10) BLOCKER reviewer 18:26 - registry cheio RECUSA sem enfileirar e sem
# quarentenar (capacidade e transitoria; quarentena bloquearia resume/arm).
register_body = body_of(
    injector_cpp, r"bool register_click_job\(click_job \*job\)", "register_click_job"
)
check(
    "return false;" in register_body,
    "register_click_job deve sinalizar falta de slot com false",
)
check(
    "return true;" in register_body,
    "register_click_job deve sinalizar slot ocupado com true",
)
check(
    "job_reserved()" in register_body, "registro efetivo deve incrementar pending_jobs"
)
check(
    "quarantine()" not in register_body,
    "registry cheio NAO pode quarentenar (capacidade transitoria)",
)

schedule_body = body_of(
    injector_cpp,
    r"schedule_outcome schedule_click\(lv_obj_t \*target\)",
    "schedule_click",
)
refused_marker = "if (!register_click_job(job))"
check(
    refused_marker in schedule_body,
    "schedule_click deve tratar register_click_job == false",
)
if refused_marker in schedule_body:
    start = schedule_body.index(refused_marker)
    opening = schedule_body.index("{", start)
    depth = 0
    refused = ""
    for index in range(opening, len(schedule_body)):
        if schedule_body[index] == "{":
            depth += 1
        elif schedule_body[index] == "}":
            depth -= 1
            if depth == 0:
                refused = schedule_body[opening + 1 : index]
                break
    check(
        "click_gate().cancel(ticket)" in refused,
        "recusa deve devolver o ticket do gate",
    )
    check("std::free(job)" in refused, "recusa deve liberar o job exatamente uma vez")
    check(
        "schedule_outcome::backpressure" in refused,
        "recusa deve reportar backpressure tipado",
    )
    for forbidden in (
        "lv_obj_",
        "lv_async_call",
        "quarantine()",
        "job_reserved()",
        "job_freed()",
    ):
        check(
            forbidden not in refused,
            f"recusa por capacidade nao pode conter `{forbidden}`",
        )
    # A recusa acontece ANTES de qualquer contato com LVGL.
    check(
        schedule_body.index(refused_marker)
        < index_of(schedule_body, "lv_obj_add_event_cb", "schedule_click"),
        "recusa deve preceder o add do delete callback (nenhum LVGL tocado)",
    )
    check(
        schedule_body.index(refused_marker)
        < index_of(schedule_body, "lv_async_call(", "schedule_click"),
        "recusa deve preceder o lv_async_call (nada enfileirado)",
    )

# Quarentena restrita a ambiguidade real: delete callback, teardown e quiesce.
allowed_quarantine = [
    body_of(
        injector_cpp,
        r"void on_click_target_delete\(lv_event_t \*event\)",
        "on_click_target_delete",
    ),
    body_of(injector_cpp, r"void teardown_click_jobs\(\)", "teardown_click_jobs"),
    body_of(
        injector_cpp,
        r"bool quiesce_for_shutdown\(std::uint32_t remaining_ms\)",
        "quiesce_for_shutdown",
    ),
]
quarantine_total = injector_cpp.count("quarantine()")
quarantine_allowed = sum(body.count("quarantine()") for body in allowed_quarantine)
check(
    quarantine_total >= 3,
    "quarentena deve continuar existindo para ambiguidade/teardown",
)
check(
    quarantine_total == quarantine_allowed,
    f"quarantine() fora de delete/teardown/quiesce: total={quarantine_total} permitido={quarantine_allowed}",
)
check("quarantine()" not in schedule_body, "schedule_click nao pode quarentenar")

# Contrato tipado: enum interno no TU, sem inventar erro publico, mapa explicito.
check(
    "enum class schedule_outcome { none, fenced, backpressure, internal };"
    in injector_cpp,
    "schedule_outcome deve ser interno com os 4 resultados",
)
check(
    "dispatch_error" not in injector_cpp
    and "cyberdeck_serial_bridge.h" not in injector_cpp,
    "injector nao deve depender do enum/header do protocolo serial (camada errada)",
)
schedule_target_body = body_of(
    injector_cpp, r"result schedule_target\(lv_obj_t \*target\)", "schedule_target"
)
for outcome, value in (
    ("none", "result::scheduled"),
    ("fenced", "result::fenced"),
    ("backpressure", "result::backpressure"),
    ("internal", "result::internal"),
):
    check(
        f"schedule_outcome::{outcome}" in schedule_target_body
        and value in schedule_target_body,
        f"schedule_target deve mapear {outcome} -> {value}",
    )
check(
    "enum class result { scheduled, fenced, backpressure, internal, not_found };"
    in injector_h,
    "result publico deve manter os 5 valores consumidos pelo bridge",
)

if failures:
    print(f"FAIL: serial click drain contract ({checks} checks, {failures} failures)")
    sys.exit(1)

print(f"PASS: serial click drain contract ({checks} checks)")
