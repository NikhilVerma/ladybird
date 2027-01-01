/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/CharacterTypes.h>
#include <AK/HashMap.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <LibCore/Timer.h>
#include <LibGfx/Rect.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <LibWebView/MCP/PageMirror.h>
#include <LibWebView/ViewImplementation.h>

namespace WebView::MCP {

static constexpr auto refresh_timeout = AK::Duration::from_seconds(5);
static constexpr size_t longest_name_in_code_points = 300;
static constexpr size_t longest_name_from_content_in_code_points = 120;

static bool is_space(u32 code_point)
{
    return is_ascii_space(code_point) || code_point == 0xA0 || code_point == 0x200B || code_point == 0x2028 || code_point == 0x2029;
}

// Makes one line of a page's text: runs of white space become one space, and the ends are trimmed. A limit cuts the
// text after that many code points and marks the cut.
static String collapse_whitespace(StringView text, Optional<size_t> limit = {})
{
    StringBuilder builder;
    bool pending_space = false;
    size_t length = 0;
    for (auto code_point : Utf8View { text }) {
        if (is_space(code_point) || is_ascii_control(code_point)) {
            pending_space = true;
            continue;
        }
        if (limit.has_value() && length >= *limit) {
            builder.append("..."sv);
            break;
        }
        if (pending_space && !builder.is_empty()) {
            builder.append(' ');
            ++length;
        }
        pending_space = false;
        builder.append_code_point(code_point);
        ++length;
    }
    return builder.to_string_without_validation();
}

// Page text must not be able to end the block that marks it as untrusted.
static String neutralize_markers(String text)
{
    if (!text.contains("page-content"sv, CaseSensitivity::CaseInsensitive))
        return text;
    return MUST(text.replace("<"sv, "<\\"sv, ReplaceMode::All));
}

static String quoted(StringView collapsed_text)
{
    StringBuilder builder;
    builder.append('"');
    for (auto code_point : Utf8View { collapsed_text }) {
        if (code_point == '"' || code_point == '\\')
            builder.append('\\');
        builder.append_code_point(code_point);
    }
    builder.append('"');
    return neutralize_markers(builder.to_string_without_validation());
}

static bool is_one_of(Utf16FlyString const& role, ReadonlySpan<StringView> roles)
{
    for (auto candidate : roles) {
        if (role == candidate)
            return true;
    }
    return false;
}

static bool is_text_leaf(AccessibilityNodeData const& node)
{
    return node.role == "text leaf"sv;
}

static bool is_wrapper_role(AccessibilityNodeData const& node)
{
    static constexpr Array roles { "generic"sv, "none"sv, "presentation"sv, ""sv };
    return is_one_of(node.role, roles);
}

static bool is_landmark(AccessibilityNodeData const& node)
{
    static constexpr Array roles { "banner"sv, "complementary"sv, "contentinfo"sv, "form"sv, "main"sv, "navigation"sv, "region"sv, "search"sv };
    return is_one_of(node.role, roles);
}

static bool is_announcement(AccessibilityNodeData const& node)
{
    static constexpr Array roles { "alert"sv, "status"sv };
    return is_one_of(node.role, roles);
}

static bool is_dialog(AccessibilityNodeData const& node)
{
    static constexpr Array roles { "dialog"sv, "alertdialog"sv };
    return is_one_of(node.role, roles);
}

static bool has_actionable_role(AccessibilityNodeData const& node)
{
    static constexpr Array roles {
        "link"sv, "button"sv, "textbox"sv, "searchbox"sv, "combobox"sv, "listbox"sv, "option"sv, "checkbox"sv, "radio"sv, "switch"sv,
        "slider"sv, "spinbutton"sv, "menuitem"sv, "menuitemcheckbox"sv, "menuitemradio"sv, "tab"sv, "treeitem"sv
    };
    return is_one_of(node.role, roles);
}

static bool is_block(AccessibilityNodeData const& node)
{
    return !node.display.is_empty() && !node.display.starts_with("inline"sv) && node.display != "contents"sv;
}

// NB: A node's ID is its DOM node's: a number in the low 32 bits, under a prefix in the high bits. The nodes of a
//     document often share the root's prefix, but not always: on some pages every node but the root has another. A
//     ref prints the low number, and the prefix after a `p` when it is not the root's: e12, e743p1.
static constexpr i64 node_id_prefix_mask = ~static_cast<i64>(NumericLimits<u32>::max());

static String ref_for_node(AccessibilityTreeManager const& tree, i64 node_id)
{
    if (!tree.is_empty() && (node_id & node_id_prefix_mask) == (tree.root_id() & node_id_prefix_mask))
        return MUST(String::formatted("e{}", node_id & ~node_id_prefix_mask));
    if (node_id >= 0)
        return MUST(String::formatted("e{}p{}", node_id & ~node_id_prefix_mask, node_id >> 32));
    return MUST(String::formatted("e{}", node_id));
}

String SnapshotLine::indented() const
{
    StringBuilder builder;
    for (size_t i = 0; i < depth; ++i)
        builder.append("  "sv);
    builder.append(text);
    return builder.to_string_without_validation();
}

namespace {

// Turns a tree into the lines of a snapshot.
class Renderer {
public:
    Renderer(AccessibilityTreeManager const& tree, SnapshotOptions const& options, Optional<Gfx::IntRect> viewport, Optional<URL::URL> page_url)
        : m_tree(tree)
        , m_options(options)
        , m_viewport(move(viewport))
        , m_page_url(move(page_url))
    {
    }

