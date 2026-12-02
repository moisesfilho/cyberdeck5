#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

/*
 * Ponte manual USB Serial-JTAG NDJSON (REQ-002/003/005/006/007/008/009) e
 * fs.write seguro (REQ-001..REQ-011).
 *
 * Este header e PURO: nao inclui esp_err.h, FreeRTOS, LVGL ou qualquer
 * dependencia de hardware. A logica host-testavel vive em
 * cyberdeck_serial_bridge.cpp; o lado de dispositivo (task, driver
 * USB Serial-JTAG, hooks de UI/Wi-Fi) fica atras de `#ifdef ESP_PLATFORM`
 * e e iniciado por bridge_start(), chamado pela porta do system app Serial.
 *
 * Contrato NDJSON:
 *   - Entrada limitada a k_max_ndjson_line (4096) bytes por linha; linhas
 *     maiores sao rejeitadas com dispatch_error::too_large.
 *   - Toda resposta e UM objeto JSON de uma linha, SEM '\\n' interno e com o
 *     `rid` da requisicao ecoado.
 *   - Sucesso: {"rid":"...","ok":true,"result":<json>}
 *   - Erro:    {"rid":"...","ok":false,"error":"<detalle>","error_code":"<enum>"}
 *   - fs.write: {"rid","type":"fs.write","path","data_b64","size"} com path
 *     confinado a /sdcard, Base64 estrito canonico de ate k_fs_write_max_bytes
 *     bytes decodificados (NUL-safe), commit seguro por temp unico e limitado
 *     no mesmo diretorio + rename e resposta {"size":<n>,"crc32":<ieee>}. O
 *     temp e criado com O_CREAT|O_EXCL em um numero limitado de tentativas;
 *     somente o nome efetivamente criado por esta invocacao pode ser removido
 *     em falha, nunca um candidato preexistente.
 *     No host POSIX, renameat pode substituir o destino atomicamente; no
 *     ESP/FATFS, um destino existente e rejeitado (io_error) porque o VFS nao
 *     garante replace atomico, e rename nunca e seguido por unlink do destino.
 *   - control.key: devolve a chave HMAC dedicada do canal HTTP de comandos
 *     (rotas /control/...), provisionada no NVS e gerada no primeiro boot. E
 *     exclusivo da ponte USB: nunca e exposta pela LAN, pelo terminal, pelo log
 *     ou pela captura de tela. A bridge nao envia comandos ao canal HTTP; ela
 *     apenas entrega a chave para o provisionamento local do cliente.
 */

/*
 * Protecao de tela: quando `screen_off_is_active()` e verdadeiro, a UI ativa
 * do firmware e a sobreposicao preta da protecao (s_off_screen), e nao a
 * arvore de widgets da sessao. Operar as cegas ali alcanca widgets escondidos
 * (um `ui.click` alterava o estado de um app com a tela apagada) e os dumps
 * reportam um estado que nao corresponde ao que o usuario ve.
 *
 * Comandos que LEEM ou OPERAM a arvore/framebuffer ativos sao recusados com
 * `dispatch_error::screen_off` e a mensagem k_screen_off_detail enquanto a
 * tela estiver apagada:
 *   - ui.click, ui.tap  : hit-test + LV_EVENT_CLICKED em widget escondido.
 *   - ui.type, ui.clear : injetam teclado; o guard de wake da UI consumiria a
 *                         primeira tecla para religar a tela e a injecao se
 *                         perderia silenciosamente.
 *   - ui.dump           : a arvore consultada nao e a tela visivel.
 *   - ui.escape         : Escape nao deve atingir a app oculta.
 *   - term.dump         : snapshot textual da tela ativa.
 *   - screen.shot       : captura o framebuffer (tela preta) e substitui a
 *                         sessao de dump ativa.
 *   - screen.dump       : stream do framebuffer (tela preta).
 *
 * Continuam disponiveis com a tela apagada (nao tocam a arvore ativa):
 * ping, sys.info, sys.safe_mode.clear, ui.echo, wifi.status, wifi.scan,
 * events.read e fs.write, alem dos dois comandos de saida da protecao: *   - screen.status -> {"ok":true,"off":<bool>}
 * (`screen_off_is_active()`)
 *   - screen.wake   -> {"ok":true,"woke":<bool>} (`screen_off_turn_on()` so
 *     quando a tela estava apagada; `woke` indica que houve religamento)
 * Ambos leem `screen_off_is_active()` e, no wake, executam
 * `screen_off_turn_on()` (troca de tela ativa) SOB `bsp_display_lock`, porque
 * esse estado pertence a task do LVGL (o timer de inatividade le s_active ali);
 * a resposta e composta apos o unlock e, se o lock expirar, a recusa e
 * `dispatch_error::internal` com "display busy".
 * Os comandos que MUDAM a protecao (`screen on|off|timeout`) continuam
 * exclusivos do shell, via `ui.type`; a ponte nao tem side channel para eles.
 */
