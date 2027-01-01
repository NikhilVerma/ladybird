/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/CharacterTypes.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/NeverDestroyed.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <LibCore/Timer.h>
#include <LibGfx/Rect.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <LibWebView/CanonicalDocument.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/MCP/PageMirror.h>
#include <LibWebView/ViewImplementation.h>
#include <LibWebView/WebContentPage.h>

namespace WebView::MCP {

static constexpr auto refresh_timeout = AK::Duration::from_seconds(5);
static constexpr size_t longest_name_in_code_points = 300;
static constexpr size_t longest_name_from_content_in_code_points = 120;
static constexpr size_t longest_name_of_a_container_in_code_points = 40;
// What one snapshot may cost the browser, however large the page is and whatever it says of itself.
static constexpr size_t most_nodes_visited_per_snapshot = 400000;
static constexpr size_t most_bytes_per_snapshot = 8 * MiB;
// The refs that a tab holds at once. Past that many, the refs start over at a number that none has had.
static constexpr size_t most_refs_held = 1000000;
// The outline of the controls keeps a text that stands beside them, such as the points of a story or the text of a
// row, where the block it is in has no more text than this: more is prose, which the text mode is for.
static constexpr size_t longest_text_of_a_block_beside_controls_in_code_points = 200;
static constexpr size_t most_bytes_of_text_beside_controls = 2500;
// An outline with no more lines than this says too little of a page, so the text of the page goes with it.
static constexpr size_t most_lines_of_a_thin_outline = 2;
static constexpr size_t longest_block_text_to_search_in_bytes = 8000;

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

// Some sites hide a duplicate label to preserve the width of a control. The mirror removes the leading copy from
// names such as "IssuesIssues (907)".
static StringView without_doubled_start(StringView name)
{
    if (name.length() < 6 || !is_ascii_upper_alpha(name[0]))
        return name;
    for (size_t length = name.length() / 2; length >= 3; --length) {
        // NB: The halves are compared as bytes, so they start where characters do.
        if ((static_cast<u8>(name[length]) & 0xC0) == 0x80)
            continue;
        if (name.substring_view(0, length) == name.substring_view(length, length))
            return name.substring_view(length);
    }
    return name;
}

static bool is_block(AccessibilityNodeData const& node)
{
    return !node.display.is_empty() && !node.display.starts_with("inline"sv) && node.display != "contents"sv;
}

String PageMirror::input_kind_of(AccessibilityNodeData const& node)
{
    static constexpr size_t longest_value_in_bytes = 40;
    StringBuilder builder;
    for (auto word : node.details->input_kind.bytes_as_string_view().split_view(' ')) {
        auto separator = word.find('=');
        if (!separator.has_value())
            continue;
        auto name = word.substring_view(0, *separator);
        auto value = word.substring_view(*separator + 1);
        if (!name.is_one_of("type"sv, "min"sv, "max"sv, "step"sv) || value.is_empty() || value.length() > longest_value_in_bytes)
            continue;
        auto is_plain = true;
        for (auto character : value)
            is_plain &= is_ascii_alphanumeric(character) || character == ':' || character == '.' || character == '-' || character == '+' || character == '#';
        if (!is_plain)
            continue;
        builder.appendff("{}{}", builder.is_empty() ? ""sv : " "sv, word);
    }
    return builder.to_string_without_validation();
}

String PageMirror::input_type_of(AccessibilityNodeData const& node)
{
    auto kind = input_kind_of(node);
    for (auto word : kind.bytes_as_string_view().split_view(' ')) {
        if (word.starts_with("type="sv))
            return MUST(String::from_utf8(word.substring_view(5)));
    }
    return {};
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
    Renderer(PageMirror const& mirror, SnapshotOptions const& options, Optional<Gfx::IntRect> viewport, Optional<URL::URL> page_url)
        : m_mirror(mirror)
        , m_tree(mirror.tree())
        , m_options(options)
        , m_viewport(move(viewport))
        , m_page_url(move(page_url))
    {
    }

    // Whether the page was too large to render whole, so the lines stop early.
    bool ran_out_of_budget() const { return m_ran_out_of_budget; }

    Vector<SnapshotLine> render(i64 start_id)
    {
        visit(start_id, 0, {}, start_id != m_tree.root_id());

        // A text that only says the name of a control again, as a label does, says nothing new.
        HashTable<String> names_of_controls;
        if (m_options.mode == SnapshotOptions::Mode::Interactive) {
            for (auto const& entry : m_entries) {
                if (!entry.is_text && !entry.name.is_empty())
                    names_of_controls.set(entry.name);
            }
        }

        Vector<SnapshotLine> lines;
        lines.ensure_capacity(m_entries.size());
        for (auto& entry : m_entries) {

            if (!entry.is_text) {
                lines.unchecked_append(SnapshotLine { entry.depth, move(entry.text), entry.node_id });
                continue;
            }
            if (entry.keeps_line_breaks && m_options.mode == SnapshotOptions::Mode::Text) {
                // The lines of preformatted text stay lines, with what they are indented by.
                for (auto line : entry.raw_text.string_view().split_view('\n')) {
                    auto without_end = line.trim_whitespace(TrimMode::Right);
                    if (!without_end.is_whitespace())
                        lines.append(SnapshotLine { 0, neutralize_markers(MUST(MUST(String::from_utf8(without_end)).replace("\t"sv, "    "sv, ReplaceMode::All))), entry.node_id });
                }
                continue;
            }
            auto text = collapse_whitespace(entry.raw_text.string_view());
            if (text.is_empty())
                continue;
            if (m_options.mode == SnapshotOptions::Mode::Interactive) {
                if (text == entry.parent_name || names_of_controls.contains(text) || !is_text_beside_controls(entry, text))
                    continue;
                m_bytes_of_text_beside_controls += text.bytes().size();
                if (m_bytes_of_text_beside_controls > most_bytes_of_text_beside_controls)
                    continue;
                lines.unchecked_append(SnapshotLine { entry.depth, MUST(String::formatted("text {}", quoted(text))), entry.node_id });
                continue;
            }
            if (m_options.mode == SnapshotOptions::Mode::Text) {
                StringBuilder builder;
                // NB: The page says what level a heading has, and it can say any number.
                for (i32 i = 0; i < min(entry.heading_level, 6); ++i)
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
        if (!node.name.is_empty()) {
            // A clickable row or card is named by all the text in it, which the lines of what it holds say again.
            auto holds_controls = m_options.mode == SnapshotOptions::Mode::Interactive && node.has_click_listener && !has_actionable_role(node) && has_actionable_descendant(node);
            return collapse_whitespace(without_doubled_start(node.name), holds_controls ? longest_name_of_a_container_in_code_points : longest_name_in_code_points);
        }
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
        // NB: Password, date, and time fields lack distinct roles, as do elements that the page makes editable. The
        //     mirror treats each as a text field.
        if ((node.is_password || node.is_editable) && is_wrapper_role(node))
            builder.append("textbox"sv);
        else if (node.role.is_empty())
            builder.append("generic"sv);
        else
            builder.append(MUST(node.role.view().to_utf8()));
        if (!name.is_empty())
            builder.appendff(" {}", quoted(name));
        if (always_with_ref || has_ref(node))
            builder.appendff(" [{}]", m_mirror.ref_for(node.id));
        // Nearby text helps agents distinguish unnamed controls. Examples include a checkbox label in a list row and
        // a title beside an icon link.
        // NB: The full mode prints that text itself.
        if (name.is_empty() && m_options.mode == SnapshotOptions::Mode::Interactive && is_actionable(node)) {
            if (auto nearby = nearby_text(node); !nearby.is_empty())
                builder.appendff(" near={}", quoted(nearby));
        }

        // The kind of a field tells an agent which format fill takes, and the limits tell which values the page accepts.
        if (auto kind = PageMirror::input_kind_of(node); !kind.is_empty())
            builder.appendff(" {}", kind);

        auto const& details = *node.details;
        if (node.is_password) {
            // NB: The mirror never prints a password or its length.
            builder.append(" password"sv);
        } else if (!details.value.is_empty() && (!is_wrapper_role(node) || node.is_editable)) {
            builder.appendff(" value={}", quoted(collapse_whitespace(details.value, longest_name_in_code_points)));
        } else if (details.value_numeric.has_value()) {
            builder.appendff(" value={}", *details.value_numeric);
        } else if (is_select(node)) {
            // A select without its own value shows the selected option.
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

        // The destination distinguishes an unnamed link.
        if ((m_options.urls || (name.is_empty() && node.role == "link"sv)) && !details.url.is_empty()) {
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
        // The name that the line of a node prints.
        String name;
        i32 heading_level { 0 };
        // The block that a text is in, as an index into m_blocks.
        Optional<size_t> block;
        bool keeps_line_breaks { false };
    };

    // What the outline of the controls needs to know of a block to tell whether its text stands beside controls.
    struct Block {
        Optional<size_t> parent;
        size_t text_length_in_code_points { 0 };
        bool holds_a_control { false };
    };

    bool is_text_beside_controls(Entry const& entry, StringView text) const
    {
        if (!entry.block.has_value())
            return false;
        auto const& block = m_blocks[*entry.block];
        if (block.text_length_in_code_points > longest_text_of_a_block_beside_controls_in_code_points)
            return false;
        if (!block.holds_a_control && !(block.parent.has_value() && m_blocks[*block.parent].holds_a_control))
            return false;
        // A separator between two links says nothing.
        for (auto code_point : Utf8View { text }) {
            if (is_ascii_alphanumeric(code_point) || code_point >= 0x80)
                return true;
        }
        return false;
    }

    // Whether a node holds anything to read or to see: a text, or an element that has a role, such as an image.
    bool has_content(AccessibilityNodeData const& node) const
    {
        for (auto child_id : node.child_ids) {
            auto const* child = m_tree.node(child_id);
            if (!child)
                continue;
            if (is_text_leaf(*child) ? !child->name.bytes_as_string_view().is_whitespace() : (!is_wrapper_role(*child) || !child->name.is_empty() || has_content(*child)))
                return true;
        }
        return false;
    }

    // Whether the line breaks of a text leaf are the page's own, as in a pre element: every one of them ends a line
    // that the page renders.
    static bool keeps_line_breaks(AccessibilityNodeData const& node)
    {
        if (!node.name.contains('\n'))
            return false;
        auto line_starts = node.text_geometry->line_break_character_offsets();
        if (line_starts.size() < 2)
            return false;
        size_t index = 0;
        size_t next_line = 1;
        auto code_points = Utf8View { node.name.bytes_as_string_view() };
        auto length = code_points.length();
        for (auto code_point : code_points) {
            ++index;
            if (code_point != '\n' || index >= length)
                continue;
            while (next_line < line_starts.size() && static_cast<size_t>(line_starts[next_line]) < index)
                ++next_line;
            if (next_line >= line_starts.size() || static_cast<size_t>(line_starts[next_line]) != index)
                return false;
        }
        return true;
    }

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
        if (++m_nodes_visited > most_nodes_visited_per_snapshot || m_bytes > most_bytes_per_snapshot) {
            m_ran_out_of_budget = true;
            return;
        }
        if (is_text_leaf(*node)) {
            visit_text_leaf(*node, depth, parent_name);
            return;
        }

        auto block = is_block(*node);
        auto outer_block = m_current_block;
        if (block) {
            m_text_is_broken = true;
            m_blocks.append(Block { outer_block, 0, false });
            m_current_block = m_blocks.size() - 1;
        }

        auto print = prints(*node);
        // The mirror skips empty elements with click listeners when nearby content gives no clue to their purpose. An
        // agent would have no way to choose them.
        if (print && is_wrapper_role(*node) && node->name.is_empty() && !node->is_editable && !node->is_password && node->heading_level == 0
            && !is_landmark(*node) && !is_dialog(*node) && !is_announcement(*node) && !has_content(*node) && nearby_text(*node).is_empty())
            print = false;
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
            entry.name = name;
            m_bytes += entry.text.bytes().size();
            m_entries.append(move(entry));
            m_text_is_broken = true;
            if (is_actionable(*node)) {
                // NB: A control stands beside the text of the block it is in, and of the block around that one: the
                //     cells of a row are blocks, and the number in one cell belongs to the link in the next.
                if (m_current_block.has_value()) {
                    auto& nearest = m_blocks[*m_current_block];
                    nearest.holds_a_control = true;
                    if (nearest.parent.has_value())
                        m_blocks[*nearest.parent].holds_a_control = true;
                }
            }
        }
        // The text inside a node that is named by it is in its line already.
        auto names_its_text = print && !name.is_empty() && (is_actionable(*node) || node->heading_level > 0 || node->role == "heading"sv);
        if (names_its_text)
            ++m_depth_in_named_nodes;

        static constexpr Array items { "link"sv, "listitem"sv, "button"sv, "cell"sv, "gridcell"sv, "columnheader"sv, "rowheader"sv, "option"sv, "tab"sv, "menuitem"sv };
        auto is_item = is_one_of(node->role, items);
        if (is_item)
            m_text_crossed_an_item = true;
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
        if (is_item)
            m_text_crossed_an_item = true;
        if (names_its_text)
            --m_depth_in_named_nodes;
        if (block)
            m_current_block = outer_block;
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
        if (m_options.mode == SnapshotOptions::Mode::Interactive) {
            // NB: How much text a block has says whether it is prose, so all of it counts, wherever it is.
            if (m_current_block.has_value())
                m_blocks[*m_current_block].text_length_in_code_points += Utf8View { node.name.bytes_as_string_view() }.length();
            if (m_depth_in_named_nodes > 0 || m_select_depth > 0)
                return;
        }
        if (!is_in_region(node))
            return;
        if (m_options.mode == SnapshotOptions::Mode::Text && keeps_line_breaks(node)) {
            Entry entry;
            entry.depth = depth;
            entry.node_id = node.id;
            entry.is_text = true;
            entry.keeps_line_breaks = true;
            entry.raw_text.append(node.name);
            m_bytes += node.name.bytes().size();
            m_entries.append(move(entry));
            m_text_is_broken = true;
            return;
        }
        // Adjacent text leaves read as one text.
        if (!m_text_is_broken && !m_entries.is_empty() && m_entries.last().is_text && m_entries.last().depth == depth) {
            // The texts of two items in a row, such as two links of a menu, are two words.
            auto& text = m_entries.last().raw_text;
            auto name = node.name.bytes_as_string_view();
            if (exchange(m_text_crossed_an_item, false) && !text.is_empty() && !name.is_empty()) {
                auto last = static_cast<u8>(text.string_view()[text.length() - 1]);
                auto first = static_cast<u8>(name[0]);
                if (!is_ascii_space(last) && (is_ascii_alphanumeric(first) || first >= 0x80))
                    text.append(' ');
            }
            text.append(node.name);
            m_bytes += node.name.bytes().size() + 1;
            return;
        }
        m_text_crossed_an_item = false;
        if (node.name.bytes_as_string_view().is_whitespace())
            return;
        Entry entry;
        entry.depth = depth;
        entry.node_id = node.id;
        entry.is_text = true;
        entry.parent_name = parent_name;
        entry.heading_level = m_heading_level;
        entry.block = m_current_block;
        entry.raw_text.append(node.name);
        m_bytes += node.name.bytes().size();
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
        // NB: The mirror omits the query to keep lines short. If the remaining path points to the site root or the
        //     current page, it cannot distinguish the target, so the mirror omits the target altogether.
        auto path = url->serialize_path();
        if (builder.is_empty() && (url->query().has_value() || url->fragment().has_value()) && (path == "/"sv || (m_page_url.has_value() && path == m_page_url->serialize_path())))
            return {};
        builder.append(path);
        return neutralize_markers(collapse_whitespace(builder.string_view(), longest_name_in_code_points));
    }

    PageMirror const& m_mirror;
    AccessibilityTreeManager const& m_tree;
    SnapshotOptions m_options;
    Optional<Gfx::IntRect> m_viewport;
    Optional<URL::URL> m_page_url;

    Vector<Entry> m_entries;
    HashMap<i64, bool> m_wrapper_is_actionable;
    // Whether the next text leaf starts a text of its own instead of continuing the one before it.
    bool m_text_is_broken { true };
    // Whether an item such as a link or a list item started or ended since the last text leaf.
    bool m_text_crossed_an_item { false };
    size_t m_select_depth { 0 };
    size_t m_depth_in_named_nodes { 0 };
    Vector<Block> m_blocks;
    Optional<size_t> m_current_block;
    size_t m_bytes_of_text_beside_controls { 0 };
    i32 m_heading_level { 0 };
    size_t m_nodes_visited { 0 };
    size_t m_bytes { 0 };
    bool m_ran_out_of_budget { false };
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

// The document the tab shows, which a tree and everything read of it belong to.
Optional<Web::HTML::CrossProcessId> PageMirror::document_of(ViewImplementation const& view)
{
    if (!view.has_traversable())
        return {};
    return view.traversable().active_document().id();
}

// NB: Agents read websites, and nothing else the browser shows: not its own pages, an extension's, or a file.
// NB: The tab URL comes from its history entry. Browser pages such as load error pages and the PDF viewer can share
//     that URL, so the mirror also checks the document itself.
bool PageMirror::shows_a_website(ViewImplementation const& view)
{
    if (!view.has_traversable())
        return false;
    if (!view.url().scheme().is_one_of("http"sv, "https"sv))
        return false;
    auto const& traversable = view.traversable();
    auto const& document = traversable.active_document();
    if (document.is_the_browsers_own())
        return false;
    if (!document.creation_url().scheme().is_one_of("http"sv, "https"sv))
        return false;
    if (auto page = traversable.display_page(); page && page->web_ui())
        return false;
    return true;
}

bool PageMirror::shows_a_failed_load(ViewImplementation const& view)
{
    if (!view.has_traversable() || !view.url().scheme().is_one_of("http"sv, "https"sv))
        return false;
    return view.traversable().active_document().creation_url() == URL::about_error();
}

static bool is_readable_document(ViewImplementation const& view)
{
    return PageMirror::shows_a_website(view);
}

// NB: A view has one callback per message and cannot remove a wrapper once it wraps a callback. Each view keeps one
//     pair of wrappers for its lifetime. They look up the current mirror because a server restart creates new mirrors
//     and must avoid wrapping the callbacks again.
static HashMap<u64, WeakPtr<PageMirror>>& mirrors_by_view()
{
    static NeverDestroyed<HashMap<u64, WeakPtr<PageMirror>>> mirrors;
    return *mirrors;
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
    auto& mirrors = mirrors_by_view();
    mirrors.remove_all_matching([](auto view_id, auto const&) { return !ViewImplementation::find_view_by_id(view_id).has_value(); });
    auto view_id = view.view_id();
    auto is_watched = mirrors.contains(view_id);
    mirrors.set(view_id, make_weak_ptr());
    if (is_watched)
        return;

    view.on_accessibility_tree_received = [previous = move(view.on_accessibility_tree_received), view_id](u64 sequence, EncodedAccessibilityTree tree) {
        if (previous)
            previous(sequence, tree);
        if (auto mirror = mirrors_by_view().get(view_id).value_or({}))
            mirror->did_receive_tree(sequence, tree);
    };
    view.on_accessibility_tree_changed = [previous = move(view.on_accessibility_tree_changed), view_id](u64 base_sequence, u64 sequence, EncodedAccessibilityTreeDelta delta) {
        if (previous)
            previous(base_sequence, sequence, delta);
        if (auto mirror = mirrors_by_view().get(view_id).value_or({}))
            mirror->did_receive_delta(base_sequence, sequence, delta);
    };
}

PageMirror::~PageMirror()
{
    // NB: Callers waiting for a tree hold weak pointers. Those pointers must already report that the mirror is gone
    //     when the callers receive the notification.
    revoke_weak_ptrs();
    finish_refresh(Error::from_string_literal("The tab is closed"));
}

void PageMirror::forget_tree()
{
    if (m_tree->is_empty() && !m_tree_document.has_value())
        return;
    m_tree = make<AccessibilityTreeManager>();
    m_tree_document.clear();
    did_change();
}

bool PageMirror::has_tree() const
{
    if (m_tree->is_empty())
        return false;
    // Each tree describes one document. After navigation to another document, the old tree no longer describes the
    // tab.
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    return view.has_value() && is_readable_document(*view) && m_tree_document == document_of(*view);
}

void PageMirror::refresh(OnRefreshed on_refreshed)
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    if (!view.has_value()) {
        on_refreshed(Error::from_string_literal("The tab is closed"));
        return;
    }
    if (!is_readable_document(*view)) {
        forget_tree();
        on_refreshed(Error::from_string_literal("The tab shows a page that agents cannot read"));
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
    m_refresh_document = document_of(*view);
    view->request_accessibility_tree();
}

void PageMirror::finish_refresh(ErrorOr<void> result)
{
    if (m_refresh_timeout)
        m_refresh_timeout->stop();
    m_refresh_document.clear();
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
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    if (!view.has_value() || !is_readable_document(*view)) {
        // NB: The UI requests trees for every page for its own use. The mirror discards trees for pages that agents
        //     cannot read.
        forget_tree();
        if (!m_refresh_waiters.is_empty())
            finish_refresh(Error::from_string_literal("The tab now shows a page that agents cannot read"));
        return;
    }

    auto document = document_of(*view);
    if (!m_refresh_waiters.is_empty() && m_refresh_document != document) {
        // The tab changed documents during the request. The response could describe either document, so the mirror
        // asks the new document for its tree.
        forget_tree();
        m_refresh_document = document;
        view->request_accessibility_tree();
        return;
    }

    auto nodes = tree.decode();
    if (nodes.is_error()) {
        forget_tree();
        finish_refresh(nodes.release_error());
        return;
    }
    m_tree->update_tree(nodes.release_value(), sequence);
    m_tree_document = document;
    did_change();
    finish_refresh({});
}

void PageMirror::did_receive_delta(u64 base_sequence, u64 sequence, EncodedAccessibilityTreeDelta const& encoded_delta)
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    if (!view.has_value() || !is_readable_document(*view) || m_tree_document != document_of(*view)) {
        forget_tree();
        return;
    }

    // NB: Even an update the mirror cannot apply signals a change to the page.
    m_last_page_change_time = MonotonicTime::now();
    auto delta = encoded_delta.decode();
    if (delta.is_error() || !m_tree->apply_delta(delta.value(), base_sequence, sequence).has_value()) {
        // A change to a tree the mirror does not hold: Start over from the whole tree, unless it is on its way.
        forget_tree();
        if (m_refresh_waiters.is_empty())
            view->request_accessibility_tree();
        return;
    }
    did_change();
}

// NB: The mirror assigns a small number to each node when it first prints that node. Refs stay short regardless of
//     the page or how many pages the tab has shown. The mirror continues numbering across documents without reusing
//     numbers, so an old ref cannot identify a node in a later document.
String PageMirror::ref_for(i64 node_id) const
{
    if (auto number = m_ref_of_node.get(node_id); number.has_value())
        return MUST(String::formatted("e{}", *number));
    if (m_node_of_ref.size() >= most_refs_held)
        forget_refs();
    m_node_of_ref.append(node_id);
    auto number = m_first_ref + m_node_of_ref.size() - 1;
    m_ref_of_node.set(node_id, number);
    return MUST(String::formatted("e{}", number));
}

void PageMirror::forget_refs() const
{
    m_first_ref += m_node_of_ref.size();
    m_node_of_ref.clear();
    m_ref_of_node.clear();
}

// The mirror now prints refs for the current document and discards refs from other documents.
void PageMirror::will_print_refs() const
{
    if (m_refs_document != m_tree_document)
        forget_refs();
    m_refs_document = m_tree_document;
}

Optional<i64> PageMirror::node_id_for_ref(StringView ref) const
{
    ref = ref.trim_whitespace();
    if (ref.starts_with('[') && ref.ends_with(']'))
        ref = ref.substring_view(1, ref.length() - 2);
    if (!ref.starts_with('e'))
        return {};
    auto number = ref.substring_view(1).to_number<u64>();
    if (!number.has_value())
        return {};
    // The mirror has yet to print a ref for the current document, so this ref belongs to a previous document.
    if (!m_tree_document.has_value() || m_refs_document != m_tree_document)
        return id_of_no_node;
    if (*number < m_first_ref || *number - m_first_ref >= m_node_of_ref.size())
        return id_of_no_node;
    return m_node_of_ref[*number - m_first_ref];
}

String PageMirror::stale_ref_message(StringView ref)
{
    return MUST(String::formatted("stale ref {}: element is gone, call page_read", ref));
}

// NB: A URL can carry a user name and a password, which no agent needs, and a fragment, which can carry a token.
String PageMirror::url_for_agents(URL::URL url)
{
    url.set_username(""sv);
    url.set_password(""sv);
    return neutralize_markers(url.serialize(URL::ExcludeFragment::Yes));
}

String PageMirror::tab_line(ViewImplementation const& view)
{
    auto title = collapse_whitespace(view.title().to_utf8(), longest_name_in_code_points);
    return MUST(String::formatted("t{} {} {}", view.view_id(), quoted(title), url_for_agents(view.url())));
}

String PageMirror::failed_tab_line(ViewImplementation const& view)
{
    return MUST(String::formatted("t{} (load failed) {}", view.view_id(), url_for_agents(view.url())));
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

ErrorOr<Vector<SnapshotLine>, SnapshotError> PageMirror::snapshot_lines(SnapshotOptions const& options, bool* was_cut) const
{
    auto view = ViewImplementation::find_view_by_id(m_view_id);
    if (!view.has_value())
        return SnapshotError { MUST(String::formatted("tab t{} is closed: call tabs_list", m_view_id)) };
    if (!has_tree())
        return SnapshotError { "the page has no content to read yet: call page_read again"_string };

    auto start_id = m_tree->root_id();
    if (options.scope.has_value()) {
        if (!m_tree->node(*options.scope))
            return SnapshotError { stale_ref_message(*options.scope == id_of_no_node ? "of an earlier page"_string : ref_for(*options.scope)) };
        start_id = *options.scope;
    }
    will_print_refs();

    Renderer renderer { *this, options, options.region == SnapshotOptions::Region::Viewport ? viewport_of(*view) : Optional<Gfx::IntRect> {}, view->url() };
    auto lines = renderer.render(start_id);
    if (was_cut)
        *was_cut = renderer.ran_out_of_budget();
    return lines;
}

namespace {

// Where the viewport is on the page, in CSS pixels.
struct PageGeometry {
    Gfx::IntRect viewport;
    // How far the user has scrolled the page.
    Gfx::IntPoint scroll_offset;
    // How far down the boxes of the page reach, from the top of the page.
    int content_height { 0 };
};

// NB: The root's box is the box of the html element. A page can make that box as small as the viewport while its
//     content goes on below it. The boxes of all nodes together say how far the page reaches, which is what the
//     document's scroll height says in the page.
Optional<PageGeometry> geometry_of(AccessibilityTreeManager const& tree, Optional<Gfx::IntRect> viewport)
{
    auto const* root = tree.root();
    if (!root || !viewport.has_value() || viewport->is_empty())
        return {};
    PageGeometry geometry;
    geometry.viewport = *viewport;
    geometry.scroll_offset = { max(0, -root->bounds.x()), max(0, -root->bounds.y()) };

    struct Pending {
        i64 id { 0 };
        Gfx::IntPoint origin;
    };
    Vector<Pending> pending;
    pending.append({ root->id, {} });
    size_t visited = 0;
    while (!pending.is_empty() && ++visited <= most_nodes_visited_per_snapshot) {
        auto current = pending.take_last();
        auto const* node = tree.node(current.id);
        if (!node)
            continue;
        if (!node->bounds.is_empty()) {
            auto on_page = node->bounds.translated(current.origin).translated(geometry.scroll_offset);
            // NB: A page parks menus and helper texts at negative positions, where no scroll reaches them.
            if (on_page.right() > 0 && on_page.bottom() > 0)
                geometry.content_height = max(geometry.content_height, on_page.bottom());
        }
        auto origin_of_children = current.origin.translated(node->bounds.location());
        for (auto child_id : node->child_ids)
            pending.append({ child_id, origin_of_children });
    }
    return geometry;
}

// Where a node that a viewport snapshot leaves out is, as seen from the viewport.
enum class Place : u8 {
    // The node is in the viewport. A line budget left its line out.
    InViewport,
    Above,
    Below,
    Beside,
    // The node has no box, or its box is at a negative position of the page. No scroll shows it.
    Hidden,
};

Place place_of(AccessibilityTreeManager const& tree, AccessibilityNodeData const& node, PageGeometry const& geometry)
{
    auto bounds = tree.bounds_in_viewport(node);
    if (bounds.is_empty())
        return Place::Hidden;
    auto on_page = bounds.translated(geometry.scroll_offset);
    if (on_page.right() <= 0 || on_page.bottom() <= 0)
        return Place::Hidden;
    auto const& viewport = geometry.viewport;
    if (bounds.top() >= viewport.bottom())
        return Place::Below;
    if (bounds.bottom() <= viewport.top())
        return Place::Above;
    if (bounds.left() >= viewport.right() || bounds.right() <= viewport.left())
        return Place::Beside;
    // A box that crosses the viewport belongs to a container. Its line is left out because all its lines are.
    if (bounds.bottom() > viewport.bottom())
        return Place::Below;
    if (bounds.top() < viewport.top())
        return Place::Above;
    return Place::InViewport;
}

// The lines that a viewport snapshot leaves out, counted by kind.
struct LinesLeftOut {
    size_t lines { 0 };
    size_t headings { 0 };
    size_t links { 0 };
    size_t controls { 0 };

    void count(SnapshotLine const& line)
    {
        ++lines;
        if (line.text.starts_with_bytes("link"sv))
            ++links;
        else if (line.text.starts_with_bytes("heading"sv))
            ++headings;
        else if (line.text.contains(" [e"sv))
            ++controls;
    }

    // The kinds in parentheses with a space in front, or nothing when the lines are of no counted kind.
    String kinds() const
    {
        StringBuilder builder;
        auto add = [&](size_t count, StringView one, StringView many) {
            if (count > 0)
                builder.appendff("{}{} {}", builder.is_empty() ? " ("sv : ", "sv, count, count == 1 ? one : many);
        };
        add(headings, "heading"sv, "headings"sv);
        add(links, "link"sv, "links"sv);
        add(controls, "other control"sv, "other controls"sv);
        if (!builder.is_empty())
            builder.append(')');
        return builder.to_string_without_validation();
    }
};

// A viewport snapshot leaves lines out. The note counts the lines that a scroll would show and says where they are.
// It counts the lines in parts that the page hides apart from them.
Optional<String> note_on_lines_left_out(AccessibilityTreeManager const& tree, Optional<Gfx::IntRect> viewport, Vector<SnapshotLine> const& lines, Vector<SnapshotLine> const& whole_page_lines)
{
    if (whole_page_lines.size() <= lines.size())
        return {};
    auto geometry = geometry_of(tree, move(viewport));
    if (!geometry.has_value())
        return MUST(String::formatted("--- {} more lines outside the viewport: page_read region=\"page\" ---", whole_page_lines.size() - lines.size()));

    HashTable<i64> shown;
    for (auto const& line : lines)
        shown.set(line.node_id);
    size_t above = 0;
    size_t below = 0;
    size_t beside = 0;
    LinesLeftOut reachable;
    LinesLeftOut hidden;
    for (auto const& line : whole_page_lines) {
        auto const* node = shown.contains(line.node_id) ? nullptr : tree.node(line.node_id);
        if (!node)
            continue;
        switch (place_of(tree, *node, *geometry)) {
        case Place::InViewport:
            continue;
        case Place::Hidden:
            hidden.count(line);
            continue;
        case Place::Above:
            ++above;
            break;
        case Place::Below:
            ++below;
            break;
        case Place::Beside:
            ++beside;
            break;
        }
        reachable.count(line);
    }
    if (reachable.lines == 0 && hidden.lines == 0)
        return {};

    StringBuilder note;
    note.append("--- "sv);
    auto const& shown_rect = geometry->viewport;
    auto scroll_y = geometry->scroll_offset.y();
    if (scroll_y == 0 && geometry->content_height <= shown_rect.height())
        note.appendff("the viewport, {} by {} px, shows the whole page, which is {} px high", shown_rect.width(), shown_rect.height(), geometry->content_height);
    else
        note.appendff("the viewport shows {} by {} px, from {} px down a page {} px high", shown_rect.width(), shown_rect.height(), scroll_y, max(geometry->content_height, scroll_y + shown_rect.height()));

    if (reachable.lines > 0) {
        StringBuilder places;
        auto add = [&](size_t count, StringView place) {
            if (count > 0)
                places.appendff("{}{} {}", places.is_empty() ? ""sv : ", "sv, count, place);
        };
        add(above, "above"sv);
        add(below, "below"sv);
        add(beside, "beside"sv);
        note.appendff("; {} more {} outside the viewport, {}{}", reachable.lines, reachable.lines == 1 ? "line"sv : "lines"sv, places.string_view(), reachable.kinds());
    }
    if (hidden.lines > 0)
        note.appendff("; {} more {} in parts that the page hides or keeps off the page, which no scroll shows{}", hidden.lines, hidden.lines == 1 ? "line"sv : "lines"sv, hidden.kinds());
    note.append(": page_read region=\"page\""sv);
    note.append(" ---"sv);
    return note.to_string_without_validation();
}

// A navigation landmark folds into one line once it has this many lines under it.
constexpr size_t fewest_lines_of_a_folded_navigation = 4;

// An agent that arrives on a page wants its content before its menus. This function moves the lines of the main
// landmark to the front. It folds each navigation landmark outside the main landmark into one line, which says how
// much the landmark holds and which scope prints it. The function returns a note for the agent when it changed the
// lines.
Optional<String> lead_with_main(PageMirror const& mirror, Vector<SnapshotLine>& lines)
{
    auto const& tree = mirror.tree();
    auto has_role = [&](SnapshotLine const& line, StringView role) {
        auto const* node = tree.node(line.node_id);
        return node && node->role == role;
    };
    auto end_of_subtree = [&](size_t index) {
        auto end = index + 1;
        while (end < lines.size() && lines[end].depth > lines[index].depth)
            ++end;
        return end;
    };

    Optional<size_t> main_start;
    for (size_t index = 0; index < lines.size(); ++index) {
        if (has_role(lines[index], "main"sv) && end_of_subtree(index) > index + 1) {
            main_start = index;
            break;
        }
    }
    if (!main_start.has_value())
        return {};
    auto main_end = end_of_subtree(*main_start);
    auto main_depth = lines[*main_start].depth;

    Vector<SnapshotLine> main_lines;
    Vector<SnapshotLine> other_lines;
    size_t folded = 0;
    for (size_t index = 0; index < lines.size();) {
        if (index == *main_start) {
            for (; index < main_end; ++index) {
                auto line = move(lines[index]);
                line.depth -= main_depth;
                main_lines.append(move(line));
            }
            continue;
        }
        auto end = end_of_subtree(index);
        auto holds_main = index < *main_start && end > *main_start;
        if (has_role(lines[index], "navigation"sv) && !holds_main && end - index - 1 >= fewest_lines_of_a_folded_navigation) {
            LinesLeftOut held;
            for (auto inner = index + 1; inner < end; ++inner)
                held.count(lines[inner]);
            auto line = move(lines[index]);
            auto kinds = held.kinds();
            if (kinds.is_empty())
                kinds = MUST(String::formatted(" ({} lines)", held.lines));
            line.text = MUST(String::formatted("{}{}: page_read scope=\"{}\" to expand", line.text, kinds, mirror.ref_for(line.node_id)));
            other_lines.append(move(line));
            ++folded;
            index = end;
            continue;
        }
        other_lines.append(move(lines[index]));
        ++index;
    }
    auto main_was_first = *main_start == 0;
    lines = move(main_lines);
    lines.extend(move(other_lines));
    // NB: A page whose main landmark is its first line, with no menu to fold, reads as it did.
    if (folded == 0 && main_was_first)
        return {};
    if (folded == 0)
        return "--- the main content comes first, then the rest of the page ---"_string;
    return "--- the main content comes first, then the rest of the page, with each navigation menu folded into one line ---"_string;
}

}

ErrorOr<String, SnapshotError> PageMirror::snapshot_text(SnapshotOptions const& options) const
{
    auto was_cut = false;
    auto lines = TRY(snapshot_lines(options, &was_cut));

    Vector<String> notes;
    if (was_cut)
        notes.append("--- the page is too large to read whole, so the end is missing: page_read with scope=\"<ref of a part>\", or page_find ---"_string);
    if (options.region == SnapshotOptions::Region::Viewport) {
        auto whole_page_options = options;
        whole_page_options.region = SnapshotOptions::Region::Page;
        auto whole_page_lines = TRY(snapshot_lines(whole_page_options));
        auto view = ViewImplementation::find_view_by_id(m_view_id);
        if (auto note = note_on_lines_left_out(*m_tree, view.has_value() ? viewport_of(*view) : Optional<Gfx::IntRect> {}, lines, whole_page_lines); note.has_value())
            notes.append(note.release_value());
    }

    // The mirror includes page text when a page has too few controls for a useful outline. Plain text and JSON pages
    // often need this fallback.
    if (options.mode == SnapshotOptions::Mode::Interactive && lines.size() <= most_lines_of_a_thin_outline) {
        auto text_options = options;
        text_options.mode = SnapshotOptions::Mode::Text;
        if (auto text_lines = snapshot_lines(text_options); !text_lines.is_error() && text_lines.value().size() > lines.size()) {
            notes.append("--- the page has next to nothing to act on, so its text follows, as page_read mode=\"text\" gives it ---"_string);
            lines.extend(text_lines.release_value());
        }
    }

    // NB: The notes above count lines by their nodes, so the lines change their order only now.
    if (options.leads_with_main && options.mode == SnapshotOptions::Mode::Interactive && !options.scope.has_value()) {
        if (auto note = lead_with_main(*this, lines); note.has_value())
            notes.append(note.release_value());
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
    if (!has_tree())
        return "the page has no content to read yet: call page_find again"_string;
    will_print_refs();
    SnapshotOptions options;
    options.mode = SnapshotOptions::Mode::Full;
    options.region = SnapshotOptions::Region::Page;
    Renderer renderer { *this, options, {}, view.has_value() ? Optional<URL::URL> { view->url() } : Optional<URL::URL> {} };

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

    // NB: A sentence is often several text leaves, with a link or an emphasis between them. So a text is searched and
    //     printed as the whole text of the block it is in, once for the block.
    HashMap<i64, String> block_texts;
    HashTable<i64> blocks_matched;
    auto block_of = [&](AccessibilityNodeData const& text_leaf) {
        auto const* block = m_tree->node(text_leaf.parent_id);
        while (block && !is_block(*block) && m_tree->node(block->parent_id) && block->id != m_tree->root_id())
            block = m_tree->node(block->parent_id);
        return block;
    };
    Function<void(AccessibilityNodeData const&, StringBuilder&)> collect_block_text = [&](AccessibilityNodeData const& node, StringBuilder& text) {
        if (node.is_password || text.length() > longest_block_text_to_search_in_bytes)
            return;
        for (auto child_id : node.child_ids) {
            auto const* child = m_tree->node(child_id);
            if (!child)
                continue;
            if (is_text_leaf(*child))
                text.append(child->name);
            else if (!is_block(*child) || child->child_ids.is_empty())
                collect_block_text(*child, text);
            else
                text.append(' ');
        }
    };
    auto text_of_block = [&](AccessibilityNodeData const& block) -> String const& {
        return block_texts.ensure(block.id, [&] {
            StringBuilder text;
            collect_block_text(block, text);
            return collapse_whitespace(text.string_view());
        });
    };
    // The part of a long text around the place that matches.
    auto excerpt_of = [&](String const& text) {
        auto bytes = text.bytes_as_string_view();
        static constexpr size_t most_bytes_around = 160;
        if (bytes.length() <= most_bytes_around * 2)
            return text;
        size_t position = 0;
        while (position < bytes.length() && !bytes.substring_view(position).starts_with(query, CaseSensitivity::CaseInsensitive))
            ++position;
        auto start = position > most_bytes_around ? position - most_bytes_around : 0;
        auto end = min(bytes.length(), position + query.length() + most_bytes_around);
        auto is_inside_a_character = [&](size_t index) { return index < bytes.length() && (static_cast<u8>(bytes[index]) & 0xC0) == 0x80; };
        while (start > 0 && is_inside_a_character(start))
            --start;
        while (end < bytes.length() && is_inside_a_character(end))
            ++end;
        return MUST(String::formatted("{}{}{}", start > 0 ? "..."sv : ""sv, bytes.substring_view(start, end - start), end < bytes.length() ? "..."sv : ""sv));
    };

    Function<void(i64, i64, bool)> visit = [&](i64 node_id, i64 element_id, bool ancestor_matched) {
        auto const* node = m_tree->node(node_id);
        if (!node)
            return;

        auto text_leaf = is_text_leaf(*node);
        auto matched = false;
        if (node_id != m_tree->root_id() && (!role.has_value() || node->role == *role || (text_leaf && *role == "text"sv))) {
            if (text_leaf) {
                auto const* block = block_of(*node);
                if (!ancestor_matched && block && !blocks_matched.contains(block->id) && contains_query(text_of_block(*block))) {
                    matched = true;
                    blocks_matched.set(block->id);
                } else if (!block) {
                    matched = !ancestor_matched && contains_query(node->name);
                }
            } else {
                auto const& details = *node->details;
                matched = contains_query(node->name) || contains_query(details.description) || (!node->is_password && contains_query(details.value));
            }
        }

        String line;
        auto is_context = !text_leaf && (is_landmark(*node) || is_dialog(*node) || node->heading_level > 0);
        if (matched || is_context) {
            if (auto const* block = text_leaf ? block_of(*node) : nullptr)
                line = MUST(String::formatted("text {} [{}]", quoted(excerpt_of(text_of_block(*block))), ref_for(block->id)));
            else if (text_leaf)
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