    Vector<SnapshotLine> render(i64 start_id)
    {
        visit(start_id, 0, {}, start_id != m_tree.root_id());

        Vector<SnapshotLine> lines;
        lines.ensure_capacity(m_entries.size());
        for (auto& entry : m_entries) {
            if (!entry.is_text) {
                lines.unchecked_append(SnapshotLine { entry.depth, move(entry.text), entry.node_id });
                continue;
            }
            auto text = collapse_whitespace(entry.raw_text.string_view());
            if (text.is_empty())
                continue;
            if (m_options.mode == SnapshotOptions::Mode::Text) {
                StringBuilder builder;
                for (i32 i = 0; i < entry.heading_level; ++i)
                    builder.append('#');
                if (entry.heading_level > 0)
                    builder.append(' ');
                builder.append(text);
                lines.unchecked_append(SnapshotLine { 0, neutralize_markers(builder.to_string_without_validation()), entry.node_id });
                continue;
            }
            // A text leaf that only repeats the name of the node it is in says nothing new.
            if (text == entry.parent_name)
                continue;
            lines.unchecked_append(SnapshotLine { entry.depth, MUST(String::formatted("text {}", quoted(text))), entry.node_id });
        }
        return lines;
    }

    bool is_actionable(AccessibilityNodeData const& node)
    {
        if (node.id == m_tree.root_id() || is_text_leaf(node))
            return false;
        if (has_actionable_role(node) || node.is_editable)
            return true;
        if (!node.has_click_listener)
            return false;
        if (!is_wrapper_role(node) || !node.name.is_empty())
            return true;
        // A page often listens for clicks on a wrapper around many controls. Such a wrapper is no target of its own.
        if (auto known = m_wrapper_is_actionable.get(node.id); known.has_value())
            return *known;
        auto actionable = !has_actionable_descendant(node);
        m_wrapper_is_actionable.set(node.id, actionable);
        return actionable;
    }

    bool has_ref(AccessibilityNodeData const& node)
    {
        static constexpr Array tables { "table"sv, "grid"sv, "treegrid"sv };
        return is_actionable(node) || is_landmark(node) || is_dialog(node) || is_one_of(node.role, tables);
    }

    // The name to print for a node: its accessible name, or for a node that should have one and has none, the start of
    // the text inside it.
    String name_of(AccessibilityNodeData const& node)
    {
        if (!node.name.is_empty())
            return collapse_whitespace(node.name, longest_name_in_code_points);
        if (!is_actionable(node) && node.heading_level == 0 && !is_announcement(node))
            return {};
        // NB: The text inside a select is the text of all its options, which names nothing.
        if (is_select(node))
            return {};
        StringBuilder text;
        collect_text(node, text);
        return collapse_whitespace(text.string_view(), longest_name_from_content_in_code_points);
    }

