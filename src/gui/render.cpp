#include "gui.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

namespace hyprworks::lua {

namespace {

constexpr std::size_t max_buffer_bytes = 256 * 1024 * 1024;

Box intersect(Box a, Box b) {
    const auto x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0.0, std::min(a.x + a.w, b.x + b.w) - x),
        std::max(0.0, std::min(a.y + a.h, b.y + b.h) - y)};
}

void text_layout(Gui& gui, Element& element, double width) {
    if (!element.layout) {
        if (!gui.text_context) {
            auto* fonts = pango_cairo_font_map_new();
            if (!fonts) throw std::runtime_error("cannot initialize Pango font map");
            gui.text_context = pango_font_map_create_context(fonts);
            g_object_unref(fonts);
            if (!gui.text_context) throw std::runtime_error("cannot initialize Pango");
        }
        element.layout = pango_layout_new(gui.text_context);
        auto* font = pango_font_description_from_string(element.font.c_str());
        pango_layout_set_font_description(element.layout, font); pango_font_description_free(font);
        element.text_dirty = true;
    }
    const int text_width = width < 0 || (!element.wrap && !element.ellipsize) ? -1 :
        static_cast<int>(std::clamp(width, 0.0, 16384.0) * PANGO_SCALE);
    pango_layout_set_width(element.layout, text_width);
    if (!element.text_dirty) return;
    std::string display;
    if (element.kind == Kind::input && element.text.empty() && element.preedit.empty()) {
        pango_layout_set_text(element.layout, element.placeholder.data(), static_cast<int>(element.placeholder.size()));
    } else if (element.password) {
        const auto count = g_utf8_strlen(element.text.c_str(), -1);
        display.reserve(static_cast<std::size_t>(count) * element.mask.size());
        for (glong i = 0; i < count; ++i) display += element.mask;
        pango_layout_set_text(element.layout, display.data(), static_cast<int>(display.size()));
    } else if (element.kind == Kind::input && !element.preedit.empty()) {
        display = element.text;
        display.insert(static_cast<std::size_t>(element.cursor), element.preedit);
        pango_layout_set_text(element.layout, display.data(), static_cast<int>(display.size()));
    } else pango_layout_set_text(element.layout, element.text.data(), static_cast<int>(element.text.size()));
    pango_layout_set_single_paragraph_mode(element.layout, element.kind == Kind::input && !element.wrap);
    if (element.preedit.empty()) pango_layout_set_attributes(element.layout, nullptr);
    else {
        auto* attributes = pango_attr_list_new();
        auto* underline = pango_attr_underline_new(PANGO_UNDERLINE_SINGLE);
        underline->start_index = static_cast<unsigned>(element.cursor);
        underline->end_index = underline->start_index + static_cast<unsigned>(element.preedit.size());
        pango_attr_list_insert(attributes, underline);
        pango_layout_set_attributes(element.layout, attributes);
        pango_attr_list_unref(attributes);
    }
    pango_layout_set_wrap(element.layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_alignment(element.layout, static_cast<PangoAlignment>(element.align));
    pango_layout_set_ellipsize(element.layout,
        element.ellipsize && !element.wrap && element.kind != Kind::input ? PANGO_ELLIPSIZE_END : PANGO_ELLIPSIZE_NONE);
    element.text_dirty = false;
}

int natural_text_width(Gui& gui, Element& element) {
    if (element.natural_text_width < 0) {
        text_layout(gui, element, -1);
        pango_layout_get_pixel_size(element.layout, &element.natural_text_width, nullptr);
    }
    return element.natural_text_width;
}

bool horizontal_flow(const Element& element) {
    return element.kind == Kind::row || (element.kind == Kind::scroll && element.horizontal);
}

double intrinsic_width(Surface& surface, int index) {
    auto& elements = surface.elements;
    auto& element = elements[static_cast<std::size_t>(index)];
    if (element.width >= 0) return element.width;
    if (element.intrinsic_width >= 0) return element.intrinsic_width;
    element.measured_width = -1;
    double width = 0;
    if (!element.font.empty()) {
        width = natural_text_width(*surface.gui, element);
    } else if (element.image) {
        if (element.image->icon_size) width = element.image->icon_size;
        else if (element.image->ready() && element.image->surface) width = element.image->width / surface.scale();
    }
    const bool horizontal = horizontal_flow(element);
    int count = 0;
    for (int child = index + 1; child < element.end; child = elements[static_cast<std::size_t>(child)].end) {
        const auto child_width = intrinsic_width(surface, child);
        if (horizontal) width += child_width;
        else width = std::max(width, child_width);
        ++count;
    }
    if (horizontal) width += std::max(0, count - 1) * element.gap;
    element.intrinsic_width = width + element.padding * 2;
    return element.intrinsic_width;
}

void measure(Surface& surface, int index, double width) {
    auto& elements = surface.elements;
    auto& element = elements[static_cast<std::size_t>(index)];
    element.measured_width = width; element.arrange_dirty = true;
    const double inner = std::max(0.0, width - element.padding * 2);
    double height = 0;
    if (!element.font.empty() && (element.height < 0 || element.layout)) {
        text_layout(*surface.gui, element, inner);
        if (element.height < 0) {
            int pixels;
            pango_layout_get_pixel_size(element.layout, nullptr, &pixels);
            height = pixels;
        }
    } else if (element.image) {
        if (element.image->icon_size) height = element.image->icon_size;
        else if (element.image->ready() && element.image->surface) height = element.image->height / surface.scale();
    }
    double available = inner, growth = 0;
    const bool horizontal = horizontal_flow(element);
    const bool vertical = element.kind == Kind::column || (element.kind == Kind::scroll && !element.horizontal);
    if (element.kind == Kind::row) {
        double used = 0;
        int count = 0;
        for (int child = index + 1; child < element.end; child = elements[static_cast<std::size_t>(child)].end) {
            const auto& item = elements[static_cast<std::size_t>(child)];
            if (item.grow > 0) growth += item.grow;
            else used += intrinsic_width(surface, child);
            ++count;
        }
        available = std::max(0.0, inner - used - element.gap * std::max(0, count - 1));
    }
    double content_width = 0;
    int count = 0;
    element.has_growing_children = false;
    for (int child = index + 1; child < element.end; child = elements[static_cast<std::size_t>(child)].end) {
        auto& item = elements[static_cast<std::size_t>(child)];
        if (item.grow > 0) element.has_growing_children = true;
        double child_width = inner;
        if (element.kind == Kind::row && item.grow > 0) child_width = available * item.grow / growth;
        else if (item.width >= 0) child_width = item.width;
        else if (horizontal || item.halign) child_width = intrinsic_width(surface, child);
        if (item.measured_width != child_width) measure(surface, child, child_width);
        if (vertical) height += item.measured_height;
        else height = std::max(height, item.measured_height);
        if (element.kind == Kind::scroll && horizontal) content_width += child_width;
        ++count;
    }
    const double gaps = element.gap * std::max(0, count - 1);
    if (vertical) height += gaps;
    if (element.kind == Kind::scroll) element.scroll_extent = horizontal ? content_width + gaps : height;
    element.measured_height = element.height >= 0 ? element.height : height + 2 * element.padding;
}

void damage(Surface& surface, Box box) {
    if (box.w <= 0 || box.h <= 0) return;
    surface.dirty = true;
    for (auto& buffer : surface.gui->buffers)
        if (buffer->surface == surface.id) buffer->add_damage(box);
}

Box content_box(const Element& element) {
    const auto box = element.box;
    return {box.x + element.padding, box.y + element.padding,
        std::max(0.0, box.w - element.padding * 2), std::max(0.0, box.h - element.padding * 2)};
}

double aligned_x(Box inner, const Element& item) {
    if (item.halign < 2) return inner.x;
    return inner.x + (inner.w - item.measured_width) * (item.halign == 2 ? 0.5 : 1);
}

void arrange_children(Surface& surface, int index, Box clip);

void arrange(Surface& surface, int index, Box box, Box clip) {
    auto& element = surface.elements[static_cast<std::size_t>(index)];
    const auto next_clip = intersect(box, clip);
    if (element.box != box || element.clip != next_clip) {
        damage(surface, element.clip);
        damage(surface, next_clip);
        element.box = box;
        element.clip = next_clip;
    } else if (!element.arrange_dirty) return;
    element.arrange_dirty = false;
    if (element.kind == Kind::scroll) element.scroll = std::clamp(element.scroll, 0.0, element.scroll_limit());
    if (element.end > index + 1 && element.target_index < 0) arrange_children(surface, index, clip);
}

void arrange_children(Surface& surface, int index, Box clip) {
    auto& elements = surface.elements;
    auto& element = elements[static_cast<std::size_t>(index)];
    const auto inner = content_box(element);
    double used = 0, growth = 0; int count = 0;
    const bool horizontal = horizontal_flow(element);
    const bool vertical = element.kind == Kind::column || (element.kind == Kind::scroll && !element.horizontal);
    if (element.kind == Kind::column && element.has_growing_children) {
        for (int child = index + 1; child < element.end; child = elements[static_cast<std::size_t>(child)].end) {
            const auto& item = elements[static_cast<std::size_t>(child)];
            if (item.grow > 0) growth += item.grow;
            else used += item.measured_height;
            ++count;
        }
        used += element.gap * std::max(0, count - 1);
    }
    double offset = element.kind == Kind::scroll ? -element.scroll : 0;
    const auto child_clip = intersect(inner, clip);
    for (int child = index + 1; child < element.end; child = elements[static_cast<std::size_t>(child)].end) {
        auto& item = elements[static_cast<std::size_t>(child)];
        Box child_box{inner.x, inner.y, item.measured_width, item.height >= 0 ? item.height : item.valign ? item.measured_height : inner.h};
        if (horizontal) { child_box.x += offset; offset += child_box.w + element.gap; }
        else if (vertical) {
            child_box.y += offset;
            child_box.h = item.grow > 0 && growth > 0 ? std::max(0.0, inner.h - used) * item.grow / growth : item.measured_height;
            offset += child_box.h + element.gap;
        }
        if (!horizontal) child_box.x = aligned_x(inner, item);
        if (!vertical && item.valign >= 2) child_box.y += (inner.h - child_box.h) * (item.valign == 2 ? 0.5 : 1);
        child_box.x += item.x; child_box.y += item.y;
        if (element.kind == Kind::slider && child == element.thumb_index) {
            const double track = element.inner_length();
            double length = element.horizontal ? child_box.w : child_box.h;
            if (element.target_index >= 0 && (element.horizontal ? item.width : item.height) < 0) {
                const auto& target = elements[static_cast<std::size_t>(element.target_index)];
                const double viewport = target.inner_length();
                length = target.scroll_extent > viewport ? track * viewport / target.scroll_extent : track;
            }
            length = std::clamp(length, 0.0, track);
            if (element.horizontal) {
                child_box.x = inner.x + (track - length) * element.value;
                child_box.w = length;
            } else {
                child_box.y = inner.y + (track - length) * element.value;
                child_box.h = length;
            }
        }
        arrange(surface, child, child_box, child_clip);
    }
}

void color(cairo_t* cr, std::uint32_t rgba) {
    cairo_set_source_rgba(cr, (rgba >> 24) / 255.0, ((rgba >> 16) & 255) / 255.0, ((rgba >> 8) & 255) / 255.0, (rgba & 255) / 255.0);
}

void rounded(cairo_t* cr, Box box, double radius) {
    const double r = std::min({radius, box.w / 2, box.h / 2});
    if (r <= 0) {
        cairo_rectangle(cr, box.x, box.y, box.w, box.h);
        return;
    }
    constexpr double pi = 3.14159265358979323846;
    cairo_new_sub_path(cr);
    cairo_arc(cr, box.x + box.w - r, box.y + r, r, -pi / 2, 0);
    cairo_arc(cr, box.x + box.w - r, box.y + box.h - r, r, 0, pi / 2);
    cairo_arc(cr, box.x + r, box.y + box.h - r, r, pi / 2, pi);
    cairo_arc(cr, box.x + r, box.y + r, r, pi, pi * 1.5);
    cairo_close_path(cr);
}

void paint(Surface& surface, cairo_t* cr, std::span<const Box> damage) {
    const bool flat = !surface.lock && !surface.elements.empty() && surface.elements.front().radius == 0;
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (flat) color(cr, surface.elements.front().background);
    else cairo_set_source_rgba(cr, 0, 0, 0, surface.lock ? 1 : 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    const int outlined = surface.focus_visible ? surface.focused : -1;
    for (std::size_t index = 0; index < surface.elements.size(); ++index) {
        auto& element = surface.elements[index];
        const auto box = element.box;
        const auto clip = element.clip;
        if (clip.w <= 0 || clip.h <= 0 || std::ranges::none_of(damage, [&](Box rect) {
            return clip.x < rect.x + rect.w && clip.y < rect.y + rect.h &&
                clip.x + clip.w > rect.x && clip.y + clip.h > rect.y;
        })) {
            index = static_cast<std::size_t>(element.end - 1);
            continue;
        }
        if (!element.font.empty()) ensure_text_layout(*surface.gui, element);
        const auto background = index == 0 && flat ? 0u : element.background;
        const bool border = element.border_width > 0 && (element.border_color & 255);
        const bool outline = static_cast<int>(index) == outlined && element.focus_width > 0 && (element.focus_color & 255);
        if (!(background & 255) && !border && !outline && !element.layout && !element.image) continue;
        cairo_save(cr);
        cairo_rectangle(cr, element.clip.x, element.clip.y, element.clip.w, element.clip.h); cairo_clip(cr);
        if (background & 255) {
            color(cr, background);
            rounded(cr, box, element.radius); cairo_fill(cr);
        }
        if (border) {
            const double inset = element.border_width / 2;
            color(cr, element.border_color); cairo_set_line_width(cr, element.border_width);
            rounded(cr, {box.x + inset, box.y + inset, std::max(0.0, box.w - 2 * inset),
                std::max(0.0, box.h - 2 * inset)}, element.radius);
            cairo_stroke(cr);
        }
        if (element.image && element.image->ready() && element.image->surface) {
            const auto& image = *element.image;
            const double factor = std::min(box.w / image.width, box.h / image.height);
            cairo_save(cr);
            cairo_translate(cr, box.x + (box.w - image.width * factor) / 2, box.y + (box.h - image.height * factor) / 2);
            if (factor > 0) {
                cairo_scale(cr, factor, factor); cairo_set_source_surface(cr, image.surface, 0, 0);
                cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR); cairo_paint(cr);
            }
            cairo_restore(cr);
        }
        if (element.layout) {
            double x = box.x + element.padding;
            double y = box.y + element.padding;
            if (element.kind != Kind::input && !element.wrap && !element.ellipsize && element.align) {
                const auto width = natural_text_width(*surface.gui, element);
                x += (box.w - element.padding * 2 - width) * (element.align == 1 ? 0.5 : 1);
            }
            cairo_rectangle(cr, x, y, std::max(0.0, box.w - element.padding * 2), std::max(0.0, box.h - element.padding * 2));
            cairo_clip(cr);
            double offset = 0;
            if (element.kind == Kind::input) {
                if (element.wrap) y -= element.scroll;
                else offset = element.scroll;
                if ((element.cursor != element.anchor && element.preedit.empty()) ||
                    (!element.preedit.empty() && element.preedit_cursor >= 0 && element.preedit_end >= 0 && element.preedit_cursor != element.preedit_end)) {
                    const int begin = element.preedit.empty() ? std::min(element.cursor, element.anchor) : element.cursor + std::min(element.preedit_cursor, element.preedit_end);
                    const int end = element.preedit.empty() ? std::max(element.cursor, element.anchor) : element.cursor + std::max(element.preedit_cursor, element.preedit_end);
                    color(cr, element.selection_color);
                    auto* iter = pango_layout_get_iter(element.layout);
                    const int first = layout_index(element, begin), last = layout_index(element, end);
                    do {
                        auto* line = pango_layout_iter_get_line_readonly(iter);
                        if (line->start_index >= last) break;
                        if (line->start_index + line->length < first) continue;
                        int* ranges = nullptr, count = 0, top, bottom;
                        pango_layout_iter_get_line_yrange(iter, &top, &bottom);
                        pango_layout_line_get_x_ranges(line, first, last, &ranges, &count);
                        for (int i = 0; i < count; ++i)
                            cairo_rectangle(cr, x + ranges[i * 2] / double(PANGO_SCALE) - offset, y + top / double(PANGO_SCALE),
                                (ranges[i * 2 + 1] - ranges[i * 2]) / double(PANGO_SCALE), (bottom - top) / double(PANGO_SCALE));
                        g_free(ranges);
                    } while (pango_layout_iter_next_line(iter));
                    pango_layout_iter_free(iter);
                    cairo_fill(cr);
                }
            }
            color(cr, element.kind == Kind::input && element.text.empty() && element.preedit.empty() ?
                element.placeholder_color : element.color);
            cairo_move_to(cr, x - offset, y); pango_cairo_show_layout(cr, element.layout);
            if (static_cast<int>(index) == surface.focused && surface.caret &&
                (element.preedit.empty() || element.preedit_cursor >= 0)) {
                const auto& cursor = *surface.caret;
                color(cr, element.caret_color);
                cairo_rectangle(cr, x + cursor.x / double(PANGO_SCALE) - offset, y + cursor.y / double(PANGO_SCALE),
                    element.caret_width, cursor.height / double(PANGO_SCALE)); cairo_fill(cr);
            }
        }
        cairo_restore(cr);
        if (outline) {
            cairo_save(cr);
            cairo_rectangle(cr, element.clip.x, element.clip.y, element.clip.w, element.clip.h); cairo_clip(cr);
            const double inset = element.focus_width / 2;
            color(cr, element.focus_color); cairo_set_line_width(cr, element.focus_width);
            rounded(cr, {box.x + inset, box.y + inset, std::max(0.0, box.w - element.focus_width),
                std::max(0.0, box.h - element.focus_width)}, element.radius);
            cairo_stroke(cr); cairo_restore(cr);
        }
    }
}

const wl_buffer_listener buffer_listener{
    .release = [](void* data, wl_buffer*) {
        auto& buffer = *static_cast<Buffer*>(data);
        auto& gui = *buffer.gui;
        buffer.busy = false;
        for (auto& surface : gui.surfaces) if (surface) surface->waiting_buffer = false;
        if (!find_surface(gui, buffer.surface))
            std::erase_if(gui.buffers, [&](const auto& item) { return item.get() == data; });
    }
};
const wl_callback_listener frame_listener{
    .done = [](void* data, wl_callback* callback, std::uint32_t) {
        auto& surface = *static_cast<Surface*>(data);
        wl_callback_destroy(callback); surface.frame = nullptr;
    }
};

void commit_frame(Surface& surface) {
    surface.frame = wl_surface_frame(surface.native);
    if (!surface.frame) throw std::runtime_error("cannot create frame callback");
    wl_callback_add_listener(surface.frame, &frame_listener, &surface);
    wl_surface_commit(surface.native);
    surface.commit_pending = false;
}

}

