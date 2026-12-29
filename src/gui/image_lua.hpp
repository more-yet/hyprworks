#pragma once

#include "images.hpp"
#include <lua.hpp>

namespace hyprworks::lua {

inline constexpr char image_type[] = "hyprworks.image";
void collect_images(lua_State* lua, const Images& images, std::size_t bytes);
int push_image_reference(lua_State* lua, const std::shared_ptr<Image>& image);
int push_new_image(lua_State* lua, const std::shared_ptr<Image>& image);

}
