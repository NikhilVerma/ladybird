# The Model Context Protocol server of the browser. Its sources are listed here, and not in the list of LibWebView,
# so that adding one does not touch that file.
target_sources(LibWebView PRIVATE
    CookieTools.cpp
    FieldValues.cpp
    InteractTools.cpp
    PageMirror.cpp
    Server.cpp
    Tools.cpp
)