void ensure_text_layout(Gui& gui, Element& element) {
    if (element.text_dirty)
        text_layout(gui, element, std::max(0.0, element.measured_width - 2 * element.padding));
}

static void invalidate_measurement(Surface& surface, int index) {
    for (int i = index; i >= 0; i = surface.elements[static_cast<std::size_t>(i)].parent) {
        auto& element = surface.elements[static_cast<std::size_t>(i)];
        element.measured_width = element.intrinsic_width = -1;
    }
}

static void invalidate_arrangement(Surface& surface, int index) {
    for (int i = index; i >= 0; i = surface.elements[static_cast<std::size_t>(i)].parent)
        surface.elements[static_cast<std::size_t>(i)].arrange_dirty = true;
}

void invalidate_element(Surface& surface, int index, Damage change) {
    if (change == unchanged) return;
    ++surface.accessible_change;
    if (index < 0 || change == accessibility_changed) return;
    if (surface.focused == index) surface.caret.reset();
    auto& target = surface.elements[static_cast<std::size_t>(index)];
    damage(surface, target.clip);
    if (change == paint_changed) return;
    if (change == shaping_changed) {
        if (target.text_dirty) return;
        target.invalidate_text();
        if (target.intrinsic_width < 0 && target.height >= 0) return;
        if (target.parent >= 0 && target.measured_width >= 0 && (target.intrinsic_width < 0 || target.end == index + 1)) {
            surface.pending_text.push_back(index);
            return;
        }
    } else if (change == placement_changed) {
        invalidate_arrangement(surface, index);
        return;
    }
    invalidate_measurement(surface, index);
}

