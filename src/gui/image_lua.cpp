#include "image_lua.hpp"
#include <cassert>

namespace hyprworks::lua {

int push_image(lua_State* lua, const std::shared_ptr<Image>& image) {
    assert(image && image->ready() && image->surface);
    auto* storage = new (lua_newuserdatauv(lua, sizeof(std::shared_ptr<Image>), 0)) std::shared_ptr<Image>();
    luaL_setmetatable(lua, image_type);
    *storage = image;
    return 1;
}

}
