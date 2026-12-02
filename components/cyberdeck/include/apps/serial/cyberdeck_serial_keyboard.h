#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace cyberdeck_serial_keyboard {

/* Resultado de uma injecao serial (D1-08).  `fenced` cobre rejected_fenced,
 * denied_fenced e cancelled (nunca sucesso falso); `timeout` nunca reenvia e
 * mantem o token retido para o reaper; `unavailable` e falha fechada de
 * capacidade/backlog. */
enum class status : std::uint8_t { delivered, fenced, invalid, timeout, unavailable };

/* Resultado tipado da submissao: `unavailable` NAO e fence (mapeia para
 * `internal` no bridge); `fenced` cobre apenas rejected_fenced. */
enum class submit_result : std::uint8_t { queued, rejected_fenced, rejected_invalid, unavailable };

/* Resultado de espera por token, como o dispatcher devolve (D1). */
enum class delivery : std::uint8_t { delivered, cancelled, denied_fenced, timeout, invalid };

/* Porta injetavel: o bridge ESP fornece o dispatcher real; os testes usam um
 * fake deterministico.  `submit` devolve false para rejected_fenced/invalid/
 * unavailable (sem token); `wait` nao bloqueia alem do deadline; `release` so
 * libera resultado final (pendente devolve false). */
struct gateway {
    void *context = nullptr;
    submit_result (*submit)(void *context, const char *text, std::size_t length, std::uint8_t modifier,
                            std::uint32_t special_key, std::uint32_t *token) = nullptr;
    delivery (*wait)(void *context, std::uint32_t token, std::uint32_t timeout_ms) = nullptr;
    bool (*release)(void *context, std::uint32_t token) = nullptr;
    void (*delay)(void *context, std::uint32_t ms) = nullptr;
};

/* Sessao de injecao do bridge serial.  Cada submissao usa token/resultado por
 * evento, espera com deadline e libera o token em TODO terminal.  No timeout o
 * token fica retido (nunca liberado pendente) e um reaper bounded tenta liberar
 * resultados ja concluidos na proxima submissao, sem bloquear; com o backlog
 * cheio a sessao falha fechada (`unavailable`) em vez de vazar em silencio. */
class session {
  public:
    static constexpr std::size_t k_max_retained = 8;
    static constexpr std::size_t k_inject_delay_ms = 30;
    static constexpr std::uint32_t k_wait_ms = 2000;
    static constexpr std::size_t k_segment_bytes = 1024;
    static constexpr int k_clear_backspaces = 64;

    explicit session(const gateway &ops) noexcept;
    session(const session &) = delete;
    session &operator=(const session &) = delete;

    /* Texto cru (sem Enter), em segmentos que nao cortam UTF-8. */
    status type_segments(const std::string &text);
    /* Enter, Escape ou Backspace. */
    status press(std::uint32_t special_key);
    /* "clear" digitado no prompt + Enter (prefixo de backspaces bounded). */
    status clear_line();
    /* ui.type: linhas separadas por '\n' + Enter final. */
    status type_text(const std::string &text);

    std::size_t retained() const noexcept {
        return retained_count_;
    }

  private:
    status submit_and_wait(const char *text, std::size_t length, std::uint32_t special_key);
    bool reap_completed();
    void retain(std::uint32_t token);

    gateway ops_{};
    std::uint32_t retained_[k_max_retained]{};
    std::size_t retained_count_ = 0;
};

} // namespace cyberdeck_serial_keyboard
