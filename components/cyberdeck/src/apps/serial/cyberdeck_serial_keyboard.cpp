#include "apps/serial/cyberdeck_serial_keyboard.h"

#include <algorithm>
#include <vector>

namespace cyberdeck_serial_keyboard {

session::session(const gateway &ops) noexcept : ops_(ops) {}

bool session::reap_completed() {
    if (ops_.release == nullptr)
        return retained_count_ == 0;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < retained_count_; ++i) {
        /* Release so tem efeito depois do resultado final; pendente fica retido. */
        if (!ops_.release(ops_.context, retained_[i]))
            retained_[kept++] = retained_[i];
    }
    retained_count_ = kept;
    return retained_count_ < k_max_retained;
}

void session::retain(std::uint32_t token) {
    if (retained_count_ < k_max_retained)
        retained_[retained_count_++] = token;
}

status session::submit_and_wait(const char *text, std::size_t length, std::uint32_t special_key) {
    /* Antes de alocar/enfileirar: reaper bounded e fail-closed quando o
     * backlog de tokens pendentes (timeouts anteriores) esta cheio. */
    if (!reap_completed())
        return status::unavailable;
    if (ops_.submit == nullptr || ops_.wait == nullptr)
        return status::unavailable;
    std::uint32_t token = 0;
    switch (ops_.submit(ops_.context, text, length, 0, special_key, &token)) {
    case submit_result::queued:
        break;
    case submit_result::rejected_fenced:
        return status::fenced; /* fence: nunca sucesso falso */
    case submit_result::rejected_invalid:
        return status::invalid;
    case submit_result::unavailable:
    default:
        return status::unavailable;
    }
    if (token == 0)
        return status::invalid;
    const delivery result = ops_.wait(ops_.context, token, static_cast<std::uint32_t>(k_wait_ms));
    switch (result) {
    case delivery::delivered:
        if (ops_.release != nullptr)
            (void)ops_.release(ops_.context, token);
        return status::delivered;
    case delivery::timeout:
        /* Nunca libera enquanto pendente; o reaper libera ao concluir. */
        retain(token);
        return status::timeout;
    case delivery::cancelled:
    case delivery::denied_fenced:
        if (ops_.release != nullptr)
            (void)ops_.release(ops_.context, token);
        return status::fenced;
    case delivery::invalid:
    default:
        return status::unavailable;
    }
}

status session::press(std::uint32_t special_key) {
    return submit_and_wait(nullptr, 0, special_key);
}

status session::type_segments(const std::string &text) {
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t n = std::min<std::size_t>(k_segment_bytes, text.size() - i);
        if (i + n < text.size()) {
            while (n > 1 && (static_cast<unsigned char>(text[i + n]) & 0xC0) == 0x80)
                --n;
        }
        const status result = submit_and_wait(text.data() + i, n, 0);
        if (result != status::delivered)
            return result; /* prefixo entregue permanece */
        i += n;
        if (ops_.delay != nullptr)
            ops_.delay(ops_.context, static_cast<std::uint32_t>(k_inject_delay_ms));
    }
    return status::delivered;
}

status session::clear_line() {
    for (int i = 0; i < k_clear_backspaces; ++i) {
        const status result = press(/*LV_KEY_BACKSPACE=*/8);
        if (result != status::delivered)
            return result;
        if (ops_.delay != nullptr)
            ops_.delay(ops_.context, static_cast<std::uint32_t>(k_inject_delay_ms));
    }
    const status typed = type_segments("clear");
    if (typed != status::delivered)
        return typed;
    const status enter = press(/*LV_KEY_ENTER=*/10);
    if (enter != status::delivered)
        return enter;
    if (ops_.delay != nullptr)
        ops_.delay(ops_.context, static_cast<std::uint32_t>(k_inject_delay_ms));
    return status::delivered;
}

status session::type_text(const std::string &text) {
    std::vector<std::string> lines;
    std::string current;
    for (char c : text) {
        if (c == '\n') {
            lines.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    lines.push_back(current);
    /* O '\n' final ja vira o Enter final: sem linha vazia/Enter extra. */
    if (lines.size() > 1 && lines.back().empty())
        lines.pop_back();
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const status typed = type_segments(lines[i]);
        if (typed != status::delivered)
            return typed;
        if (i + 1 < lines.size()) {
            const status enter = press(/*LV_KEY_ENTER=*/10);
            if (enter != status::delivered)
                return enter;
        }
    }
    return press(/*LV_KEY_ENTER=*/10);
}

} // namespace cyberdeck_serial_keyboard
