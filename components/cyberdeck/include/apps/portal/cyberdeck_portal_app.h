#pragma once

#include "apps/runtime/cyberdeck_app_runtime.h"

#include <atomic>

namespace cyberdeck_portal {

class application final : public cyberdeck_apps::application {
  public:
    using request_open_fn = bool (*)();

    const cyberdeck_apps::manifest &get_manifest() const override;
    bool start() override;
    bool stop() override;
    bool running() const override;
    cyberdeck_apps::result execute(std::string_view command, std::string_view args) override;

    void bind_open(request_open_fn request);
    void mark_closed();

  private:
    bool running_ = false;
    std::atomic<bool> opening_or_active_{false};
    request_open_fn request_open_ = nullptr;
};

application &global_application();

} // namespace cyberdeck_portal