void dirty(Surface& surface) {
    ++surface.accessible_change;
    surface.waiting_buffer = false;
    surface.dirty = true;
    if (!surface.elements.empty()) surface.elements.front().arrange_dirty = true;
    damage(surface, {0, 0, static_cast<double>(surface.width), static_cast<double>(surface.height)});
}

static void remeasure_text(Surface& surface, int index) {
    auto& elements = surface.elements;
    auto& element = elements[static_cast<std::size_t>(index)];
    if (element.measured_width < 0) return;
    const auto& parent = elements[static_cast<std::size_t>(element.parent)];
    const auto height = element.measured_height;
    const auto old_width = std::exchange(element.measured_width, -1);
    double width = old_width;
    if (element.intrinsic_width >= 0) {
        const auto previous = std::exchange(element.intrinsic_width, -1);
        const auto natural = intrinsic_width(surface, index);
        if (natural != previous) {
            if (!element.halign || parent.intrinsic_width >= 0 || horizontal_flow(parent) || parent.kind == Kind::slider) {
                invalidate_measurement(surface, element.parent);
                return;
            }
            width = natural;
        }
    }
    measure(surface, index, width);
    if (element.measured_height != height) {
        const bool auto_height = element.parent != 0 && parent.height < 0;
        if (auto_height || (parent.kind == Kind::scroll && !parent.horizontal)) invalidate_measurement(surface, element.parent);
        else invalidate_arrangement(surface, element.parent);
    } else if (old_width != width) {
        const auto inner = content_box(parent);
        arrange(surface, index, {aligned_x(inner, element) + element.x, element.box.y, width, element.box.h},
            intersect(inner, parent.clip));
    }
}

