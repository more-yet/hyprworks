#include "gui.hpp"
#include "portal.hpp"
#include "portal_dbus.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <fcntl.h>
#include <glib.h>
#include <map>
#include <pwd.h>
#include <thread>
#include <tuple>
#include <unistd.h>

namespace hyprworks::lua {
using namespace portal_dbus;

const std::string& portal_dbus::dialog_text(const Value& value, std::size_t& bytes, std::size_t limit) {
    const auto& result = string(value);
    if (result.size() > limit || result.size() > 65536 - bytes)
        throw std::runtime_error("portal dialog text exceeds its budget");
    if (value.signature != "ay" && (result.contains('\0') ||
        !g_utf8_validate(result.data(), static_cast<gssize>(result.size()), nullptr)))
        throw std::runtime_error("portal text must be valid UTF-8 without NUL");
    bytes += result.size();
    return result;
}

std::string portal_dbus::dialog_option(const Value& options, std::string_view name, std::size_t& bytes) {
    const auto* value = option(options, name, "s");
    return value ? dialog_text(*value, bytes) : std::string{};
}

namespace {
std::atomic<unsigned> account_jobs{0};

std::vector<std::string> application_choices(const Value& value) {
    const auto& values = items(value);
    if (values.size() > 256) throw std::runtime_error("portal application choice limit exceeded");
    std::vector<std::string> result;
    std::size_t bytes = 0;
    for (const auto& item : values) {
        const auto& id = dialog_text(item, bytes, 255);
        if (id.empty()) throw std::runtime_error("application ID is required");
        if (!std::ranges::contains(result, id)) result.push_back(id);
    }
    return result;
}

std::vector<PortalChoice> access_choices(const Value& value, std::size_t& bytes) {
    if (items(value).size() > 32) throw std::runtime_error("portal choice limit exceeded");
    std::vector<PortalChoice> result;
    std::size_t option_count = 0;
    for (const auto& entry : items(value)) {
        const auto& fields = items(entry);
        PortalChoice choice;
        choice.id = dialog_text(fields[0], bytes, 255);
        if (choice.id.empty()) throw std::runtime_error("choice ID is required");
        if (std::ranges::find(result, choice.id, &PortalChoice::id) != result.end()) continue;
        choice.label = dialog_text(fields[1], bytes);
        const auto& options = items(fields[2]);
        if (options.size() > 32) throw std::runtime_error("portal choice option limit exceeded");
        option_count += options.size();
        if (option_count > 512) throw std::runtime_error("portal choice options exceed 512 entries");
        for (const auto& item : options) {
            const auto& pair = items(item);
            const auto& id = dialog_text(pair[0], bytes, 255);
            if (id.empty()) throw std::runtime_error("choice option ID is required");
            if (std::ranges::find(choice.options, id, &PortalChoice::Option::id) == choice.options.end())
                choice.options.push_back({id, dialog_text(pair[1], bytes)});
        }
        choice.initial = dialog_text(fields[3], bytes, 255);
        if (!choice.accepts(choice.initial)) choice.initial.clear();
        result.push_back(std::move(choice));
    }
    return result;
}

std::string file_path(const Value& value, std::size_t& bytes, bool absolute) {
    auto path = dialog_text(value, bytes, 4096);
    if (path.empty() || path.back() != '\0') throw std::runtime_error("file path must be nul-terminated");
    path.pop_back();
    if (path.empty() || path.contains('\0') || (absolute && path.front() != '/') ||
        (!absolute && (path.contains('/') || path == "." || path == "..")))
        throw std::runtime_error("invalid file path");
    return path;
}

PortalFilter file_filter(const Value& value, std::size_t& bytes) {
    const auto& fields = items(value);
    PortalFilter filter;
    filter.name = dialog_text(fields[0], bytes, 255);
    if (items(fields[1]).empty() || items(fields[1]).size() > 64)
        throw std::runtime_error("file filter requires 1..64 rules");
    for (const auto& entry : items(fields[1])) {
        const auto& rule = items(entry);
        const auto type = integer(rule[0]);
        const auto& pattern = dialog_text(rule[1], bytes, 4096);
        if (type > 1 || pattern.empty()) throw std::runtime_error("invalid file filter rule");
        filter.rules.emplace_back(static_cast<std::uint32_t>(type), pattern);
    }
    return filter;
}

auto local_filename(const Value& value, std::size_t& bytes) {
    const auto& uri = dialog_text(value, bytes);
    gchar* hostname = nullptr;
    auto* decoded = g_filename_from_uri(uri.c_str(), &hostname, nullptr);
    const bool local = !hostname || !*hostname || std::string_view(hostname) == "localhost";
    g_free(hostname);
    std::unique_ptr<gchar, decltype(&g_free)> filename(decoded, g_free);
    if (!local || !decoded || decoded[0] != '/' || uri.contains('?') || uri.contains('#'))
        throw std::runtime_error("select a local file URI");
    return filename;
}

std::string file_uri(const Value& value, std::size_t& bytes) {
    const auto filename = local_filename(value, bytes);
    std::unique_ptr<gchar, decltype(&g_free)> encoded(g_filename_to_uri(filename.get(), nullptr, nullptr), g_free);
    if (!encoded) throw std::runtime_error("cannot normalize file URI");
    return encoded.get();
}

Value serialized_icon(const Value& value, std::size_t& bytes) {
    const auto& icon = items(value).front();
    if (icon.signature != "(sv)") throw std::runtime_error("invalid serialized icon");
    const auto& fields = items(icon);
    const auto& type = string(fields[0]);
    const auto& content = items(fields[1]).front();
    if (type == "bytes" && content.signature == "ay") dialog_text(content, bytes, 32768);
    else if (type == "themed" && content.signature == "as") {
        if (items(content).empty() || items(content).size() > 32) throw std::runtime_error("invalid icon name count");
        for (const auto& name : items(content)) dialog_text(name, bytes, 255);
    } else throw std::runtime_error("unsupported serialized icon");
    return value;
}

void action_parameter(const Value& value, std::size_t& nodes, std::size_t& bytes) {
    if (++nodes > 16) throw std::runtime_error("notification target exceeds 16 values");
    if (std::holds_alternative<dbus::FileDescriptor>(value.data))
        throw std::runtime_error("notification targets cannot retain descriptors");
    if (const auto* text = std::get_if<std::string>(&value.data)) {
        if (text->size() > 4096 - bytes) throw std::runtime_error("notification target exceeds 4096 bytes");
        bytes += text->size();
    }
    if (const auto* children = std::get_if<Body>(&value.data))
        for (const auto& child : *children) action_parameter(child, nodes, bytes);
}

Value print_values(const Value& input, bool page) {
    Body values;
    std::size_t bytes = 0;
    if (page) {
        for (const auto* key : {"PPDName", "Name", "DisplayName", "Orientation"})
            if (const auto* value = option(input, key, "s")) add_field(values, key, text(dialog_text(*value, bytes, 255)));
        for (const auto* key : {"Width", "Height", "MarginTop", "MarginBottom", "MarginLeft", "MarginRight"}) {
            const auto* value = option(input, key, "d");
            if (!value) continue;
            const auto number = std::get<double>(value->data);
            if (!std::isfinite(number) || number < 0 || number > 10000) throw std::runtime_error("invalid page dimension");
            add_field(values, key, *value);
        }
    } else {
        for (const auto* key : {"printer", "n-copies", "orientation", "paper-format", "paper-width", "paper-height",
            "resolution", "resolution-x", "resolution-y", "use-color", "duplex", "collate", "reverse", "media-type",
            "dither", "scale", "print-pages", "page-ranges", "page-set", "finishings", "number-up", "number-up-layout",
            "output-bin", "printer-lpi", "output-basename", "output-file-format", "output-uri", "default-source", "quality"})
            if (const auto* value = option(input, key, "s")) add_field(values, key, text(dialog_text(*value, bytes, 4096)));
    }
    return {"a{sv}", std::move(values)};
}

std::uint32_t print_number(std::string_view value, std::uint32_t low, std::uint32_t high) {
    std::uint32_t number;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || number < low || number > high)
        throw std::runtime_error("print setting is outside its supported range");
    return number;
}

PrintJob::Options print_options(const PortalDialog& dialog, const Value& settings, const Value& page) {
    PrintJob::Options options;
    options.title = dialog.title; options.document = dialog.print->document;
    const auto get = [&](const char* key) {
        const auto* value = lookup_option(settings, key);
        return value ? string(*value) : std::string{};
    };
    options.printer = get("printer");
    const auto output = get("output-uri");
    if (!output.empty()) {
        std::size_t bytes = 0;
        options.destination = local_filename(text(output), bytes).get();
    } else if (std::ranges::find(dialog.print->printers, options.printer, &Printer::name) == dialog.print->printers.end())
        throw std::runtime_error("select an offered printer or an output file");
    const auto add = [&](std::string key, std::string value) {
        if (!value.empty()) options.values.emplace_back(std::move(key), std::move(value));
    };
    for (const auto& [key, target, low, high] : {
        std::tuple{"n-copies", "copies", 1U, 999U}, {"resolution", "printer-resolution", 1U, 9600U},
        {"number-up", "number-up", 1U, 64U}, {"scale", "scaling", 1U, 1000U}}) {
        const auto value = get(key);
        if (!value.empty()) add(target, std::to_string(print_number(value, low, high)) + (std::string_view(key) == "resolution" ? "dpi" : ""));
    }
    for (const auto& [key, target, yes, no] : {
        std::tuple{"use-color", "print-color-mode", "color", "monochrome"}, {"collate", "Collate", "True", "False"},
        {"reverse", "outputorder", "reverse", "normal"}}) {
        const auto value = get(key);
        if (value.empty()) continue;
        if (value != "true" && value != "false") throw std::runtime_error("invalid boolean print setting");
        add(target, value == "true" ? yes : no);
    }
    auto orientation = get("orientation");
    if (const auto* value = lookup_option(page, "Orientation")) orientation = string(*value);
    if (!orientation.empty()) {
        static const std::array names{"portrait", "landscape", "reverse-landscape", "reverse-portrait"};
        const auto found = std::ranges::find(names, orientation);
        if (found == names.end()) throw std::runtime_error("invalid print orientation");
        add("orientation-requested", std::to_string(3 + (found - names.begin())));
    }
    const auto duplex = get("duplex");
    if (!duplex.empty()) {
        if (duplex != "simplex" && duplex != "horizontal" && duplex != "vertical") throw std::runtime_error("invalid duplex mode");
        add("sides", duplex == "simplex" ? "one-sided" : duplex == "horizontal" ? "two-sided-short-edge" : "two-sided-long-edge");
    }
    const auto* width = lookup_option(page, "Width");
    const auto* height = lookup_option(page, "Height");
    if (width && height) {
        const auto w = std::get<double>(width->data), h = std::get<double>(height->data);
        if (w < 1 || h < 1) throw std::runtime_error("paper size must be positive");
        add("media", "Custom." + std::to_string(w) + "x" + std::to_string(h) + "mm");
    } else add("media", get("paper-format"));
    add("media-source", get("default-source"));
    const auto quality = get("quality");
    if (!quality.empty()) {
        if (quality != "normal" && quality != "high" && quality != "low" && quality != "draft")
            throw std::runtime_error("invalid print quality");
        add("print-quality", quality == "high" ? "5" : quality == "normal" ? "4" : "3");
    }
    if (get("resolution").empty() && !get("resolution-x").empty() && !get("resolution-y").empty())
        add("printer-resolution", std::to_string(print_number(get("resolution-x"), 1, 9600)) + "x" +
            std::to_string(print_number(get("resolution-y"), 1, 9600)) + "dpi");
    for (const auto* key : {"media-type", "page-set", "finishings", "number-up-layout", "output-bin"}) add(key, get(key));
    const auto selection = get("print-pages");
    if (!selection.empty() && selection != "all" && selection != "selection" && selection != "current" && selection != "ranges")
        throw std::runtime_error("invalid print page selection");
    if (selection == "ranges") {
        auto ranges = get("page-ranges");
        if (ranges.empty()) throw std::runtime_error("page ranges are required");
        std::string converted;
        std::string_view rest = ranges;
        unsigned count = 0;
        while (!rest.empty()) {
            if (++count > 64) throw std::runtime_error("print page range count exceeds 64");
            const auto separator = rest.find(',');
            const auto range = rest.substr(0, separator);
            const auto dash = range.find('-');
            const auto first = print_number(range.substr(0, dash), 0, 999999);
            const auto last = dash == std::string_view::npos ? first : print_number(range.substr(dash + 1), first, 999999);
            if (!converted.empty()) converted += ',';
            converted += std::to_string(first + 1);
            if (last != first) converted += '-' + std::to_string(last + 1);
            if (separator == std::string_view::npos) break;
            rest.remove_prefix(separator + 1);
            if (rest.empty()) throw std::runtime_error("invalid print page range");
        }
        add("page-ranges", std::move(converted));
    }
    return options;
}

}