    String line_for(AccessibilityNodeData const& node, String const& name, bool always_with_ref)
    {
        StringBuilder builder;
        if (node.is_password && is_wrapper_role(node))
            builder.append("textbox"sv);
        else if (node.role.is_empty())
            builder.append("generic"sv);
        else
            builder.append(MUST(node.role.view().to_utf8()));
        if (!name.is_empty())
            builder.appendff(" {}", quoted(name));
        if (always_with_ref || has_ref(node))
            builder.appendff(" [{}]", ref_for_node(m_tree, node.id));
        // A control without a name is told apart by the text around it: the label of a checkbox in a list row, or
        // the title next to an icon link.
        // NB: The full mode prints that text itself.
        if (name.is_empty() && m_options.mode == SnapshotOptions::Mode::Interactive && is_actionable(node)) {
            if (auto nearby = nearby_text(node); !nearby.is_empty())
                builder.appendff(" near={}", quoted(nearby));
        }

        auto const& details = *node.details;
        if (node.is_password) {
            // NB: The value of a password field is never printed, not even its length.
            builder.append(" password"sv);
        } else if (!details.value.is_empty() && !is_wrapper_role(node)) {
            builder.appendff(" value={}", quoted(collapse_whitespace(details.value, longest_name_in_code_points)));
        } else if (details.value_numeric.has_value()) {
            builder.appendff(" value={}", *details.value_numeric);
        } else if (is_select(node)) {
            // A select without a value of its own shows the option that is chosen.
            if (auto const* option = selected_option(node); option && !option->name.is_empty())
                builder.appendff(" value={}", quoted(collapse_whitespace(option->name, longest_name_from_content_in_code_points)));
        }
        if (node.role == "combobox"sv || node.role == "listbox"sv) {
            if (auto options = count_options(node); options > 0)
                builder.appendff(" options={}", options);
        }
        if (node.heading_level > 0)
            builder.appendff(" level={}", node.heading_level);

        switch (node.checked_state) {
        case AccessibilityNodeData::CheckedState::Checked:
            builder.append(" checked"sv);
            break;
        case AccessibilityNodeData::CheckedState::Mixed:
            builder.append(" mixed"sv);
            break;
        case AccessibilityNodeData::CheckedState::Unchecked:
        case AccessibilityNodeData::CheckedState::NotApplicable:
            break;
        }
        switch (node.expanded_state) {
        case AccessibilityNodeData::ExpandedState::Expanded:
            builder.append(" expanded"sv);
            break;
        case AccessibilityNodeData::ExpandedState::Collapsed:
            builder.append(" collapsed"sv);
            break;
        case AccessibilityNodeData::ExpandedState::NotApplicable:
            break;
        }
        switch (node.pressed_state) {
        case AccessibilityNodeData::PressedState::Pressed:
            builder.append(" pressed"sv);
            break;
        case AccessibilityNodeData::PressedState::Mixed:
            builder.append(" mixed"sv);
            break;
        case AccessibilityNodeData::PressedState::NotPressed:
        case AccessibilityNodeData::PressedState::NotApplicable:
            break;
        }
        if (node.is_selected)
            builder.append(" selected"sv);
        if (node.is_disabled)
            builder.append(" disabled"sv);
        if (node.is_read_only)
            builder.append(" readonly"sv);
        if (node.is_required)
            builder.append(" required"sv);
        if (node.is_invalid)
            builder.append(" invalid"sv);
        if (node.is_focused)
            builder.append(" focused"sv);

        if (m_options.urls && !details.url.is_empty()) {
            if (auto target = short_link_target(details.url); !target.is_empty())
                builder.appendff(" -> {}", target);
        }
        return builder.to_string_without_validation();
    }

private:
    struct Entry {
        size_t depth { 0 };
        i64 node_id { -1 };
        String text;
        bool is_text { false };
        StringBuilder raw_text;
        String parent_name;
        i32 heading_level { 0 };
    };

