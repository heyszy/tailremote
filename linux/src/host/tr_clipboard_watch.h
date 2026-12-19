#pragma once

/*
 * Watches the Wayland clipboard with `wl-paste --watch` and reports each new selection as a
 * data-channel message for the web viewer, matching what the macOS and Windows hosts send:
 *   {"type":"clipboard-text","text":"..."}  text up to TR_CLIP_WATCH_INLINE_TEXT bytes
 *   {"type":"clipboard-text","fetch":true}  longer text; the viewer GETs /api/clipboard
 *   {"type":"clipboard-rich"}               images, files or other non-text content
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_CLIP_WATCH_INLINE_TEXT (64u * 1024u)
#define TR_CLIP_WATCH_MAX_TEXT    (2u * 1024u * 1024u)

typedef enum {
    TR_CLIP_WATCH_NONE,
    TR_CLIP_WATCH_TEXT,
    TR_CLIP_WATCH_RICH,
} tr_clip_watch_kind_t;

/* Classify a `wl-paste --list-types` listing. For TEXT, *text_type is the type to read. */
tr_clip_watch_kind_t tr_clipboard_watch_classify(const char *types, const char **text_type);

/* Message for a text selection, or NULL when there is nothing to send. Caller frees. */
char *tr_clipboard_watch_text_message(const char *text, size_t len, size_t *out_len);

typedef struct tr_clipboard_watch tr_clipboard_watch_t;

/* Return true if anyone is connected; the clipboard is only read when this is true. */
typedef bool (*tr_clipboard_watch_wanted_fn)(void *ud);
/* Deliver a message; called on the watch thread. */
typedef void (*tr_clipboard_watch_emit_fn)(void *ud, const char *json, size_t len);

tr_clipboard_watch_t *tr_clipboard_watch_start(tr_clipboard_watch_wanted_fn wanted,
                                               tr_clipboard_watch_emit_fn emit, void *ud);
void tr_clipboard_watch_stop(tr_clipboard_watch_t *w);

#ifdef __cplusplus
}
#endif
