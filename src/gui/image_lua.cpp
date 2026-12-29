#include "image_lua.hpp"
#include <cassert>

namespace hyprworks::lua {

void collect_images(lua_State* lua, const Images& images, std::size_t bytes) {
    if (bytes > Images::limit - images.bytes.load(std::memory_order_relaxed) && lua_gc(lua, LUA_GCISRUNNING) > 0)
        lua_gc(lua, LUA_GCCOLLECT);
}

int push_image_reference(lua_State* lua, const std::shared_ptr<Image>& image) {
    assert(image && image->ready() && image->surface);
    auto* storage = new (lua_newuserdatauv(lua, sizeof(std::shared_ptr<Image>), 0)) std::shared_ptr<Image>();
    luaL_setmetatable(lua, image_type);
    *storage = image;
    return 1;
}

int push_new_image(lua_State* lua, const std::shared_ptr<Image>& image) {
    if (lua_gc(lua, LUA_GCISRUNNING) > 0) lua_gc(lua, LUA_GCSTEP, image->bytes);
    return push_image_reference(lua, image);
}

}
