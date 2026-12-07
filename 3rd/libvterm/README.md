# Bundled libvterm

- Version: 0.3.3
- Upstream archive: `https://www.leonerd.org.uk/code/libvterm/libvterm-0.3.3.tar.gz`
- Archive SHA-256: `09156F43DD2128BD347CBEEBE50D9A571D32C64E0CF18D211197946AFF7226E0`
- License: MIT, see `LICENSE`

Only the library sources required by SLink are bundled. The public headers remain in
`3rd/include` so existing consumers use one ABI definition.

## SLink patch

`src/screen.c` stops the reflow scan at row zero instead of decrementing to `-1` when
the first visible row is itself a continuation. The subsequent code uses that row as
an array index, so the original boundary could cause the access violation observed in
terminal resize crash dumps. The inclusive cursor-range comparison is synchronized
with the corrected upstream implementation as well.

SLink provides an optional `reflow_primary` callback to lay out the primary screen
and bounded application history together. It preserves explicit spaces, hard line
breaks and the cursor's deferred-wrap state. Streaming output holds at most one
screen of native rows instead of a native-cell copy of the entire history;
earlier rows are compacted under the existing history limits. Native input/output
snapshots are temporary and released before resize returns. Wide-character wrap
padding is marked separately in `VTermLineInfo`,
excluded from subsequent reflow and never exported as historical text. The
alternate screen retains coordinate-based layout for full-screen applications.

The record-count limit counts logical lines, not their display wraps. Resizing
alone cannot consume extra record slots. Physical-row storage is still charged
against the existing byte budget, which remains a hard memory limit. Blank-column
cursor offsets (Tab/CSI positioning) reflow across rows like written cells.

The fallback `sb_popline_info` callback restores complete historical rows and their
continuation metadata when the screen grows. It uses the new column capacity;
rows that are still too wide stay in bounded history instead of being truncated.
The screen initializes restored line metadata before use. Headers and bundled
sources must be rebuilt together.

The bundled public callback structs also provide the optional SLink
`sb_pushline_info` extension. The state layer reports outgoing row metadata before
scrolling mutates `lineinfo`; the screen layer forwards cells together with their
soft-wrap boundaries. Consumers that only use the original `sb_pushline` keep
the original path. SLink uses this information for logical-line history search
and copying, without treating explicit CR/LF as soft wraps. These headers and
the static library must be rebuilt together; this is not an upstream ABI change.

For memory-safety verification, configure with
`-DSLINK_ENABLE_ADDRESS_SANITIZER=ON -DSLINK_BUILD_TESTS=ON` and build a
`RelWithDebInfo` test target. The terminal resize regression suite is compatible with
MSVC AddressSanitizer.