void layout(Surface& surface) {
    auto& elements = surface.elements;
    if (elements.empty()) return;
    if (surface.caret && !surface.layout_pending()) return;
    surface.caret.reset();
    for (int index : surface.pending_text) remeasure_text(surface, index);
    surface.pending_text.clear();
    if (elements.front().measured_width != surface.width) measure(surface, 0, surface.width);
    if (elements.front().arrange_dirty) {
        arrange(surface, 0, {0, 0, static_cast<double>(surface.width), static_cast<double>(surface.height)},
            {0, 0, static_cast<double>(surface.width), static_cast<double>(surface.height)});
        for (const int index : surface.range_elements) {
            auto& range = elements[static_cast<std::size_t>(index)];
            if (range.target_index < 0) continue;
            const auto& target = elements[static_cast<std::size_t>(range.target_index)];
            const double limit = target.scroll_limit();
            range.value = limit > 0 ? target.scroll / limit : 0;
            arrange_children(surface, index, range.clip);
        }
    }
    if (surface.focused < 0) return;
    auto& editor = elements[static_cast<std::size_t>(surface.focused)];
    if (editor.kind != Kind::input) return;
    ensure_text_layout(*surface.gui, editor);
    const auto preedit = std::clamp(editor.preedit_cursor, 0, static_cast<int>(editor.preedit.size()));
    auto& cursor = surface.caret.emplace();
    pango_layout_get_cursor_pos(editor.layout, layout_index(editor, editor.cursor + preedit), &cursor, nullptr);
    const double position = std::max(0.0, (editor.wrap ? cursor.y : cursor.x) / double(PANGO_SCALE));
    const double extent = editor.wrap ? editor.box.h - cursor.height / double(PANGO_SCALE) : editor.box.w - editor.caret_width;
    const double visible = std::max(0.0, extent - editor.padding * 2);
    const double scroll = std::clamp(editor.scroll, std::max(0.0, position - visible), position);
    if (editor.scroll != scroll) {
        editor.scroll = scroll;
        damage(surface, editor.clip);
    }
}

