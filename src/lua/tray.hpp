#pragma once

#include "action_observer.hpp"
#include <vector>
#include <hyprworks/dbusmenu.hpp>

namespace hyprworks::lua {

struct MenuBinding : ActionObserver<dbusmenu::MenuConnection> {
    static constexpr std::size_t limit = 32;
    int on_activation = LUA_NOREF;
    std::vector<dbusmenu::Activation> activations;

    bool pending() const {
        return ActionObserver::pending() || (on_activation >= 0 && !activations.empty());
    }
    void retain(dbusmenu::Update update) {
        activations.append_range(update.activations);
        ActionObserver::retain(std::move(update));
    }
};

}