PortalNotification::PortalNotification(const dbus::Event& event) {
    std::size_t bytes = 0;
    app = dialog_text(event.arguments[0], bytes, 255);
    id = dialog_text(event.arguments[1], bytes, 255);
    const auto& fields = event.arguments[2];
    title = dialog_option(fields, "title", bytes); body = dialog_option(fields, "body", bytes);
    priority = dialog_option(fields, "priority", bytes);
    if (priority.empty()) priority = "normal";
    if (priority != "low" && priority != "normal" && priority != "high" && priority != "urgent")
        throw std::runtime_error("invalid notification priority");
    if (const auto* value = option(fields, "icon", "v")) icon = serialized_icon(*value, bytes);
    const auto add = [&](const Value& fields, const char* action, const char* target, std::string label) {
        Action item;
        item.id = dialog_option(fields, action, bytes); item.label = std::move(label);
        if (item.id.empty()) return;
        if (const auto* value = option(fields, target, "v")) {
            std::size_t nodes = 0, target_bytes = 0;
            action_parameter(*value, nodes, target_bytes);
            if (target_bytes > 65536 - bytes) throw std::runtime_error("notification text budget exceeded");
            bytes += target_bytes; item.parameter.push_back(*value);
        }
        actions.push_back(std::move(item));
    };
    add(fields, "default-action", "default-action-target", {});
    if (const auto* buttons = option(fields, "buttons", "aa{sv}")) {
        if (items(*buttons).size() > 3) throw std::runtime_error("notification button limit reached");
        for (const auto& button : items(*buttons)) add(button, "action", "target", dialog_option(button, "label", bytes));
    }
}

