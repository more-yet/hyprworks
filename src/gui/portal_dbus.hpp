#pragma once

#include <hyprworks/dbus.hpp>
#include <stdexcept>
#include <utility>

namespace hyprworks::lua::portal_dbus {

using dbus::Body;
using dbus::Value;
using Clock = dbus::Clock;

inline constexpr char path[] = "/org/freedesktop/portal/desktop";
inline constexpr char request_interface[] = "org.freedesktop.impl.portal.Request";
inline constexpr char clipboard[] = "org.freedesktop.impl.portal.Clipboard";
inline constexpr char app_chooser[] = "org.freedesktop.impl.portal.AppChooser";
inline constexpr char access_dialog[] = "org.freedesktop.impl.portal.Access";
inline constexpr char file_chooser[] = "org.freedesktop.impl.portal.FileChooser";
inline constexpr char account[] = "org.freedesktop.impl.portal.Account";
inline constexpr char launcher[] = "org.freedesktop.impl.portal.DynamicLauncher";
inline constexpr char background[] = "org.freedesktop.impl.portal.Background";
inline constexpr char wallpaper[] = "org.freedesktop.impl.portal.Wallpaper";
inline constexpr char usb[] = "org.freedesktop.impl.portal.Usb";
inline constexpr char printing[] = "org.freedesktop.impl.portal.Print";
inline constexpr char screenshot[] = "org.freedesktop.impl.portal.Screenshot";

inline Value number(std::uint64_t value, const char* signature = "u") { return {signature, value}; }
inline Value text(std::string value, const char* signature = "s") { return {signature, std::move(value)}; }
inline const Body& items(const Value& value) { return std::get<Body>(value.data); }
inline const std::string& string(const Value& value) { return std::get<std::string>(value.data); }
inline std::uint64_t integer(const Value& value) { return std::get<std::uint64_t>(value.data); }

inline void add_field(Body& fields, std::string key, Value value) {
    fields.push_back({"{sv}", Body{text(std::move(key)), {"v", Body{std::move(value)}}}});
}

inline Value dictionary(std::initializer_list<std::pair<std::string, Value>> fields) {
    Body entries;
    entries.reserve(fields.size());
    for (const auto& [key, value] : fields) add_field(entries, key, value);
    return {"a{sv}", std::move(entries)};
}

inline const Value* lookup_option(const Value& options, std::string_view name) {
    for (const auto& entry : items(options)) {
        const auto& pair = items(entry);
        if (string(pair[0]) == name) return &items(pair[1]).front();
    }
    return nullptr;
}

inline const Value* option(const Value& options, std::string_view name, std::string_view signature) {
    const auto* value = lookup_option(options, name);
    return value && value->signature == signature ? value : nullptr;
}

template<class T>
T require(std::expected<T, std::string> result) {
    if (!result) throw std::runtime_error(result.error());
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

const std::string& dialog_text(const Value& value, std::size_t& bytes, std::size_t limit = 16384);
std::string dialog_option(const Value& options, std::string_view name, std::size_t& bytes);

}
