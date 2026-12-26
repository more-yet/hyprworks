#pragma once

#include "operation.hpp"
#include <memory>

namespace hyprworks {

class Setting {
public:
    Setting(const std::string& schema, const std::string& key, GMainContext* watch_context = nullptr);
    ~Setting();
    Setting(const Setting&) = delete;
    Field read() const;
    void write(const Field& value);
    void reset();
    bool changed = false;

private:
    std::unique_ptr<GSettingsSchemaKey, decltype(&g_settings_schema_key_unref)> key_{nullptr, g_settings_schema_key_unref};
    std::unique_ptr<GSettings, decltype(&g_object_unref)> settings_{nullptr, g_object_unref};
    gulong handler_ = 0;
};

void get_setting(Operation& job, const std::string& schema, const std::string& key);
void set_setting(Operation& job, const std::string& schema, const std::string& key, const Field& value);
void reset_setting(Operation& job, const std::string& schema, const std::string& key);

}