Value PortalNotification::snapshot() const {
    Body buttons;
    for (std::size_t i = 0; i < actions.size(); ++i) buttons.push_back(dictionary({
        {"id", number(i + 1)}, {"label", text(actions[i].label)}, {"action", text(actions[i].id)}}));
    auto value = dictionary({{"id", number(token, "t")}, {"kind", text("notification")}, {"app_id", text(app)},
        {"notification_id", text(id)}, {"title", text(title)}, {"body", text(body)}, {"priority", text(priority)},
        {"actions", {"aa{sv}", std::move(buttons)}}});
    if (icon) add_field(std::get<Body>(value.data), "icon", *icon);
    return value;
}

bool PortalChoice::accepts(std::string_view value) const {
    if (options.empty()) return value == "true" || value == "false";
    return std::ranges::find(options, value, &Option::id) != options.end();
}

Value PortalFilter::value() const {
    Body entries;
    for (const auto& [type, pattern] : rules) entries.push_back({"(us)", Body{number(type), text(pattern)}});
    return {"(sa(us))", Body{text(name), {"a(us)", std::move(entries)}}};
}

PortalFiles::PortalFiles(const dbus::Event& event, std::size_t& bytes) {
    if (event.member == "SaveFile") mode = Mode::save;
    else if (event.member == "SaveFiles") mode = Mode::save_multiple;
    const auto& options = event.arguments.back();
    accept_label = dialog_option(options, "accept_label", bytes);
    if (mode == Mode::open) {
        if (const auto* value = option(options, "multiple", "b")) multiple = std::get<bool>(value->data);
        if (const auto* value = option(options, "directory", "b")) directory = std::get<bool>(value->data);
    }
    if (const auto* value = option(options, "current_folder", "ay")) current_folder = file_path(*value, bytes, true);
    if (mode == Mode::save) {
        current_name = dialog_option(options, "current_name", bytes);
        if (current_name.contains('/') || current_name == "." || current_name == "..")
            throw std::runtime_error("invalid suggested file name");
        if (const auto* value = option(options, "current_file", "ay")) current_file = file_path(*value, bytes, true);
    }
    if (mode == Mode::save_multiple) {
        const auto* value = option(options, "files", "aay");
        if (!value || items(*value).empty() || items(*value).size() > 256)
            throw std::runtime_error("SaveFiles requires 1..256 file names");
        for (const auto& entry : items(*value)) names.push_back(file_path(entry, bytes, false));
    } else {
        if (const auto* value = option(options, "filters", "a(sa(us))")) {
            if (items(*value).size() > 32) throw std::runtime_error("file filter limit exceeded");
            std::size_t rules = 0;
            for (const auto& entry : items(*value)) {
                auto filter = file_filter(entry, bytes);
                rules += filter.rules.size();
                if (rules > 128) throw std::runtime_error("file filters exceed 128 rules");
                filters.push_back(std::move(filter));
            }
        }
        if (const auto* value = option(options, "current_filter", "(sa(us))")) {
            auto filter = file_filter(*value, bytes);
            if (filters.empty() || std::ranges::contains(filters, filter))
                current_filter = std::move(filter);
        }
    }
}