namespace cyberdeck_music {
struct diagnostics_snapshot;
struct trace_page;
struct snapshot;
struct scan_measurements;
} // namespace cyberdeck_music
namespace cyberdeck_serial {

/* Limites do protocolo (contrato fixado pelos testes host). */
constexpr std::size_t k_max_ndjson_line = 4096;
constexpr std::size_t k_max_rid_len = 64;
constexpr std::size_t k_screen_chunk_bytes = 1024;
/* Limite de BYTES decodificados por fs.write (REQ-001..REQ-011). */
constexpr std::size_t k_fs_write_max_bytes = 2048;

/* Erros tipados de dispatch. `internal` e aditivo (falha de hardware/UI no
 * dispositivo) e nao fazia parte da enum original; `invalid_path`,
 * `invalid_payload` e `io_error` tambem sao aditivos, criados para os
 * erros tipados de fs.write; `screen_off` (aditivo, sempre no fim) recusa os
 * comandos de UI enquanto a protecao de tela esta ativa; os testes preservam
 * os codigos originais. */
enum class dispatch_error {
    none = 0,
    too_large,
    invalid_json,
    missing_rid,
    missing_type,
    unknown_type,
    invalid_utf8,
    internal,
    invalid_path,
    invalid_payload,
    io_error,
    screen_off,
    player_not_running,
    /* D1-08: injecao de teclado negada/cancelada pelo fence de input. */
    fenced,
};

struct request {
    std::string rid;
    std::string type;
    /* Objeto JSON original (recortado), preservado para extracao de
     * argumentos pelo dispatch (text, x, y, target, symbol...). */
    std::string payload_raw;
};

struct response {
    std::string rid;
    bool ok = false;
    std::string result_json;
    dispatch_error err = dispatch_error::none;
    std::string err_detail;
};

struct dispatch_result {
    bool ok = false;
    std::string envelope_json;
    dispatch_error err = dispatch_error::none;
    std::string rid;
    std::string type;
};

/* Parseia UMA linha NDJSON em uma requisicao. Retorna false preenchendo
 * `err`; `out.rid`/`out.type` podem ja ter sido preenchidos quando o falha
 * ocorre depois deles (ex.: unknown_type), permitindo ecoar o rid no erro. */
bool parse_ndjson_line(const char *data, std::size_t len, request &out, dispatch_error &err);

/* Monta o envelope de uma linha (sucesso ou erro) sem '\\n'. */
std::string build_envelope(const response &r);
std::string build_error_envelope(const std::string &rid, dispatch_error err, const std::string &detail);

/* Parseia + despacha UMA linha. Nunca aloca acima de k_max_ndjson_line para
 * a linha de entrada; o envelope de saida e limitado pelo resultado. */
dispatch_result dispatch_one(const char *line, std::size_t len);

/* ------------------------------------------------------------------ */
/* sys.info / wifi (REQ-008/REQ-009): JSON puro, sem hardware.         */
/* ------------------------------------------------------------------ */

struct SysInfo {
    std::string fw_version;
    std::string idf_version;
    std::string chip;
    int free_heap = 0;
    std::string uptime;
    bool safe_mode = false;
    std::uint32_t interrupted_boots = 0;
    bool recovery_persisted = false;
    std::uint32_t internal_free = 0;
    std::uint32_t internal_largest = 0;
    std::uint32_t dma_free = 0;
    std::uint32_t dma_largest = 0;
    std::uint32_t psram_free = 0;
    std::uint32_t internal_min_free = 0;
    std::uint32_t dma_min_free = 0;
    std::uint32_t psram_min_free = 0;
    std::uint32_t serial_stack_high_water_bytes = 0;
};

struct WifiNet {
    std::string ssid;
    int rssi = 0;
    bool open = false;
};

std::string sys_info_to_json(const SysInfo &info);
bool sys_info_from_json(const std::string &json, SysInfo &out);
std::string wifi_scan_to_json(const std::vector<WifiNet> &nets);
std::string handle_sys_info(const std::string &rid);
std::string handle_wifi_scan(const std::string &rid, const std::vector<WifiNet> &nets);
std::string music_diagnostics_to_json(const cyberdeck_music::diagnostics_snapshot &stats);
std::string music_trace_to_json(const cyberdeck_music::trace_page &page);
std::string music_status_to_json(const cyberdeck_music::snapshot &status, bool queue_scanning);
std::string music_scan_to_json(const cyberdeck_music::scan_measurements &metrics);
#ifndef ESP_PLATFORM
using music_diagnostics_provider = bool (*)(void *, cyberdeck_music::diagnostics_snapshot &);
using music_trace_provider = bool (*)(void *, std::uint32_t, std::uint32_t, cyberdeck_music::trace_page &);
using music_status_provider = bool (*)(void *, cyberdeck_music::snapshot &, bool &);
using music_scan_provider = bool (*)(void *, cyberdeck_music::scan_measurements &);
void set_music_diagnostics_provider_for_test(music_diagnostics_provider provider, void *context);
void set_music_trace_provider_for_test(music_trace_provider provider, void *context);
void set_music_status_provider_for_test(music_status_provider provider, void *context);
void set_music_scan_provider_for_test(music_scan_provider provider, void *context);
#endif

/* ------------------------------------------------------------------ */
/* Guarda da protecao de tela (screen.status / screen.wake)            */
/* ------------------------------------------------------------------ */

/* Mensagem unica de recusa: identifica a causa e o caminho de saida. */
constexpr char k_screen_off_detail[] = "tela apagada: use screen.wake antes";

/* Tipo de requisicao que exige a tela ativa (lista fechada documentada no
 * comentario acima do namespace). Puro: o estado da protecao entra por
 * parametro no chamador (`screen_off_is_active()`). */
bool ui_command_needs_screen_on(const std::string &type);

/* Resultado de `screen.status` para o estado informado. */
std::string screen_status_result(bool off);

/* `screen.wake` so religa quando a tela estava apagada; separar a decisao do
 * efeito mantem o handler testavel sem hardware. */
bool screen_wake_should_turn_on(bool off);

/* Resultado de `screen.wake`; `woke` = a tela estava apagada e foi religada. */
std::string screen_wake_result(bool woke);

/* ------------------------------------------------------------------ */
/* screen.dump: BMP 24-bit em chunks com CRC IEEE (REQ-006/REQ-007).  */
/* ------------------------------------------------------------------ */

/* CRC32 IEEE (polinomio 0xEDB88320). crc32(nullptr, 0) == 0. */
std::uint32_t crc32(const std::uint8_t *data, std::size_t len);

/* Paridade exata com screenshot_bmp_calc_size() (reimplementado aqui para o
 * bridge nao depender de um objeto a mais no link dos testes host). */
std::size_t screen_bmp_size(int width, int height);

/* Faixa de linhas [start, end) de um chunk de altura, em passos de
 * k_screen_chunk_bytes/4 linhas (256). API auxiliar: o chunking do dump e
 * por BYTES do BMP, nao por linha. */
bool screen_chunk_bounds(int height, std::uint32_t chunk_index, std::uint32_t *out_start, std::uint32_t *out_end);

/* Prepara a sessao de dump: valida dimensoes/pixel_count, monta o BMP
 * bottom-up conforme biHeight positivo e publica total/crc/chunks.
 * Uma falha NAO destrói a sessao ativa anterior. */
bool screen_dump_init(const char *rid, int width, int height, const std::uint16_t *rgb565, std::size_t pixel_count,
                      std::size_t *out_total_bmp_bytes, std::uint32_t *out_total_crc, std::uint32_t *out_total_chunks);
bool screen_dump_init_strided(const char *rid, int width, int height, const std::uint16_t *rgb565,
                              std::size_t source_stride_bytes, std::size_t source_bytes,
                              std::size_t *out_total_bmp_bytes, std::uint32_t *out_total_crc,
                              std::uint32_t *out_total_chunks);
inline bool screen_dump_init(const std::string &rid, int width, int height, const std::uint16_t *rgb565,
                             std::size_t pixel_count, std::size_t *out_total_bmp_bytes, std::uint32_t *out_total_crc,
                             std::uint32_t *out_total_chunks) {
    return screen_dump_init(rid.c_str(), width, height, rgb565, pixel_count, out_total_bmp_bytes, out_total_crc,
                            out_total_chunks);
}

/* Devolve o slice [idx*1024, ...) da sessao ativa. rid deve casar; indice
 * fora do intervalo rejeita. Ordem de leitura livre (deterministica). */
bool screen_dump_get_chunk(const char *rid, std::uint32_t chunk_index, std::vector<std::uint8_t> &out_bytes,
                           std::uint32_t &out_crc, bool &out_is_last);
inline bool screen_dump_get_chunk(const std::string &rid, std::uint32_t chunk_index,
                                  std::vector<std::uint8_t> &out_bytes, std::uint32_t &out_crc, bool &out_is_last) {
    return screen_dump_get_chunk(rid.c_str(), chunk_index, out_bytes, out_crc, out_is_last);
}

/* ------------------------------------------------------------------ */
/* Feeder tolerante a logs/leitura fragmentada (REQ-007/REQ-008).      */
/* ------------------------------------------------------------------ */

/* Monta linhas a partir de bytes arbitrarios (leituras cortadas em qualquer
 * ponto). Linhas vazias sao entregues; o consumidor filtra. `\r` final e
 * removido (CRLF/LF produzem a mesma linha). NUL nao trunca. Linha que
 * exceder k_max_ndjson_line e descartada ate o proximo `\n`. */
class LineAssembler {
  public:
    void feed(const char *data, std::size_t len);
    bool next_line(std::string &out);
    void reset();

  private:
    std::string m_buf;
    std::deque<std::string> m_lines;
    bool m_discarding = false;
};

/* Linha (recortada) que NAO comeca com '{': log/console, nao-JSON. */
bool is_log_line(const std::string &line);
/* Extrai a linha se ela for um envelope NDJSON (objeto com "rid" e "ok"). */
bool extract_envelope(const std::string &line, std::string &envelope);

/* ------------------------------------------------------------------ */
/* Lado de dispositivo (somente ESP-IDF; ausente no build host).       */
/* ------------------------------------------------------------------ */

#ifdef ESP_PLATFORM
/* Cria o mutex de frames (compartilhado com o writer de log), instala o
 * driver USB Serial-JTAG e inicia a task da ponte. Retorno false em falha. */
bool bridge_start(void);
bool bridge_stop(std::uint32_t timeout_ms);
/* D2b-1: shutdown sticky (poweroff); nao reabre admissao de clique. */
bool bridge_quiesce_for_shutdown(std::uint32_t timeout_ms);
#endif

} // namespace cyberdeck_serial
