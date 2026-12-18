#ifndef DESCRY_APP_H
#define DESCRY_APP_H

#include <SDL.h>
#include <stdbool.h>
#include <stdint.h>

#include "buffer.h"
#include "decor.h"
#include "graph.h"
#include "image.h"
#include "markdown.h"
#include "mermaid.h"
#include "spell.h"
#include "tabs.h"
#include "vault.h"

typedef struct Font    Font;
typedef struct LuaHost LuaHost;

/* Top-level menus in the title-bar strip (and their mirrors in the
 * native macOS / Hisashi menu bars): File, Edit, View, Go, Help. */
#define MENU_COUNT 5

/* Per-frame record of an overflowing preview table's horizontal scrollbar,
 * rebuilt every render_preview and consumed by mouse/drag handling. The
 * scroll offset itself lives in MdLine.h_scroll (reset on re-parse). */
typedef struct {
    size_t   line;        /* index of the table's first MdLine (the scroll key) */
    SDL_Rect table;       /* visible table rect, for wheel hit-testing */
    SDL_Rect track;       /* scrollbar groove */
    SDL_Rect thumb;       /* draggable thumb */
    int      max_scroll;  /* content width - visible width */
} PreviewTableBar;

/* A cached, laid-out mermaid diagram + its scroll offsets, keyed by the
 * block's source text so it survives re-renders (and edits elsewhere in the
 * note). */
typedef struct {
    char*      src;          /* owned source copy (cache key)         */
    MmDiagram* diagram;      /* built layout (status carries OK/…)    */
    int        scroll_x;
    int        scroll_y;
} MermaidEntry;

/* Per-frame on-screen record of a mermaid block, for mouse hit-testing. */
typedef struct {
    int      cache_idx;
    SDL_Rect view;           /* clipped diagram viewport               */
    SDL_Rect htrack, hthumb; /* horizontal scrollbar (w/h 0 if absent) */
    SDL_Rect vtrack, vthumb; /* vertical scrollbar                     */
    int      max_x, max_y;
} MermaidBar;

