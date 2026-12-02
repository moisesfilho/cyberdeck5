#include "apps/system/cyberdeck_time_sync.h"

#include "apps/wifi/wifi_mgr.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform/logging/event_log.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/time.h>

namespace {
constexpr char kTimeApiUrl[] = "https://timeapi.io/api/time/current/zone?timeZone=UTC";
constexpr char kWorldTimeApiUrl[] = "https://worldtimeapi.org/api/timezone/Etc/UTC";
constexpr size_t kBodyLimit = 2048;
constexpr uint32_t kHttpTimeoutMs = 4000;
constexpr uint32_t kLifecycleTimeoutMs = 9000;
constexpr uint32_t kTaskStackBytes = 16384;
constexpr uint64_t kNoConnectionToken = UINT64_MAX;
constexpr uint8_t kMaxAttemptsPerToken = 3;

/* ACK do owner: o manager real devolve ESP_ERR_NOT_FOUND quando o listener ja
 * nao esta registrado (o add nunca ocorreu ou um ACK anterior ja removeu).
 * Para o rollback/retry do time_sync isso e sucesso IDEMPOTENTE; timeout,
 * reentrante e invalido continuam sendo falha e exigem retencao. */
bool remove_acked(esp_err_t result) {
    return result == ESP_OK || result == ESP_ERR_NOT_FOUND;
}

struct response_buffer {
    char data[kBodyLimit + 1]{};
    size_t length = 0;
    bool overflow = false;
};

struct context {
    TaskHandle_t task = nullptr;
    SemaphoreHandle_t quiesced = nullptr;
    SemaphoreHandle_t wake = nullptr;
    std::atomic<bool> stop{false};
    std::atomic<bool> ready{false};
    std::atomic<bool> boot_completed{false};
    std::atomic<bool> requested{false};
    std::atomic<uint64_t> requested_token{kNoConnectionToken};
    std::atomic<uint64_t> completed_token{kNoConnectionToken};
    std::atomic<bool> started{false};
    /* Stop iniciado (remocao ACK/join pendente): start recusa ate o join/retry. */
    std::atomic<bool> stopping{false};
    /* Fases sob mutex + geracao/ownership (start x stop concorrentes). */
    std::atomic<uint8_t> phase{0}; /* 0 stopped, 1 starting, 2 running, 3 stopping */
    std::atomic<uint64_t> generation{0};
    SemaphoreHandle_t mutex{nullptr};
    SemaphoreHandle_t start_done{nullptr};
    /* Init unica dos dois handles: 0 idle, 1 busy, 2 ready.  Os handles acima
     * so sao publicados (release) depois que o PAR valido existe; quem le os
     * handles passou por um acquire de init_phase == 2 (ou por `started`). */
    std::atomic<uint8_t> init_phase{0};
    /* Dono exclusivo do cleanup do stop; impede dois stops simultaneos. */
    std::atomic<bool> cleanup_owner{false};
};

/* Init UNICA e bounded dos semaforos de ciclo de vida.  Um unico inicializador
 * (CAS idle->busy) cria os DOIS handles e so entao publica o par (release);
 * concorrentes esperam bounded (nunca criam um segundo par).  Falha de criacao
 * limpa APENAS os handles locais e volta para idle, permitindo retry. */
constexpr uint8_t kInitIdle = 0;
constexpr uint8_t kInitBusy = 1;
constexpr uint8_t kInitReady = 2;
constexpr uint32_t kLazyInitWaitMs = 1000;

esp_err_t ensure_lifecycle_locks(context &ctx) {
    const TickType_t wait_started = xTaskGetTickCount();
    for (;;) {
        const uint8_t phase = ctx.init_phase.load(std::memory_order_acquire);
        if (phase == kInitReady)
            return ESP_OK;
        if (phase == kInitIdle) {
            uint8_t expected = kInitIdle;
            if (!ctx.init_phase.compare_exchange_strong(expected, kInitBusy, std::memory_order_acq_rel))
                continue; /* perdeu a corrida: espera o inicializador */
            SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
            SemaphoreHandle_t start_done = mutex != nullptr ? xSemaphoreCreateBinary() : nullptr;
            if (mutex == nullptr || start_done == nullptr) {
                /* Nunca publica um par parcial: limpa so o que criamos aqui. */
                if (start_done != nullptr)
                    vSemaphoreDelete(start_done);
                if (mutex != nullptr)
                    vSemaphoreDelete(mutex);
                ctx.init_phase.store(kInitIdle, std::memory_order_release);
                return ESP_ERR_NO_MEM;
            }
            ctx.mutex = mutex;
            ctx.start_done = start_done;
            ctx.init_phase.store(kInitReady, std::memory_order_release);
            return ESP_OK;
        }
        /* kInitBusy: espera bounded (fail-closed) pelo dono da inicializacao. */
        if ((xTaskGetTickCount() - wait_started) >= pdMS_TO_TICKS(kLazyInitWaitMs))
            return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

context &state() {
    static context value;
    return value;
}

bool append_body(response_buffer &body, const char *data, size_t length) {
    if (body.overflow || data == nullptr || body.length > kBodyLimit || length > kBodyLimit - body.length) {
        body.overflow = true;
        return false;
    }
    std::memcpy(body.data + body.length, data, length);
    body.length += length;
    body.data[body.length] = '\0';
    return true;
}

bool leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

time_t utc_epoch(const struct tm &value) {
    const int year = value.tm_year + 1900;
    if (year < 1970 || value.tm_mon < 0 || value.tm_mon > 11 || value.tm_mday < 1 || value.tm_hour < 0 ||
        value.tm_hour > 23 || value.tm_min < 0 || value.tm_min > 59 || value.tm_sec < 0 || value.tm_sec > 60)
        return static_cast<time_t>(-1);
    static constexpr int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const int max_day = month_days[value.tm_mon] + (value.tm_mon == 1 && leap_year(year) ? 1 : 0);
    if (value.tm_mday > max_day)
        return static_cast<time_t>(-1);
    int64_t days = 0;
    for (int current = 1970; current < year; ++current)
        days += leap_year(current) ? 366 : 365;
    for (int month = 0; month < value.tm_mon; ++month)
        days += month_days[month] + (month == 1 && leap_year(year) ? 1 : 0);
    days += value.tm_mday - 1;
    return static_cast<time_t>(days * 86400 + value.tm_hour * 3600 + value.tm_min * 60 + value.tm_sec);
}

esp_err_t http_event(esp_http_client_event_t *event) {
    if (event == nullptr || event->user_data == nullptr)
        return ESP_OK;
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data != nullptr && event->data_len > 0) {
        append_body(*static_cast<response_buffer *>(event->user_data), static_cast<const char *>(event->data),
                    static_cast<size_t>(event->data_len));
    }
    return ESP_OK;
}

bool parse_utc_fields(int year, int month, int day, int hour, int minute, int second, time_t &out) {
    if (year < 1970 || year > 2100)
        return false;
    struct tm value{};
    value.tm_year = year - 1900;
    value.tm_mon = month - 1;
    value.tm_mday = day;
    value.tm_hour = hour;
    value.tm_min = minute;
    value.tm_sec = second;
    value.tm_isdst = 0;
    const time_t candidate = utc_epoch(value);
    struct tm round_trip{};
    if (candidate < 1577836800 || gmtime_r(&candidate, &round_trip) == nullptr || round_trip.tm_year != value.tm_year ||
        round_trip.tm_mon != value.tm_mon || round_trip.tm_mday != value.tm_mday ||
        round_trip.tm_hour != value.tm_hour || round_trip.tm_min != value.tm_min || round_trip.tm_sec != value.tm_sec)
        return false;
    out = candidate;
    return true;
}

bool integer_field(const cJSON *object, const char *name, int &out) {
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(field) || !std::isfinite(field->valuedouble) ||
        std::floor(field->valuedouble) != field->valuedouble)
        return false;
    out = field->valueint;
    return static_cast<double>(out) == field->valuedouble;
}

bool parse_timeapi_response(const char *payload, time_t &out) {
    cJSON *root = cJSON_ParseWithLength(payload, std::strlen(payload));
    if (root == nullptr || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    const cJSON *zone = cJSON_GetObjectItemCaseSensitive(root, "timeZone");
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    const bool valid = cJSON_IsString(zone) && std::strcmp(zone->valuestring, "UTC") == 0 &&
                       integer_field(root, "year", year) && integer_field(root, "month", month) &&
                       integer_field(root, "day", day) && integer_field(root, "hour", hour) &&
                       integer_field(root, "minute", minute) && integer_field(root, "seconds", second) &&
                       parse_utc_fields(year, month, day, hour, minute, second, out);
    cJSON_Delete(root);
    return valid;
}

bool parse_worldtime_response(const char *payload, time_t &out) {
    cJSON *root = cJSON_ParseWithLength(payload, std::strlen(payload));
    if (root == nullptr || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }
    const cJSON *zone = cJSON_GetObjectItemCaseSensitive(root, "timezone");
    const cJSON *stamp = cJSON_GetObjectItemCaseSensitive(root, "utc_datetime");
    bool valid = cJSON_IsString(zone) && std::strcmp(zone->valuestring, "Etc/UTC") == 0 && cJSON_IsString(stamp);
    struct tm value{};
    if (valid) {
        const char *text = stamp->valuestring;
        const size_t length = std::strlen(text);
        valid = length >= 25 && length <= 34 && text[4] == '-' && text[7] == '-' && text[10] == 'T' &&
                text[13] == ':' && text[16] == ':' &&
                ((text[19] == '+' && length == 25) || (text[19] == '.' && length >= 26)) && text[length - 6] == '+' &&
                text[length - 5] == '0' && text[length - 4] == '0' && text[length - 3] == ':' &&
                text[length - 2] == '0' && text[length - 1] == '0';
        if (valid) {
            for (size_t index = 0; index < 19; ++index)
                if (index != 4 && index != 7 && index != 10 && index != 13 && index != 16 &&
                    (text[index] < '0' || text[index] > '9'))
                    valid = false;
            for (size_t index = 20; index < length - 6; ++index)
                if (text[index] < '0' || text[index] > '9')
                    valid = false;
        }
        if (valid) {
            const int year = (text[0] - '0') * 1000 + (text[1] - '0') * 100 + (text[2] - '0') * 10 + text[3] - '0';
            const int month = (text[5] - '0') * 10 + text[6] - '0';
            const int day = (text[8] - '0') * 10 + text[9] - '0';
            const int hour = (text[11] - '0') * 10 + text[12] - '0';
            const int minute = (text[14] - '0') * 10 + text[15] - '0';
            const int second = (text[17] - '0') * 10 + text[18] - '0';
            valid = year >= 1970 && year <= 2100;
            value.tm_year = year - 1900;
            value.tm_mon = month - 1;
            value.tm_mday = day;
            value.tm_hour = hour;
            value.tm_min = minute;
            value.tm_sec = second;
            value.tm_isdst = 0;
        }
    }
    if (valid) {
        const time_t candidate = utc_epoch(value);
        struct tm round_trip{};
        valid = candidate >= 1577836800 && gmtime_r(&candidate, &round_trip) != nullptr &&
                round_trip.tm_year == value.tm_year && round_trip.tm_mon == value.tm_mon &&
                round_trip.tm_mday == value.tm_mday && round_trip.tm_hour == value.tm_hour &&
                round_trip.tm_min == value.tm_min && round_trip.tm_sec == value.tm_sec;
        if (valid)
            out = candidate;
    }
    cJSON_Delete(root);
    return valid;
}

bool fetch_bounded(const char *url, response_buffer &body) {
    esp_http_client_config_t config{};
    config.url = url;
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 1024;
    config.buffer_size_tx = 512;
    config.event_handler = http_event;
    config.user_data = &body;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr)
        return false;
    const esp_err_t result = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (result != ESP_OK || status < 200 || status >= 300 || body.overflow || body.length == 0)
        return false;
    return true;
}

bool fetch_and_parse(const char *url, bool (*parser)(const char *, time_t &), time_t &out) {
    response_buffer body;
    if (!fetch_bounded(url, body))
        return false;
    return parser(body.data, out);
}

esp_err_t set_clock(time_t timestamp) {
    struct timeval tv{timestamp, 0};
    if (settimeofday(&tv, nullptr) != 0)
        return ESP_FAIL;
    /* Do not expose success until events.log has acknowledged the fsync. */
    return event_log_write_durable('I', "time_sync", "success");
}

esp_err_t fetch_and_set_clock(const context &ctx) {
    time_t timestamp = 0;
    if (fetch_and_parse(kTimeApiUrl, parse_timeapi_response, timestamp)) {
        if (ctx.stop.load(std::memory_order_acquire))
            return ESP_ERR_INVALID_STATE;
        return set_clock(timestamp);
    }
    // The fallback is a second bounded network operation.  Do not start it
    // after teardown has been requested; this keeps stop quiescent without
    // adding an unbounded wait to the boot path.
    if (ctx.stop.load(std::memory_order_acquire))
        return ESP_ERR_INVALID_STATE;
    if (!fetch_and_parse(kWorldTimeApiUrl, parse_worldtime_response, timestamp))
        return ESP_FAIL;
    if (ctx.stop.load(std::memory_order_acquire))
        return ESP_ERR_INVALID_STATE;
    return set_clock(timestamp);
}

void request_for_status(const wifi_status_t &status) {
    context &ctx = state();
    if (!ctx.ready.load(std::memory_order_acquire) || !status.connected || !status.has_ip)
        return;
    const uint64_t token = status.connection_token;
    uint64_t expected = ctx.completed_token.load(std::memory_order_acquire);
    if (expected == token || ctx.requested_token.load(std::memory_order_acquire) == token)
        return;
    ctx.requested_token.store(token, std::memory_order_release);
    ctx.requested.store(true, std::memory_order_release);
    if (ctx.wake != nullptr)
        (void)xSemaphoreGive(ctx.wake);
}

void wifi_callback(const wifi_status_t *status, bool, void *) {
    if (status != nullptr)
        request_for_status(*status);
}

void sync_task(void *) {
    context &ctx = state();
    uint64_t attempt_token = kNoConnectionToken;
    uint8_t attempts = 0;
    for (;;) {
        (void)xSemaphoreTake(ctx.wake, pdMS_TO_TICKS(250));
        if (ctx.stop.load(std::memory_order_acquire))
            break;
        if (!ctx.requested.exchange(false, std::memory_order_acq_rel))
            continue;
        const uint64_t token = ctx.requested_token.load(std::memory_order_acquire);
        if (attempt_token != token) {
            attempt_token = token;
            attempts = 0;
        }
        ++attempts;
        const esp_err_t result = fetch_and_set_clock(ctx);
        if (result == ESP_OK) {
            ctx.completed_token.store(token, std::memory_order_release);
        } else if (result != ESP_ERR_TIMEOUT && !ctx.stop.load(std::memory_order_acquire) &&
                   attempts < kMaxAttemptsPerToken) {
            /* Retry boundedly from the worker, never from the Wi-Fi callback.
             * A durable-log failure remains a failed attempt until fsync is
             * confirmed, but one token cannot keep the worker alive forever. */
            ctx.requested_token.store(kNoConnectionToken, std::memory_order_release);
            vTaskDelay(pdMS_TO_TICKS(1000));
            wifi_status_t status{};
            if (wifi_mgr_get_status(&status) == ESP_OK)
                request_for_status(status);
        }
    }
    (void)xSemaphoreGive(ctx.quiesced);
    vTaskDeleteWithCaps(nullptr);
}
} // namespace

