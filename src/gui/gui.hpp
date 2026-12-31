#pragma once
#include "ext-data-control-v1-client.h"

#include "images.hpp"
#include "../runtime/context.hpp"
#include "../runtime/wait.hpp"
#include "windows.hpp"
#include <lua.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <poll.h>
#include <sys/types.h>
#include <wayland-client.h>
#include <pango/pangocairo.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include "xdg-shell-client.h"
#include "xdg-foreign-unstable-v2-client.h"
#include "xdg-activation-v1-client.h"
#include "xdg-dialog-v1-client.h"
#include "xdg-output-unstable-v1-client.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include "viewporter-client.h"
#include "fractional-scale-v1-client.h"
#include "cursor-shape-v1-client.h"
#include "text-input-unstable-v3-client.h"
#include "hyprland-focus-grab-v1-client.h"
#include "hyprland-input-capture-v1-client.h"
#include "ext-session-lock-v1-client.h"
#include "ext-idle-notify-v1-client.h"
#include "idle-inhibit-unstable-v1-client.h"
#include "wlr-output-power-management-unstable-v1-client.h"
#include "virtual-keyboard-unstable-v1-client.h"
#include "wlr-virtual-pointer-unstable-v1-client.h"

namespace hyprworks::lua {

inline constexpr char surface_type[] = "hyprworks.surface";
inline constexpr char element_type[] = "hyprworks.element";
inline constexpr std::size_t max_text = 16384, max_content = 1024 * 1024;
inline constexpr std::size_t regular_surface_limit = 32, lock_surface_limit = 128;
struct Handle { std::uint64_t surface, revision; int element; };

struct Gui;

struct Box {
    double x = 0, y = 0, w = 0, h = 0;
    double area() const { return w * h; }
    bool contains(double px, double py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    bool operator==(const Box&) const = default;
};

enum class Kind { row, column, scroll, box, text, image, button, toggle, slider, input };
struct Element {
    Box clip, box;
    int end = 0, parent = -1;
    Kind kind = Kind::box;
    bool arrange_dirty = true, text_dirty = true, image_notified = false, has_growing_children = false;
    double intrinsic_width = -1, measured_width = -1, measured_height = 0;
    double width = -1, height = -1, grow = 0, padding = 0, gap = 0, radius = 0;
    double x = 0, y = 0, border_width = 0;
    int halign = 0, valign = 0, align = 0;
    std::uint32_t background = 0, color = 0, border_color = 0;
    PangoLayout* layout = nullptr;
    std::shared_ptr<Image> image;
    std::string id, text, placeholder, font, mask, scroll_target;
    std::string accessible_role, accessible_name, accessible_description;
    double value = 0, scroll = 0, scroll_extent = 0, step = 0;
    double caret_width = 0, focus_width = 0;
    std::optional<double> scroll_origin;
    std::uint64_t edit_revision = 0;
    std::string preedit;
    int thumb_index = -1, target_index = -1;
    std::uint32_t selection_color = 0, caret_color = 0, placeholder_color = 0, focus_color = 0;
    int callback = -2, natural_text_width = -1;
    int cursor = 0, anchor = 0;
    std::uint32_t preedit_seat = 0;
    int preedit_cursor = 0, preedit_end = 0;
    bool accessible_hidden = false;
    bool enabled = true, wrap = false, ellipsize = false, password = false, horizontal = false, thumb = false, jump = false;

    double inner_length() const { return std::max(0.0, (horizontal ? box.w : box.h) - 2 * padding); }
    double scroll_limit() const { return std::max(0.0, scroll_extent - inner_length()); }