void PortalFiles::snapshot(Body& fields) const {
    static const char* modes[] = {"open", "save", "save_multiple"};
    add_field(fields, "mode", text(modes[static_cast<unsigned>(mode)]));
    add_field(fields, "multiple", {"b", multiple});
    add_field(fields, "directory", {"b", directory});
    add_field(fields, "accept_label", text(accept_label));
    add_field(fields, "current_name", text(current_name));
    if (!current_folder.empty()) add_field(fields, "current_folder", text(current_folder + '\0', "ay"));
    if (!current_file.empty()) add_field(fields, "current_file", text(current_file + '\0', "ay"));
    Body offered;
    for (const auto& filter : filters) offered.push_back(filter.value());
    add_field(fields, "filters", {"a(sa(us))", std::move(offered)});
    if (current_filter) add_field(fields, "current_filter", current_filter->value());
    Body files;
    for (const auto& name : names) files.push_back(text(name + '\0', "ay"));
    add_field(fields, "files", {"aay", std::move(files)});
}

void PortalFiles::results(const Value& input, Body& fields) const {
    const auto* values = option(input, "uris", "as");
    const auto maximum = mode == Mode::save_multiple ? names.size() : (multiple ? 256U : 1U);
    if (!values || items(*values).empty() || items(*values).size() > maximum ||
        (mode == Mode::save_multiple && items(*values).size() != names.size()))
        throw std::runtime_error("invalid file selection count");
    Body uris;
    std::size_t bytes = 0;
    for (const auto& entry : items(*values)) {
        auto uri = file_uri(entry, bytes);
        uris.push_back(text(std::move(uri)));
    }
    add_field(fields, "uris", {"as", std::move(uris)});
    if (mode == Mode::open)
        if (const auto* value = option(input, "writable", "b")) add_field(fields, "writable", *value);
    if (const auto* value = option(input, "current_filter", "(sa(us))")) {
        auto filter = file_filter(*value, bytes);
        if (std::ranges::contains(filters, filter) || (current_filter && filter == *current_filter))
            add_field(fields, "current_filter", filter.value());
    }
}