extern "C" esp_err_t cyberdeck_time_sync_start(void) {
    context &ctx = state();
    /* Init unica dos semaforos de ciclo de vida: um par por processo, sem
     * double-create/leak e com espera bounded entre inicializadores. */
    const esp_err_t locks = ensure_lifecycle_locks(ctx);
    if (locks != ESP_OK)
        return locks;
    /* (a) Drena o ACK residual de uma geracao anterior ANTES de entrar em nova
     * fase; sem isso um stop aguardando start_done adota `starting` por engano. */
    while (xSemaphoreTake(ctx.start_done, 0) == pdTRUE) {
    }
    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(kLifecycleTimeoutMs)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    const uint8_t phase = ctx.phase.load(std::memory_order_acquire);
    if (phase == 2) { /* running */
        xSemaphoreGive(ctx.mutex);
        return ESP_OK;
    }
    if (phase != 0) { /* starting/stopping: nunca OK/segundo task */
        xSemaphoreGive(ctx.mutex);
        return ESP_ERR_INVALID_STATE;
    }
    const uint64_t generation = ctx.generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    ctx.phase.store(1, std::memory_order_release);
    ctx.started.store(true, std::memory_order_release);
    ctx.stopping.store(false, std::memory_order_release);
    xSemaphoreGive(ctx.mutex);

    const auto start_rollback = [&](esp_err_t failure) -> esp_err_t {
        /* Cleanup local SEM o mutex durante remove/wake/join; so o estado final
         * e publicado sob o mutex.  Nunca deixa callback/task com started=false
         * nem reporta OK: a remocao do callback vem ANTES de tocar no contexto
         * e, se ela falhar, tudo e retido em `stopping` para o retry do stop. */
        const esp_err_t removed = wifi_mgr_remove_state_callback_bounded(wifi_callback, nullptr, kLifecycleTimeoutMs);
        const bool removable = remove_acked(removed);
        if (removable) {
            ctx.ready.store(false, std::memory_order_release);
            ctx.stop.store(true, std::memory_order_release);
            if (ctx.wake != nullptr)
                (void)xSemaphoreGive(ctx.wake);
        }
        const bool joined = removable && ctx.quiesced != nullptr &&
                            xSemaphoreTake(ctx.quiesced, pdMS_TO_TICKS(kLifecycleTimeoutMs)) == pdTRUE;
        xSemaphoreTake(ctx.mutex, portMAX_DELAY);
        if (ctx.generation.load(std::memory_order_acquire) == generation) {
            if (joined) {
                if (ctx.wake != nullptr)
                    vSemaphoreDelete(ctx.wake);
                if (ctx.quiesced != nullptr)
                    vSemaphoreDelete(ctx.quiesced);
                ctx.wake = nullptr;
                ctx.quiesced = nullptr;
                ctx.task = nullptr;
                ctx.started.store(false, std::memory_order_release);
                ctx.phase.store(0, std::memory_order_release);
            } else {
                ctx.phase.store(3, std::memory_order_release); /* stopping */
                ctx.stopping.store(true, std::memory_order_release);
            }
        }
        xSemaphoreGive(ctx.mutex);
        (void)xSemaphoreGive(ctx.start_done); /* acorda stop que esperava o start */
        return ctx.started.load(std::memory_order_acquire) ? ESP_ERR_INVALID_STATE : failure;
    };

    ctx.wake = xSemaphoreCreateBinary();
    ctx.quiesced = xSemaphoreCreateBinary();
    if (ctx.wake == nullptr || ctx.quiesced == nullptr) {
        if (ctx.wake != nullptr) {
            vSemaphoreDelete(ctx.wake);
            ctx.wake = nullptr;
        }
        if (ctx.quiesced != nullptr) {
            vSemaphoreDelete(ctx.quiesced);
            ctx.quiesced = nullptr;
        }
        xSemaphoreTake(ctx.mutex, portMAX_DELAY);
        if (ctx.generation.load(std::memory_order_acquire) == generation) {
            ctx.started.store(false, std::memory_order_release);
            ctx.phase.store(0, std::memory_order_release);
        }
        xSemaphoreGive(ctx.mutex);
        (void)xSemaphoreGive(ctx.start_done);
        return ESP_ERR_NO_MEM;
    }
    ctx.stop.store(false, std::memory_order_release);
    ctx.ready.store(false, std::memory_order_release);
    ctx.requested.store(false, std::memory_order_release);
    ctx.requested_token.store(kNoConnectionToken, std::memory_order_release);
    ctx.completed_token.store(kNoConnectionToken, std::memory_order_release);
    BaseType_t result =
        xTaskCreateWithCaps(sync_task, "time_sync", kTaskStackBytes, nullptr, 4, &ctx.task, MALLOC_CAP_SPIRAM);
    if (result != pdPASS) {
        ctx.task = nullptr;
        return start_rollback(ESP_ERR_NO_MEM);
    }
    if (wifi_mgr_add_state_callback(wifi_callback, nullptr) != ESP_OK) {
        /* (b) Cleanup LOCAL (remove/join bounded): um stop publico durante
         * phase=starting nao conclui remove/join, entao o dono do rollback e o
         * proprio start.  Se o cleanup local nao provar o join, a fase fica em
         * stopping e o stop publico abaixo faz o retry bounded. */
        const esp_err_t rollback = start_rollback(ESP_ERR_NO_MEM);
        if (rollback != ESP_ERR_NO_MEM) {
            const esp_err_t retried = cyberdeck_time_sync_stop(kLifecycleTimeoutMs);
            if (retried != ESP_OK)
                return ESP_ERR_INVALID_STATE;
        }
        return ESP_ERR_NO_MEM;
    }
    /* (d) Commit linearizado sob o mutex curto: phase/ready/request_for_status
     * (ultimo uso de ctx.wake, sem bloquear) e SO ENTAO start_done.  Assim um
     * stop nao libera ctx.wake entre o check e o ACK do start. */
    xSemaphoreTake(ctx.mutex, portMAX_DELAY);
    const bool stop_intent =
        ctx.generation.load(std::memory_order_acquire) != generation || ctx.phase.load(std::memory_order_acquire) == 3;
    if (stop_intent) {
        /* O stop venceu a corrida e e o dono exclusivo do cleanup: este start
         * NAO libera nem junta nada.  Fora do mutex, garante apenas a remocao
         * bounded do callback que ele proprio registrou (idempotente se o stop
         * ja removeu) e publica o ACK de conclusao da fase. */
        xSemaphoreGive(ctx.mutex);
        (void)wifi_mgr_remove_state_callback_bounded(wifi_callback, nullptr, kLifecycleTimeoutMs);
        (void)xSemaphoreGive(ctx.start_done);
        return ESP_ERR_INVALID_STATE;
    }
    ctx.phase.store(2, std::memory_order_release);
    ctx.ready.store(ctx.boot_completed.load(std::memory_order_acquire), std::memory_order_release);
    if (ctx.ready.load(std::memory_order_acquire)) {
        wifi_status_t status{};
        if (wifi_mgr_get_status(&status) == ESP_OK)
            request_for_status(status);
    }
    (void)xSemaphoreGive(ctx.start_done);
    xSemaphoreGive(ctx.mutex);
    return ESP_OK;
}