    void invalidate_text() {
        text_dirty = true;
        natural_text_width = -1;
    }
};

struct PopupPlacement {
    int x = 0, y = 0, width = 0, height = 0;
};

struct SurfaceFocus {
    bool focused = false, within = false;
    bool operator==(const SurfaceFocus&) const = default;
};

struct ActivationRequest {
    Gui& gui;
    xdg_activation_token_v1* native = nullptr;
    int callback = -2;
    std::string token;
    explicit ActivationRequest(Gui& gui) : gui(gui) {}
    ~ActivationRequest();
    ActivationRequest(const ActivationRequest&) = delete;
    ActivationRequest& operator=(const ActivationRequest&) = delete;
};

struct Surface {
    explicit Surface(Gui& owner);
    ~Surface();
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    Gui* const gui;
    const std::uint64_t id;
    std::uint64_t revision = 0;
    Surface* parent = nullptr;
    Surface* child = nullptr;
    std::uint64_t accessible_change = 1;
    wl_surface* native = nullptr;
    xdg_surface* xdg = nullptr;
    xdg_toplevel* toplevel = nullptr;
    zxdg_imported_v2* imported_parent = nullptr;
    xdg_dialog_v1* dialog = nullptr;
    std::unique_ptr<ActivationRequest> activation;
    std::string activation_token;
    xdg_popup* popup = nullptr;
    zwlr_layer_surface_v1* layer = nullptr;
    ext_session_lock_surface_v1* lock = nullptr;
    zwp_idle_inhibitor_v1* idle_inhibitor = nullptr;
    wp_viewport* viewport = nullptr;
    wp_fractional_scale_v1* fractional = nullptr;
    hyprland_focus_grab_v1* grab = nullptr;
    std::uint64_t grab_generation = 0;
    std::uint64_t input_generation = 0;
    wl_callback* frame = nullptr;
    std::uint32_t popup_grab_seat = 0, popup_grab_serial = 0;
    std::vector<std::uint32_t> outputs;
    std::vector<Element> elements;
    std::vector<int> named_elements, image_elements, scroll_elements, range_elements;
    std::vector<int> pending_text;
    int width = 0, height = 0, pending_width = 0, pending_height = 0;
    PopupPlacement popup_placement;
    int popup_x = 0, popup_y = 0, pending_popup_x = 0, pending_popup_y = 0;
    std::uint32_t configure_serial = 0;
    std::uint32_t output = 0;
    SurfaceFocus reported_focus;
    int scale_120 = 120;
    int focused = -1;
    std::optional<PangoRectangle> caret;
    struct PointerPress {
        std::uint32_t seat, serial;
        bool touch;
        double drag_offset;
    };
    struct KeyPress {
        std::uint32_t seat, code, serial;
    };
    std::optional<PointerPress> pointer_press;
    std::optional<KeyPress> key_press;
    bool focus_visible = false;
    bool closed = false, configured = false, dirty = true, waiting_buffer = false;
    enum class ImageWork { idle, changed, loading };
    ImageWork image_work = ImageWork::idle;
    bool configure_pending = false, close_pending = false, grab_pending = false;
    bool mapped = false, commit_pending = false, popup_reposition_pending = false;
    bool dismiss_focus_loss = false, dismiss_escape = false, dismiss_grab_cleared = false, focus_seen = false;
    const char* close_reason = nullptr;
    int on_configure = -2, on_frame = -2, on_close = -2, on_grab_cleared = -2, on_input = -2, on_focus_change = -2;
    std::size_t content_bytes = 0;

    double scale() const { return scale_120 / 120.0; }
    bool frame_ready() const { return configured && !frame && !waiting_buffer && !closed && !close_pending; }
    bool layout_pending() const {
        return !pending_text.empty() ||
            (!elements.empty() && (elements.front().measured_width != width || elements.front().arrange_dirty));
    }
};

struct Buffer {
    Gui* gui = nullptr;
    std::uint64_t surface = 0;
    wl_buffer* native = nullptr;
    cairo_surface_t* cairo = nullptr;
    void* mapping = nullptr;
    std::size_t bytes = 0;
    int width = 0, height = 0;
    bool busy = false;
    std::array<Box, 4> damage;
    std::size_t damage_count = 0;
    void add_damage(Box box);
    double damaged_area() const;
    ~Buffer();
};

struct OutputState {
    std::string name, description, make, model;
    int scale = 1, transform = 0, pixel_width = 0, pixel_height = 0, refresh_mhz = 0;
    int physical_width = 0, physical_height = 0;
    int x = 0, y = 0, width = 0, height = 0;
    bool logical = false;
    bool operator==(const OutputState&) const = default;
};

struct Output {
    Gui* gui = nullptr;
    wl_output* native = nullptr;
    zxdg_output_v1* logical = nullptr;
    zwlr_output_power_v1* power = nullptr;
    std::optional<bool> powered;
    bool power_failed = false;
    std::uint32_t id = 0;
    OutputState state, pending;
    bool ready = false;
};

struct Offer {
    wl_data_offer* native = nullptr;
    ext_data_control_offer_v1* control = nullptr;
    std::vector<std::string> types;
    Gui* gui = nullptr;
    std::uint32_t actions = 0, action = 0;
    bool sensitive = false;
    void add_type(const char* mime);
    ~Offer();
};
extern const ext_data_control_offer_v1_listener control_offer_listener;

struct ClipboardPayload {
    std::string data;
    int file = -1;
    std::size_t file_size = 0;
    std::size_t size() const { return file >= 0 ? file_size : data.size(); }
    ~ClipboardPayload();
};
struct ClipboardFormat {
    std::string mime;
    std::shared_ptr<ClipboardPayload> payload;
};

struct ControlledSelection {
    ext_data_control_source_v1* source = nullptr;
    Offer* offer = nullptr;
    std::vector<ClipboardFormat> formats;
    std::uint64_t revision = 0;
};

struct Seat {
    struct Contact {
        std::uint64_t surface;
        int id;
        double x, y;
    };