void reveal_focus(Surface& surface, bool native) {
    layout(surface);
    if (surface.scroll_elements.empty()) return;
    auto& elements = surface.elements;
    const auto& focused = elements[static_cast<std::size_t>(surface.focused)];
    auto target = focused.box;
    bool changed = false;
    for (int index = focused.parent; index >= 0; index = elements[static_cast<std::size_t>(index)].parent) {
        auto& element = elements[static_cast<std::size_t>(index)];
        const auto viewport = content_box(element);
        if (element.kind == Kind::scroll) {
            const double start = element.horizontal ? target.x : target.y;
            const double size = element.horizontal ? target.w : target.h;
            const double visible_start = element.horizontal ? viewport.x : viewport.y;
            const double visible_size = element.horizontal ? viewport.w : viewport.h;
            const double end = start + size, visible_end = visible_start + visible_size;
            double delta = 0;
            if (size <= visible_size) {
                if (start < visible_start) delta = start - visible_start;
                else if (end > visible_end) delta = end - visible_end;
            } else {
                if (start > visible_start) delta = start - visible_start;
                else if (end < visible_end) delta = end - visible_end;
            }
            const double next = std::clamp(element.scroll + delta, 0.0, element.scroll_limit());
            if (next != element.scroll) {
                if (native) {
                    if (!element.scroll_origin) element.scroll_origin = element.scroll;
                } else element.scroll_origin.reset();
                if (element.horizontal) target.x -= next - element.scroll;
                else target.y -= next - element.scroll;
                element.scroll = next;
                invalidate_element(surface, index, placement_changed);
                changed = true;
            }
        }
        target = intersect(target, viewport);
    }
    if (changed) layout(surface);
}

