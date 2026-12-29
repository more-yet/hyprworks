#include "accessibility.hpp"
#include "../lua/binding.hpp"
#include <atspi/atspi-constants.h>
#include <atspi/atspi-misc.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <clocale>

namespace hyprworks::lua {
namespace {
using dbus::check;
using dbus::require;
constexpr char root[] = "/org/a11y/atspi/accessible/root";
constexpr char prefix[] = "/org/a11y/atspi/accessible/";
constexpr char accessible[] = "org.a11y.atspi.Accessible";
constexpr char application[] = "org.a11y.atspi.Application";
constexpr char component[] = "org.a11y.atspi.Component";
constexpr char action_interface[] = "org.a11y.atspi.Action";
constexpr char text_interface[] = "org.a11y.atspi.Text";
constexpr char editable[] = "org.a11y.atspi.EditableText";
constexpr char value_interface[] = "org.a11y.atspi.Value";
constexpr char null_path[] = "/org/a11y/atspi/null";

struct Node { Surface* surface = nullptr; int index = -1; };
std::string path(std::uint64_t surface, std::uint64_t revision, int index) {
    return std::string(prefix) + "s" + std::to_string(surface) + "_" +
        std::to_string(revision) + "_" + std::to_string(index + 1);
}
std::string path(Node node) {
    if (!node.surface) return root;
    return path(node.surface->id, node.surface->revision, node.index);
}
bool visible(const Surface& surface, int index) {
    for (int i = index; i >= 0; i = surface.elements[static_cast<std::size_t>(i)].parent)
        if (surface.elements[static_cast<std::size_t>(i)].accessible_hidden) return false;
    return !surface.closed && !surface.close_pending;
}
Node resolve(Accessibility& state, std::string_view name) {
    if (state.gui.stopping || state.gui.owner.closing) throw std::runtime_error("accessibility is stopping");
    if (name == root) return {};
    if (!name.starts_with(std::string_view(prefix)) || name.size() <= sizeof(prefix) || name[sizeof(prefix) - 1] != 's')
        throw std::runtime_error("unknown accessible");
    name.remove_prefix(sizeof(prefix));
    std::array<std::uint64_t, 3> values{};
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto result = std::from_chars(name.data(), name.data() + name.size(), values[i]);
        if (result.ec != std::errc{}) throw std::runtime_error("invalid accessible identity");
        name.remove_prefix(static_cast<std::size_t>(result.ptr - name.data()));
        if (i < 2) {
            if (name.empty() || name.front() != '_') throw std::runtime_error("invalid accessible identity");
            name.remove_prefix(1);
        }
    }
    auto* surface = find_surface(state.gui, values[0]);
    if (!name.empty() || !surface || surface->revision != values[1] || values[2] > surface->elements.size())
        throw std::runtime_error("accessible is retired");
    const int index = static_cast<int>(values[2]) - 1;
    if (!visible(*surface, index)) throw std::runtime_error("accessible is hidden");
    return {surface, index};
}
Element* element(Node node) { return node.index < 0 ? nullptr : &node.surface->elements[static_cast<std::size_t>(node.index)]; }
std::vector<Node> children(Accessibility& state, Node node) {
    std::vector<Node> result;
    if (!node.surface) {
        for (const auto& surface : state.gui.surfaces) if (surface && visible(*surface, -1)) result.push_back({surface.get(), -1});
    } else {
        for (int i = node.index + 1; i < static_cast<int>(node.surface->elements.size()); ++i) {
            const auto& item = node.surface->elements[static_cast<std::size_t>(i)];
            if (item.parent == node.index && visible(*node.surface, i)) result.push_back({node.surface, i});
        }
    }
    return result;
}
Node parent(Node node) {
    if (node.index < 0) return {};
    return {node.surface, element(node)->parent};
}
const char* unique(Accessibility& state) {
    const char* name;
    check(sd_bus_get_unique_name(state.bus, &name));
    return name;
}
void reference(sd_bus_message* message, Accessibility& state, Node node) {
    check(sd_bus_message_append(message, "(so)", unique(state), path(node).c_str()));
}
unsigned role(Node node) {
    const auto* item = element(node);
    if (!item) return node.surface ? ATSPI_ROLE_FRAME : ATSPI_ROLE_APPLICATION;
    if (item->password) return ATSPI_ROLE_PASSWORD_TEXT;
    const std::array<std::pair<std::string_view, unsigned>, 13> roles{{
        {"group", ATSPI_ROLE_PANEL}, {"label", ATSPI_ROLE_LABEL}, {"image", ATSPI_ROLE_IMAGE},
        {"button", ATSPI_ROLE_PUSH_BUTTON}, {"checkbox", ATSPI_ROLE_CHECK_BOX}, {"slider", ATSPI_ROLE_SLIDER},
        {"textbox", ATSPI_ROLE_ENTRY}, {"heading", ATSPI_ROLE_HEADING}, {"list", ATSPI_ROLE_LIST},
        {"list_item", ATSPI_ROLE_LIST_ITEM}, {"link", ATSPI_ROLE_LINK}, {"menu", ATSPI_ROLE_MENU}, {"menu_item", ATSPI_ROLE_MENU_ITEM}}};
    for (const auto& [name, value] : roles) if (item->accessible_role == name) return value;
    constexpr unsigned kinds[]{ATSPI_ROLE_PANEL, ATSPI_ROLE_PANEL, ATSPI_ROLE_SCROLL_PANE, ATSPI_ROLE_PANEL,
        ATSPI_ROLE_LABEL, ATSPI_ROLE_IMAGE, ATSPI_ROLE_PUSH_BUTTON, ATSPI_ROLE_CHECK_BOX, ATSPI_ROLE_SLIDER, ATSPI_ROLE_ENTRY};
    return kinds[static_cast<unsigned>(item->kind)];
}
bool has_text(Node node) {
    const auto* item = element(node);
    return item && !item->password && (item->kind == Kind::text || item->kind == Kind::input);
}
bool has_action(Node node) {
    const auto* item = element(node);
    return item && (item->kind == Kind::button || item->kind == Kind::toggle);
}
std::vector<const char*> interfaces(Node node) {
    std::vector<const char*> result{accessible};
    const auto* item = element(node);
    if (!node.surface) result.push_back(application);
    else result.push_back(component);
    if (has_action(node)) result.push_back(action_interface);
    if (has_text(node)) {
        result.push_back(text_interface);
        if (item->kind == Kind::input) result.push_back(editable);
    }
    if (item && item->kind == Kind::slider) result.push_back(value_interface);
    return result;
}
int characters(const Element& item) { return static_cast<int>(g_utf8_strlen(item.text.c_str(), static_cast<gssize>(item.text.size()))); }
int character_offset(const Element& item, int byte) {
    return static_cast<int>(g_utf8_pointer_to_offset(item.text.c_str(), item.text.c_str() + byte));
}
int byte_offset(const Element& item, int offset) {
    if (offset < 0 || offset > characters(item)) throw std::runtime_error("text offset is outside its range");
    return static_cast<int>(g_utf8_offset_to_pointer(item.text.c_str(), offset) - item.text.c_str());
}
bool queue(Accessibility& state, Node node, Accessibility::Action::Kind kind, double value = 0,
    int begin = 0, int end = 0, std::string text = {}) {
    const auto* item = element(node);
    if (!item || !item->enabled || state.actions.size() == 64) return false;
    const Handle target{node.surface->id, node.surface->revision, node.index};
    state.actions.push_back({kind, target, std::move(text), value, begin, end, item->edit_revision});
    return true;
}
dbus::Message reply(sd_bus_message* request) {
    sd_bus_message* raw;
    check(sd_bus_message_new_method_return(request, &raw));
    return {raw, sd_bus_message_unref};
}
void empty(sd_bus_message* message, const char* type) {
    check(sd_bus_message_open_container(message, 'a', type));
    check(sd_bus_message_close_container(message));
}
int find(sd_bus*, const char* name, const char* interface, void* data, void** found, sd_bus_error*) noexcept {
    try {
        auto& state = *static_cast<Accessibility*>(data);
        const auto available = interfaces(resolve(state, name));
        if (std::ranges::none_of(available, [&](const char* candidate) { return std::string_view(candidate) == interface; })) return 0;
        *found = data;
        return 1;
    } catch (...) { return 0; }
}
int property(sd_bus*, const char* name, const char* interface, const char* property,
    sd_bus_message* output, void* data, sd_bus_error* error) noexcept {
    try {
        auto& state = *static_cast<Accessibility*>(data);
        const auto node = resolve(state, name);
        const auto* item = element(node);
        const std::string_view key(property), domain(interface);
        if (key == "version" || key == "InterfaceVersion") return sd_bus_message_append(output, "u", 0U);
        if (key == "Name") {
            const auto text = !item ? "Hyprworks" : !item->accessible_name.empty() ? item->accessible_name.c_str() :
                item->kind == Kind::input || item->password ? "" : item->text.c_str();
            return sd_bus_message_append(output, "s", text);
        }
        if (key == "Description" || key == "HelpText")
            return sd_bus_message_append(output, "s", item ? item->accessible_description.c_str() : "");
        if (key == "AccessibleId") return sd_bus_message_append(output, "s", item ? item->id.c_str() : "");
        if (key == "Locale") return sd_bus_message_append(output, "s", setlocale(LC_MESSAGES, nullptr));
        if (key == "Parent") {
            if (!node.surface) return sd_bus_message_append(output, "(so)", state.registry.c_str(),
                state.registry_path.empty() ? null_path : state.registry_path.c_str());
            reference(output, state, parent(node)); return 1;
        }
        if (key == "ChildCount") return sd_bus_message_append(output, "i", static_cast<int>(children(state, node).size()));
        if (domain == application) {
            if (key == "Id") return sd_bus_message_append(output, "i", state.application_id);
            return sd_bus_message_append(output, "s", key == "ToolkitName" ? "Hyprworks" :
                key == "AtspiVersion" ? "2.1" : HYPRWORKS_VERSION);
        }
        if (key == "NActions") return sd_bus_message_append(output, "i", 1);
        if (domain == text_interface) {
            return sd_bus_message_append(output, "i", key == "CharacterCount" ? characters(*item) : character_offset(*item, item->cursor));
        }
        if (key == "Text") return sd_bus_message_append(output, "s", "");
        if (key == "CurrentValue" && item->target_index >= 0) layout(*node.surface);
        const double value = key == "MinimumValue" ? 0 : key == "MaximumValue" ? 1 : key == "MinimumIncrement" ? item->step : item->value;
        return sd_bus_message_append(output, "d", value);
    } catch (const std::exception& failure) { return sd_bus_error_setf(error, SD_BUS_ERROR_FAILED, "%s", failure.what()); }
}
int set_property(sd_bus*, const char* name, const char*, const char* property, sd_bus_message* input,
    void* data, sd_bus_error* error) noexcept {
    try {
        auto& state = *static_cast<Accessibility*>(data);
        const auto node = resolve(state, name);
        if (std::string_view(property) == "Id") {
            require(sd_bus_message_read(input, "i", &state.application_id)); return 1;
        }
        const double value = dbus::finite_number(input);
        const int target = element(node)->target_index;
        if (target >= 0) {
            layout(*node.surface);
            const auto& scroll = node.surface->elements[static_cast<std::size_t>(target)];
            if (!scroll.enabled || !scroll.scroll_limit) throw std::runtime_error("scroll target cannot move");
        }
        if (value < 0 || value > 1 || !queue(state, node, Accessibility::Action::Kind::value, value))
            throw std::runtime_error("value cannot be changed");
        return 1;
    } catch (const std::exception& failure) { return sd_bus_error_setf(error, SD_BUS_ERROR_FAILED, "%s", failure.what()); }
}

int method(sd_bus_message* request, void* data, sd_bus_error* error) noexcept {
    try {
        auto& state = *static_cast<Accessibility*>(data);
        const auto node = resolve(state, sd_bus_message_get_path(request));
        auto* item = element(node);
        const std::string_view member(sd_bus_message_get_member(request));
        auto output = reply(request);
        if (member == "GetChildren" || member == "GetChildAtIndex") {
            const auto list = children(state, node);
            if (member == "GetChildAtIndex") {
                int index; require(sd_bus_message_read(request, "i", &index));
                if (index < 0 || static_cast<std::size_t>(index) >= list.size()) throw std::runtime_error("child index is outside its range");
                reference(output.get(), state, list[static_cast<std::size_t>(index)]);
            } else {
                check(sd_bus_message_open_container(output.get(), 'a', "(so)"));
                for (const auto child : list) reference(output.get(), state, child);
                check(sd_bus_message_close_container(output.get()));
            }
        } else if (member == "GetIndexInParent") {
            int index = -1;
            if (node.surface) {
                const auto list = children(state, parent(node));
                for (std::size_t i = 0; i < list.size(); ++i)
                    if (list[i].surface == node.surface && list[i].index == node.index) index = static_cast<int>(i);
            }
            check(sd_bus_message_append(output.get(), "i", index));
        } else if (member == "GetApplication") reference(output.get(), state, {});
        else if (member == "GetRole") check(sd_bus_message_append(output.get(), "u", role(node)));
        else if (member == "GetRoleName" || member == "GetLocalizedRoleName") {
            std::unique_ptr<gchar, decltype(&g_free)> name(atspi_role_get_name(static_cast<AtspiRole>(role(node))), g_free);
            check(sd_bus_message_append(output.get(), "s", name.get()));
        }
        else if (member == "GetState") {
            std::uint64_t bits = UINT64_C(1) << ATSPI_STATE_VISIBLE;
            if (!node.surface || node.surface->mapped) bits |= UINT64_C(1) << ATSPI_STATE_SHOWING;
            if (!item || item->enabled) bits |= (UINT64_C(1) << ATSPI_STATE_ENABLED) | (UINT64_C(1) << ATSPI_STATE_SENSITIVE);
            if (item && focusable(*item)) bits |= UINT64_C(1) << ATSPI_STATE_FOCUSABLE;
            if (item && node.surface->focused == node.index && surface_focus(*node.surface).focused) bits |= UINT64_C(1) << ATSPI_STATE_FOCUSED;
            if (item && item->kind == Kind::input) bits |= (UINT64_C(1) << ATSPI_STATE_EDITABLE) |
                (UINT64_C(1) << (item->wrap ? ATSPI_STATE_MULTI_LINE : ATSPI_STATE_SINGLE_LINE));
            if (item && item->kind == Kind::toggle) {
                bits |= UINT64_C(1) << ATSPI_STATE_CHECKABLE;
                if (item->value != 0) bits |= UINT64_C(1) << ATSPI_STATE_CHECKED;
            }
            const std::array<std::uint32_t, 2> words{static_cast<std::uint32_t>(bits), static_cast<std::uint32_t>(bits >> 32)};
            check(sd_bus_message_append_array(output.get(), 'u', words.data(), sizeof(words)));
        } else if (member == "GetInterfaces") {
            check(sd_bus_message_open_container(output.get(), 'a', "s"));
            for (const auto* value : interfaces(node)) check(sd_bus_message_append(output.get(), "s", value));
            check(sd_bus_message_close_container(output.get()));
        } else if (member == "GetRelationSet") empty(output.get(), "(ua(so))");
        else if (member == "GetAttributes" || member == "GetDefaultAttributes" || member == "GetDefaultAttributeSet")
            empty(output.get(), "{ss}");
        else if (member == "GetLocale") check(sd_bus_message_append(output.get(), "s", setlocale(LC_MESSAGES, nullptr)));
        else if (member == "GetApplicationBusAddress") check(sd_bus_message_append(output.get(), "s", state.address.c_str()));
        else if (member == "GetActions") {
            check(sd_bus_message_append(output.get(), "a(sss)", 1, "activate", "Activate", ""));
        } else if (member == "GetName" || member == "GetLocalizedName" || member == "GetDescription" || member == "GetKeyBinding" || member == "DoAction") {
            int index; require(sd_bus_message_read(request, "i", &index));
            if (index != 0) throw std::runtime_error("action index is outside its range");
            if (member == "DoAction") check(sd_bus_message_append(output.get(), "b", queue(state, node, Accessibility::Action::Kind::activate)));
            else check(sd_bus_message_append(output.get(), "s", member == "GetKeyBinding" ? "" : "activate"));
        } else if (member == "GrabFocus") {
            check(sd_bus_message_append(output.get(), "b", item && focusable(*item) && queue(state, node, Accessibility::Action::Kind::focus)));
        } else if (member == "GetExtents" || member == "GetPosition" || member == "GetSize") {
            unsigned coordinates = ATSPI_COORD_TYPE_WINDOW;
            if (member != "GetSize") require(sd_bus_message_read(request, "u", &coordinates));
            if (coordinates == ATSPI_COORD_TYPE_SCREEN) throw std::runtime_error("Wayland does not expose global window coordinates");
            if (item) layout(*node.surface);
            Box box = item ? item->box : Box{0, 0, double(node.surface->width), double(node.surface->height)};
            if (coordinates == ATSPI_COORD_TYPE_PARENT && item && item->parent >= 0) {
                const auto& parent = node.surface->elements[static_cast<std::size_t>(item->parent)].box;
                box.x -= parent.x; box.y -= parent.y;
            }
            if (member == "GetExtents") check(sd_bus_message_append(output.get(), "(iiii)", int(box.x), int(box.y), int(box.w), int(box.h)));
            else check(sd_bus_message_append(output.get(), "ii", int(member == "GetSize" ? box.w : box.x), int(member == "GetSize" ? box.h : box.y)));
        } else if (member == "GetLayer") check(sd_bus_message_append(output.get(), "u", unsigned(ATSPI_LAYER_WIDGET)));
        else if (member == "GetMDIZOrder") check(sd_bus_message_append(output.get(), "n", 0));
        else if (member == "GetAlpha") check(sd_bus_message_append(output.get(), "d", 1.0));
        else if (member == "GetText") {
            int begin, end; require(sd_bus_message_read(request, "ii", &begin, &end));
            if (end == -1) end = characters(*item);
            if (end < begin) throw std::runtime_error("invalid text range");
            const auto first = byte_offset(*item, begin), last = byte_offset(*item, end);
            check(sd_bus_message_append(output.get(), "s", item->text.substr(static_cast<std::size_t>(first), static_cast<std::size_t>(last - first)).c_str()));
        } else if (member == "GetCharacterAtOffset") {
            int offset; require(sd_bus_message_read(request, "i", &offset));
            const auto position = byte_offset(*item, offset);
            check(sd_bus_message_append(output.get(), "i", static_cast<int>(g_utf8_get_char(item->text.c_str() + position))));
        } else if (member == "GetStringAtOffset") {
            int offset; unsigned granularity; require(sd_bus_message_read(request, "iu", &offset, &granularity));
            const auto count = characters(*item);
            byte_offset(*item, offset);
            int begin = offset, end = std::min(count, offset + 1);
            if (granularity != ATSPI_TEXT_GRANULARITY_CHAR) {
                std::vector<PangoLogAttr> attributes(static_cast<std::size_t>(count) + 1);
                pango_get_log_attrs(item->text.c_str(), static_cast<int>(item->text.size()), -1, nullptr, attributes.data(), count + 1);
                const auto boundary = [&](int i) {
                    const auto& attr = attributes[static_cast<std::size_t>(i)];
                    return granularity == ATSPI_TEXT_GRANULARITY_WORD ? attr.is_word_boundary :
                        granularity == ATSPI_TEXT_GRANULARITY_SENTENCE ? attr.is_sentence_boundary : attr.is_mandatory_break;
                };
                while (begin > 0 && !boundary(begin)) --begin;
                while (end < count && !boundary(end)) ++end;
            }
            const auto first = byte_offset(*item, begin), last = byte_offset(*item, end);
            check(sd_bus_message_append(output.get(), "sii", item->text.substr(static_cast<std::size_t>(first),
                static_cast<std::size_t>(last - first)).c_str(), begin, end));
        } else if (member == "GetNSelections") check(sd_bus_message_append(output.get(), "i", item->cursor != item->anchor ? 1 : 0));
        else if (member == "GetSelection") {
            int index; require(sd_bus_message_read(request, "i", &index));
            if (index != 0 || item->cursor == item->anchor) throw std::runtime_error("selection index is outside its range");
            check(sd_bus_message_append(output.get(), "ii", character_offset(*item, std::min(item->cursor, item->anchor)),
                character_offset(*item, std::max(item->cursor, item->anchor))));
        } else if (member == "SetCaretOffset" || member == "AddSelection" || member == "SetSelection" || member == "RemoveSelection") {
            int begin = 0, end = 0, index = 0;
            if (member == "SetSelection") require(sd_bus_message_read(request, "iii", &index, &begin, &end));
            else if (member == "AddSelection") require(sd_bus_message_read(request, "ii", &begin, &end));
            else if (member == "SetCaretOffset") { require(sd_bus_message_read(request, "i", &begin)); end = begin; }
            else { require(sd_bus_message_read(request, "i", &index)); begin = end = character_offset(*item, item->cursor); }
            check(sd_bus_message_append(output.get(), "b", index == 0 && item->kind == Kind::input &&
                queue(state, node, Accessibility::Action::Kind::selection, 0, byte_offset(*item, begin), byte_offset(*item, end))));
        } else if (member == "SetTextContents") {
            std::size_t bytes = 0;
            const auto text = dbus::text(request, 's', bytes);
            check(sd_bus_message_append(output.get(), "b", valid_text(text) && queue(state, node, Accessibility::Action::Kind::text, 0, 0, 0, text)));
        } else throw std::runtime_error("accessibility method is unavailable");
        return sd_bus_send(state.bus, output.get(), nullptr);
    } catch (const std::exception& failure) { return sd_bus_error_setf(error, SD_BUS_ERROR_FAILED, "%s", failure.what()); }
}

constexpr auto flags = SD_BUS_VTABLE_UNPRIVILEGED;
const sd_bus_vtable accessible_methods[]{
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("version", "u", property, 0, 0),
    SD_BUS_PROPERTY("Name", "s", property, 0, 0), SD_BUS_PROPERTY("Description", "s", property, 0, 0),
    SD_BUS_PROPERTY("Parent", "(so)", property, 0, 0), SD_BUS_PROPERTY("ChildCount", "i", property, 0, 0),
    SD_BUS_PROPERTY("Locale", "s", property, 0, 0), SD_BUS_PROPERTY("AccessibleId", "s", property, 0, 0),
    SD_BUS_METHOD("GetChildren", "", "a(so)", method, flags), SD_BUS_METHOD("GetChildAtIndex", "i", "(so)", method, flags),
    SD_BUS_METHOD("GetIndexInParent", "", "i", method, flags), SD_BUS_METHOD("GetRole", "", "u", method, flags),
    SD_BUS_METHOD("GetRoleName", "", "s", method, flags), SD_BUS_METHOD("GetLocalizedRoleName", "", "s", method, flags),
    SD_BUS_METHOD("GetState", "", "au", method, flags), SD_BUS_METHOD("GetAttributes", "", "a{ss}", method, flags),
    SD_BUS_METHOD("GetInterfaces", "", "as", method, flags), SD_BUS_METHOD("GetApplication", "", "(so)", method, flags),
    SD_BUS_METHOD("GetRelationSet", "", "a(ua(so))", method, flags), SD_BUS_VTABLE_END};
const sd_bus_vtable application_methods[]{
    SD_BUS_VTABLE_START(0), SD_BUS_PROPERTY("ToolkitName", "s", property, 0, 0),
    SD_BUS_PROPERTY("Version", "s", property, 0, 0), SD_BUS_PROPERTY("ToolkitVersion", "s", property, 0, 0),
    SD_BUS_PROPERTY("AtspiVersion", "s", property, 0, 0), SD_BUS_PROPERTY("InterfaceVersion", "u", property, 0, 0),
    SD_BUS_WRITABLE_PROPERTY("Id", "i", property, set_property, 0, 0),
    SD_BUS_METHOD("GetLocale", "u", "s", method, flags), SD_BUS_METHOD("GetApplicationBusAddress", "", "s", method, flags), SD_BUS_VTABLE_END};
const sd_bus_vtable component_methods[]{
    SD_BUS_VTABLE_START(0), SD_BUS_PROPERTY("version", "u", property, 0, 0),
    SD_BUS_METHOD("GetExtents", "u", "(iiii)", method, flags), SD_BUS_METHOD("GetPosition", "u", "ii", method, flags),
    SD_BUS_METHOD("GetSize", "", "ii", method, flags), SD_BUS_METHOD("GrabFocus", "", "b", method, flags),
    SD_BUS_METHOD("GetLayer", "", "u", method, flags), SD_BUS_METHOD("GetMDIZOrder", "", "n", method, flags),
    SD_BUS_METHOD("GetAlpha", "", "d", method, flags), SD_BUS_VTABLE_END};
const sd_bus_vtable action_methods[]{
    SD_BUS_VTABLE_START(0), SD_BUS_PROPERTY("version", "u", property, 0, 0), SD_BUS_PROPERTY("NActions", "i", property, 0, 0),
    SD_BUS_METHOD("GetName", "i", "s", method, flags), SD_BUS_METHOD("GetLocalizedName", "i", "s", method, flags),
    SD_BUS_METHOD("GetDescription", "i", "s", method, flags), SD_BUS_METHOD("GetKeyBinding", "i", "s", method, flags),
    SD_BUS_METHOD("GetActions", "", "a(sss)", method, flags), SD_BUS_METHOD("DoAction", "i", "b", method, flags), SD_BUS_VTABLE_END};
const sd_bus_vtable text_methods[]{
    SD_BUS_VTABLE_START(0), SD_BUS_PROPERTY("version", "u", property, 0, 0),
    SD_BUS_PROPERTY("CharacterCount", "i", property, 0, 0), SD_BUS_PROPERTY("CaretOffset", "i", property, 0, 0),
    SD_BUS_METHOD("GetText", "ii", "s", method, flags), SD_BUS_METHOD("GetCharacterAtOffset", "i", "i", method, flags),
    SD_BUS_METHOD("GetStringAtOffset", "iu", "sii", method, flags), SD_BUS_METHOD("SetCaretOffset", "i", "b", method, flags),
    SD_BUS_METHOD("GetNSelections", "", "i", method, flags), SD_BUS_METHOD("GetSelection", "i", "ii", method, flags),
    SD_BUS_METHOD("AddSelection", "ii", "b", method, flags), SD_BUS_METHOD("SetSelection", "iii", "b", method, flags),
    SD_BUS_METHOD("RemoveSelection", "i", "b", method, flags), SD_BUS_METHOD("GetDefaultAttributes", "", "a{ss}", method, flags),
    SD_BUS_METHOD("GetDefaultAttributeSet", "", "a{ss}", method, flags), SD_BUS_VTABLE_END};
const sd_bus_vtable editable_methods[]{
    SD_BUS_VTABLE_START(0), SD_BUS_METHOD("SetTextContents", "s", "b", method, flags), SD_BUS_VTABLE_END};
const sd_bus_vtable value_methods[]{
    SD_BUS_VTABLE_START(0), SD_BUS_PROPERTY("version", "u", property, 0, 0),
    SD_BUS_PROPERTY("MinimumValue", "d", property, 0, 0), SD_BUS_PROPERTY("MaximumValue", "d", property, 0, 0),
    SD_BUS_PROPERTY("MinimumIncrement", "d", property, 0, 0), SD_BUS_PROPERTY("Text", "s", property, 0, 0),
    SD_BUS_WRITABLE_PROPERTY("CurrentValue", "d", property, set_property, 0, 0), SD_BUS_VTABLE_END};

int embedded(sd_bus_message* message, void* data, sd_bus_error*) noexcept {
    auto& state = *static_cast<Accessibility*>(data);
    state.query = sd_bus_slot_unref(state.query);
    try {
        if (const auto* error = sd_bus_message_get_error(message)) throw std::runtime_error(dbus::error_message(error));
        const char *name, *path;
        require(sd_bus_message_read(message, "(so)", &name, &path));
        state.registry = name; state.registry_path = path; state.embedded = true; state.delay = 1;
    } catch (...) { state.failure = std::current_exception(); }
    return 0;
}
int registry_changed(sd_bus_message* message, void* data, sd_bus_error*) noexcept {
    auto& state = *static_cast<Accessibility*>(data);
    try {
        const char *name, *before, *after;
        require(sd_bus_message_read(message, "sss", &name, &before, &after));
        if (*before) {
            state.query = sd_bus_slot_unref(state.query);
            state.embedded = false;
            state.registry.clear(); state.registry_path.clear(); state.notices.clear();
        }
    } catch (...) { state.failure = std::current_exception(); }
    return 0;
}
int address_changed(sd_bus_message* message, void* data, sd_bus_error*) noexcept {
    auto& state = *static_cast<Accessibility*>(data);
    try {
        const char *name, *before, *after;
        require(sd_bus_message_read(message, "sss", &name, &before, &after));
        if (*before) throw std::runtime_error("accessibility bus owner changed");
    } catch (...) { state.failure = std::current_exception(); }
    return 0;
}
int address_reply(sd_bus_message* message, void* data, sd_bus_error*) noexcept {
    auto& state = *static_cast<Accessibility*>(data);
    state.query = sd_bus_slot_unref(state.query);
    try {
        if (const auto* error = sd_bus_message_get_error(message)) throw std::runtime_error(dbus::error_message(error));
        std::size_t bytes = 0;
        state.address = dbus::text(message, 's', bytes);
        dbus::open(state.bus, state.address);
        check(sd_bus_add_match_async(state.bus, &state.registry_watch,
            "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
            "member='NameOwnerChanged',arg0='org.a11y.atspi.Registry'", registry_changed, nullptr, &state));
        for (const auto& [interface, methods] : std::array<std::pair<const char*, const sd_bus_vtable*>, 7>{{
            {accessible, accessible_methods}, {application, application_methods}, {component, component_methods},
            {action_interface, action_methods}, {text_interface, text_methods}, {editable, editable_methods}, {value_interface, value_methods}}}) {
            sd_bus_slot* slot = nullptr;
            check(sd_bus_add_fallback_vtable(state.bus, &slot, "/org/a11y/atspi/accessible", interface, methods, find, &state));
            state.exports.push_back(slot);
        }
    } catch (...) { state.failure = std::current_exception(); }
    return 0;
}
void event(Accessibility& state, const std::string& path, const char* member, const char* detail, int first = 0,
    int second = 0, const char* value = "", bool object = false) {
    sd_bus_message* raw;
    check(sd_bus_message_new_signal(state.bus, &raw, path.c_str(), "org.a11y.atspi.Event.Object", member));
    dbus::Message message(raw, sd_bus_message_unref);
    check(sd_bus_message_append(raw, "sii", detail, first, second));
    check(sd_bus_message_open_container(raw, 'v', object ? "(so)" : "s"));
    if (object) check(sd_bus_message_append(raw, "(so)", unique(state), value));
    else check(sd_bus_message_append(raw, "s", value));
    check(sd_bus_message_close_container(raw));
    empty(raw, "{sv}");
    check(sd_bus_send(state.bus, raw, nullptr));
}
}