    bool is_in_region(AccessibilityNodeData const& node) const
    {
        if (!m_viewport.has_value())
            return true;
        auto bounds = m_tree.bounds_in_viewport(node);
        // An element without a box cannot be placed, so it is not left out. A text leaf without one renders nothing.
        if (bounds.is_empty())
            return !is_text_leaf(node);
        return bounds.intersects(*m_viewport);
    }

    bool prints(AccessibilityNodeData const& node)
    {
        if (node.id == m_tree.root_id())
            return false;
        switch (m_options.mode) {
        case SnapshotOptions::Mode::Text:
            return false;
        case SnapshotOptions::Mode::Interactive:
            // A select says how many options it has. Its scope, in the full mode, lists them.
            if (node.role == "option"sv && m_select_depth > 0)
                return false;
            return is_actionable(node) || node.heading_level > 0 || node.role == "heading"sv || is_landmark(node) || is_dialog(node) || is_announcement(node);
        case SnapshotOptions::Mode::Full:
            return !is_wrapper_role(node) || !node.name.is_empty() || is_actionable(node);
        }
        VERIFY_NOT_REACHED();
    }

    // Whether a node is only worth a line for the lines inside it.
    bool is_dropped_when_empty(AccessibilityNodeData const& node)
    {
        if (is_actionable(node) || node.heading_level > 0 || node.role == "heading"sv || is_announcement(node))
            return false;
        if (m_options.mode == SnapshotOptions::Mode::Interactive)
            return true;
        static constexpr Array leaves { "img"sv, "image"sv, "separator"sv, "progressbar"sv, "meter"sv };
        return node.name.is_empty() && !is_one_of(node.role, leaves);
    }

    void visit(i64 node_id, size_t depth, String const& parent_name, bool is_scope_root)
    {
        auto const* node = m_tree.node(node_id);
        if (!node)
            return;
        if (is_text_leaf(*node)) {
            visit_text_leaf(*node, depth, parent_name);
            return;
        }

        auto block = is_block(*node);
        if (block)
            m_text_is_broken = true;

        auto print = prints(*node);
        auto dropped_when_empty = print && is_dropped_when_empty(*node);
        // A node that holds others is in the region whenever one of them is.
        if (print && !dropped_when_empty && !is_scope_root && !is_in_region(*node))
            print = false;

        auto index = m_entries.size();
        String name;
        if (print) {
            name = name_of(*node);
            // A heading without text is a line only for what is inside it.
            if (name.is_empty() && (node->heading_level > 0 || node->role == "heading"sv))
                dropped_when_empty = true;
            Entry entry;
            entry.depth = depth;
            entry.node_id = node_id;
            entry.text = line_for(*node, name, false);
            m_entries.append(move(entry));
            m_text_is_broken = true;
        }

        auto in_select = is_select(*node);
        auto is_heading = node->heading_level > 0;
        if (in_select)
            ++m_select_depth;
        if (is_heading)
            m_heading_level = node->heading_level;
        // NB: Whatever a password field holds inside it stays there.
        if (!node->is_password) {
            for (auto child_id : node->child_ids)
                visit(child_id, print ? depth + 1 : depth, print ? name : parent_name, false);
        }
        if (in_select)
            --m_select_depth;
        if (is_heading)
            m_heading_level = 0;

        if (dropped_when_empty && !is_scope_root && m_entries.size() == index + 1)
            m_entries.take_last();
        if (block || print)
            m_text_is_broken = true;
    }

    void visit_text_leaf(AccessibilityNodeData const& node, size_t depth, String const& parent_name)
    {
        if (m_options.mode == SnapshotOptions::Mode::Interactive || !is_in_region(node))
            return;
        // Adjacent text leaves read as one text.
        if (!m_text_is_broken && !m_entries.is_empty() && m_entries.last().is_text && m_entries.last().depth == depth) {
            m_entries.last().raw_text.append(node.name);
            return;
        }
        if (node.name.bytes_as_string_view().is_whitespace())
            return;
        Entry entry;
        entry.depth = depth;
        entry.node_id = node.id;
        entry.is_text = true;
        entry.parent_name = parent_name;
        entry.heading_level = m_heading_level;
        entry.raw_text.append(node.name);
        m_entries.append(move(entry));
        m_text_is_broken = false;
    }

