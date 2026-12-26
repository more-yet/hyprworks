#include "gsettings.hpp"
#define G_SETTINGS_ENABLE_BACKEND
#include <gio/gsettingsbackend.h>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace hyprworks {
namespace {

using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
using Backend = std::unique_ptr<GSettingsBackend, decltype(&g_object_unref)>;

GType keyfile_backend() {
    static const auto type = []() -> GType {
        Backend backend(g_settings_backend_get_default(), g_object_unref);
        auto* point = g_io_extension_point_lookup(G_SETTINGS_BACKEND_EXTENSION_POINT_NAME);
        auto* keyfile = g_io_extension_point_get_extension_by_name(point, "keyfile");
        if (!keyfile || G_OBJECT_TYPE(backend.get()) != g_io_extension_get_type(keyfile)) return G_TYPE_INVALID;
        return G_OBJECT_TYPE(backend.get());
    }();
    return type;
}

std::unique_lock<std::mutex> lock_keyfile() {
    static std::mutex writes;
    std::unique_lock lock(writes, std::defer_lock);
    if (keyfile_backend()) lock.lock();
    return lock;
}

GVariant* encode(const Field& value, const GVariantType* type) {
    if (const auto* text = std::get_if<std::string>(&value)) {
        if (!g_utf8_validate(text->data(), static_cast<gssize>(text->size()), nullptr))
            throw std::runtime_error("invalid GSettings string");
        if (g_variant_type_equal(type, G_VARIANT_TYPE_STRING)) return g_variant_new_string(text->c_str());
    } else if (const auto* flag = std::get_if<bool>(&value)) {
        if (g_variant_type_equal(type, G_VARIANT_TYPE_BOOLEAN)) return g_variant_new_boolean(*flag);
    } else if (const auto* number = std::get_if<std::int64_t>(&value)) {
        if (g_variant_type_equal(type, G_VARIANT_TYPE_INT32) && std::in_range<gint32>(*number))
            return g_variant_new_int32(static_cast<gint32>(*number));
        if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT32) && std::in_range<guint32>(*number))
            return g_variant_new_uint32(static_cast<guint32>(*number));
        if (g_variant_type_equal(type, G_VARIANT_TYPE_DOUBLE)) return g_variant_new_double(static_cast<double>(*number));
    } else if (g_variant_type_equal(type, G_VARIANT_TYPE_DOUBLE) && std::isfinite(std::get<double>(value))) {
        return g_variant_new_double(std::get<double>(value));
    }
    throw std::runtime_error("value does not match GSettings key type");
}

}

Setting::Setting(const std::string& schema, const std::string& key, GMainContext* watch_context) {
    auto* source = g_settings_schema_source_get_default();
    std::unique_ptr<GSettingsSchema, decltype(&g_settings_schema_unref)> definition(
        source ? g_settings_schema_source_lookup(source, schema.c_str(), TRUE) : nullptr, g_settings_schema_unref);
    if (!definition) throw std::runtime_error("unknown GSettings schema: " + schema);
    if (!g_settings_schema_get_path(definition.get())) throw std::runtime_error("GSettings schema requires a path");
    if (key.starts_with('.') || key.contains('/') || !g_settings_schema_has_key(definition.get(), key.c_str()))
        throw std::runtime_error("unknown GSettings key: " + key);
    key_.reset(g_settings_schema_get_key(definition.get(), key.c_str()));
    if (!std::string_view("sbiud").contains(*g_variant_type_peek_string(g_settings_schema_key_get_value_type(key_.get()))))
        throw std::runtime_error("unsupported GSettings key type");
    const auto type = keyfile_backend();
    std::unique_ptr<GMainContextPusher, decltype(&g_main_context_pusher_free)> scope(
        watch_context ? g_main_context_pusher_new(watch_context) : nullptr, g_main_context_pusher_free);
    Backend backend(type ? G_SETTINGS_BACKEND(g_object_new(type, nullptr)) : nullptr, g_object_unref);
    settings_.reset(g_settings_new_full(definition.get(), backend.get(), nullptr));
    if (watch_context) {
        const auto signal = "changed::" + key;
        handler_ = g_signal_connect(settings_.get(), signal.c_str(), G_CALLBACK(+[](GSettings*, const char*, gpointer data) {
            static_cast<Setting*>(data)->changed = true;
        }), this);
        changed = true;
    }
}

Setting::~Setting() {
    if (handler_) g_signal_handler_disconnect(settings_.get(), handler_);
}

Field Setting::read() const {
    Variant value(g_settings_get_value(settings_.get(), g_settings_schema_key_get_name(key_.get())), g_variant_unref);
    switch (g_variant_classify(value.get())) {
    case G_VARIANT_CLASS_STRING: return std::string(g_variant_get_string(value.get(), nullptr));
    case G_VARIANT_CLASS_BOOLEAN: return g_variant_get_boolean(value.get()) != 0;
    case G_VARIANT_CLASS_INT32: return std::int64_t(g_variant_get_int32(value.get()));
    case G_VARIANT_CLASS_UINT32: return std::int64_t(g_variant_get_uint32(value.get()));
    case G_VARIANT_CLASS_DOUBLE: return g_variant_get_double(value.get());
    default: throw std::runtime_error("unsupported GSettings key type");
    }
}

void Setting::write(const Field& field) {
    const auto* name = g_settings_schema_key_get_name(key_.get());
    Variant value(g_variant_ref_sink(encode(field, g_settings_schema_key_get_value_type(key_.get()))), g_variant_unref);
    if (!g_settings_schema_key_range_check(key_.get(), value.get())) throw std::runtime_error("GSettings value outside schema range");
    if (!g_settings_set_value(settings_.get(), name, value.get())) throw std::runtime_error("GSettings key is not writable");
    g_settings_sync();
}

void Setting::reset() {
    const auto* name = g_settings_schema_key_get_name(key_.get());
    if (!g_settings_is_writable(settings_.get(), name)) throw std::runtime_error("GSettings key is not writable");
    g_settings_reset(settings_.get(), name);
    g_settings_sync();
}

void get_setting(Operation& job, const std::string& schema, const std::string& key) {
    job.send({{"kind", "setting"}, {"value", Setting(schema, key).read()}});
}

void set_setting(Operation& job, const std::string& schema, const std::string& key, const Field& value) {
    const auto lock = lock_keyfile();
    Setting setting(schema, key);
    job.check();
    setting.write(value);
}

void reset_setting(Operation& job, const std::string& schema, const std::string& key) {
    const auto lock = lock_keyfile();
    Setting setting(schema, key);
    job.check();
    setting.reset();
}

}
