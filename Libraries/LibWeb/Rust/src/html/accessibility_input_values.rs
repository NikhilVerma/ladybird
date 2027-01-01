/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! What the accessibility tree says about the kind and the limits of an input element, and the action that gives an
//! input element a whole value at once.
//!
//! NB: The user edits a date or a time one field at a time, picks a color in a picker, and drags the thumb of a
//!     slider. A client of the tree holds the whole value as one string in the format that the element submits. The
//!     action takes that string and runs the steps that the engine runs when the user commits such a value.

use ak::Utf16String;

use super::accessibility_actions::set_focus_target;
use super::color_well::parses_as_a_css_color_value;
use super::focus::{FocusTrigger, RequestedFocusVisibility, ScrollIntoViewOnFocus, focused_area, run_focusing_steps};
use super::form_controls::is_actually_disabled;
use super::html_element::input_method_context_changed;
use super::html_input_element::is_mutable;
use super::input::convert_string_to_number;
use super::input_interaction::{did_pick_color, set_slider_value_from_user};
use super::input_state::{sanitize_value, type_state};
use super::key_input::replace_selected_text;
use super::microsyntaxes::code_units;
use super::presentational_hints::attribute;
use super::text_control::{SELECTION_DIRECTION_NONE, SelectionSource, relevant_value_length, set_the_selection_range};
use super::{date_time_fields, input};
use crate::dom::document::is_fully_active;
use crate::dom::element::as_element;
use crate::dom::element_core::{
    INPUT_TYPE_STATE_COLOR, INPUT_TYPE_STATE_DATE, INPUT_TYPE_STATE_EMAIL, INPUT_TYPE_STATE_FILE_UPLOAD,
    INPUT_TYPE_STATE_LOCAL_DATE_AND_TIME, INPUT_TYPE_STATE_MONTH, INPUT_TYPE_STATE_NUMBER, INPUT_TYPE_STATE_RANGE,
    INPUT_TYPE_STATE_TELEPHONE, INPUT_TYPE_STATE_TIME, INPUT_TYPE_STATE_URL, INPUT_TYPE_STATE_WEEK,
};
use crate::dom::entry_node::EntryNode;
use crate::dom::node_class::NodeClassId;
use crate::dom::node_ref::NodeRef;
use crate::stage::MainThread;

/// The type keyword of an input element in the state `type_state`, for the states whose role leaves the kind of the
/// field open.
fn described_type_keyword(type_state: u8) -> Option<&'static str> {
    match type_state {
        INPUT_TYPE_STATE_TELEPHONE => Some("tel"),
        INPUT_TYPE_STATE_URL => Some("url"),
        INPUT_TYPE_STATE_EMAIL => Some("email"),
        INPUT_TYPE_STATE_DATE => Some("date"),
        INPUT_TYPE_STATE_MONTH => Some("month"),
        INPUT_TYPE_STATE_WEEK => Some("week"),
        INPUT_TYPE_STATE_TIME => Some("time"),
        INPUT_TYPE_STATE_LOCAL_DATE_AND_TIME => Some("datetime-local"),
        INPUT_TYPE_STATE_NUMBER => Some("number"),
        INPUT_TYPE_STATE_RANGE => Some("range"),
        INPUT_TYPE_STATE_COLOR => Some("color"),
        INPUT_TYPE_STATE_FILE_UPLOAD => Some("file"),
        _ => None,
    }
}

/// The value of the attribute `name` of `input` as the page wrote it, where `is_valid` accepts its code units.
/// NB: A valid limit holds only ASCII letters, digits and punctuation, so the result has no space and no markup.
fn valid_attribute(
    main_thread: &MainThread<'_>,
    input: NodeRef,
    name: usize,
    is_valid: impl Fn(&[u16]) -> bool,
) -> Option<String> {
    let units = code_units(attribute(as_element(main_thread, input), name)?.units());
    if !is_valid(&units) {
        return None;
    }
    let text = String::from_utf16(&units).ok()?;
    text.bytes().all(|byte| byte.is_ascii_graphic()).then_some(text)
}