    void collect_text(AccessibilityNodeData const& node, StringBuilder& text) const
    {
        if (node.is_password || text.length() > longest_name_from_content_in_code_points * 4)
            return;
        for (auto child_id : node.child_ids) {
            auto const* child = m_tree.node(child_id);
            if (!child)
                continue;
            if (is_text_leaf(*child)) {
                text.append(child->name);
                text.append(' ');
            } else if (!child->name.is_empty()) {
                text.append(child->name);
                text.append(' ');
            } else {
                collect_text(*child, text);
            }
        }
    }

    static bool is_select(AccessibilityNodeData const& node)
    {
        return node.role == "combobox"sv || node.role == "listbox"sv;
    }

    AccessibilityNodeData const* selected_option(AccessibilityNodeData const& node) const
    {
        for (auto child_id : node.child_ids) {
            auto const* child = m_tree.node(child_id);
            if (!child)
                continue;
            if (child->role == "option"sv) {
                if (child->is_selected)
                    return child;
            } else if (auto const* option = selected_option(*child)) {
                return option;
            }
        }
        return nullptr;
    }

    // The text around a node, for a node that has no name: the text of the nearest ancestor that has a little text
    // beside the node. An ancestor with a lot of text is a part of the page, and says nothing of the node.
    String nearby_text(AccessibilityNodeData const& node) const
    {
        static constexpr size_t most_ancestors = 3;
        auto const* skipped = &node;
        size_t ancestors_seen = 0;
        for (auto const* ancestor = m_tree.node(node.parent_id); ancestor && ancestor->id != m_tree.root_id() && ancestors_seen < most_ancestors; ancestor = m_tree.node(ancestor->parent_id), ++ancestors_seen) {
            StringBuilder text;
            collect_nearby_text(*ancestor, skipped->id, text);
            auto collapsed = collapse_whitespace(text.string_view());
            if (collapsed.code_points().length() > longest_name_from_content_in_code_points)
                return {};
            if (!collapsed.is_empty())
                return collapsed;
            skipped = ancestor;
        }
        return {};
    }

    void collect_nearby_text(AccessibilityNodeData const& node, i64 skipped_id, StringBuilder& text) const
    {
        if (node.is_password || is_select(node) || text.length() > longest_name_from_content_in_code_points * 4)
            return;
        for (auto child_id : node.child_ids) {
            auto const* child = m_tree.node(child_id);
            // NB: Another control beside the node has a line of its own.
            if (!child || child->id == skipped_id || has_actionable_role(*child))
                continue;
            if (is_text_leaf(*child) || !child->name.is_empty()) {
                text.append(child->name);
                text.append(' ');
            } else {
                collect_nearby_text(*child, skipped_id, text);
            }
        }
    }

    bool has_actionable_descendant(AccessibilityNodeData const& node)
    {
        for (auto child_id : node.child_ids) {
            auto const* child = m_tree.node(child_id);
            if (child && (is_actionable(*child) || has_actionable_descendant(*child)))
                return true;
        }
        return false;
    }

    size_t count_options(AccessibilityNodeData const& node) const
    {
        size_t count = 0;
        for (auto child_id : node.child_ids) {
            auto const* child = m_tree.node(child_id);
            if (!child)
                continue;
            count += child->role == "option"sv ? 1 : count_options(*child);
        }
        return count;
    }

    // Where a link goes, without its query and fragment: the path for a link within the page's origin, else the origin
    // and the path.
    String short_link_target(String const& href) const
    {
        auto url = URL::Parser::basic_parse(href, m_page_url.has_value() ? Optional<URL::URL const&> { *m_page_url } : Optional<URL::URL const&> {});
        if (!url.has_value())
            return {};
        StringBuilder builder;
        if (!m_page_url.has_value() || !url->origin().is_same_origin(m_page_url->origin())) {
            if (url->origin().is_opaque())
                builder.appendff("{}:", url->scheme());
            else
                builder.append(url->origin().serialize());
        }
        builder.append(url->serialize_path());
        return neutralize_markers(collapse_whitespace(builder.string_view(), longest_name_in_code_points));
    }