Accessibility::Accessibility(Gui& gui) : gui(gui) {
    exports.reserve(7);
}
Accessibility::~Accessibility() { stop(); }
void Accessibility::stop() {
    query = sd_bus_slot_unref(query);
    registry_watch = sd_bus_slot_unref(registry_watch);
    address_watch = sd_bus_slot_unref(address_watch);
    for (auto* slot : exports) sd_bus_slot_unref(slot);
    exports.clear();
    bus = sd_bus_close_unref(bus); session = sd_bus_close_unref(session);
    actions.clear(); notices.clear(); embedded = more = false;
    registry.clear(); registry_path.clear(); failure = {};
}
void Accessibility::connect() {
    dbus::open(session, {});
    check(sd_bus_add_match_async(session, &address_watch,
        "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.a11y.Bus'",
        address_changed, nullptr, this));
    auto message = dbus::method(session, "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress");
    check(sd_bus_call_async(session, &query, message.get(), address_reply, this, UINT64_MAX));
}
void Accessibility::prepare(WaitSet& wait) {
    if (!session) {
        wait.include_deadline(deadline);
        return;
    }
    if (more || !actions.empty()) wait.include_deadline(dbus::Clock::time_point::min());
    offset = wait.fds.size();
    deadline.reset();
    try {
        for (auto* connection : {session, bus}) if (connection) {
            pollfd fd{};
            dbus::prepare(connection, fd, deadline);
            wait.append(fd);
        }
        wait.include_deadline(deadline);
    } catch (...) { failure = std::current_exception(); wait.include_deadline(dbus::Clock::time_point::min()); }
}
int Accessibility::dispatch(const WaitSet& wait) {
    try {
        if (failure) std::rethrow_exception(std::exchange(failure, {}));
        bool ready = more || (deadline && dbus::Clock::now() >= *deadline);
        if (session) {
            ready |= wait.fds[offset].revents || (bus && wait.fds[offset + 1].revents);
        } else {
            if (!ready) return 0;
            connect();
        }
        if (ready) {
            more = false;
            for (auto* connection : {session, bus}) if (connection) more |= dbus::process(connection, failure);
        }
        if (bus && !embedded && !query && sd_bus_is_ready(bus) > 0) {
            auto message = dbus::method(bus, "org.a11y.atspi.Registry", root, "org.a11y.atspi.Socket", "Embed");
            reference(message.get(), *this, {});
            check(sd_bus_call_async(bus, &query, message.get(), ::hyprworks::lua::embedded, this, UINT64_MAX));
        }
        for (const auto& command : std::exchange(actions, {})) {
            const auto& target = command.target;
            const Node node{find_surface(gui, target.surface), target.element};
            if (!node.surface || node.surface->revision != target.revision || !visible(*node.surface, node.index)) continue;
            auto& item = *element(node);
            if (!item.enabled) continue;
            const char* notification = nullptr;
            switch (command.kind) {
                case Action::Kind::activate:
                    if (item.kind == Kind::toggle) toggle(*node.surface, node.index);
                    notification = item.kind == Kind::button ? "activate" : "change";
                    break;
                case Action::Kind::focus: focus(*node.surface, node.index); reveal_focus(*node.surface, false); break;
                case Action::Kind::value:
                    if (change_range(*node.surface, node.index, command.value)) notification = "change";
                    break;
                case Action::Kind::text:
                    if (!item.password && replace_text(*node.surface, item, 0, static_cast<int>(item.text.size()), command.text))
                        notification = "change";
                    break;
                case Action::Kind::selection:
                    if (item.edit_revision != command.edit) continue;
                    set_selection(*node.surface, node.index, command.begin, command.end);
                    continue;
            }
            if (notification && notify_element(*node.surface, node.index, notification) < 0) return -1;
            if (gui.owner.requests.load(std::memory_order_relaxed)) return 0;
        }
        if (!embedded) return 0;
        notices.resize(gui.surfaces.size());
        int child_index = 0;
        for (std::size_t i = 0; i < gui.surfaces.size(); ++i) {
            const auto& surface = gui.surfaces[i];
            auto& notice = notices[i];
            const bool shown = surface && visible(*surface, -1);
            if (notice.surface && (!shown || notice.surface != surface->id || notice.revision != surface->revision)) {
                const auto previous = path(notice.surface, notice.revision, -1);
                event(*this, root, "ChildrenChanged", "remove", child_index, 0, previous.c_str(), true);
                notice = {};
            }
            if (!shown) continue;
            if (!notice.surface) {
                notice.surface = surface->id;
                notice.revision = surface->revision;
                event(*this, root, "ChildrenChanged", "add", child_index, 0, path({surface.get(), -1}).c_str(), true);
            }
            ++child_index;
            if (notice.change != surface->accessible_change) {
                if (!surface->range_elements.empty()) layout(*surface);
                notice.change = surface->accessible_change;
                event(*this, path({surface.get(), -1}), "VisibleDataChanged", "");
                for (std::size_t n = 0; n < surface->elements.size(); ++n) {
                    const auto& item = surface->elements[n];
                    if (n >= notice.controls.size()) notice.controls.push_back({item.value, item.enabled});
                    auto& previous = notice.controls[n];
                    if ((previous.enabled != item.enabled || previous.value != item.value) && visible(*surface, static_cast<int>(n))) {
                        const auto target = path({surface.get(), static_cast<int>(n)});
                        if (previous.enabled != item.enabled)
                            event(*this, target, "StateChanged", "enabled", item.enabled);
                        if (previous.value != item.value) {
                            if (item.kind == Kind::toggle) event(*this, target, "StateChanged", "checked", item.value != 0);
                            if (item.kind == Kind::slider) event(*this, target, "PropertyChange", "accessible-value");
                        }
                    }
                    previous = {item.value, item.enabled};
                }
            }
            const int focus = surface->focused >= 0 && visible(*surface, surface->focused) && surface_focus(*surface).focused ?
                surface->focused : -1;
            if (focus != notice.focus) {
                if (notice.focus >= 0) event(*this, path({surface.get(), notice.focus}), "StateChanged", "focused");
                notice.focus = focus; notice.text.clear(); notice.cursor = notice.anchor = -1;
                if (focus >= 0) event(*this, path({surface.get(), focus}), "StateChanged", "focused", 1);
            }
            if (focus < 0) continue;
            const auto& item = surface->elements[static_cast<std::size_t>(focus)];
            if (!has_text({surface.get(), focus})) { notice.text.clear(); notice.cursor = notice.anchor = -1; continue; }
            const bool text_changed = notice.text != item.text;
            if (!text_changed && notice.cursor == item.cursor && notice.anchor == item.anchor) continue;
            const auto focused = path({surface.get(), focus});
            if (text_changed) {
                if (!notice.text.empty()) event(*this, focused, "TextChanged", "delete", 0,
                    static_cast<int>(g_utf8_strlen(notice.text.c_str(), -1)), notice.text.c_str());
                notice.text = item.text;
                if (!notice.text.empty()) event(*this, focused, "TextChanged", "insert", 0, characters(item), item.text.c_str());
            }
            if (notice.cursor != item.cursor || notice.anchor != item.anchor) {
                if (notice.cursor != item.cursor) event(*this, focused, "TextCaretMoved", "", character_offset(item, item.cursor));
                notice.cursor = item.cursor;
                notice.anchor = item.anchor;
                event(*this, focused, "TextSelectionChanged", "");
            }
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Accessibility: %s\n", error.what());
        stop(); deadline = dbus::Clock::now() + std::chrono::seconds(delay); delay = std::min(30U, delay * 2);
    }
    return 0;
}
}