int layout_index(const Element& element, int index) {
    return element.password ? static_cast<int>(g_utf8_pointer_to_offset(element.text.c_str(), element.text.c_str() + index)) *
        static_cast<int>(element.mask.size()) : index;
}

void Buffer::add_damage(Box box) {
    const auto combined = [&](Box rect) {
        const double x = std::min(box.x, rect.x), y = std::min(box.y, rect.y);
        return Box{x, y, std::max(box.x + box.w, rect.x + rect.w) - x,
            std::max(box.y + box.h, rect.y + rect.h) - y};
    };
    for (std::size_t i = 0; i < damage_count;) {
        const auto& rect = damage[i];
        if (box.x >= rect.x && box.y >= rect.y &&
            box.x + box.w <= rect.x + rect.w && box.y + box.h <= rect.y + rect.h) return;
        if (box.x > rect.x + rect.w || box.y > rect.y + rect.h ||
            box.x + box.w < rect.x || box.y + box.h < rect.y) {
            ++i;
            continue;
        }
        box = combined(rect);
        damage[i] = damage[--damage_count];
    }
    if (damage_count < damage.size()) {
        damage[damage_count++] = box;
        return;
    }
    auto& closest = *std::ranges::min_element(damage, {}, [&](Box rect) {
        return combined(rect).area() - rect.area();
    });
    closest = combined(closest);
}