    AccessibilityTreeManager const& m_tree;
    SnapshotOptions m_options;
    Optional<Gfx::IntRect> m_viewport;
    Optional<URL::URL> m_page_url;

    Vector<Entry> m_entries;
    HashMap<i64, bool> m_wrapper_is_actionable;
    // Whether the next text leaf starts a text of its own instead of continuing the one before it.
    bool m_text_is_broken { true };
    size_t m_select_depth { 0 };
    i32 m_heading_level { 0 };
};

}

static Optional<Gfx::IntRect> viewport_of(ViewImplementation const& view)
{
    auto scale = view.device_pixel_ratio() * view.zoom_level();
    if (scale <= 0)
        scale = 1;
    auto size = view.viewport_size();
    return Gfx::IntRect { 0, 0, static_cast<int>(size.width().value() / scale), static_cast<int>(size.height().value() / scale) };
}

NonnullOwnPtr<PageMirror> PageMirror::create(ViewImplementation& view)
{
    return adopt_own(*new PageMirror(view));
}

PageMirror::PageMirror(ViewImplementation& view)
    : m_view_id(view.view_id())
    , m_tree(make<AccessibilityTreeManager>())
    , m_last_change_time(MonotonicTime::now())
{
    view.on_accessibility_tree_received = [previous = move(view.on_accessibility_tree_received), weak_self = make_weak_ptr()](u64 sequence, EncodedAccessibilityTree tree) {
        if (previous)
            previous(sequence, tree);
        if (weak_self)
            weak_self->did_receive_tree(sequence, tree);
    };
    view.on_accessibility_tree_changed = [previous = move(view.on_accessibility_tree_changed), weak_self = make_weak_ptr()](u64 base_sequence, u64 sequence, EncodedAccessibilityTreeDelta delta) {
        if (previous)
            previous(base_sequence, sequence, delta);
        if (weak_self)
            weak_self->did_receive_delta(base_sequence, sequence, delta);
    };
}

PageMirror::~PageMirror()
{
    finish_refresh(Error::from_string_literal("The MCP server stopped"));
}

void PageMirror::refresh(OnRefreshed on_refreshed)
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    if (!view.has_value()) {
        on_refreshed(Error::from_string_literal("The tab is closed"));
        return;
    }

    m_refresh_waiters.append(move(on_refreshed));
    if (m_refresh_waiters.size() > 1)
        return;

    if (!m_refresh_timeout) {
        m_refresh_timeout = Core::Timer::create_single_shot(refresh_timeout, [this] {
            finish_refresh(Error::from_string_literal("The page did not send its accessibility tree in time"));
        });
    }
    m_refresh_timeout->restart();
    view->request_accessibility_tree();
}

void PageMirror::finish_refresh(ErrorOr<void> result)
{
    if (m_refresh_timeout)
        m_refresh_timeout->stop();
    auto waiters = move(m_refresh_waiters);
    for (auto& waiter : waiters) {
        if (result.is_error())
            waiter(Error::copy(result.error()));
        else
            waiter({});
    }
}

void PageMirror::did_change()
{
    m_last_change_time = MonotonicTime::now();
    if (on_change)
        on_change();
}

void PageMirror::did_receive_tree(u64 sequence, EncodedAccessibilityTree const& tree)
{
    auto nodes = tree.decode();
    if (nodes.is_error()) {
        finish_refresh(nodes.release_error());
        return;
    }
    m_tree->update_tree(nodes.release_value(), sequence);
    did_change();
    finish_refresh({});
}

void PageMirror::did_receive_delta(u64 base_sequence, u64 sequence, EncodedAccessibilityTreeDelta const& encoded_delta)
{
    auto delta = encoded_delta.decode();
    if (delta.is_error() || !m_tree->apply_delta(delta.value(), base_sequence, sequence).has_value()) {
        // A change to a tree the mirror does not hold: Start over from the whole tree, unless it is on its way.
        if (m_refresh_waiters.is_empty()) {
            if (auto view = ViewImplementation::find_view_by_id(m_view_id); view.has_value())
                view->request_accessibility_tree();
        }
        return;
    }
    did_change();
}