extern "C" esp_err_t cyberdeck_time_sync_stop(uint32_t timeout_ms) {
    context &ctx = state();
    /* `started` (acquire) e publicado depois da init: sem start valido nao ha
     * handles para ler e o stop e um no-op idempotente. */
    if (!ctx.started.load(std::memory_order_acquire))
        return ESP_OK;
    if (ctx.mutex == nullptr || ctx.start_done == nullptr)
        return ESP_ERR_INVALID_STATE;
    const TickType_t started_at = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(ctx.mutex, budget) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    uint8_t phase = ctx.phase.load(std::memory_order_acquire);
    if (phase == 0) {
        ctx.stopping.store(false, std::memory_order_release);
        xSemaphoreGive(ctx.mutex);
        return ESP_OK;
    }
    if (phase == 1) {
        /* Start provisionando: espera o ACK bounded sem segurar o mutex; o
         * start que falha faz o proprio rollback local. */
        xSemaphoreGive(ctx.mutex);
        TickType_t elapsed = xTaskGetTickCount() - started_at;
        const TickType_t left = budget == 0 || elapsed >= budget ? 0 : budget - elapsed;
        if (xSemaphoreTake(ctx.start_done, left) != pdTRUE)
            return ESP_ERR_TIMEOUT;
        if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(kLifecycleTimeoutMs)) != pdTRUE)
            return ESP_ERR_TIMEOUT;
        phase = ctx.phase.load(std::memory_order_acquire);
        if (phase == 0) {
            ctx.stopping.store(false, std::memory_order_release);
            xSemaphoreGive(ctx.mutex);
            return ESP_OK;
        }
        if (phase == 1) {
            xSemaphoreGive(ctx.mutex);
            return ESP_ERR_TIMEOUT; /* start ainda provisionando: retem tudo */
        }
    }
    if (phase == 3) {
        /* (c) Fase stopping apos timeout de um stop anterior: RETRY bounded
         * permitido quando nao ha dono ativo, reusando o join em ctx.quiesced
         * do caminho normal.  Dois stops simultaneos nunca entram juntos. */
        if (ctx.cleanup_owner.load(std::memory_order_acquire) || ctx.quiesced == nullptr) {
            xSemaphoreGive(ctx.mutex);
            return ESP_ERR_INVALID_STATE;
        }
    }
    if (phase != 2) {
        if (phase != 3) {
            xSemaphoreGive(ctx.mutex);
            return ESP_ERR_INVALID_STATE;
        }
    }
    bool expected_owner = false;
    if (!ctx.cleanup_owner.compare_exchange_strong(expected_owner, true, std::memory_order_acq_rel)) {
        xSemaphoreGive(ctx.mutex);
        return ESP_ERR_INVALID_STATE; /* outro stop ja e o dono exclusivo do cleanup */
    }
    /* Intencao de stop publicada sob o mutex; start nunca mais retorna OK. */
    const uint64_t generation = ctx.generation.load(std::memory_order_acquire);
    ctx.phase.store(3, std::memory_order_release);
    ctx.stopping.store(true, std::memory_order_release);
    xSemaphoreGive(ctx.mutex);

    const auto release_owner = [&ctx]() {
        xSemaphoreTake(ctx.mutex, portMAX_DELAY);
        ctx.cleanup_owner.store(false, std::memory_order_release);
        xSemaphoreGive(ctx.mutex);
    };

    const esp_err_t removed = wifi_mgr_remove_state_callback_bounded(wifi_callback, nullptr, timeout_ms);
    if (!remove_acked(removed)) {
        release_owner();
        return removed; /* timeout/reentrante: retem callback/contexto/task/wake */
    }
    /* OK ou NOT_FOUND (listener ja ausente, ex.: add nunca ocorreu ou um ACK
     * anterior ja removeu): segue para o join/release como sucesso idempotente. */
    ctx.ready.store(false, std::memory_order_release);
    ctx.stop.store(true, std::memory_order_release);
    if (ctx.wake != nullptr)
        (void)xSemaphoreGive(ctx.wake);
    TickType_t elapsed = xTaskGetTickCount() - started_at;
    const TickType_t remaining = budget == 0 || elapsed >= budget ? 0 : budget - elapsed;
    if (ctx.quiesced == nullptr || xSemaphoreTake(ctx.quiesced, remaining) != pdTRUE) {
        release_owner();
        return ESP_ERR_TIMEOUT; /* task/wake retidos; um novo stop faz o retry */
    }
    xSemaphoreTake(ctx.mutex, portMAX_DELAY);
    bool released = false;
    if (ctx.generation.load(std::memory_order_acquire) == generation) {
        ctx.task = nullptr;
        if (ctx.wake != nullptr)
            vSemaphoreDelete(ctx.wake);
        if (ctx.quiesced != nullptr)
            vSemaphoreDelete(ctx.quiesced);
        ctx.wake = nullptr;
        ctx.quiesced = nullptr;
        ctx.requested.store(false, std::memory_order_release);
        ctx.requested_token.store(kNoConnectionToken, std::memory_order_release);
        ctx.completed_token.store(kNoConnectionToken, std::memory_order_release);
        ctx.started.store(false, std::memory_order_release);
        ctx.stopping.store(false, std::memory_order_release);
        ctx.phase.store(0, std::memory_order_release);
        released = true;
    }
    ctx.cleanup_owner.store(false, std::memory_order_release);
    xSemaphoreGive(ctx.mutex);
    /* Sucesso so quando o estado voltou a `stopped` sob o mutex. */
    return released ? ESP_OK : ESP_ERR_INVALID_STATE;
}

extern "C" void cyberdeck_time_sync_boot_ready(void) {
    context &ctx = state();
    ctx.boot_completed.store(true, std::memory_order_release);
    if (!ctx.started.load(std::memory_order_acquire) || ctx.stopping.load(std::memory_order_acquire) ||
        ctx.phase.load(std::memory_order_acquire) != 2)
        return;
    ctx.ready.store(true, std::memory_order_release);
    wifi_status_t status{};
    if (wifi_mgr_get_status(&status) == ESP_OK)
        request_for_status(status);
}