double Buffer::damaged_area() const {
    double area = 0;
    for (std::size_t i = 0; i < damage_count; ++i) area += damage[i].area();
    return area;
}

static void paint_buffer(Surface& surface, Buffer& buffer) {
    assert(!buffer.busy);
    if (!buffer.damage_count) return;
    const double sx = static_cast<double>(buffer.width) / surface.width, sy = static_cast<double>(buffer.height) / surface.height;
    auto pending = std::span(buffer.damage).first(buffer.damage_count);
    const std::unique_ptr<cairo_t, decltype(&cairo_destroy)> cr(cairo_create(buffer.cairo), cairo_destroy);
    for (auto& rect : pending) {
        const int left = std::clamp(static_cast<int>(std::floor(rect.x * sx)) - 1, 0, buffer.width);
        const int top = std::clamp(static_cast<int>(std::floor(rect.y * sy)) - 1, 0, buffer.height);
        const int right = std::clamp(static_cast<int>(std::ceil((rect.x + rect.w) * sx)) + 1, 0, buffer.width);
        const int bottom = std::clamp(static_cast<int>(std::ceil((rect.y + rect.h) * sy)) + 1, 0, buffer.height);
        cairo_rectangle(cr.get(), left, top, right - left, bottom - top);
        wl_surface_damage_buffer(surface.native, left, top, right - left, bottom - top);
        rect = {left / sx, top / sy, (right - left) / sx, (bottom - top) / sy};
    }
    cairo_clip(cr.get());
    cairo_scale(cr.get(), sx, sy);
    paint(surface, cr.get(), pending);
    if (cairo_status(cr.get()) != CAIRO_STATUS_SUCCESS) throw std::runtime_error(cairo_status_to_string(cairo_status(cr.get())));
    cairo_surface_flush(buffer.cairo);
    buffer.damage_count = 0;
}