String PageMirror::ref_for(i64 node_id) const
{
    return ref_for_node(*m_tree, node_id);
}

Optional<i64> PageMirror::node_id_for_ref(StringView ref) const
{
    ref = ref.trim_whitespace();
    if (ref.starts_with('[') && ref.ends_with(']'))
        ref = ref.substring_view(1, ref.length() - 2);
    if (!ref.starts_with('e'))
        return {};
    if (auto separator = ref.find('p'); separator.has_value()) {
        auto number = ref.substring_view(1, *separator - 1).to_number<u32>();
        auto prefix = ref.substring_view(*separator + 1).to_number<u32>();
        if (!number.has_value() || !prefix.has_value() || *prefix > static_cast<u32>(NumericLimits<i32>::max()))
            return {};
        return (static_cast<i64>(*prefix) << 32) | *number;
    }
    auto number = ref.substring_view(1).to_number<i64>();
    if (!number.has_value() || *number < 0)
        return {};
    if (*number <= NumericLimits<u32>::max() && !m_tree->is_empty())
        return (m_tree->root_id() & node_id_prefix_mask) | *number;
    return number;
}

String PageMirror::stale_ref_message(StringView ref)
{
    return MUST(String::formatted("stale ref {}: element is gone, call page_read", ref));
}

String PageMirror::tab_line(ViewImplementation const& view)
{
    auto title = collapse_whitespace(view.title().to_utf8(), longest_name_in_code_points);
    return MUST(String::formatted("t{} {} {}", view.view_id(), quoted(title), view.url().serialize()));
}

String PageMirror::header_line() const
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    if (!view.has_value())
        return MUST(String::formatted("page t{} (closed)", m_view_id));
    return MUST(String::formatted("page {}", tab_line(*view)));
}

String PageMirror::page_content_opening_line() const
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    auto origin = view.has_value() ? view->url().origin().serialize() : "null"_string;
    return MUST(String::formatted("<page-content origin=\"{}\">", origin));
}

ErrorOr<Vector<SnapshotLine>, SnapshotError> PageMirror::snapshot_lines(SnapshotOptions const& options) const
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    if (!view.has_value())
        return SnapshotError { MUST(String::formatted("tab t{} is closed: call tabs_list", m_view_id)) };
    if (!has_tree())
        return SnapshotError { "the page has no content to read yet: call page_read again"_string };

    auto start_id = m_tree->root_id();
    if (options.scope.has_value()) {
        if (!m_tree->node(*options.scope))
            return SnapshotError { stale_ref_message(ref_for(*options.scope)) };
        start_id = *options.scope;
    }

    Renderer renderer { *m_tree, options, options.region == SnapshotOptions::Region::Viewport ? viewport_of(*view) : Optional<Gfx::IntRect> {}, view->url() };
    return renderer.render(start_id);
}

ErrorOr<String, SnapshotError> PageMirror::snapshot_text(SnapshotOptions const& options) const
{
    auto lines = TRY(snapshot_lines(options));

    Vector<String> notes;
    if (options.region == SnapshotOptions::Region::Viewport) {
        auto whole_page_options = options;
        whole_page_options.region = SnapshotOptions::Region::Page;
        auto whole_page_lines = TRY(snapshot_lines(whole_page_options));
        if (whole_page_lines.size() > lines.size())
            notes.append(MUST(String::formatted("--- {} more lines outside the viewport: page_read region=\"page\" ---", whole_page_lines.size() - lines.size())));
    }

    StringBuilder body;
    size_t printed = 0;
    for (auto const& line : lines) {
        auto text = line.indented();
        if (body.length() + text.bytes().size() + 1 > options.max_chars)
            break;
        body.append(text);
        body.append('\n');
        ++printed;
    }
    if (printed < lines.size())
        notes.append(MUST(String::formatted("--- cut at {} characters, {} more lines: page_read with scope=\"<ref of a part>\", a larger max_chars, or page_find ---", options.max_chars, lines.size() - printed)));
    if (lines.is_empty())
        notes.append("--- no lines in this mode and region: page_read mode=\"full\" or region=\"page\" ---"_string);

    StringBuilder builder;
    builder.append(header_line());
    builder.append('\n');
    for (auto const& note : notes) {
        builder.append(note);
        builder.append('\n');
    }
    builder.append(page_content_opening_line());
    builder.append('\n');
    builder.append(body.string_view());
    builder.append(page_content_closing_line());
    return builder.to_string_without_validation();
}

