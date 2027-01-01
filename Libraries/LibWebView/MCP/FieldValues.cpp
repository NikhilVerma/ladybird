/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/CharacterTypes.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <LibWebView/MCP/FieldValues.h>
#include <LibWebView/MCP/PageMirror.h>
#include <math.h>

namespace WebView::MCP {

static constexpr size_t longest_value_shown_in_code_points = 80;
static constexpr size_t longest_text_collected_in_bytes = 100000;

bool takes_a_whole_value(StringView input_type)
{
    return input_type.is_one_of("date"sv, "month"sv, "week"sv, "time"sv, "datetime-local"sv, "number"sv, "range"sv, "color"sv);
}

bool is_edited_in_parts(StringView input_type)
{
    return input_type.is_one_of("date"sv, "month"sv, "week"sv, "time"sv, "datetime-local"sv, "range"sv, "color"sv);
}

StringView value_format_of(StringView input_type)
{
    if (input_type == "time"sv)
        return "the time as HH:MM, such as 18:30"sv;
    if (input_type == "date"sv)
        return "the date as YYYY-MM-DD, such as 2027-01-31"sv;
    if (input_type == "datetime-local"sv)
        return "the date and time as YYYY-MM-DDTHH:MM, such as 2027-01-31T18:30"sv;
    if (input_type == "month"sv)
        return "the month as YYYY-MM, such as 2027-01"sv;
    if (input_type == "week"sv)
        return "the week as YYYY-Www, such as 2027-W05"sv;
    if (input_type == "color"sv)
        return "the color as #rrggbb, such as #ff8800"sv;
    if (input_type.is_one_of("number"sv, "range"sv))
        return "a number, such as 42"sv;
    return {};
}

// Makes one line of a text for an answer: white space runs become one space, and a long text ends in "...".
static String on_one_line(StringView text, Optional<size_t> limit = {})
{
    StringBuilder builder;
    auto pending_space = false;
    size_t length = 0;
    for (auto code_point : Utf8View { text }) {
        if (is_ascii_space(code_point) || is_ascii_control(code_point) || code_point == 0xA0) {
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

static String shown(StringView value)
{
    StringBuilder builder;
    builder.append('"');
    auto line = on_one_line(value, longest_value_shown_in_code_points);
    for (auto code_point : Utf8View { line.bytes_as_string_view() }) {
        if (code_point == '"' || code_point == '\\')
            builder.append('\\');
        // NB: An answer must not carry the markers that wrap page content.
        if (code_point == '<')
            builder.append('\\');
        builder.append_code_point(code_point);
    }
    builder.append('"');
    return builder.to_string_without_validation();
}

static void collect_text(AccessibilityTreeManager const& tree, AccessibilityNodeData const& node, StringBuilder& text)
{
    if (node.is_password || text.length() > longest_text_collected_in_bytes)
        return;
    for (auto child_id : node.child_ids) {
        auto const* child = tree.node(child_id);
        if (!child)
            continue;
        if (child->role == "text leaf"sv) {
            text.append(child->name);
        } else {
            // NB: A block inside editable text starts a line of its own.
            text.append(' ');
            collect_text(tree, *child, text);
        }
    }
}

String text_held_by(AccessibilityTreeManager const& tree, AccessibilityNodeData const& node)
{
    auto const& details = *node.details;
    if (!details.value.is_empty())
        return details.value;
    if (node.is_password)
        return {};
    if (details.value_numeric.has_value() && !isnan(*details.value_numeric))
        return MUST(String::formatted("{}", *details.value_numeric));
    // An element that the page makes editable holds its text in the nodes inside it.
    StringBuilder text;
    collect_text(tree, node, text);
    return on_one_line(text.string_view());
}

static bool is_same_color(StringView first, StringView second)
{
    return first.equals_ignoring_ascii_case(second);
}

FillOutcome check_fill(AccessibilityTreeManager const& tree, AccessibilityNodeData const& node, StringView ref, StringView wanted, StringView text_before)
{
    auto input_type = PageMirror::input_type_of(node);
    auto held = text_held_by(tree, node);

    if (node.is_password) {
        // NB: An answer never says what a password field holds, or how long it is.
        if (wanted.is_empty() == held.is_empty())
            return { true, "ok"_string };
        return { false, MUST(String::formatted("{} is a password field and is {} after the fill: click it, then use type", ref, held.is_empty() ? "still empty"sv : "not empty"sv)) };
    }

    if (takes_a_whole_value(input_type.bytes_as_string_view())) {
        auto took = held == wanted;
        if (input_type == "color"sv)
            took = is_same_color(held.bytes_as_string_view(), wanted);
        if (input_type.is_one_of("number"sv, "range"sv)) {
            auto wanted_number = wanted.to_number<double>();
            auto const& held_number = node.details->value_numeric;
            took = wanted.is_empty() ? !held_number.has_value() : (wanted_number.has_value() && held_number.has_value() && *wanted_number == *held_number);
        }
        if (took)
            return { true, "ok"_string };
        StringBuilder reason;
        reason.appendff("{} is {} and ", ref, PageMirror::input_kind_of(node));
        if (held.is_empty())
            reason.append("is empty after the fill"sv);
        else
            reason.appendff("holds {} after the fill", shown(held.bytes_as_string_view()));
        reason.appendff(", not {}: pass {}", shown(wanted), value_format_of(input_type.bytes_as_string_view()));
        if (input_type.is_one_of("number"sv, "range"sv))
            reason.append(", that its limits and its step allow"sv);
        else if (input_type != "color"sv)
            reason.append(", within its limits"sv);
        return { false, reason.to_string_without_validation() };
    }

    // NB: A field with one line drops line breaks, and a page may trim what it is given. Such a text took.
    if (held == wanted || on_one_line(held.bytes_as_string_view()) == on_one_line(wanted))
        return { true, "ok"_string };
    // NB: The "set_text" action sets input and textarea elements. It leaves an element that the page itself makes
    //     editable as it was, which the two answers below report.
    if (held.is_empty())
        return { false, MUST(String::formatted("{} is still empty after the fill, so the page did not take the text: click it, then use type", ref)) };
    if (held == text_before)
        return { false, MUST(String::formatted("{} still holds {} after the fill, so the page did not take the text: click it, press ControlOrMeta+a, then use type", ref, shown(held.bytes_as_string_view()))) };
    return { true, MUST(String::formatted("ok, and the page changed the text: the field now holds {}", shown(held.bytes_as_string_view()))) };
}

}
