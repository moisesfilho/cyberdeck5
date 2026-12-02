#include "apps/portal/cyberdeck_portal_app.h"

namespace cyberdeck_portal {
namespace {

constexpr cyberdeck_apps::manifest k_manifest{
    "cyberdeck.portal",
    "SD card portal",
    "1.0.0",
    "Exclusive SD card access from the local network",
    "",
    {"cyberdeck.wifi"},
    1,
    {"display", "input", "storage", "network"},
    4,
    5000,
    "1",
    cyberdeck_apps::app_type::service,
    {},
    0,
    8192,
    4,
    {"portal"},
    1,
    false,
    {{{"portal", "Open the exclusive SD card portal; close it on the Tab5\n"}}},
};

} // namespace

const cyberdeck_apps::manifest &application::get_manifest() const {
    return k_manifest;
}

bool application::start() {
    if (running_)
        return true;
    const auto grant = app_grant();
    if (!grant.allows(cyberdeck_apps::resource::display) ||
        !grant.allows(cyberdeck_apps::resource::input) ||
        !grant.allows(cyberdeck_apps::resource::storage) ||
        !grant.allows(cyberdeck_apps::resource::network))
        return false;
    running_ = true;
    return true;
}

bool application::stop() {
    if (!running_)
        return true;
    // A portal with an active listener must be closed through its physical
    // lifecycle owner before the foreground can be released.
    if (opening_or_active_)
        return false;
    running_ = false;
    return true;
}

bool application::running() const {
    return running_;
}

cyberdeck_apps::result application::execute(std::string_view command, std::string_view args) {
    if (command != "portal" || args.find_first_not_of(" \t") != std::string_view::npos)
        return {cyberdeck_apps::result_status::rejected, "portal: usage: portal\n"};
    if (!running_ || request_open_ == nullptr || opening_or_active_.exchange(true))
        return {cyberdeck_apps::result_status::rejected, "portal: exclusive SD handoff unavailable\n"};
    if (!request_open_()) {
        opening_or_active_ = false;
        return {cyberdeck_apps::result_status::rejected, "portal: exclusive SD handoff unavailable\n"};
    }
    return {cyberdeck_apps::result_status::handled, "portal: preparing exclusive SD access\n"};
}

void application::bind_open(request_open_fn request) {
    request_open_ = request;
}

void application::mark_closed() {
    opening_or_active_ = false;
}

application &global_application() {
    static application instance;
    return instance;
}

} // namespace cyberdeck_portal
