#!/usr/bin/env python3
"""Structural lifecycle contract for repeated cat-worker start/teardown.

FreeRTOS/LVGL are intentionally not faked on the host.  The contract catches
the lifecycle ordering that cannot be proven by the pure shell tests: a
binary stop semaphore must be drained for every generation, the join must be
the terminal observation of the worker, and no stale queue/callback state may
cross a restart.
"""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
WORKER = ROOT / "components/cyberdeck/src/apps/shell/cyberdeck_cat_worker.cpp"
HEADER = ROOT / "components/cyberdeck/include/apps/shell/cyberdeck_cat_worker.h"


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def body(source: str, marker: str) -> str:
    start = source.find(marker)
    require(start >= 0, f"missing {marker}")
    opening = source.find("{", start)
    require(opening >= 0, f"missing body for {marker}")
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening:index + 1]
    raise AssertionError(f"unterminated body for {marker}")


def before(text: str, first: str, second: str, message: str) -> None:
    require(first in text and second in text, message)
    require(text.index(first) < text.index(second), message)


def main() -> int:
    source = WORKER.read_text(encoding="utf-8")
    start = body(source, "bool cyberdeck_cat_worker_start")
    teardown = body(source, "static bool stop_cat_worker")
    worker = body(source, "void cat_worker_task")
    delivery = body(source, "void deliver_cat_result")
    pause = body(source, "bool cyberdeck_cat_worker_pause_for_portal(")
    resume = body(source, "bool cyberdeck_cat_worker_resume_after_portal()")
    enqueue = body(source, "bool cyberdeck_cat_worker_enqueue(")
    header = HEADER.read_text(encoding="utf-8")

    require("cyberdeck_cat_worker_pause_for_portal(unsigned timeout_ms)" in header and
            "cyberdeck_cat_worker_resume_after_portal()" in header,
            "portal-only reversible pause must be declared")
    before(pause, "s_portal_paused.store(true", "stop_cat_worker(timeout_ms)",
           "pause must fence new cat work before joining")
    require("s_shutdown.store(true" not in pause,
            "portal pause must not set the permanent poweroff fence")
    require("s_portal_paused.load" in start and "s_portal_paused.load" in enqueue and
            enqueue.count("s_portal_paused.load") >= 2,
            "start and both enqueue checks must reject a paused portal")
    for guard in ("s_portal_paused.load", "s_shutdown.load",
                  "global_normal_access_ready()", "s_task == nullptr",
                  "s_queue == nullptr", "s_callback == nullptr"):
        require(guard in resume, f"resume must verify {guard}")
    require(source.count("s_portal_paused.store(false") == 2,
            "only the guarded resume branches may lift the cat portal fence")

    # Each generation must consume a stale binary-semaphore token before its
    # task can be created; otherwise start-teardown-start can join immediately.
    require("xSemaphoreCreateBinary()" in start, "stop semaphore must be binary")
    before(start, "xSemaphoreTake(s_stopped, 0)", "xTaskCreate(",
           "start must drain s_stopped before creating a new worker")
    require("s_closing = false;" in start, "restart must reopen lifecycle state")

    # The worker announces termination and the task-present teardown joins it.
    # Deleting a handle after the task has already ended is explicitly forbidden.
    require("xSemaphoreGive(s_stopped)" in worker,
            "worker must publish its stopped state")
    no_task = body(teardown, "if (s_task == nullptr)")
    require("vQueueDelete(s_queue)" in no_task and "s_queue = nullptr" in no_task,
            "no-task teardown must release queue state without a join")
    require("xSemaphoreTake(s_stopped" not in no_task and "xTaskNotifyGive" not in no_task,
            "no-task teardown must not claim a task acknowledgement")
    no_task_end = teardown.find("return true;", teardown.find("if (s_task == nullptr)"))
    require(no_task_end >= 0, "no-task teardown branch must return")
    task_branch = teardown[teardown.find("s_closing = true;", no_task_end):]
    before(task_branch, "xTaskNotifyGive", "xSemaphoreTake(s_stopped, remaining())",
           "task teardown must wake before joining")
    before(task_branch, "xSemaphoreTake(s_stopped, remaining())", "vQueueDelete(s_queue)",
           "queue must survive until the worker join")
    require("vTaskDelete(task)" not in task_branch,
            "teardown must not delete an already-ended task handle")

    # Queue and all callback/root state must be invalidated after the join and
    # must not leak into the next start.
    before(task_branch, "vQueueDelete(s_queue)", "s_queue = nullptr",
           "queue handle must be cleared after destruction")
    before(task_branch, "xSemaphoreTake(s_stopped, remaining())",
           "xSemaphoreTake(s_lifecycle_mutex, remaining())",
           "post-join reset must reacquire lifecycle synchronization")
    for state in ("s_task = nullptr", "std::memset(s_host_root, 0",
                  "s_callback = nullptr", "s_context = nullptr"):
        require(state in source, f"restart state must reset {state}")

    # A queued LVGL callback may run after teardown; it must be gated while the
    # lifecycle lock is held, and teardown must invalidate callback ownership
    # before waking the worker.
    before(delivery, "xSemaphoreTake(s_lifecycle_mutex", "if (!s_closing",
           "late callback must be lifecycle-gated")
    before(teardown, "s_callback = nullptr", "xTaskNotifyGive",
           "teardown must invalidate callback ownership before wakeup")
    require("s_context = nullptr" in teardown,
             "teardown must invalidate callback context")
    require("portMAX_DELAY" not in teardown, "stop must have a bounded deadline")
    require("xSemaphoreTake(s_stopped, remaining()) != pdTRUE) return false" in teardown,
            "timeout must return without destroying live queue/root")
    require("++s_generation" in start and "result->generation == s_generation" in delivery,
            "restart must invalidate stale callback generations")

    print("PASS: cat repeated start/teardown lifecycle contract")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, OSError, UnicodeError) as error:
        print(f"FAIL: {error}")
        raise SystemExit(1)
