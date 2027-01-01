/*
 * Copyright (c) 2027-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibCore/Forward.h>
#include <LibURL/URL.h>
#include <LibWebCommon/HTML/CrossProcessId.h>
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

    // Whether a tree of the document that the tab shows now is held. A tree is of one document: the mirror drops it
    // when the tab shows another, and keeps none of a page that agents cannot read.
    bool has_tree() const;
    AccessibilityTreeManager const& tree() const { return *m_tree; }
    // When the tree held last changed, for a caller that waits for the page to settle.
    MonotonicTime last_change_time() const { return m_last_change_time; }
    // When the page last sent a change to the tree held, if it has. A whole tree that was asked for is no change.
    Optional<MonotonicTime> last_page_change_time() const { return m_last_page_change_time; }
    Function<void()> on_change;

    // The lines of a snapshot, without the header and the wrapper.
    // A page too large to render whole gives the lines up to a limit, and says so in `was_cut`.
    ErrorOr<Vector<SnapshotLine>, SnapshotError> snapshot_lines(SnapshotOptions const&, bool* was_cut = nullptr) const;
    // The whole answer of page_read: the header, what was cut, and the lines between the markers of untrusted content.
    ErrorOr<String, SnapshotError> snapshot_text(SnapshotOptions const&) const;
    // The whole answer of page_find.
    String find_text(StringView query, Optional<StringView> role, size_t max_results) const;

    // The first line of a snapshot, and the markers that page content goes between.
    String header_line() const;
    // The same without the word in front, as tabs_list prints it: the tab's ID, its title, and its URL.
    static String tab_line(ViewImplementation const&);
    // The same for a tab whose page did not load: its ID and the URL, and no title, which is the error page's.
    static String failed_tab_line(ViewImplementation const&);
    String page_content_opening_line() const;
    // Whether the tab shows a website: a document that a server sent over http or https. A page of the browser is none,
    // and neither is what the browser shows in place of a website under the website's URL: an error page, or the PDF
    // viewer. Every tool asks this, at the start of a call and whenever it goes on after a wait.
    static bool shows_a_website(ViewImplementation const&);
    // Whether the tab shows the browser's error page for a website that did not load. Such a tab is no website, so
    // nothing reads it or acts on it, but an agent may know of it and send it somewhere else.
    static bool shows_a_failed_load(ViewImplementation const&);
    // The document the tab shows, which whatever a tool reads of the tab or does to it belongs to.
    static Optional<Web::HTML::CrossProcessId> document_of(ViewImplementation const&);
    // A URL as agents see it: without a user name, a password, or a fragment.
    static String url_for_agents(URL::URL);
    static StringView page_content_closing_line() { return "</page-content>"sv; }

    // A ref such as "e12" names a node of a document this mirror has printed. The mirror numbers the nodes as it
    // prints them, and gives no number twice, so a ref never names a node of a document other than the one it was
    // printed for.
    // NB: A ref is good only while the tab shows the document that refs were last printed for: until then,
    //     node_id_for_ref() answers with an ID that no tree has.
    String ref_for(i64 node_id) const;
    Optional<i64> node_id_for_ref(StringView) const;
    static constexpr i64 id_of_no_node = -1;
    static String stale_ref_message(StringView ref);

private:
    explicit PageMirror(ViewImplementation&);

    void did_receive_tree(u64 sequence, EncodedAccessibilityTree const&);
    void did_receive_delta(u64 base_sequence, u64 sequence, EncodedAccessibilityTreeDelta const&);
    void finish_refresh(ErrorOr<void>);
    void did_change();
    void forget_tree();

    u64 m_view_id { 0 };
    NonnullOwnPtr<AccessibilityTreeManager> m_tree;
    MonotonicTime m_last_change_time;
    Optional<MonotonicTime> m_last_page_change_time;
    Vector<OnRefreshed> m_refresh_waiters;
    RefPtr<Core::Timer> m_refresh_timeout;
    // The document the tree held is of, and the one that a refresh under way asked.
    Optional<Web::HTML::CrossProcessId> m_tree_document;
    Optional<Web::HTML::CrossProcessId> m_refresh_document;
    // The nodes that have a ref, in the order of their refs, the first of which has the number m_first_ref.
    mutable Vector<i64> m_node_of_ref;
    mutable HashMap<i64, u64> m_ref_of_node;
    mutable u64 m_first_ref { 1 };
    void forget_refs() const;
    void will_print_refs() const;
    // The document that refs were printed for last. A ref means a node of that document alone.
    mutable Optional<Web::HTML::CrossProcessId> m_refs_document;
};

}