String PageMirror::find_text(StringView query, Optional<StringView> role, size_t max_results) const
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    SnapshotOptions options;
    options.mode = SnapshotOptions::Mode::Full;
    options.region = SnapshotOptions::Region::Page;
    Renderer renderer { *m_tree, options, {}, view.has_value() ? Optional<URL::URL> { view->url() } : Optional<URL::URL> {} };

    struct Match {
        String line;
        String context;
    };
    Vector<Match> matches;
    size_t match_count = 0;
    Vector<String> landmarks;
    String last_heading;

    auto contains_query = [&](StringView text) {
        return text.contains(query, CaseSensitivity::CaseInsensitive);
    };

    Function<void(i64, i64, bool)> visit = [&](i64 node_id, i64 element_id, bool ancestor_matched) {
        auto const* node = m_tree->node(node_id);
        if (!node)
            return;

        auto text_leaf = is_text_leaf(*node);
        auto matched = false;
        if (node_id != m_tree->root_id() && (!role.has_value() || node->role == *role || (text_leaf && *role == "text"sv))) {
            if (text_leaf) {
                matched = !ancestor_matched && contains_query(node->name);
            } else {
                auto const& details = *node->details;
                matched = contains_query(node->name) || contains_query(details.description) || (!node->is_password && contains_query(details.value));
            }
        }

        String line;
        auto is_context = !text_leaf && (is_landmark(*node) || is_dialog(*node) || node->heading_level > 0);
        if (matched || is_context) {
            if (text_leaf)
                line = MUST(String::formatted("text {} [{}]", quoted(collapse_whitespace(node->name, longest_name_in_code_points)), ref_for(element_id)));
            else
                line = renderer.line_for(*node, renderer.name_of(*node), matched);
        }

        if (matched) {
            ++match_count;
            if (matches.size() < max_results) {
                StringBuilder context;
                // The landmarks the match is in, outermost first.
                context.join(" > "sv, landmarks);
                if (!last_heading.is_empty() && !node->heading_level) {
                    if (!context.is_empty())
                        context.append(" / "sv);
                    context.append(last_heading);
                }
                matches.append({ line, context.to_string_without_validation() });
            }
        }

        auto is_container_context = is_context && node->heading_level == 0;
        if (is_container_context)
            landmarks.append(line);
        else if (is_context)
            last_heading = line;
        if (!node->is_password) {
            for (auto child_id : node->child_ids)
                visit(child_id, text_leaf ? element_id : node_id, ancestor_matched || matched);
        }
        if (is_container_context)
            landmarks.take_last();
    };
    if (has_tree())
        visit(m_tree->root_id(), m_tree->root_id(), false);

    StringBuilder builder;
    if (match_count == 0)
        builder.append("no matches: try a shorter query or no role, or page_read mode=\"full\" region=\"page\"\n"sv);
    else if (match_count > matches.size())
        builder.appendff("{} matches, the first {} shown: narrow the query or the role, or raise max_results\n", match_count, matches.size());
    else
        builder.appendff("{} {}\n", match_count, match_count == 1 ? "match"sv : "matches"sv);
    builder.append(page_content_opening_line());
    builder.append('\n');
    for (auto const& match : matches) {
        builder.append(match.line);
        builder.append('\n');
        if (!match.context.is_empty())
            builder.appendff("  in: {}\n", match.context);
    }
    builder.append(page_content_closing_line());
    return builder.to_string_without_validation();
}

}