wl_buffer* create_shm_buffer(wl_shm* shm, int width, int height, std::uint32_t format, void*& mapping) {
    const auto bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
    assert(!mapping && width > 0 && height > 0 && bytes <= INT32_MAX);
    const int fd = memfd_create("hyprworks-buffer", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) throw std::runtime_error("cannot create shared memory buffer");
    if (ftruncate(fd, static_cast<off_t>(bytes)) < 0 ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0) {
        close(fd); throw std::runtime_error("cannot set shared memory buffer size");
    }
    void* pixels = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) { close(fd); throw std::runtime_error("cannot map shared memory buffer"); }
    auto* pool = wl_shm_create_pool(shm, fd, static_cast<int>(bytes));
    close(fd);
    wl_buffer* buffer = nullptr;
    if (pool) {
        buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, format);
        wl_shm_pool_destroy(pool);
    }
    if (!buffer) { munmap(pixels, bytes); throw std::runtime_error("cannot create Wayland buffer"); }
    mapping = pixels;
    return buffer;
}

void render(Surface& surface) {
    if (!surface.frame_ready()) return;
    if (surface.dirty || surface.layout_pending()) layout(surface);
    if (!surface.dirty) {
        if (surface.commit_pending || surface.on_frame >= 0) commit_frame(surface);
        return;
    }
    auto& gui = *surface.gui;
    const auto pixels = [&](int size) { return std::max(1, (size * surface.scale_120 + 60) / 120); };
    const int width = pixels(surface.width), height = pixels(surface.height);
    if (width > 16384 || height > 16384) throw std::runtime_error("scaled surface dimensions exceed 16384");
    const auto bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
    if (bytes > max_buffer_bytes / 2) throw std::runtime_error("surface exceeds 128 MiB buffer limit");
    Buffer* buffer = nullptr;
    std::size_t count = 0;
    std::erase_if(gui.buffers, [&](auto& item) {
        return !item->busy && item->surface == surface.id && (item->width != width || item->height != height);
    });
    for (auto& item : gui.buffers) {
        if (item->surface != surface.id) continue;
        ++count;
        if (!item->busy && (!buffer || item->damaged_area() < buffer->damaged_area())) buffer = item.get();
    }
    if (!buffer) {
        if (count >= 3) { surface.waiting_buffer = true; return; }
        if (bytes > max_buffer_bytes - gui.buffer_bytes) {
            std::erase_if(gui.buffers, [](const auto& item) { return !item->busy; });
            if (bytes > max_buffer_bytes - gui.buffer_bytes) { surface.waiting_buffer = true; return; }
        }
        auto replacement = std::make_unique<Buffer>();
        replacement->gui = &gui; replacement->surface = surface.id;
        replacement->width = width; replacement->height = height;
        replacement->add_damage({0, 0, static_cast<double>(surface.width), static_cast<double>(surface.height)});
        replacement->native = create_shm_buffer(gui.shm, width, height, WL_SHM_FORMAT_ARGB8888, replacement->mapping);
        replacement->bytes = bytes; gui.buffer_bytes += bytes;
        wl_buffer_add_listener(replacement->native, &buffer_listener, replacement.get());
        replacement->cairo = cairo_image_surface_create_for_data(static_cast<unsigned char*>(replacement->mapping), CAIRO_FORMAT_ARGB32, width, height, width * 4);
        if (cairo_surface_status(replacement->cairo) != CAIRO_STATUS_SUCCESS) throw std::runtime_error("cannot create Cairo buffer");
        buffer = replacement.get(); gui.buffers.push_back(std::move(replacement));
    }
    paint_buffer(surface, *buffer);
    wl_surface_attach(surface.native, buffer->native, 0, 0);
    buffer->busy = true; surface.dirty = false;
    commit_frame(surface);
    surface.mapped = true;
    if (!surface.activation_token.empty()) {
        xdg_activation_v1_activate(gui.activation, surface.activation_token.c_str(), surface.native);
        surface.activation_token.clear();
    }
}

Buffer::~Buffer() {
    if (native) wl_buffer_destroy(native);
    if (cairo) cairo_surface_destroy(cairo);
    if (bytes) munmap(mapping, bytes);
    gui->buffer_bytes -= bytes;
}

}
