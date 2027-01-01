/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/String.h>
#include <AK/StringView.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>
#include <LibWebView/AccessibilityTreeManager.h>

namespace WebView::MCP {

// Whether the fill step gives an input of this type its whole value at once, through the "set_input_value"
// accessibility action: a date, a time, a number, a slider or a color. The fill step sets every other field as text.
bool takes_a_whole_value(StringView input_type);

// Whether the keys that a user types into an input of this type edit one part of its value, or none of it. The type
// step cannot enter a value into such an input.
bool is_edited_in_parts(StringView input_type);

// The format that the fill step takes for an input of this type, with an example, as the end of a sentence:
// "the time as HH:MM, such as 18:30". Empty for a type that takes any text.
StringView value_format_of(StringView input_type);

// What a field holds, as the accessibility tree reports it. The fill step reads it before and after it sets the field.
// NB: The text of a password field is its mask. The mask tells whether the field is empty and nothing else.
String text_held_by(AccessibilityTreeManager const&, AccessibilityNodeData const&);

// What the fill step found when it read the field back.
struct FillOutcome {
    bool took { false };
    // For a fill that took: "ok", or "ok" with what the page made of the text. For one that did not: the reason, with
    // what the field holds and the format to pass.
    String detail;
};

// Compares what the field holds after a fill with the text that the step asked for. `ref` names the field in the
// answer, and `text_before` is what text_held_by() gave before the fill.
FillOutcome check_fill(AccessibilityTreeManager const&, AccessibilityNodeData const&, StringView ref, StringView wanted, StringView text_before);

}
