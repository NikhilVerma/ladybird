/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibCore/Forward.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>
#include <LibWebView/AccessibilityTreeManager.h>
#include <LibWebView/Forward.h>

namespace WebView::MCP {

struct SnapshotOptions {
    enum class Mode : u8 {
        // The nodes an agent can act on, with headings and landmarks as context.
        Interactive,
        // Every meaningful node, text included.
        Full,
        // The readable text alone, one paragraph a line, without refs.
        Text,
    };
    enum class Region : u8 {
        Viewport,
        Page,
    };

    Mode mode { Mode::Interactive };
    Region region { Region::Viewport };
    // The node whose subtree to print, instead of the page's.
    Optional<i64> scope;
    size_t max_chars { 20000 };
    // Whether links print a short form of their target.
    bool urls { false };
};

// Why there is no snapshot, in words for the agent that name the fix.
struct SnapshotError {
    String message;
};

// One line of a snapshot, before indentation. A caller that compares two snapshots compares these.
struct SnapshotLine {
    size_t depth { 0 };
    String text;
    // The node the line is for.
    i64 node_id { -1 };

    String indented() const;
};

// What the MCP server knows of one tab's page: a copy of its accessibility tree, kept current by the changes that
// WebContent sends, and the text that an agent reads of it.
class PageMirror : public Weakable<PageMirror> {
public:
    AK_ALLOC_WITH_KMALLOC;

    // NB: The view has one callback for whole trees and one for changes, and the UI owns both. The mirror wraps them:
    //     The callbacks it installs call the UI's first, and keep doing so once the mirror is gone.
    static NonnullOwnPtr<PageMirror> create(ViewImplementation&);
    ~PageMirror();

    u64 view_id() const { return m_view_id; }

    // Asks WebContent for the whole tree again, and calls back once it has arrived, or with an error once it has not
    // for some seconds. The tree held then is as fresh as the page can say.
    using OnRefreshed = Function<void(ErrorOr<void>)>;
    void refresh(OnRefreshed);

    bool has_tree() const { return !m_tree->is_empty(); }
    AccessibilityTreeManager const& tree() const { return *m_tree; }
    // When the tree held last changed, for a caller that waits for the page to settle.
    MonotonicTime last_change_time() const { return m_last_change_time; }
    Function<void()> on_change;

    // The lines of a snapshot, without the header and the wrapper.
    ErrorOr<Vector<SnapshotLine>, SnapshotError> snapshot_lines(SnapshotOptions const&) const;
    // The whole answer of page_read: the header, what was cut, and the lines between the markers of untrusted content.
    ErrorOr<String, SnapshotError> snapshot_text(SnapshotOptions const&) const;
    // The whole answer of page_find.
    String find_text(StringView query, Optional<StringView> role, size_t max_results) const;

    // The first line of a snapshot, and the markers that page content goes between.
    String header_line() const;
    // The same without the word in front, as tabs_list prints it: the tab's ID, its title, and its URL.
    static String tab_line(ViewImplementation const&);
    String page_content_opening_line() const;
    static StringView page_content_closing_line() { return "</page-content>"sv; }

    // A ref such as "e12" names a node of the tree held. Refs are short forms of node IDs, so they are read against
    // the tree that printed them.
    String ref_for(i64 node_id) const;
    Optional<i64> node_id_for_ref(StringView) const;
    static String stale_ref_message(StringView ref);

private:
    explicit PageMirror(ViewImplementation&);

    void did_receive_tree(u64 sequence, EncodedAccessibilityTree const&);
    void did_receive_delta(u64 base_sequence, u64 sequence, EncodedAccessibilityTreeDelta const&);
    void finish_refresh(ErrorOr<void>);
    void did_change();

    u64 m_view_id { 0 };
    NonnullOwnPtr<AccessibilityTreeManager> m_tree;
    MonotonicTime m_last_change_time;
    Vector<OnRefreshed> m_refresh_waiters;
    RefPtr<Core::Timer> m_refresh_timeout;
};

}
