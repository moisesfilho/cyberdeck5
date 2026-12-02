#include "apps/control/cyberdeck_control_input.h"

#include <string>

namespace cyberdeck_control_input {

cyberdeck_serial_keyboard::status inject(cyberdeck_serial_keyboard::session &session, const char *text,
                                         std::size_t length, std::uint32_t special_key) {
    if (special_key != 0)
        return session.press(special_key);
    if (text == nullptr || length == 0)
        return cyberdeck_serial_keyboard::status::invalid;
    return session.type_segments(std::string(text, length));
}

} // namespace cyberdeck_control_input