    Gui* gui = nullptr;
    std::uint32_t id = 0;
    wl_seat* native = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    wl_touch* touch = nullptr;
    wp_cursor_shape_device_v1* cursor_shape = nullptr;
    zwp_text_input_v3* ime = nullptr;
    wl_data_device* data_device = nullptr;
    wl_data_source* source = nullptr;
    std::vector<ClipboardFormat> clipboard;
    std::vector<std::unique_ptr<Offer>> offers;
    Offer* selection = nullptr;
    ext_data_control_device_v1* control = nullptr;
    std::vector<std::unique_ptr<Offer>> control_offers;
    std::array<ControlledSelection, 2> selections;
    bool primary_available = false;
    wl_data_source* drag_source = nullptr;
    std::vector<ClipboardFormat> drag_formats;
    Offer* drag_offer = nullptr;
    std::uint64_t drag_surface = 0, drag_revision = 0;
    std::uint32_t drag_serial = 0;
    bool drag_dropped = false, drag_accepted = false;
    xkb_state* keys = nullptr;
    xkb_compose_state* compose = nullptr;
    std::uint64_t pointer_surface = 0, ime_surface = 0;
    std::uint64_t ime_revision = 0, ime_edit = 0, ime_applied_edit = 0;
    std::uint64_t keyboard_generation = 0;
    std::array<std::uint64_t, regular_surface_limit + 1> keyboard_tree{};
    std::uint64_t keyboard_surface() const { return keyboard_tree.front(); }
    std::array<int, 4> ime_cursor{};
    int ime_element = -1;
    std::uint32_t ime_serial = 0, repeat_key = 0, serial = 0;
    double x = 0, y = 0;
    int repeat_rate = 0, repeat_delay = 0;
    std::optional<Contact> contact;
    std::optional<std::chrono::steady_clock::time_point> repeat_at;
    bool ime_enabled = false, ime_blocked = false, ime_surrounding = false, commit_set = false;
    std::string preedit, commit;
    int preedit_cursor = 0, preedit_end = 0;
    std::uint32_t delete_before = 0, delete_after = 0;
};

struct Input {
    enum class Type { motion, leave, button, axis, key, focus, blur, ime, ime_leave,
        drag_enter, drag_motion, drag_leave, drop } type = Type::motion;
    std::uint64_t surface = 0, revision = 0, generation = 0, keyboard_generation = 0;
    std::uint32_t seat = 0, serial = 0, key = 0, code = 0;
    double x = 0, y = 0, delta = 0;
    bool pressed = false, shift = false, ctrl = false, alt = false, touch = false, horizontal = false, repeated = false;
    std::string text{}, preedit{};
    int element = -1, preedit_cursor = 0, preedit_end = 0;
    bool commit_set = false;
    std::uint32_t before = 0, after = 0;
    std::uint64_t offer = 0;

