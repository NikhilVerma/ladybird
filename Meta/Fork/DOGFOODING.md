# MCP dogfooding issues

A running list of problems found while using the MCP server as a real agent would. Newest first. Each says whether
it is fixed, and where the fix lives.

## Open

- **A cross-origin sign-in form is invisible to the agent.** The Apple ID sign-in page puts its form in an iframe from
  another origin, so `page_read` shows only the outer page's footer. An agent cannot see or fill the username and
  password fields. This is the cross-site frame limit below, met on a page that matters: sign-in. A sign-in grant that
  reads and fills a named auth frame would address it.
- **A session moves only when its cookies are in the other browser's store.** The Apple developer portal kept asking
  to sign in after an import, because the Chrome profile held no developer.apple.com session cookie to copy. Import
  moves what is there; it cannot recreate a session the source browser does not hold.
- **Refs grow across pages.** A ref such as `e100002016` appears after several navigations. They stay correct and
  bound to their document, but they get long and easy to mistype. A per-document or per-tab short prefix would help.
- **Page height in the cut note is an estimate.** The UI process has no scroll height, so the figure is the lowest
  box edge in the tree. A tall scrolling box inside a short page makes it too large.
- **Cross-site frames are not in `page_read`.** Their content needs its own grant and is left out for now.
- **The bridge is not inside the macOS `.app` bundle.** It is run from the build folder.
- **Self-modification by the shell.** A program with shell access to the same account can edit `Settings.json`
  before the browser starts, or start the browser with `--mcp-allow`. No tool can change settings, but the file and
  the flags are outside the browser. A confirmation in browser chrome when grants differ from the last user choice is
  designed, not built.
- **No video capture.**

## Fixed

- **`navigate` refused to run from `about:blank` or the new-tab page.** A browser that opened blank gave an agent no
  way in, because `navigate` rejected the only tab as an internal page. The tool now accepts a tab that shows an empty
  starting page when the agent navigates it to a URL, whoever opened that tab. The tab stays out of reading and acting
  until it holds a website.
- **Two browsers on the default socket.** The second one now says so in the settings status and refuses to start its
  own server, instead of showing "Off" with no reason.
- **Time, date, and number fields.** `fill` now sets these and reads the value back to confirm; the outline names the
  field type and its limits.
- **The cut note counted hidden nodes as "outside the viewport".** Fixed: hidden and box-less nodes are counted
  apart.
- **Default read dropped the text an agent came for.** It now keeps short text next to controls, folds site-wide
  navigation into one line, and leads with the main landmark.
- **Missing form controls.** Every input, select, and textarea appears now, whatever its type.
- **The settings switch did nothing.** `agents.js` was missing from the resource list, so the page never shipped its
  script. Fixed, with a test that clicks the real settings page.
- **`page_find` cut a sentence at an inline link.** It now returns the enclosing block's text.

## Notes, not bugs

- **A copied login can break.** Some sites bind a session to the device or ask for a second factor, so imported
  cookies do not always keep the user signed in. Observed to survive on claude.ai, which uses device binding.