/// The kind and the limits of `input`, an input element, as words of the form `name=value` with one space between
/// them: its type keyword, then its min, max and step attributes where they hold values that are valid for the type.
/// A time input with all three gives `type=time min=11:00 max=21:00 step=900`. The function gives nothing for an
/// input whose role tells its kind already, such as a checkbox or a plain text field.
pub(crate) fn describe(main_thread: &MainThread<'_>, input: NodeRef) -> Option<Utf16String> {
    let type_state = type_state(input);
    let mut words = vec![format!("type={}", described_type_keyword(type_state)?)];
    if input::value_as_number_applies(type_state) {
        let is_limit = |units: &[u16]| convert_string_to_number(type_state, units).is_some();
        let is_step =
            |units: &[u16]| convert_string_to_number(INPUT_TYPE_STATE_NUMBER, units).is_some_and(|step| step > 0.0);
        let is_range = type_state == INPUT_TYPE_STATE_RANGE;
        let minimum = valid_attribute(main_thread, input, ak::fly_string_raw!("min"), is_limit);
        let maximum = valid_attribute(main_thread, input, ak::fly_string_raw!("max"), is_limit);
        // NB: A slider always has limits. Without the attributes they are 0 and 100.
        if let Some(minimum) = minimum.or_else(|| is_range.then(|| "0".to_owned())) {
            words.push(format!("min={minimum}"));
        }
        if let Some(maximum) = maximum.or_else(|| is_range.then(|| "100".to_owned())) {
            words.push(format!("max={maximum}"));
        }
        if let Some(step) = valid_attribute(main_thread, input, ak::fly_string_raw!("step"), is_step) {
            words.push(format!("step={step}"));
        }
    }
    Some(Utf16String::from_utf8(&words.join(" ")))
}

/// The user replaces the text of a number input by selecting all of it and typing. This function does the same to
/// `input` with `text`, and answers whether `input` took the focus and stayed mutable.
fn replace_text_of_number_input(main_thread: &mut MainThread<'_>, input: NodeRef, text: &Utf16String) -> bool {
    let document = input.document();
    set_focus_target(main_thread, document, None);
    run_focusing_steps(
        main_thread,
        Some(input),
        None,
        FocusTrigger::Key,
        ScrollIntoViewOnFocus::Yes,
        RequestedFocusVisibility::Unspecified,
    );
    // NB: A focus handler can move the input to another document, take the focus away, or make the input read-only.
    if input.document() != document || focused_area(document) != Some(input) || !is_mutable(main_thread, input) {
        return false;
    }
    let length = u32::try_from(relevant_value_length(main_thread, input)).unwrap_or(u32::MAX);
    set_the_selection_range(
        main_thread,
        input,
        Some(0),
        Some(length),
        SELECTION_DIRECTION_NONE,
        SelectionSource::Dom,
    );
    replace_selected_text(main_thread, document, text);
    input_method_context_changed(document);
    true
}

/// This action sets the value of the input element `node` to `text`, a raw string that the caller keeps. It does
/// what the user does with the picker, the fields, the thumb or the keyboard of the input. `text` is in the format
/// that the input submits: `18:30` for a time, `2027-01-31` for a date, `#ff8800` for a color, and a number for a
/// slider or a number input. The input fires the input and change events that the user's own change fires. The
/// action answers whether the input is of a kind that it sets, was free to change, and takes `text` as a value. A
/// `text` in another format changes nothing.
///
/// Runs script.
///
/// # Safety
///
/// `text` must be the raw word of a live string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rust_accessibility_set_input_value(node: EntryNode<'_>, text: usize) -> bool {
    // SAFETY: Guaranteed by the caller.
    let text = unsafe { Utf16String::from_raw_borrowed(text) };
    let (mut main_thread, node) = node.enter();
    let main_thread = &mut main_thread;
    if node.class_id() != NodeClassId::HTMLInputElement
        || !is_fully_active(node.document())
        || !node.is_connected()
        || is_actually_disabled(main_thread, node)
        || !is_mutable(main_thread, node)
    {
        return false;
    }
    match type_state(node) {
        INPUT_TYPE_STATE_DATE
        | INPUT_TYPE_STATE_MONTH
        | INPUT_TYPE_STATE_WEEK
        | INPUT_TYPE_STATE_TIME
        | INPUT_TYPE_STATE_LOCAL_DATE_AND_TIME => {
            // NB: A picker only offers valid values. A text that the input would sanitize away leaves the input as
            //     it is, so that a wrong format does not clear a value the page had.
            if !text.is_empty() && sanitize_value(main_thread, node, text.clone()).is_empty() {
                return false;
            }
            // NB: The user who picks a value in the date picker commits it the same way.
            date_time_fields::date_picker_closed(main_thread, node, Some(text));
            true
        }
        INPUT_TYPE_STATE_COLOR => {
            if !parses_as_a_css_color_value(&text) {
                return false;
            }
            did_pick_color(main_thread, node, text, true);
            true
        }
        INPUT_TYPE_STATE_RANGE => {
            let Some(number) = convert_string_to_number(INPUT_TYPE_STATE_RANGE, &text.to_utf16()) else {
                return false;
            };
            set_slider_value_from_user(main_thread, node, number, true);
            true
        }
        INPUT_TYPE_STATE_NUMBER => replace_text_of_number_input(main_thread, node, &text),
        _ => false,
    }
}