    bool lifecycle() const {
        return type == Type::leave || type == Type::focus || type == Type::blur || type == Type::ime_leave;
    }
    bool drag() const {
        return type == Type::drag_enter || type == Type::drag_motion || type == Type::drag_leave || type == Type::drop;
    }
    bool matches_pointer(const Surface& s) const {
        return s.pointer_press && s.pointer_press->seat == seat && s.pointer_press->touch == touch;
    }
    bool matches_key(const Surface& s) const {
        return s.key_press && s.key_press->seat == seat && s.key_press->code == code;
    }
};

struct Transfer {
    int fd = -1, callback = -2;
    std::shared_ptr<const ClipboardPayload> source;
    std::unique_ptr<host::AtomicFileWriter> destination;
    std::string data, error;
    std::size_t offset = 0, limit = 1024 * 1024;
    std::uint64_t surface = 0, revision = 0, edit_revision = 0;
    int element = -1;
    std::unique_ptr<Offer> drop;
};

struct Clipboard {
    bool active = false, pending = false;
    int callback = -2;
    std::vector<Transfer> transfers;
    std::size_t wait_offset = 0, wait_count = 0;
    void prepare(WaitSet& wait);
    void read(const WaitSet& wait);
    void close(lua_State* lua);
};

struct Gui {
    RuntimeContext& owner;
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* shell = nullptr;
    zxdg_importer_v2* importer = nullptr;
    xdg_activation_v1* activation = nullptr;
    xdg_wm_dialog_v1* dialogs = nullptr;
    zxdg_output_manager_v1* output_manager = nullptr;
    zwlr_layer_shell_v1* layers = nullptr;
    wp_viewporter* viewporter = nullptr;
    wp_fractional_scale_manager_v1* fractions = nullptr;
    wp_cursor_shape_manager_v1* cursors = nullptr;
    zwp_text_input_manager_v3* text_input = nullptr;
    wl_data_device_manager* data = nullptr;
    ext_data_control_manager_v1* data_control = nullptr;
    zwp_virtual_keyboard_manager_v1* virtual_keyboard = nullptr;
    zwlr_virtual_pointer_manager_v1* virtual_pointer = nullptr;
    std::uint32_t virtual_keyboard_name = 0, virtual_pointer_name = 0;
    std::uint32_t data_control_name = 0;
    Clipboard clipboard;
    hyprland_focus_grab_manager_v1* focus_grabs = nullptr;
    xkb_context* xkb = nullptr;
    xkb_compose_table* compose = nullptr;
    PangoContext* text_context = nullptr;
    std::array<std::unique_ptr<Surface>, regular_surface_limit + lock_surface_limit> surface_slots;
    std::span<std::unique_ptr<Surface>> surfaces;
    std::unique_ptr<WindowCatalog> windows;
    std::unique_ptr<struct Portal> portal;
    std::unique_ptr<struct SessionLock> session_lock;
    std::unique_ptr<struct Displays> displays;
    ext_session_lock_manager_v1* lock_manager = nullptr;
    std::uint32_t lock_manager_name = 0;
    ext_idle_notifier_v1* idle_notifier = nullptr;
    zwp_idle_inhibit_manager_v1* idle_inhibit_manager = nullptr;
    std::uint32_t idle_notifier_name = 0, idle_inhibit_manager_name = 0;
    std::vector<std::shared_ptr<struct IdleNotification>> idle_notifications;
    std::unique_ptr<struct Accessibility> accessibility;
    hyprland_input_capture_manager_v1* input_capture_manager = nullptr;
    std::uint32_t input_capture_manager_name = 0;
    ext_image_copy_capture_manager_v1* capture_manager = nullptr;
    ext_output_image_capture_source_manager_v1* output_capture_manager = nullptr;
    hyprland_workspace_image_capture_source_manager_v1* workspace_capture_manager = nullptr;
    ext_workspace_manager_v1* capture_workspaces = nullptr;
    std::uint32_t capture_manager_name = 0, output_capture_manager_name = 0, workspace_capture_manager_name = 0, capture_workspaces_name = 0;
    std::vector<std::unique_ptr<WorkspaceCaptureTarget>> capture_targets;
    std::vector<std::unique_ptr<WorkspaceCaptureGroup>> capture_groups;
    std::array<Capture*, 8> captures{};
    std::array<std::shared_ptr<CaptureBinding>, 8> capture_bindings;
    std::array<std::shared_ptr<struct MediaFileBinding>, 4> media;
    std::vector<std::shared_ptr<struct ImageLoadBinding>> image_loads;
    std::weak_ptr<Image> last_load;
    std::size_t image_mismatch = 0;
    std::size_t capture_bytes = 0;
    bool capture_workspaces_ready = false;
    std::vector<std::unique_ptr<Buffer>> buffers;
    std::vector<std::unique_ptr<Output>> outputs;
    std::vector<std::unique_ptr<Seat>> seats;
    static constexpr std::size_t event_limit = 256;
    std::vector<Input> events;
    std::size_t buffer_bytes = 0, wait_offset = static_cast<std::size_t>(-1);
    std::uint64_t next_surface = 0;
    std::uint32_t protocols = 0;
    bool read_prepared = false, outputs_pending = true, focus_pending = false, stopping = false;
    const char* error = nullptr;
    int on_outputs = -2;
    struct {
        Seat* seat = nullptr;
        std::uint32_t serial = 0;
        std::uint64_t surface = 0;
        bool press = false;
    } input;
    Images images;
    explicit Gui(RuntimeContext& state);
    ~Gui();
    void cancel_read() noexcept {
        if (std::exchange(read_prepared, false)) wl_display_cancel_read(display);
    }
};

bool start_gui(RuntimeContext& state);
void open_gui(lua_State* lua);
void prepare_gui(Gui& gui, WaitSet& wait);
void read_gui(Gui& gui, const WaitSet& wait);
int dispatch_gui(Gui& gui, const WaitSet& wait);
void close_gui(Gui& gui) noexcept;
void begin_gui_shutdown(Gui& gui);
bool advance_gui_shutdown(Gui& gui);

template<class Function>
void protocol(Gui& gui, Function&& function) noexcept {
    if (gui.error || gui.stopping) return;
    try { function(); }
    catch (...) { gui.error = "cannot retain Wayland event"; }
}

void dirty(Surface& surface);
enum Damage { unchanged, accessibility_changed, paint_changed, placement_changed, geometry_changed, shaping_changed };
void invalidate_element(Surface& surface, int index, Damage change = paint_changed);

inline bool is_control(Kind kind) {
    return kind == Kind::button || kind == Kind::toggle || kind == Kind::slider || kind == Kind::input;
}

inline bool focusable(const Element& element) {
    return element.enabled && is_control(element.kind);
}

inline bool valid_text(std::string_view text, std::size_t limit = max_text) {
    return text.empty() || (text.size() <= limit && g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr));
}

inline bool text_boundary(std::string_view text, std::int64_t offset) {
    if (offset < 0 || static_cast<std::size_t>(offset) > text.size()) return false;
    const auto index = static_cast<std::size_t>(offset);
    return index == text.size() || (static_cast<unsigned char>(text[index]) & 0xc0) != 0x80;
}

Surface* find_surface(Gui& gui, std::uint64_t id);
Gui& gui_state(lua_State* lua);
void push_handle(lua_State* lua, Handle value, const char* type);
void focus(Surface& surface, int index);
void close_surface(Surface& surface);
void request_surface_close(Surface& surface, const char* reason = nullptr);
void cancel_surface_input(Surface& surface, bool descendants = false);
SurfaceFocus surface_focus(const Surface& surface);
int dispatch_closes(Gui& gui);
int dispatch_activation(Surface& surface);
void retire_surface(std::unique_ptr<Surface>& slot);
void reposition_popup(Surface& surface);
void initialize_popup(Surface& surface);
int notify_surface(Surface& surface, const int& callback, std::optional<std::uint64_t> grab_generation = {});
int notify_element(Surface& surface, int index);
int control_at(const Surface& surface, double x, double y);
void register_surfaces(lua_State* lua);

void layout(Surface& surface);
void ensure_text_layout(Gui& gui, Element& element);
void reveal_focus(Surface& surface, bool native);
int layout_index(const Element& element, int index);
void render(Surface& surface);
wl_buffer* create_shm_buffer(wl_shm* shm, int width, int height, std::uint32_t format, void*& mapping);

extern const wl_seat_listener seat_listener;
extern const wl_keyboard_listener keyboard_listener;
void enqueue(Seat& seat, Input event);
void cancel_touch(Seat& seat);
void attach_seat_services(Seat& seat);
void destroy_seat(Seat& seat);
void update_ime(Seat& seat);
int dispatch_input(Gui& gui);
int dispatch_clipboard(Gui& gui);
int dispatch_scroll(Surface& surface);
void toggle(Surface& surface, int index);
bool change_range(Surface& surface, int index, double value);
void set_selection(Surface& surface, int index, int anchor, int cursor);
bool replace_text(Surface& surface, Element& element, int begin, int end, std::string_view inserted);
void transfer_io(Transfer& transfer, short events);
void register_clipboard(lua_State* lua);

}