typedef struct {
    SDL_Window*   window;
    SDL_Renderer* renderer;
    SDL_Texture* app_icon;
    struct Knit*  knit;         /* Knit theme stitch textures (knit.c) */
    struct Scriptorium* scriptorium;  /* Scriptorium theme art (scriptorium.c) */
    int           scr_dropcap_line;   /* preview line that gets the drop cap, -1 */
    int           win_w;
    int           win_h;
    float         dpi_scale;    /* device pixels / logical points; 1.0 std DPI */

    /* IDE chrome font (regular only) — title bar, menus, sidebar, status
     * bar, settings overlay, every modal/picker/popup. Independent of the
     * text font so the user can pin chrome to a clean UI sans-serif
     * while reading prose in something more bookish. */
    Font* font_ide;

    /* Text font ("Text font" in settings, font_path) + 3 inline-style
     * variants from the same TTF: body text, lists, blockquotes, tables and
     * (with font_h1..h3) headings -- in the preview AND the live-preview
     * editor. Code uses font_code* ("Code font", font_path_mono). */
    Font* font_body;
    Font* font_body_bold;
    Font* font_body_italic;
    Font* font_body_bold_italic;
    Font* font_body_small;        /* <sup>, <sub>, footnote marks */
    int   math_px;                /* pixel size formulas are set at */

    /* Heading sizes (single weight each). */
    Font* font_h1;
    Font* font_h2;
    Font* font_h3;

    /* Monospace face for code blocks AND the editor pane, plus three
     * variants used to render inline `**bold**`, `*italic*`, `` `code` ``
     * inside body lines while keeping monospace cells. */
    Font* font_code;
    Font* font_code_bold;
    Font* font_code_italic;
    Font* font_code_bold_italic;

    LuaHost*    lua;
    ImageCache* imgcache;

    char*    note_path;

    /* External-change watch. `note_mtime`/`note_size` are the file identity
     * we last read from or wrote to disk; a background stat that disagrees
     * means someone edited the file behind our back, and we ask the user
     * whose copy wins. Parked tabs keep their own stamp in Tab. */
    long long note_mtime;
    long long note_size;
    uint32_t  fs_check_next;   /* SDL_GetTicks() of the next allowed stat */

    Buffer   buf;          /* source-of-truth text */
    MdDoc    doc;          /* parsed view of buf, for preview rendering */
    bool     edit_mode;    /* false = preview, true = edit              */
    bool     viewing_image;/* current note is a raw image file (.png/.jpg/..)
                            * — buffer holds a synthetic `![](file)` so
                            * preview renders the image; edit/save blocked */

    /* buf.seq value at the last fired plugin "text_change" event. Loads and
     * tab switches resync this so they don't fire as edits. */
    unsigned long fired_seq;

    int      scroll_y;
    int      scroll_x;          /* horizontal pan offset, only used when
                                 * edit mode wrap is off (cfg_edit_wrap) */
    int      doc_height_px;
    int      doc_width_px;      /* widest visible line in px, for hscroll */

    /* Tracks the wrap settings the per-line row cache (Buffer.line_rows) was
     * computed against. When either changes between frames, the cache is
     * bulk-invalidated so we don't reuse stale heights. */
    int      row_cache_wrap_w;
    bool     row_cache_wrap_on;

    /* Split live-preview: when on, the doc area shows the editor (left) and a
     * live rendered preview of the SAME file (right). render_pane is set
     * transiently by app_render so doc_x_left/right confine each pass to one
     * half without any change to the editor/preview render bodies. */
    bool     split_preview;
    int      preview_scroll_y;     /* right pane's own vertical scroll */
    int      preview_doc_height_px;/* right pane's rendered content height */
    unsigned long preview_parsed_seq;/* buf.seq the preview doc was parsed at */
    float    split_ratio;          /* editor's fraction of the doc width (~0.5) */
    int      render_pane;          /* PANE_FULL / PANE_LEFT / PANE_RIGHT */

    /* Open tabs. The ACTIVE tab's live state lives in the a->buf / note_path /
     * scroll / edit_mode / viewing_image fields; tabs.items[tabs.active] is a
     * stale husk until parked via tabs_park_active(). */
    TabList  tabs;

    /* Vault sidebar */
    Vault    vault;
    bool     sidebar_open;
    int      sidebar_w;
    int      sidebar_hover;
    int      sidebar_scroll_y;

    /* Editor cursor blink state */
    uint32_t blink_anchor;       /* SDL_GetTicks at last cursor activity */

    /* Mouse drag-select state in edit mode */
    bool     mouse_selecting;

    /* Sidebar resize handle (drag the divider to resize) */
    bool     resizing_sidebar;
    bool     resizing_split;         /* dragging the split-preview divider */
    SDL_Cursor* cursor_resize;
    bool     cursor_is_resize;
    /* Window-edge resize cursors (used while hovering the borderless
     * window's resize zones). cur_kind is the last-set cursor index so we
     * only call SDL_SetCursor when the cursor actually changes. */
    SDL_Cursor* cur_arrow;
    SDL_Cursor* cur_ns;
    SDL_Cursor* cur_we;
    SDL_Cursor* cur_nwse;
    SDL_Cursor* cur_nesw;
    int         cur_kind;     /* 0=arrow 1=ns 2=we 3=nwse 4=nesw */

    /* Preview-mode text selection + drag */
    long     preview_sel_start;  /* -1 = no selection                       */
    size_t   preview_sel_end;
    bool     preview_selecting;

    /* Per-row layout map populated by render_line during preview render.
     * Used to map mouse (x,y) back to a doc byte position. */
    struct PreviewRow {
        int    y;
        int    lh;
        int    x_start;
        Font*  font;
        int    kind;         /* LineKind of the source line */
        /* Table cell: the bytes are measured as one styled run (as drawn)
         * and x is limited to [clip_l, clip_r) when clip_r > 0 — the
         * visible band of a horizontally scrolled table. */
        bool   cell;
        int    clip_l, clip_r;
        size_t byte_start;
        size_t byte_end;     /* exclusive */
    }*       preview_rows;
    size_t   preview_row_count;
    size_t   preview_row_cap;

    /* Hover "Copy" buttons at the top-right of preview tables and code
     * blocks: the per-frame hot list (rebuilt each render_preview), the
     * block that just got copied (its button reads "Copied" until
     * pcopy_flash_until), and the last pointer position over the window. */
    struct PreviewCopyBtn {
        SDL_Rect rect;
        size_t   line0, line1;  /* MdLine run [line0, line1) */
    }*       pcopy_btns;
    size_t   pcopy_count, pcopy_cap;
    size_t   pcopy_flash_line;
    Uint32   pcopy_flash_until;
    int      pv_mx, pv_my;

    /* Wide Markdown tables in preview get a per-table horizontal scrollbar.
     * Offsets persist in MdLine.h_scroll; this list is the per-frame hot-rect
     * map for hit-testing, rebuilt each render_preview. */
    PreviewTableBar* ptbl_bars;
    size_t           ptbl_bar_count;
    size_t           ptbl_bar_cap;
    size_t           ptbl_drag_line;  /* dragged table (sb_drag==SB_PREVIEW_TABLE) */

    /* OS file-drop staging: SDL delivers one SDL_DROPFILE per file in a burst;
     * collected here and flushed once (prompt + copy into the vault) after the
     * event drain each frame, so a multi-file drop asks a single time. */
    char**   drop_files;
    size_t   drop_file_count;
    size_t   drop_file_cap;

    /* Mermaid diagrams: a source-keyed cache of laid-out diagrams, a per-frame
     * hot list for mouse hit-testing, and scrollbar/pan drag state. */
    MermaidEntry* mmd_cache;
    size_t        mmd_cache_count, mmd_cache_cap;
    MermaidBar*   mmd_bars;
    size_t        mmd_bar_count, mmd_bar_cap;
    int           mmd_drag;       /* 0 none, 1 h-scrollbar, 2 v-scrollbar, 3 pan */
    int           mmd_drag_idx;   /* mmd_cache index being dragged               */
    int           mmd_drag_off;   /* thumb grab offset                           */
    int           mmd_pan_mx, mmd_pan_my;  /* pan: mouse at grab                  */
    int           mmd_pan_sx, mmd_pan_sy;  /* pan: scroll at grab                 */

    /* Find / Replace overlay state */
    int      search_mode;        /* 0 = off, 1 = find, 2 = find+replace    */
    char     search_query[256];
    char     search_replace[256];
    size_t   search_qlen;
    size_t   search_rlen;
    /* Caret positions inside the query/replace fields so the user can
     * edit the middle of the string instead of only the tail. */
    size_t   search_qcursor;
    size_t   search_rcursor;
    bool     search_focus_replace;
    bool     search_case_insensitive;   /* Alt+I */
    bool     search_whole_word;         /* Alt+W */
    bool     search_regex;              /* Alt+R */
    size_t*  search_matches;
    size_t*  search_match_lens;         /* parallel to search_matches */
    size_t   search_count;
    size_t   search_cap;
    int      search_current;
    char     search_re_err[64];         /* compile error (empty = OK) */

    /* Quick switcher (Ctrl+P) — fuzzy/substring file picker */
    bool     switcher_active;
    char     switcher_query[128];
    size_t   switcher_qlen;
    int*     switcher_matches;   /* indices into vault.items                */
    int      switcher_count;
    int      switcher_cap;
    int      switcher_selected;

    /* Command palette (Ctrl+Shift+P) — fuzzy-search every built-in action
     * plus every plugin-registered Lua action. cmdp_entries is rebuilt on
     * each open so newly-loaded plugins surface automatically. */
    bool     cmdp_active;
    char     cmdp_query[128];
    size_t   cmdp_qlen;
    int*     cmdp_matches;       /* indices into cmdp_entries               */
    int      cmdp_count;         /* number of filtered matches              */
    int      cmdp_cap;
    int      cmdp_selected;     /* keyboard / authoritative selection      */
    int      cmdp_hover;        /* row under mouse, doesn't scroll list    */
    int      cmdp_scroll;       /* px scroll offset within the row band    */
    /* Each entry: label is what's displayed, name is the canonical action
     * id (sent to lua_host_invoke_action for plugins), fn is non-NULL for
     * built-in C actions, category is shown as a chip on the right. */
    struct CmdEntry {
        char label[80];
        char name[64];
        char category[24];
        char shortcut[24];
        void (*fn)(void*);        /* App* — typed as void* to keep app.h C-clean */
        bool is_plugin;
    }*       cmdp_entries;
    int      cmdp_entry_count;
    int      cmdp_entry_cap;

    /* Recent vault directories — most-recent first, capped at 5. Loaded
     * from settings.lua at boot, written back on every vault change.
     * Surfaced in the File menu and quickly switchable. */
    char     recent_dirs[5][512];
    int      recent_dirs_count;

    /* Plugins overlay — flat list, one row per loaded plugin, expandable
     * to show its registered actions. */
    bool     plugins_active;
    int      plugins_selected;
    int      plugins_scroll;
    /* Snapshot built from lua_host_each_plugin on open. */
    struct PluginRow {
        char name[64];
        char path[400];
        char status[40];     /* "loaded" / "error" / etc.       */
        char error[200];
        char actions[16][48];
        int  action_count;
        int  disabled;        /* 1 = user-disabled (listed, not run) */
    }*       plugins_rows;
    int      plugins_count;
    int      plugins_cap;
    /* Clickable plugin-config value rows in the Plugins overlay, rebuilt each
     * render_plugins. idx indexes the C-side g_plugin_cfg store. */
    struct { SDL_Rect rect; int idx; } pcfg_hits[32];
    int      pcfg_hit_count;
    /* Per-plugin enable/disable toggle hit-rects (row = plugins_rows index). */
    struct { SDL_Rect rect; int row; } ptoggle_hits[64];
    int      ptoggle_hit_count;
    /* Per-plugin "settings" chip hit-rects (only for plugins with config). */
    struct { SDL_Rect rect; int row; } pset_hits[64];
    int      pset_hit_count;
    int      plugins_content_h;     /* body height last render, for scroll clamp */

    /* Relation auto-complete: `[[` offers the vault's files, `#` offers its
     * tags. Both share this one popup — only the row source differs. The
     * filter text is the slice of the buffer between wc_anchor and the
     * cursor; popup is anchored at (wc_x, wc_y) under the trigger position. */
    bool     wc_active;
    int      wc_kind;            /* WC_WIKI = files, WC_TAG = tags          */
    size_t   wc_anchor;          /* buffer pos right after the `[[` / `#`   */
    int*     wc_matches;         /* vault.items indices, or tags_entries
                                  * indices when wc_kind is WC_TAG          */
    int      wc_count;
    int      wc_cap;
    int      wc_selected;
    int      wc_x, wc_y;         /* screen-space top-left of popup          */

    /* Click hits populated each preview render. `byte_start` semantics
     * depend on `kind`: HIT_WIKI = position inside a `[[...]]` for the
     * wiki-link resolver; HIT_TASK = byte position of the ' '/'x' inside
     * a `[ ]` / `[x]` task-list checkbox to toggle. */
    struct ClickHit {
        SDL_Rect rect;
        size_t   byte_start;
        int      kind;        /* HIT_WIKI / HIT_TASK */
    }* hits;
    size_t   hit_count;
    size_t   hit_cap;

    /* Tooltip shown when hovering a wiki/external link in preview. Text
     * resolves on each motion: where the link points or "no match" for
     * unresolved wiki targets. anchor_x/y are the cursor position; the
     * renderer places the pill just below-right of the cursor. */
    bool     tip_active;
    char     tip_text[256];
    int      tip_anchor_x;
    int      tip_anchor_y;
    bool     tip_broken;          /* true when wiki target doesn't resolve */

    /* Sidebar visible-item map: indices of items currently shown after
     * applying folder collapse. Built per render; queried on click. */
    int*     sidebar_visible;
    int      sidebar_visible_count;
    int      sidebar_visible_cap;

    /* Sidebar right-click context menu. */
    bool     ctx_menu_active;
    int      ctx_menu_x;
    int      ctx_menu_y;
    int      ctx_menu_target;        /* vault item index, or -1 for empty */
    int      ctx_menu_hover;         /* index of currently hovered row    */
    /* Preview-mode right-click context: byte offset in doc.data the user
     * clicked at, so the "Go to source" action can hunt that text down in
     * the source buffer and jump the cursor there. (size_t)-1 means none. */
    size_t   ctx_menu_preview_doc_off;

    /* Live font / size config (mutable by the settings page). */
    char     cfg_font_path[260];        /* text: prose + headings, both modes */
    char     cfg_font_path_ide[260];    /* chrome / sidebar / overlays */
    char     cfg_font_path_mono[260];   /* code: fenced blocks + inline code */
    /* Base style per font slot: 0 regular, 1 bold, 2 italic, 3 bold italic.
     * Inline **bold** / *italic* still layer on top of the base. */
    int      cfg_font_style;
    int      cfg_font_style_ide;
    int      cfg_font_style_mono;
    int      cfg_font_size;             /* text font (body) */
    int      cfg_font_size_ide;         /* IDE font (chrome) */
    int      cfg_font_size_mono;        /* code font */
    int      cfg_font_size_h1;
    int      cfg_font_size_h2;
    int      cfg_font_size_h3;
    int      cfg_line_spacing;       /* extra px added between every line */

    /* Line ending policy applied at save time:
     *   0 = preserve (auto-detect majority in buffer at save time)
     *   1 = always LF
     *   2 = always CRLF                                            */
    int      cfg_line_endings;

    /* Close-window animation kind:
     *   0 = off (window vanishes instantly)
     *   1 = fade (~250ms opacity ramp)                            */
    int      cfg_close_anim;

    /* Edit-mode soft wrap. true = long lines wrap visually at the
     * viewport width (file content unchanged). false = lines extend
     * past the viewport and a horizontal scrollbar appears. Toggleable
     * via View > Toggle Word Wrap. */
    bool     cfg_edit_wrap;
    bool     cfg_table_wrap;   /* preview: wrap cells of wide tables */
    bool     cfg_autosave;     /* save a note shortly after typing stops */
    int      cfg_zoom;         /* points added to every text font size */
    /* Autosave bookkeeping: the buffer seq last seen, and when it changed. */
    unsigned long autosave_seq;
    uint32_t      autosave_ms;
    /* Recently closed tabs (paths, newest last) for Reopen Closed Tab. */
    char*    closed_tabs[16];
    int      closed_tab_count;
    /* macOS only: mirror the menus into the system menu bar and drop the
     * in-app File/Edit/View/Help strip, which is redundant there. The field
     * exists on every platform so the settings plumbing stays uniform; only
     * the macOS build shows a row for it or acts on it. */
    bool     cfg_native_menubar;
    /* Windows only: connect to the Hisashi OS Window Layer (hoswl) and, when
     * `cfg_hoswl_menus` is also on, publish File/Edit/View/Help to Hisashi's
     * menubar and drop the in-app strip while connected. Fields exist on every
     * platform so the settings plumbing stays uniform. */
    bool     cfg_hoswl;
    bool     cfg_remote_images;   /* fetch http(s) images in preview */
    bool     cfg_hoswl_menus;
    /* Windows 11: ask DWM to round the window corners (anti-aliased by the
     * compositor). The frame outline follows the curve when on. */
    bool     cfg_rounded_corners;

    /* Custom in-app confirmation modal (replaces SDL_ShowMessageBox).
     * Synchronous: confirm_discard pumps SDL events itself until the
     * user hits a button. */
    bool     confirm_active;
    int      confirm_choice;         /* -1 pending, 0 = discard, 1 = cancel */
    int      confirm_hover;          /* 0 = discard btn, 1 = cancel btn */

    /* 3-row line-ending picker (Edit > Convert line endings…). Same
     * synchronous-pump pattern as confirm_action. choice: -2 pending,
     *   -1 = cancel, 0 = LF, 1 = CRLF. hover: 0/1/2 (LF / CRLF / Cancel). */
    bool     eol_pick_active;
    int      eol_pick_choice;
    int      eol_pick_hover;
    char     confirm_title[64];
    char     confirm_msg[1024];    /* multi-line — split on '\n' at render */
    /* Optional custom button labels. Empty falls back to "Discard"/"Cancel".
     * Set by confirm_action() for "Open link?", "Quit?" style prompts. */
    char     confirm_btn0_label[32];
    char     confirm_btn1_label[32];
    /* Optional third button (drawn between btn0 and btn1). Empty = absent.
     * confirm_action_n returns its index (2) when chosen. */
    char     confirm_btn2_label[32];

    /* Compact single-line prompt modal (plugin config values, descry.prompt).
     * Same synchronous-pump pattern as confirm_action. */
    bool     prompt_active;
    char     prompt_title[96];
    char     prompt_desc[240];
    char     prompt_text[260];
    int      prompt_len;
    int      prompt_cursor;
    int      prompt_sel_anchor;
    int      prompt_scroll_x;        /* px the text is shifted left      */
    int      prompt_choice;          /* -1 pending, 0 = OK, 1 = Cancel  */
    int      prompt_hover;           /* 0 = OK, 1 = Cancel, -1 = none   */
    char     prompt_err_text[200];   /* validation error, empty = none  */

    /* Per-plugin config modal: every descry.config key a plugin declared,
     * with type-aware editing (toggle / cycle / prompt). */
    bool     pcfg_active;
    char     pcfg_owner[64];         /* plugin name filter, "" = all     */
    int      pcfg_selected;
    int      pcfg_hover;
    int      pcfg_scroll;
    int      pcfg_choice;            /* -1 open, 0 = done               */
    int      pcfg_btn_hover;         /* 0 Done, 1 Reset all, -1 none    */
    int      pcfg_content_h;

    /* In-app text-input modal (replaces native Save As / Rename dialog).
     * Synchronous like confirm_discard: app_text_modal pumps events until
     * the user hits OK or Cancel. tinput_text holds the live input. */
    bool     tinput_active;
    /* When true the modal acts as an in-app folder picker. The input
     * field becomes a path bar (Enter navigates), the OK button reads
     * "Use this folder", and the caller gets back tinput_dir. The
     * `tinput_path_err` flag toggles a red border + error label when
     * the typed path doesn't resolve. `tinput_err_text` holds the
     * specific path that failed so the error label can quote it. */
    bool     tinput_pick_dir;
    bool     tinput_path_err;
    char     tinput_err_text[260];
    /* Inline right-click context menu inside the modal. Holds the row
     * the menu was opened on plus its screen position. Click target
     * becomes the rename target. */
    bool     tinput_ctx_active;
    int      tinput_ctx_row;
    int      tinput_ctx_x, tinput_ctx_y;
    int      tinput_ctx_hover;         /* hovered menu row, -1 = none     */
    /* Rename popup: a small modal overlay on top of the picker with its
     * own input field and OK/Cancel buttons. Independent state so the
     * picker's path bar isn't touched while the popup is open. */
    bool     tinput_renpop_active;
    char     tinput_renpop_old[260];   /* original basename               */
    char     tinput_renpop_text[260];  /* live edit buffer                */
    int      tinput_renpop_len;
    int      tinput_renpop_cursor;
    int      tinput_renpop_sel_anchor; /* -1 = no selection               */
    int      tinput_renpop_scroll_x;   /* px the text is shifted left     */
    int      tinput_renpop_choice;     /* -1 pending, 0 = OK, 1 = Cancel  */
    int      tinput_renpop_hover;      /* 0 = OK, 1 = Cancel, -1 = none   */
    bool     tinput_renpop_err;
    char     tinput_renpop_err_text[260];
    int      tinput_choice;          /* -1 pending, 0 = OK, 1 = Cancel  */
    int      tinput_hover;           /* 0 = OK, 1 = Cancel, -1 = none   */
    char     tinput_title[64];
    char     tinput_text[260];
    int      tinput_len;
    int      tinput_cursor;          /* caret position within tinput_text */
    int      tinput_sel_anchor;      /* -1 = no selection                */
    /* Horizontal scroll of the one-line input, in px: how far its text is
     * shifted left so the caret stays inside the field on long paths.
     * Recomputed from the caret every frame, kept here so a caret that's
     * already visible doesn't drag the view around. */
    int      tinput_scroll_x;
    /* Dir-listing for the modal so Save/Rename/New show actual files
     * in the target directory. tinput_files entries are heap-allocated
     * basenames; freed when the modal closes. */
    char     tinput_dir[512];
    char**   tinput_files;
    bool*    tinput_files_isdir;     /* parallel to tinput_files */
    int      tinput_files_count;
    int      tinput_files_cap;
    int      tinput_files_hover;     /* row index, -1 = none */
    int      tinput_files_scroll;    /* px scroll offset */
    /* "Selected" row (single-click = select, double-click = navigate).
     * The selection drives both the visible highlight and the OK button:
     * "Use this folder" with a folder selected commits that folder,
     * otherwise it commits the current dir. -1 = no selection. */
    int      tinput_files_selected;

    /* Outline panel resize handle drag state. */
    bool     resizing_outline;

    /* Scrollbar drag state — captures which thumb is being dragged
     * and the y-offset within the thumb when the drag started. */
    enum { SB_NONE = 0, SB_DOC, SB_KEYBIND, SB_OUTLINE_PANEL,
           SB_VSEARCH, SB_OUTLINE_LIST, SB_BACKLINKS, SB_TAGS, SB_PICKER,
           SB_CMDP, SB_TINPUT, SB_DOC_H, SB_PREVIEW_TABLE, SB_SETTINGS }
                                                              sb_drag;
    int      sb_drag_offset;

    /* Settings overlay state. */
    bool     settings_active;
    int      settings_selected;
    int      settings_hover;         /* row under cursor, -1 if none */
    int      settings_font_idx;      /* preview body — index into g_font_choices */
    int      settings_font_idx_ide;  /* IDE chrome    — index into g_font_choices */
    int      settings_font_idx_mono; /* editor / mono — index into g_font_choices */
    int      settings_theme_idx;     /* index into g_themes */
    /* Vertical scroll of the settings row list, in px. The card is capped
     * at the window height, so in a short window the rows that don't fit
     * scroll inside it instead of running off the bottom edge. */
    int      settings_scroll;

    /* Keybindings overlay (F1) state — also serves as the help surface;
     * the standalone Help overlay was merged into it. */
    bool     keybind_active;
    int      keybind_selected;       /* row in the action list           */
    int      keybind_hover;          /* mouse hover row                  */
    bool     keybind_capturing;      /* true = next key combo gets bound */
    int      keybind_scroll;         /* px scroll offset                 */

    /* Color picker overlay state. */
    bool     picker_active;
    int      picker_selected;        /* color slot index */
    int      picker_hover;           /* mouse hover slot, -1 if none */
    int      picker_channel;         /* 0=R, 1=G, 2=B, 3=A */
    int      picker_scroll;

    /* Theme grid overlay (main.c "theme grid"). */
    bool     themes_active;
    int      themes_sel;             /* index into themes_vis, -1 none   */
    int      themes_hover;           /* card under the mouse, -1 none    */
    int      themes_scroll;          /* px                               */
    int      themes_orig;            /* settings_theme_idx at open       */
    char     themes_q[48];           /* type-to-filter text              */
    size_t   themes_qlen;
    int      themes_vis[512];        /* g_themes indices that match      */
    int      themes_vis_n;

    /* Font grid overlay (main.c "font grid"). */
#define FONTS_MAX_PREVIEW 64         /* = size of g_font_choices        */
    bool     fonts_active;
    int      fonts_slot;             /* SET_FONT / SET_FONT_IDE / _MONO  */
    int      fonts_sel;              /* card index; last = "other file"  */
    int      fonts_hover;
    int      fonts_scroll;
    int      fonts_orig;             /* the slot's font at open, or -1   */
    struct Font* fonts_prev[FONTS_MAX_PREVIEW];   /* card faces, lazy    */
    bool     fonts_prev_tried[FONTS_MAX_PREVIEW];

    /* Chrome bar hover tracking — which top-bar button is the mouse over
     * right now? -1 if none. Indices match enum ChromeButton in main.c. */
    int      chrome_hover;
    /* When chrome_hover last changed (SDL ticks) — the tooltip appears after
     * the cursor has rested on one button for a moment. */
    uint32_t chrome_hover_since;

    /* Breadcrumb segment hit-rects, populated each frame by render_chrome
     * so the click/motion handlers don't re-derive them. -1 in crumb_hover
     * means the cursor isn't on any segment. */
    SDL_Rect crumb_rect_vault;
    SDL_Rect crumb_rect_title;
    int      crumb_hover;            /* -1 none, 0 vault, 1 title */
    float    crumb_hover_t[2];       /* eased hover state per segment */

    /* Tab strip hit-rects, rebuilt every frame by render_chrome (parallel to
     * tabs.items, capped at 64). close_rect is the close-button sub-rect.
     * tab_strip_x0/x1 are the strip's horizontal bounds so the mouse handlers
     * can gate clicks to the strip region. */
    struct TabHit { SDL_Rect rect; SDL_Rect close_rect; } tab_hits[64];
    int      tab_strip_count;        /* tabs laid out this frame */
    int      tab_hover;              /* hovered tab index, -1 none */
    int      tab_scroll_x;           /* horizontal scroll of the strip, px */
    int      tab_strip_x0, tab_strip_x1;
    int      tab_strip_content_w;    /* every chip end to end, px (this frame) */
    /* What the strip last laid out. When the active tab, the tab count or
     * the strip width changes, render_chrome scrolls the active chip into
     * view; otherwise the offset the user wheeled to is left alone. */
    int      tab_seen_active, tab_seen_count, tab_seen_strip_w;

    /* Custom window-decoration state. Title bar window controls hover
     * tracking + animations. -1 in tb_btn_hover means no button hovered. */
    int      tb_btn_hover;           /* -1 none, 0 min, 1 max, 2 close */
    float    tb_btn_hover_t[3];      /* eased hover state per button */
    /* Top menu bar (File/Edit/View/Help). */
    int      menu_hover;             /* -1 none, 0..MENU_COUNT-1 */
    float    menu_hover_t[MENU_COUNT];  /* eased hover state per menu */
    /* The folder glyph at the left of the title bar. It opens the vault
     * picker (File > Open Dir), so it needs a rect to hit-test and its own
     * hover fade, exactly like the menu labels beside it. */
    SDL_Rect tb_icon_rect;
    bool     tb_icon_hover;
    float    tb_icon_hover_t;
    int      menu_open;              /* -1 closed, else the dropdown index */
    SDL_Rect menu_rects[MENU_COUNT]; /* hit rects per menu (set by render) */

    /* Per-button animation level [0..1] for the chrome bar; eased toward
     * 1 when the button is hovered, 0 otherwise. Drives bg fade and the
     * animated underline. Indexed by ChromeButton enum value (0..CB_COUNT-1). */
    float    chrome_hover_t[12];  /* one per CB_* enum value (CB_COUNT <= 12) */
    float    chrome_press_t[12];

    /* Animation tick for time-stepped UI animations (chrome hover/press,
     * context menu fade-in, etc.). Updated once per frame. */
    uint32_t anim_last_ms;
    /* Set by render code when an animation is mid-progress so the main
     * loop wakes at ~60fps instead of the idle 50ms timeout. */
    bool     wants_anim_frame;
    /* Live resize indicator: set to (now + ~900ms) on every SIZE_CHANGED.
     * While SDL_GetTicks() < this, render_resize_badge draws a centered
     * "WxH" pill so the user has feedback as they drag the edge. */
    uint32_t resize_show_until;

    /* Context-menu open animation [0..1], drives fade-in + slight rise. */
    float    ctx_menu_open_t;
    /* Per-row hover animation level for context menu (max 16 rows). */
    float    ctx_menu_row_t[16];
    /* Which kind of context menu is open: 0 = sidebar item, 1 = editor. */
    int      ctx_menu_kind;

    /* Recent-vaults submenu — opens to the right of the File menu when
     * the user hovers/clicks the "Recent vaults" row. Always lists the
     * entries from app->recent_dirs; doesn't need its own kind enum. */
    bool     ctx_submenu_active;
    int      ctx_submenu_x;
    int      ctx_submenu_y;
    int      ctx_submenu_hover;        /* hovered submenu row, -1 if none  */
    float    ctx_submenu_open_t;
    float    ctx_submenu_row_t[16];

    /* Frontmatter (YAML-ish `---` block at top of buffer). Populated by
     * reparse_preview; consumed by render_preview (properties pill at top),
     * update_window_title, and the tag panel. */
    bool     fm_present;
    size_t   fm_body_start;        /* byte offset in buf.data of body */
    char     fm_title[160];
    char     fm_tags_csv[400];     /* space-separated tag names */

    /* Every top-level `key: value` of the frontmatter, in source order, for
     * the preview's properties table. A list value (`[a, b]` or `- a` lines)
     * keeps its items separated by '\x1f'. */
    struct FmProp {
        char key[48];
        char val[512];
        bool list;
        /* 0 = text, 1 = date (YYYY-MM-DD), 2 = date and time. Set from the
         * value's shape, or for an empty value from the vault's
         * .obsidian/types.json. */
        unsigned char kind;
        /* Where the raw value sits in buf.data: from just after the ':'
         * to the end of the line, so an edit can rewrite it. src_end is
         * the end of the property's last line (its `- item` or block
         * scalar lines included), before the line break. */
        size_t   val_off, val_len, src_end;
        /* 0 inline scalar, 1 flow list `[a, b]`, 2 block list `- a`,
         * 3 block scalar `|` / `>`, 4 nothing after the ':' */
        unsigned char style;
        char     quote;            /* the scalar's quote char, or 0 */
        char     indent[8];        /* what precedes `-` in a block list */
        bool     trunc;            /* val is cut short: not editable here */
    }        fm_props[24];
    int      fm_prop_count;

    /* The vault's .obsidian/types.json (Obsidian's property types), read
     * once per vault scan. NULL when there is none. */
    char*    obs_types;
    unsigned obs_types_gen;
    bool     obs_types_valid;

    /* Clickable rows of the properties table (rebuilt per frame): `rect`
     * is the whole row, `anchor` the value (where a popup opens). prop is
     * an index into fm_props, FM_HIT_TITLE or FM_HIT_ADD. */
    struct FmRowHit {
        SDL_Rect rect, anchor;
        int      prop;
    }        fm_row_hits[28], fm_row_prev[28];
    int      fm_row_count, fm_row_prev_count;
    bool     fm_hover_on;          /* the mouse is over row fm_hover_prop */
    int      fm_hover_prop;

    /* Date picker popup state (open only while date_picker_modal runs). */
    struct DatePick {
        bool     active;
        bool     with_time;
        int      year, month;      /* month shown, 1..12 */
        int      sel_y, sel_m, sel_d;
        int      hour, minute, second;
        bool     has_seconds;
        int      focus;            /* 0 = days, 1 = hour, 2 = minute */
        int      digits;           /* digits typed into the time field */
        int      hover;            /* see DP_HIT_* in main.c */
        int      result;           /* -2 open, -1 cancel, 0 set, 1 clear */
        SDL_Rect anchor;           /* the value that was clicked */
    }        dp;

    /* Frontmatter `aliases` of every note in the vault, so `[[alias]]`
     * resolves like Obsidian's. Built on first need; dropped when the vault
     * is rescanned (Vault.gen) or a note is saved. */
    struct AliasEntry {
        char* alias;
        char* path;
    }*       aliases;
    size_t   alias_count, alias_cap;
    unsigned alias_gen;
    bool     alias_valid;

    /* Hit-test rects for the frontmatter tag chips, populated during
     * render_frontmatter_pill so the click handler can pivot a chip click
     * to a vault search for that tag. Capped at 16 chips per note. */
    struct FmChip {
        SDL_Rect rect;             /* in window coords (post-scroll) */
        char     tag[64];
    }        fm_chip_hits[16];
    int      fm_chip_count;

    /* MRU list of recently opened files (max 10). Persisted to .recent in the
     * per-user data dir. Updated each time load_note succeeds. The switcher
     * (Ctrl+P) shows these first when its query is empty. */
    char*    recent_paths[10];
    int      recent_count;

    /* Backlinks panel (Ctrl+Shift+B): files that wiki-link to this note. */
    bool     backlinks_active;
    int      backlinks_selected;
    int      backlinks_hover;
    int      backlinks_scroll;
    struct BacklinkHit {
        int    vault_idx;
        int    line_no;       /* 1-based */
        char   preview[160];
    }*       backlinks_hits;
    int      backlinks_count;
    int      backlinks_cap;

    /* Tag store (Ctrl+Shift+G): every `#tag` across the vault, by count.
     * `#tag` is the vault's second relation next to `[[wiki links]]` —
     * `[[…]]` points at one file, `#…` names a subject any number of notes
     * can share. One store backs three surfaces: this panel, the `#`
     * auto-complete popup, and the tag nodes in the graph view, so it is
     * collected once per open (tags_collect) rather than rescanned per
     * keystroke. */
    bool     tags_active;
    int      tags_selected;
    int      tags_hover;
    int      tags_scroll;
    struct TagEntry {
        char   name[MD_TAG_MAX_NAME + 1];  /* without the leading '#'      */
        int    count;         /* occurrences across the whole vault        */
        int    note_count;    /* distinct notes mentioning it              */
        int    first_vault;   /* vault index of the first note using it    */
    }*       tags_entries;
    int      tags_count;
    int      tags_cap;

    /* Navigation history — a browser-style back/forward stack of visited
     * locations. Every note open and every deliberate caret jump (outline,
     * search hit, Go to line) records where the user was, so Ctrl/Cmd+[
     * walks back to it and Ctrl/Cmd+] returns. Pushing from the middle of
     * the stack drops the forward entries, exactly like a browser.
     * `nav_pos` indexes the CURRENT location; -1 means the stack is empty. */
    struct NavEntry {
        char   path[600];
        size_t cursor;
        int    scroll_y;
        bool   edit_mode;
    }        nav_hist[64];
    int      nav_count;
    int      nav_pos;
    bool     nav_replaying;    /* restoring an entry: don't record it again */
    bool     nav_ready;        /* false during app_init, so startup opens
                                * seed the stack without pushing noise    */
    /* Last place the buffer was actually modified (Go > Last edit). */
    char     nav_edit_path[600];
    size_t   nav_edit_cursor;
    bool     nav_edit_valid;

    /* Template picker (shown by New File when templates/ has *.md files). */
    bool     tpl_active;
    int      tpl_selected;
    int      tpl_hover;
    int      tpl_scroll;
    struct TemplateEntry {
        char   name[80];      /* basename sans .md */
        char   path[600];
    }*       tpl_entries;
    int      tpl_count;
    int      tpl_cap;

    /* Outline (TOC) overlay (Ctrl+Shift+O) and / or right-side pin panel
     * (Ctrl+Alt+O). When pinned, the panel takes a fixed right strip and
     * the document area shrinks. The overlay flavor still works on top of
     * the pinned panel. */
    bool     outline_active;
    bool     outline_pinned;
    int      outline_panel_w;     /* width of the pinned right panel */
    int      outline_selected;
    int      outline_hover;
    int      outline_scroll;
    struct OutlineEntry {
        int    line_no;       /* 0-based */
        int    level;         /* 1..6 */
        char   text[160];
    }*       outline_entries;
    int      outline_count;
    int      outline_cap;

    /* Vault-wide search overlay (Ctrl+Shift+F). */
    bool     vsearch_active;
    char     vsearch_query[256];
    size_t   vsearch_qlen;
    bool     vsearch_regex;
    bool     vsearch_ci;
    char     vsearch_re_err[64];
    /* `vault_search_hits` array: each row is either a file header
     * (vault_idx >= 0, line_no == 0) or a hit row (line_no > 0). */
    struct VSearchHit {
        int    vault_idx;            /* index into vault.items */
        int    line_no;              /* 1-based; 0 = file header row */
        int    match_col_in_line;    /* byte offset of match within preview */
        int    match_len;
        char   preview[160];         /* ASCII line slice for display */
    }* vsearch_hits;
    int      vsearch_count;
    int      vsearch_cap;
    int      vsearch_selected;       /* index into vsearch_hits */
    int      vsearch_hover;
    int      vsearch_scroll;
    int      vsearch_files_with_hits;
    int      vsearch_total_hits;

    /* Spell check (opt-in via config `spellcheck`). The editor underlines
     * words missing from `spell`. spellcheck_on is true only once a dictionary
     * actually loaded, so an enabled-but-dictionary-less config is inert. */
    Spell    spell;
    bool     spellcheck_on;

    /* Plugin text decorations (descry.decorations.*): styled byte ranges over
     * the source buffer. The editor applies them directly; the preview maps
     * them through MdDoc.src_map. Recomputed by plugins on text_change/open. */
    DecorSet decor;

    /* Graph view (Ctrl+Shift+M): a force-directed map of the vault's
     * wiki-link graph. Built + laid out on open; pan/zoom interactively. */
    bool       graph_active;
    GraphModel graph;
    float      graph_zoom;       /* user zoom multiplier on top of fit-scale */
    float      graph_pan_x;      /* world-space pan offset                   */
    float      graph_pan_y;
    int        graph_hover_node; /* node under cursor this frame, -1 = none  */
    bool       graph_panning;    /* left-drag pan in progress                */
    int        graph_drag_mx, graph_drag_my;   /* mouse at pan grab          */
    float      graph_drag_px, graph_drag_py;   /* pan offset at grab         */

    /* Sidebar drag-and-drop. */
    bool     dnd_active;
    int      dnd_source_idx;         /* vault item being dragged           */
    int      dnd_drop_target;        /* vault index of folder under cursor */
    int      dnd_x, dnd_y;           /* current cursor coords for ghost    */
    int      dnd_press_x, dnd_press_y;   /* mouse-down coords; threshold   */
    bool     dnd_armed;              /* mouse pressed; not yet exceeded threshold */

    /* Transient status-bar notification from descry.notify(). */
    char*    notification_msg;
    uint32_t notification_until;     /* SDL_GetTicks deadline */

    SDL_Color bg;
    SDL_Color fg;
    SDL_Color fg_heading;
    SDL_Color fg_quote;
    SDL_Color fg_link;
    SDL_Color bg_code;
    SDL_Color fg_muted;
    SDL_Color bg_sidebar;
    SDL_Color bg_sidebar_hover;
    SDL_Color bg_sidebar_active;
    SDL_Color bg_status;
    SDL_Color fg_status;
    SDL_Color bg_selection;
    SDL_Color fg_cursor;
    /* Optional extras a theme can switch on (THEME_* in main.c). Tags use
     * fg_tag only when the theme sets THEME_TAG_COLOR; else fg_link. */
    SDL_Color fg_tag;
    unsigned  theme_flags;

    bool running;
} App;

#endif