PortalDialog::PortalDialog(const dbus::Event& event) : request(event.id) {
    const auto& args = event.arguments;
    std::size_t bytes = 0;
    if (event.interface == app_chooser) kind = Kind::application;
    else if (event.interface == file_chooser) kind = Kind::files;
    else if (event.interface == account) kind = Kind::account;
    else if (event.interface == launcher) kind = event.member == "RequestInstallToken" ? Kind::launcher_token : Kind::launcher;
    else if (event.interface == background) kind = Kind::background;
    else if (event.interface == wallpaper) kind = Kind::wallpaper;
    else if (event.interface == usb) kind = Kind::usb;
    else if (event.interface == printing) kind = Kind::print;
    else if (event.interface == screenshot) kind = event.member == "PickColor" ? Kind::color : Kind::screenshot;
    else if (event.interface == access_dialog) kind = Kind::access;
    else throw std::runtime_error("unsupported portal dialog");
    if (kind == Kind::launcher_token) {
        app = dialog_text(args[0], bytes, 255);
        return;
    }
    path = dialog_text(args[0], bytes, 1024);
    if (!path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid portal request identity");
    if (kind == Kind::background) {
        app = dialog_text(args[1], bytes, 255);
        title = dialog_text(args[2], bytes, 255);
        return;
    }
    app = dialog_text(args[kind == Kind::usb ? 2 : 1], bytes, 255);
    parent = dialog_text(args[kind == Kind::usb ? 1 : 2], bytes, 4096);
    const auto& options = args.back();
    if (const auto* value = option(options, "modal", "b")) modal = std::get<bool>(value->data);
    if (kind == Kind::wallpaper) {
        uri = file_uri(args[3], bytes);
        auto target = dialog_option(options, "set-on", bytes);
        if (target.empty()) target = "both";
        if (target != "background" && target != "lockscreen" && target != "both")
            throw std::runtime_error("invalid wallpaper target");
        const auto* preview = option(options, "show-preview", "b");
        details = dictionary({{"set-on", text(std::move(target))}, {"show-preview", {"b", preview && std::get<bool>(preview->data)}}});
    } else if (kind == Kind::usb) {
        if (items(args[3]).empty() || items(args[3]).size() > 64) throw std::runtime_error("expected 1..64 USB devices");
        Body devices;
        for (const auto& entry : items(args[3])) {
            const auto& fields = items(entry);
            const auto id = dialog_text(fields[0], bytes, 255);
            if (id.empty() || std::ranges::find(usb_devices, id, &UsbDevice::id) != usb_devices.end())
                throw std::runtime_error("invalid or duplicate USB device identity");
            const auto* writable = option(fields[2], "writable", "b");
            const bool write = writable && std::get<bool>(writable->data);
            usb_devices.push_back({id, write});
            devices.push_back({"(sa{sv}a{sv})", Body{text(id), fields[1], dictionary({{"writable", {"b", write}}})}});
        }
        details = dictionary({{"devices", {"a(sa{sv}a{sv})", std::move(devices)}}});
    } else if (kind == Kind::application) {
        applications = application_choices(args[3]);
        last_choice = dialog_option(options, "last_choice", bytes);
        content_type = dialog_option(options, "content_type", bytes);
        uri = dialog_option(options, "uri", bytes);
        filename = dialog_option(options, "filename", bytes);
        activation_token = dialog_option(options, "activation_token", bytes);
    } else if (kind == Kind::access) {
        title = dialog_text(args[3], bytes);
        subtitle = dialog_text(args[4], bytes);
        body = dialog_text(args[5], bytes);
        deny_label = dialog_option(options, "deny_label", bytes);
        grant_label = dialog_option(options, "grant_label", bytes);
        icon = dialog_option(options, "icon", bytes);
    } else if (kind == Kind::files) {
        title = dialog_text(args[3], bytes);
        files.emplace(event, bytes);
    } else if (kind == Kind::account) {
        body = dialog_option(options, "reason", bytes);
        details = dictionary({{"loading", {"b", true}}});
    } else if (kind == Kind::launcher) {
        title = dialog_text(args[3], bytes, 255);
        if (title.empty()) throw std::runtime_error("launcher requires a name");
        launcher_icon = serialized_icon(args[4], bytes);
        std::uint32_t type = 1;
        if (const auto* value = option(options, "launcher_type", "u")) type = static_cast<std::uint32_t>(integer(*value));
        if (type != 1 && type != 2) throw std::runtime_error("invalid launcher type");
        if (const auto* value = option(options, "editable_name", "b")) editable_name = std::get<bool>(value->data);
        auto target = dialog_option(options, "target", bytes);
        if (type == 2 && !(target.starts_with("https://") || target.starts_with("http://")))
            throw std::runtime_error("web launcher requires an HTTP or HTTPS target");
        details = dictionary({{"name", text(title)}, {"icon", launcher_icon}, {"launcher_type", number(type)},
            {"target", text(std::move(target))}, {"editable_name", {"b", editable_name}}, {"editable_icon", {"b", false}}});
    } else if (kind == Kind::print) {
        title = dialog_text(args[3], bytes, 255);
        print.emplace();
        auto& fields = std::get<Body>(details.data);
        for (const auto* key : {"has_current_page", "has_selected_pages"})
            if (const auto* value = option(options, key, "b")) add_field(fields, key, *value);
        if (const auto* value = option(options, "accept_label", "s"))
            add_field(fields, "accept_label", text(dialog_text(*value, bytes, 255)));
        if (const auto* formats = option(options, "supported_output_file_formats", "as")) {
            if (items(*formats).size() > 3 || !std::ranges::all_of(items(*formats), [](const auto& value) {
                return string(value) == "pdf" || string(value) == "ps" || string(value) == "svg";
            })) throw std::runtime_error("invalid print output format");
            add_field(fields, "supported_output_file_formats", *formats);
        }
        if (event.member == "PreparePrint") {
            print->settings = print_values(args[4], false); print->page = print_values(args[5], true);
        } else {
            print->document.emplace(std::get<dbus::FileDescriptor>(args[4].data));
        }
    } else if (kind == Kind::screenshot) {
        for (const auto* key : {"interactive", "permission_store_checked"})
            if (const auto* value = option(options, key, "b")) add_field(std::get<Body>(details.data), key, *value);
        if (const auto* target = option(options, "target", "u")) {
            if (integer(*target) != 1 && integer(*target) != 2 && integer(*target) != 4 && integer(*target) != 8)
                throw std::runtime_error("invalid screenshot target");
            add_field(std::get<Body>(details.data), "target", *target);
        }
    }
    if (kind == Kind::access || kind == Kind::files)
        if (const auto* value = option(options, "choices", "a(ssa(ss)s)")) choices = access_choices(*value, bytes);
}

Value PortalDialog::snapshot() const {
    auto options = dictionary({{"modal", {"b", modal}}});
    auto& fields = std::get<Body>(options.data);
    for (const auto& entry : items(details)) fields.push_back(entry);
    if (files) files->snapshot(fields);
    if (print) {
        add_field(fields, "settings", print->settings); add_field(fields, "page-setup", print->page);
        static const char* phases[] = {"loading", "choosing", "printing"};
        add_field(fields, "phase", text(phases[static_cast<unsigned>(print->phase)]));
        add_field(fields, "prepare", {"b", !print->document});
        Body printers;
        for (const auto& printer : print->printers) printers.push_back(dictionary({
            {"name", text(printer.name)}, {"description", text(printer.description)}, {"location", text(printer.location)},
            {"default", {"b", printer.default_printer}}}));
        add_field(fields, "printers", {"aa{sv}", std::move(printers)});
    }
    for (const auto& [name, value] : {std::pair{"last_choice", &last_choice}, {"content_type", &content_type},
        {"uri", &uri}, {"filename", &filename}, {"activation_token", &activation_token},
        {"deny_label", &deny_label}, {"grant_label", &grant_label}, {"icon", &icon}})
        if (!value->empty()) fields.push_back({"{sv}", Body{text(name), {"v", Body{text(*value)}}}});
    if (!choices.empty()) {
        Body offered;
        for (const auto& choice : choices) {
            Body entries;
            for (const auto& entry : choice.options) entries.push_back({"(ss)", Body{text(entry.id), text(entry.label)}});
            offered.push_back({"(ssa(ss)s)", Body{text(choice.id), text(choice.label),
                {"a(ss)", std::move(entries)}, text(choice.initial)}});
        }
        fields.push_back({"{sv}", Body{text("choices"), {"v", Body{{"a(ssa(ss)s)", std::move(offered)}}}}});
    }
    static const char* kinds[] = {"application", "access", "files", "account", "launcher", "print", "screenshot", "color",
        "background", "wallpaper", "usb", "launcher_token"};
    auto result = dictionary({{"id", number(token, "t")}, {"revision", number(revision, "t")},
        {"kind", text(kinds[static_cast<unsigned>(kind)])},
        {"app_id", text(app)}, {"request_path", text(path)}, {"parent_window", text(parent)}, {"options", std::move(options)}});
    auto& values = std::get<Body>(result.data);
    if (kind == Kind::application) {
        Body offered;
        for (const auto& app : applications) offered.push_back(text(app));
        values.push_back({"{sv}", Body{text("applications"), {"v", Body{{"as", std::move(offered)}}}}});
    } else {
        for (const auto& [name, value] : {std::pair{"title", &title}, {"subtitle", &subtitle}, {"body", &body}})
            values.push_back({"{sv}", Body{text(name), {"v", Body{text(*value)}}}});
    }
    return result;
}

Value PortalDialog::results(const Value& input) const {
    if (account_lookup) throw std::runtime_error("account information is still loading");
    if (kind == Kind::launcher_token || kind == Kind::wallpaper) return dictionary({});
    if (kind == Kind::background) {
        const auto* result = option(input, "result", "u");
        if (!result || integer(*result) > 2) throw std::runtime_error("background decision requires result 0, 1 or 2");
        return dictionary({{"result", *result}});
    }
    if (kind == Kind::usb) {
        const auto* devices = option(input, "devices", "a(sa{sv})");
        if (!devices || items(*devices).size() > usb_devices.size()) throw std::runtime_error("invalid USB device selection");
        Body selected;
        std::vector<std::string> seen;
        for (const auto& entry : items(*devices)) {
            const auto& fields = items(entry);
            const auto& id = string(fields[0]);
            const auto found = std::ranges::find(usb_devices, id, &UsbDevice::id);
            if (found == usb_devices.end() || std::ranges::contains(seen, id))
                throw std::runtime_error("USB selection contains an unavailable or duplicate device");
            const auto* writable = option(fields[1], "writable", "b");
            const bool write = writable && std::get<bool>(writable->data);
            if (write && !found->writable) throw std::runtime_error("USB selection escalates requested access");
            seen.push_back(id);
            selected.push_back({"(sa{sv})", Body{text(id), dictionary({{"writable", {"b", write}}})}});
        }
        return dictionary({{"devices", {"a(sa{sv})", std::move(selected)}}});
    }
    if (kind == Kind::color) {
        const auto* color = option(input, "color", "(ddd)");
        if (!color || !std::ranges::all_of(items(*color), [](const auto& channel) {
            const auto value = std::get<double>(channel.data);
            return std::isfinite(value) && value >= 0 && value <= 1;
        })) throw std::runtime_error("color requires RGB channels between zero and one");
        return dictionary({{"color", *color}});
    }
    if (kind == Kind::account) {
        Body fields;
        std::size_t bytes = 0;
        for (const auto* name : {"id", "name", "image"}) {
            const auto* value = option(input, name, "s");
            if (!value) throw std::runtime_error("account result requires id, name and image");
            add_field(fields, name, text(std::string_view(name) == "image" && !string(*value).empty() ?
                file_uri(*value, bytes) : dialog_text(*value, bytes)));
        }
        return {"a{sv}", std::move(fields)};
    }
    if (kind == Kind::launcher) {
        std::string name = title;
        if (editable_name) {
            std::size_t bytes = 0;
            name = dialog_option(input, "name", bytes);
            if (name.empty() || name.size() > 255) throw std::runtime_error("launcher requires a name within 255 bytes");
        }
        return dictionary({{"name", text(std::move(name))}, {"icon", launcher_icon}});
    }
    if (kind == Kind::application) {
        const auto* choice = option(input, "choice", "s");
        if (!choice || !std::ranges::contains(applications, string(*choice)))
            throw std::runtime_error("select an offered application");
        auto result = dictionary({{"choice", *choice}});
        if (const auto* token = option(input, "activation_token", "s")) {
            std::size_t bytes = 0;
            dialog_text(*token, bytes);
            std::get<Body>(result.data).push_back({"{sv}", Body{text("activation_token"), {"v", Body{*token}}}});
        }
        return result;
    }
    Body selected;
    if (!choices.empty()) {
        const auto* answers = option(input, "choices", "a(ss)");
        if (!answers) throw std::runtime_error("portal choice results are required");
        for (const auto& choice : choices) {
            const auto found = std::ranges::find_if(items(*answers),
                [&](const auto& answer) { return string(items(answer)[0]) == choice.id; });
            if (found == items(*answers).end() || !choice.accepts(string(items(*found)[1])))
                throw std::runtime_error("select an offered value for " + choice.id);
            selected.push_back(*found);
        }
    }
    auto result = dictionary({{"choices", {"a(ss)", std::move(selected)}}});
    if (files) files->results(input, std::get<Body>(result.data));
    return result;
}

std::shared_ptr<PortalAccount> PortalAccount::start(int wake) {
    if (account_jobs.fetch_add(1) >= 8) {
        account_jobs.fetch_sub(1);
        throw std::runtime_error("account lookup limit reached");
    }
    std::shared_ptr<PortalAccount> job;
    try { job = std::make_shared<PortalAccount>(); }
    catch (...) { account_jobs.fetch_sub(1); throw; }
    job->wake_fd = fcntl(wake, F_DUPFD_CLOEXEC, 3);
    if (job->wake_fd < 0) throw std::runtime_error("cannot retain account lookup readiness");
    std::thread([job] {
        try {
            passwd record{}, *found = nullptr;
            std::array<char, 16384> buffer{};
            if (getpwuid_r(getuid(), &record, buffer.data(), buffer.size(), &found) || !found)
                job->failed = true;
            else {
                job->id = record.pw_name;
                job->name = record.pw_gecos ? record.pw_gecos : record.pw_name;
                if (const auto comma = job->name.find(','); comma != std::string::npos) job->name.resize(comma);
                job->failed = !g_utf8_validate(job->id.data(), static_cast<gssize>(job->id.size()), nullptr) ||
                    !g_utf8_validate(job->name.data(), static_cast<gssize>(job->name.size()), nullptr);
            }
        } catch (...) { job->failed = true; }
        job->done.store(true, std::memory_order_release);
        const std::uint64_t one = 1;
        while (write(job->wake_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }).detach();
    return job;
}
PortalAccount::~PortalAccount() {
    if (wake_fd >= 0) close(wake_fd);
    account_jobs.fetch_sub(1);
}

std::expected<void, std::string> Portal::close_dialog(std::size_t index, std::uint32_t code, Value results) {
    const auto& dialog = dialogs[index];
    if (code) screenshots.cancel(dialog.token);
    for (auto& job : print_jobs) if (job->token == dialog.token) { job->cancel(); job->token = 0; }
    const bool simple = dialog.kind == PortalDialog::Kind::launcher_token || dialog.kind == PortalDialog::Kind::wallpaper;
    if (dialog.kind == PortalDialog::Kind::background && code) results = dictionary({{"result", number(0)}});
    const auto replied = bus.reply(dialog.request, simple ? Body{number(code)} : Body{number(code), std::move(results)});
    if (!dialog.path.empty()) (void)bus.unexport(dialog.path, request_interface);
    dialogs.erase(dialogs.begin() + static_cast<std::ptrdiff_t>(index));
    changed = true;
    return replied;
}

void Portal::respond_dialog(std::uint64_t token, std::uint64_t decision_revision, std::uint32_t code, const Value& input) {
    const auto found = std::ranges::find(dialogs, token, &PortalDialog::token);
    if (found == dialogs.end()) throw std::runtime_error("portal dialog is no longer active");
    if (decision_revision != found->revision) throw std::runtime_error("portal dialog response is stale");
    const auto index = static_cast<std::size_t>(found - dialogs.begin());
    if (code) return require(close_dialog(index, code));
    if (found->print) return print_decision(*found, input);
    if (found->kind != PortalDialog::Kind::screenshot) return require(close_dialog(index, 0, found->results(input)));
    if (lookup_option(found->details, "saving")) throw std::runtime_error("screenshot decision is no longer pending");
    const auto* image = option(input, "image", "h");
    if (!image) throw std::runtime_error("screenshot decision requires an image descriptor");
    screenshots.admit(found->token, std::get<dbus::FileDescriptor>(image->data), gui.owner.wake_fd);
    ++found->revision;
    add_field(std::get<Body>(found->details.data), "saving", {"b", true});
    changed = true;
}

void Portal::complete_dialog_jobs() {
    for (std::size_t i = dialogs.size(); i-- > 0;) {
        auto& dialog = dialogs[i];
        if (!dialog.account_lookup || !dialog.account_lookup->done.load(std::memory_order_acquire)) continue;
        const auto account = std::move(dialog.account_lookup);
        if (account->failed) { (void)close_dialog(i); continue; }
        dialog.details = dictionary({{"id", text(account->id)}, {"name", text(account->name)}, {"image", text({})}});
        ++dialog.revision;
        changed = true;
    }
    screenshots.expire();
    for (std::size_t i = screenshots.jobs.size(); i-- > 0;) {
        if (!screenshots.complete(i)) continue;
        const auto& job = *screenshots.jobs[i];
        const auto found = std::ranges::find(dialogs, job.token, &PortalDialog::token);
        bool published = false;
        if (found != dialogs.end()) {
            const auto index = static_cast<std::size_t>(found - dialogs.begin());
            if (job.error.empty()) published = close_dialog(index, 0, dictionary({{"uri", text(job.uri)}})).has_value();
            else (void)close_dialog(index);
        }
        screenshots.finish(i, published);
    }
    for (std::size_t i = print_jobs.size(); i-- > 0;) {
        if (!print_jobs[i]->done.load(std::memory_order_acquire)) continue;
        auto job = std::move(print_jobs[i]);
        print_jobs.erase(print_jobs.begin() + static_cast<std::ptrdiff_t>(i));
        const auto found = std::ranges::find(dialogs, job->token, &PortalDialog::token);
        if (found == dialogs.end()) continue;
        auto& print = *found->print;
        if (print.phase == PortalDialog::Print::Phase::printing) {
            (void)close_dialog(static_cast<std::size_t>(found - dialogs.begin()), job->error.empty() ? 0U : 2U);
            continue;
        }
        print.printers = std::move(job->printers);
        print.phase = PortalDialog::Print::Phase::choosing;
        if (!job->error.empty()) add_field(std::get<Body>(found->details.data), "printer_error", text(job->error));
        ++found->revision;
        changed = true;
    }
}

void Portal::dialog_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.interface == background && event.member == "GetAppState") {
        if (gui.windows->phase != WindowCatalog::Phase::ready || !gui.windows->records)
            throw std::runtime_error("application window state is unavailable");
        std::map<std::string, std::uint32_t> apps;
        for (const auto& window : *gui.windows->records)
            if (window.mapped && !window.app_class.empty())
                apps[window.app_class] = std::max(apps[window.app_class], window.focused ? 2U : 1U);
        Body values;
        for (const auto& [app, state] : apps) add_field(values, app, number(state));
        require(bus.reply(event.id, {{"a{sv}", std::move(values)}}));
        return;
    }
    if (event.member == "UpdateChoices") {
        const auto found = std::ranges::find(dialogs, string(args[0]), &PortalDialog::path);
        if (found == dialogs.end() || found->kind != PortalDialog::Kind::application)
            throw std::runtime_error("application request is no longer active");
        auto next = application_choices(args[1]);
        if (found->revision == UINT64_MAX) throw std::runtime_error("portal request revisions exhausted");
        require(bus.reply(event.id, {}));
        found->applications = std::move(next);
        ++found->revision; changed = true;
        return;
    }
    if (dialogs.size() >= 16 || next_token == UINT64_MAX) throw std::runtime_error("portal dialog capacity reached");
    PortalDialog dialog(event);
    if (dialog.kind == PortalDialog::Kind::account) dialog.account_lookup = PortalAccount::start(gui.owner.wake_fd);
    dialog.token = ++next_token;
    if (!dialog.path.empty())
        require(bus.export_interface(dialog.path, request_interface, {{"Close", "", ""}}, {}, {}));
    dialogs.push_back(std::move(dialog));
    changed = true;
}

void Portal::print_method(const dbus::Event& event) {
    if (dialogs.size() == 16 || print_jobs.size() == 4 || next_token == UINT64_MAX)
        throw std::runtime_error("print request capacity reached");
    PortalDialog dialog(event);
    dialog.token = ++next_token;
    auto prepared = print_tokens.end();
    if (event.member == "Print") if (const auto* value = option(event.arguments.back(), "token", "u")) {
        prepared = std::ranges::find_if(print_tokens, [&](const auto& token) {
            return token.id == integer(*value) && token.app == dialog.app && Clock::now() < token.deadline;
        });
    }
    PrintJob::Options options;
    if (prepared != print_tokens.end()) {
        options = prepared->options;
        options.title = dialog.title; options.document = dialog.print->document;
        dialog.print->phase = PortalDialog::Print::Phase::printing;
    }
    require(bus.export_interface(dialog.path, request_interface, {{"Close", "", ""}}, {}, {}));
    try { print_jobs.push_back(std::make_unique<PrintJob>(dialog.token, gui.owner.wake_fd, std::move(options))); }
    catch (...) { (void)bus.unexport(dialog.path, request_interface); throw; }
    if (prepared != print_tokens.end()) print_tokens.erase(prepared);
    dialogs.push_back(std::move(dialog)); changed = true;
}

void Portal::print_decision(PortalDialog& dialog, const Value& results) {
    auto& print = *dialog.print;
    if (print.phase != PortalDialog::Print::Phase::choosing) throw std::runtime_error("print decision is not pending");
    const auto* settings = option(results, "settings", "a{sv}");
    const auto* page = option(results, "page-setup", "a{sv}");
    if (!settings || !page) throw std::runtime_error("print decision requires settings and page setup");
    auto selected_settings = print_values(*settings, false), selected_page = print_values(*page, true);
    auto options = print_options(dialog, selected_settings, selected_page);
    if (!print.document) {
        std::erase_if(print_tokens, [](const auto& token) { return Clock::now() >= token.deadline; });
        if (print_tokens.size() == 16 || next_print_token == UINT32_MAX) throw std::runtime_error("print token capacity reached");
        PrintToken token{++next_print_token, dialog.app, std::move(options), Clock::now() + std::chrono::minutes(5)};
        auto response = dictionary({{"settings", std::move(selected_settings)}, {"page-setup", std::move(selected_page)}, {"token", number(token.id)}});
        print_tokens.push_back(std::move(token));
        const auto replied = close_dialog(static_cast<std::size_t>(&dialog - dialogs.data()), 0, std::move(response));
        if (!replied) { print_tokens.pop_back(); require(replied); }
        return;
    }
    if (print_jobs.size() == 4) throw std::runtime_error("print operation capacity reached");
    auto job = std::make_unique<PrintJob>(dialog.token, gui.owner.wake_fd, std::move(options));
    print_jobs.push_back(std::move(job)); print.phase = PortalDialog::Print::Phase::printing; changed = true;
}

}
