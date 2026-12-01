// terminal9 - C++ terminal emulator built on VTE (the same engine xfce4-terminal uses)
//
// Features: tabs, Terminator-style splits (paned tree inside each tab),
// menubar + context menu, font zoom, scrollback, edge wrap + reflow,
// Shift+Arrow keyboard selection.
//
// Keys:  Ctrl+Shift+T new tab        Ctrl+Shift+W close pane   Ctrl+Shift+Q quit
//        Ctrl+Shift+O split side-by-side        Ctrl+Shift+E split top/bottom
//        Alt+Arrow   move focus between panes
//        Shift+Arrow select text
//        Ctrl+Shift+C copy          Ctrl+Shift+V paste
//        Ctrl+Shift+B close all windows spawned from this window
//        Ctrl+Shift+N close all other windows
//        Ctrl+Alt+N   open new window
//        Ctrl+plus/minus/0          font zoom in/out/reset
//        F11 fullscreen             F12 roll up to titlebar / restore

#include <gtk/gtk.h>
#include <gio/gunixsocketaddress.h>
#include <vte/vte.h>
#include <algorithm>
#include <signal.h>
#include <dirent.h>
#include <unistd.h>
#include <stdio.h>
#include "history_store.hpp"

static const char *FONT_NAME = "Monospace 10";
static const gint SCROLLBACK_LINES = 10000;

struct App {
    GtkWidget *window;
    GtkWidget *notebook;
};

static App app;
static gint normal_width = 900, normal_height = 550;
static double font_scale = 1.0;

// appearance (shared by every pane)
static GdkRGBA g_fg = {1, 1, 1, 1};
static GdkRGBA g_bg = {0, 0, 0, 1};
static char   *g_bgimg = nullptr;   // path to background picture, or nullptr
static char    g_self_id[32] = "";  // this window's pid, stamped on spawned shells
static constexpr char EDITOR_ACTIVE[] = "vte.ext.terminal9.editor";

static bool selection_debug_enabled()
{
    const char *value = g_getenv("TERMINAL9_DEBUG_SELECTION");
    return value && g_str_equal(value, "1");
}

static void register_editor_property()
{
    // VTE registers its built-in property IDs during class initialization.
    gpointer terminal_class = g_type_class_ref(VTE_TYPE_TERMINAL);
    vte_install_termprop(EDITOR_ACTIVE, VTE_PROPERTY_BOOL, VTE_PROPERTY_FLAG_NONE);
    g_type_class_unref(terminal_class);
}

// The anchor and moving end are caret positions in the terminal buffer.
// The selection covers the cells from the earlier caret up to the later caret.
struct Cell {
    long col, row;
};

static bool operator<(Cell a, Cell b)
{
    return a.row < b.row || (a.row == b.row && a.col < b.col);
}

struct Sel {
    Cell anchor, end;
    Cell mouse_anchor, mouse_end;
    long preferred_col;
    bool extending;
    bool editor_selection;
    bool mouse_ready, mouse_tracking;

    bool has_range() const { return extending && (anchor < end || end < anchor); }
};

// paint the pane's background picture stretched to fill
static gboolean draw_pane_bg(GtkWidget *w, cairo_t *cr, gpointer)
{
    cairo_surface_t *s = static_cast<cairo_surface_t *>(
        g_object_get_data(G_OBJECT(w), "img"));
    if (!s)
        return FALSE;
    double iw = cairo_image_surface_get_width(s);
    double ih = cairo_image_surface_get_height(s);
    if (iw < 1 || ih < 1)
        return FALSE;
    cairo_scale(cr, gtk_widget_get_allocated_width(w)  / iw,
                    gtk_widget_get_allocated_height(w) / ih);
    cairo_set_source_surface(cr, s, 0, 0);
    cairo_paint(cr);
    return FALSE;
}

static Sel *sel_for(GtkWidget *leaf)
{
    Sel *s = static_cast<Sel *>(g_object_get_data(G_OBJECT(leaf), "sel"));
    if (!s) {
        s = g_new0(Sel, 1);
        g_object_set_data_full(G_OBJECT(leaf), "sel", s, g_free);
    }
    return s;
}

// clickable bounds of the shell cursor's row: *start = first content column (past any
// shell prompt), *end = last real character column. Prompts are detected by
// a trailing "$ ", "# ", "% " or "> " marker so they are never treated as
// selectable text. NB: end_col is EXCLUSIVE in same-row ranges, so we
// extract to `cols` to actually see the last cell.
static void clickable_line_bounds(VteTerminal *vte, long row, long cols,
                        long *start, long *end)
{
    *start = 0;
    *end = 0;
    gsize len = 0;
    gchar *txt = vte_terminal_get_text_range_format(vte, VTE_FORMAT_TEXT,
                                                    row, 0, row, cols, &len);
    if (!txt || len == 0) { g_free(txt); return; }
    const char *lim = txt + len;
    const char *e = lim;
    while (e > txt && (e[-1] == ' ' || e[-1] == '\t' ||
                       e[-1] == '\n' || e[-1] == '\r'))
        e--;
    long c = 0, content = 0, ps = 0;
    for (const char *p = txt; p < lim; p++) {
        if (p + 1 < lim && (*p == '$' || *p == '#' ||
                            *p == '%' || *p == '>') && p[1] == ' ')
            ps = c + 2;                       // content begins past "X "
        if (((unsigned char)*p & 0xC0) != 0x80) {
            c++;                              // utf-8 chars -> cells
            if (p < e) content = c;
        }
    }
    *end = content > 0 ? content - 1 : 0;
    *start = ps;
    g_free(txt);
}

static gsize range_length(VteTerminal *vte, Cell start, Cell end)
{
    gsize length = 0;
    g_free(vte_terminal_get_text_range_format(vte, VTE_FORMAT_TEXT,
        start.row, start.col, end.row, end.col, &length));
    return length;
}

// Find the last occupied column using VTE's cell ranges. Counting UTF-8
// characters would put the caret inside wide glyphs and tab stops.
static long row_end(VteTerminal *vte, long row, long cols)
{
    gsize size = range_length(vte, {0, row}, {cols, row});
    if (!size)
        return 0;
    long first = 1, last = cols;
    while (first < last) {
        long mid = first + (last - first) / 2;
        if (range_length(vte, {0, row}, {mid, row}) < size)
            first = mid + 1;
        else
            last = mid;
    }

    g_autofree gchar *glyph = vte_terminal_get_text_range_format(
        vte, VTE_FORMAT_TEXT, row, first - 1, row, first, nullptr);
    if (!glyph || !*glyph)
        return first;
    if (*glyph == '\t')
        return std::min(cols, ((first - 1) / 8 + 1) * 8);
    gunichar ch = g_utf8_get_char(glyph);
    bool wide = g_unichar_iswide(ch) ||
        (vte_terminal_get_cjk_ambiguous_width(vte) == 2 && g_unichar_iswide_cjk(ch));
    return std::min(cols, first + wide);
}

static long before_glyph(VteTerminal *vte, long row, long col)
{
    while (col > 0 && !range_length(vte, {col, row}, {col + 1, row}))
        --col;
    return col;
}

static long after_glyph(VteTerminal *vte, long row, long col, long end)
{
    ++col;
    while (col < end && !range_length(vte, {col, row}, {col + 1, row}))
        ++col;
    return col;
}

static bool has_line_break(VteTerminal *vte, long row, long cols)
{
    return range_length(vte, {cols, row}, {0, row + 1}) != 0;
}

static GtkBorder terminal_padding(GtkWidget *term)
{
    GtkBorder padding;
    GtkStyleContext *style = gtk_widget_get_style_context(term);
    gtk_style_context_get_padding(style, gtk_style_context_get_state(style), &padding);
    return padding;
}

static gboolean draw_sel_highlight(GtkWidget *term, cairo_t *cr, gpointer leaf_p)
{
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    if (!s->extending || s->editor_selection)
        return FALSE;

    VteTerminal *vte = VTE_TERMINAL(term);
    double cw = vte_terminal_get_char_width(vte);
    double ch = vte_terminal_get_char_height(vte);
    long cols = vte_terminal_get_column_count(vte);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
    double offset = gtk_adjustment_get_value(scroll);
    long rows = vte_terminal_get_row_count(vte);
    GtkBorder padding = terminal_padding(term);
    Cell start = std::min(s->anchor, s->end);
    Cell end = std::max(s->anchor, s->end);

    cairo_save(cr);
    cairo_translate(cr, padding.left, padding.top);
    cairo_rectangle(cr, 0, 0, cols * cw, rows * ch);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, 0.35, 0.6, 1.0, 0.35);
    for (long row = std::max(start.row, static_cast<long>(offset));
         row <= end.row && row < offset + rows; ++row) {
        long left = row == start.row ? start.col : 0;
        long right = row == end.row ? end.col : row_end(vte, row, cols);
        // A selected hard line break gets one highlighted cell, even on an empty row.
        if (row < end.row && right < cols && has_line_break(vte, row, cols))
            ++right;
        if (right > left)
            cairo_rectangle(cr, left * cw, (row - offset) * ch, (right - left) * cw, ch);
    }
    cairo_fill(cr);
    // Output has no editable cursor. Show a caret at the moving edge instead.
    cairo_set_source_rgba(cr, 0.76, 0.86, 1.0, 1.0);
    cairo_rectangle(cr, std::min(s->end.col * cw, cols * cw - 2),
                    (s->end.row - offset) * ch, 2, ch);
    cairo_fill(cr);
    cairo_restore(cr);
    return FALSE;
}

static bool copy_sel_to(GtkWidget *term, const Sel *s, GdkAtom which)
{
    if (!s->has_range())
        return false;
    Cell start = std::min(s->anchor, s->end);
    Cell end = std::max(s->anchor, s->end);
    g_autofree gchar *text = vte_terminal_get_text_range_format(VTE_TERMINAL(term),
        VTE_FORMAT_TEXT, start.row, start.col, end.row, end.col, nullptr);
    if (!text || !*text)
        return false;
    gtk_clipboard_set_text(gtk_widget_get_clipboard(term, which), text, -1);
    return true;
}

static void clear_keyboard_selection(GtkWidget *term, Sel *s)
{
    if (s->extending)
        gtk_widget_queue_draw(term);
    s->extending = s->editor_selection = false;
    s->mouse_ready = s->mouse_tracking = false;
}

static long last_content_row(VteTerminal *vte, GtkAdjustment *scroll, long cols)
{
    long cursor_row;
    vte_terminal_get_cursor_position(vte, nullptr, &cursor_row);
    long row = static_cast<long>(gtk_adjustment_get_upper(scroll)) - 1;
    while (row > cursor_row && !range_length(vte, {0, row}, {cols, row}))
        --row;
    return row;
}

static void extend_keyboard_selection(GtkWidget *term, Sel *s, guint key)
{
    VteTerminal *vte = VTE_TERMINAL(term);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
    long cols = vte_terminal_get_column_count(vte);
    long first_row = static_cast<long>(gtk_adjustment_get_lower(scroll));
    long last_row = last_content_row(vte, scroll, cols);
    if (!s->extending || s->anchor.row < first_row || s->anchor.row > last_row) {
        vte_terminal_unselect_all(vte);
        Cell cursor;
        vte_terminal_get_cursor_position(vte, &cursor.col, &cursor.row);
        long top = static_cast<long>(gtk_adjustment_get_value(scroll));
        long bottom = top + vte_terminal_get_row_count(vte) - 1;
        cursor.row = std::min(std::clamp(cursor.row, top, bottom), last_row);
        long end = row_end(vte, cursor.row, cols);
        cursor.col = std::clamp(cursor.col, 0L, end);
        if (cursor.col < end)
            cursor.col = before_glyph(vte, cursor.row, cursor.col);
        // A click in output is a selection caret, not the shell's input cursor.
        // Keep a mouse drag's direction so Shift+Arrow extends its moving end.
        if (s->mouse_ready && s->mouse_anchor.row >= first_row &&
            s->mouse_anchor.row <= last_row &&
            s->mouse_end.row >= first_row && s->mouse_end.row <= last_row) {
            s->anchor = s->mouse_anchor;
            s->end = s->mouse_end;
        } else {
            s->anchor = s->end = cursor;
        }
        s->mouse_ready = false;
        s->preferred_col = s->end.col;
        s->extending = true;
    }

    bool had_range = s->has_range();
    Cell &at = s->end;
    at.row = std::clamp(at.row, first_row, last_row);
    long end = row_end(vte, at.row, cols);
    at.col = std::min(at.col, end);
    switch (key) {
    case GDK_KEY_Left:
        if (at.col > 0) {
            at.col = before_glyph(vte, at.row, at.col - 1);
        } else if (at.row > first_row) {
            --at.row;
            at.col = row_end(vte, at.row, cols);
            if (at.col > 0 && !has_line_break(vte, at.row, cols))
                at.col = before_glyph(vte, at.row, at.col - 1);
        }
        s->preferred_col = at.col;
        break;
    case GDK_KEY_Right:
        if (at.col < end) {
            at.col = after_glyph(vte, at.row, at.col, end);
        } else if (at.row < last_row) {
            bool hard_break = has_line_break(vte, at.row, cols);
            ++at.row;
            at.col = 0;
            long next_end = row_end(vte, at.row, cols);
            if (!hard_break && next_end > 0)
                at.col = after_glyph(vte, at.row, 0, next_end);
        }
        s->preferred_col = at.col;
        break;
    case GDK_KEY_Up:
    case GDK_KEY_Down:
        at.row = std::clamp(at.row + (key == GDK_KEY_Up ? -1 : 1), first_row, last_row);
        end = row_end(vte, at.row, cols);
        at.col = std::min(s->preferred_col, end);
        if (at.col < end)
            at.col = before_glyph(vte, at.row, at.col);
        break;
    }

    gtk_adjustment_clamp_page(scroll, at.row, at.row + 1);
    gtk_widget_queue_draw(term);
    if (!copy_sel_to(term, s, GDK_SELECTION_PRIMARY) && had_range)
        gtk_clipboard_clear(gtk_widget_get_clipboard(term, GDK_SELECTION_PRIMARY));
}

static void editor_property_changed(VteTerminal *vte, const char *, gpointer)
{
    gboolean active = FALSE;
    bool known = vte_terminal_get_termprop_bool(vte, EDITOR_ACTIVE, &active);
    g_printerr("terminal9[%ld] selection: pane=%p editor=%s\n",
               static_cast<long>(getpid()), static_cast<void *>(vte),
               !known ? "unset" : active ? "active" : "inactive");
}

static void editor_cursor_moved(VteTerminal *vte, GtkWidget *leaf)
{
    Sel *s = sel_for(leaf);
    if (!s->editor_selection)
        return;
    bool had_range = s->has_range();
    vte_terminal_get_cursor_position(vte, &s->end.col, &s->end.row);
    if (!copy_sel_to(GTK_WIDGET(vte), s, GDK_SELECTION_PRIMARY) && had_range)
        gtk_clipboard_clear(gtk_widget_get_clipboard(GTK_WIDGET(vte), GDK_SELECTION_PRIMARY));
}

static bool select_in_editor(VteTerminal *vte, Sel *s, guint key)
{
    gboolean active = FALSE;
    bool known = vte_terminal_get_termprop_bool(vte, EDITOR_ACTIVE, &active);
    Cell cursor;
    vte_terminal_get_cursor_position(vte, &cursor.col, &cursor.row);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
    double top = gtk_adjustment_get_value(scroll);
    long rows = vte_terminal_get_row_count(vte);
    const char *reason = !known ? "editor-marker-unset" : !active ? "editor-inactive" :
        (s->extending && !s->editor_selection) ? "output-selection-in-progress" :
        (s->mouse_ready && (s->mouse_end < cursor || cursor < s->mouse_end ||
                            s->mouse_anchor < cursor || cursor < s->mouse_anchor)) ?
        "mouse-output-anchor" : nullptr;
    if (selection_debug_enabled()) {
        g_printerr("terminal9[%ld] selection: pane=%p key=%s route=%s cursor=%ld,%ld top=%.2f rows=%ld\n",
                   static_cast<long>(getpid()), static_cast<void *>(vte), gdk_keyval_name(key),
                   reason ? reason : "editor", cursor.col, cursor.row, top, rows);
    }
    if (reason)
        return false;
    // The editor cursor can be outside the viewport after clear or scrolling.
    // Keep routing keys to the editor and bring its row into view when possible.
    if (cursor.row < top || cursor.row >= top + rows)
        gtk_adjustment_clamp_page(scroll, cursor.row, cursor.row + 1);
    if (!s->editor_selection) {
        vte_terminal_unselect_all(vte);
        s->anchor = s->end = cursor;
        s->extending = s->editor_selection = true;
        s->mouse_ready = false;
    }
    // Let the line editor move point, mark and paint the selected input. Plain
    // arrows would also move point, but would not select (or replace) text.
    char sequence[] = "\033[1;2A";
    sequence[5] = key == GDK_KEY_Up ? 'A' : key == GDK_KEY_Down ? 'B' :
                  key == GDK_KEY_Right ? 'C' : 'D';
    vte_terminal_feed_child(vte, sequence, sizeof sequence - 1);
    return true;
}

static Cell pointer_cell(GtkWidget *term, double x, double y, bool nearest_edge)
{
    VteTerminal *vte = VTE_TERMINAL(term);
    GtkBorder padding = terminal_padding(term);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term));
    long cols = vte_terminal_get_column_count(vte);
    long top = static_cast<long>(gtk_adjustment_get_value(scroll));
    long row = top + static_cast<long>(std::max(0.0, y - padding.top) /
                                      vte_terminal_get_char_height(vte));
    row = std::clamp(row, static_cast<long>(gtk_adjustment_get_lower(scroll)),
                    last_content_row(vte, scroll, cols));
    double column = std::max(0.0, x - padding.left) / vte_terminal_get_char_width(vte);
    long col = std::min(static_cast<long>(column + (nearest_edge ? 0.5 : 0.0)),
                        row_end(vte, row, cols));
    if (col < row_end(vte, row, cols))
        col = before_glyph(vte, row, col);
    return {col, row};
}

static gboolean on_term_release(GtkWidget *term, GdkEventButton *ev, gpointer leaf_p)
{
    if (ev->button == GDK_BUTTON_MIDDLE) return TRUE;
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    if (ev->button == 1 && s->mouse_tracking) {
        s->mouse_end = pointer_cell(term, ev->x, ev->y, true);
        s->mouse_ready = true;
        s->mouse_tracking = false;
    }
    return FALSE;
}

enum class PastePolicy { Allow, Confirm, Reject };

// Never try to repair a command by silently deleting control characters.
static PastePolicy paste_policy(const char *text)
{
    if (!text || !g_utf8_validate(text, -1, nullptr))
        return PastePolicy::Reject;
    PastePolicy policy = PastePolicy::Allow;
    for (const char *p = text; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (c == '\t') continue;
        if (c == '\n' || c == 0x2028 || c == 0x2029)
            policy = PastePolicy::Confirm;
        else if (g_unichar_iscntrl(c) || c == 0x061c || c == 0x200e ||
                 c == 0x200f || (c >= 0x202a && c <= 0x202e) ||
                 (c >= 0x2066 && c <= 0x2069))
            return PastePolicy::Reject;
    }
    return policy;
}

static void request_paste(GtkWidget *term, GdkAtom selection)
{
    // The target pane may close while the clipboard owner is responding.
    auto *target = g_new(GWeakRef, 1);
    g_weak_ref_init(target, term);
    gtk_clipboard_request_text(gtk_widget_get_clipboard(term, selection),
        +[](GtkClipboard *, const gchar *text, gpointer data) {
            auto *ref = static_cast<GWeakRef *>(data);
            g_autoptr(GtkWidget) t = GTK_WIDGET(g_weak_ref_get(ref));
            g_weak_ref_clear(ref);
            g_free(ref);
            if (!t || !gtk_widget_get_realized(t) || !text || !*text) return;
            auto policy = paste_policy(text);
            if (policy == PastePolicy::Reject) {
                GtkWidget *warning = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(t)),
                    GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE,
                    "Paste blocked: the text contains hidden control characters.");
                gtk_window_set_title(GTK_WINDOW(warning), "Paste blocked");
                g_signal_connect(warning, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
                gtk_widget_show(warning);
                return;
            }
            g_autofree gchar *opt_out = g_build_filename(g_get_user_config_dir(),
                "terminal9", "multiline-paste-confirmation-off", nullptr);
            if (policy == PastePolicy::Confirm && !g_file_test(opt_out, G_FILE_TEST_IS_REGULAR)) {
                GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(t)),
                    GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                    GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE, "Paste text containing line breaks?");
                gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                    "Some shells may run commands immediately. Only paste text you trust.");
                gtk_dialog_add_buttons(GTK_DIALOG(dlg), "_Cancel", GTK_RESPONSE_CANCEL,
                                       "_Paste", GTK_RESPONSE_ACCEPT, nullptr);
                gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_CANCEL);
                gtk_window_set_title(GTK_WINDOW(dlg), "Confirm paste");
                g_object_ref_sink(dlg);
                gint response = gtk_dialog_run(GTK_DIALOG(dlg));
                gtk_widget_destroy(dlg);
                g_object_unref(dlg);
                if (response != GTK_RESPONSE_ACCEPT || !gtk_widget_get_realized(t)) return;
            }
            vte_terminal_paste_text(VTE_TERMINAL(t), text);
        }, target);
}

// primary click: clear our highlight, and if the click lands on a real
// character of the cursor's row, move the shell cursor there by feeding
// readline arrow keys; blank cells, the prompt and other rows do nothing
static gboolean on_term_click(GtkWidget *t, GdkEventButton *ev, gpointer leaf_p)
{
    if (ev->button == GDK_BUTTON_MIDDLE) {
        if (ev->type == GDK_BUTTON_PRESS) {
            gboolean enabled = FALSE;
            g_object_get(gtk_widget_get_settings(t), "gtk-enable-primary-paste", &enabled, nullptr);
            if (enabled) request_paste(t, GDK_SELECTION_PRIMARY);
        }
        return TRUE;
    }
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    // Opening the context menu must not discard the text it is about to copy.
    if (ev->button != 1)
        return FALSE;
    clear_keyboard_selection(t, s);
    if (ev->type == GDK_BUTTON_PRESS &&
        !(ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK))) {
        VteTerminal *vte = VTE_TERMINAL(t);
        GtkBorder padding = terminal_padding(t);
        GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
        long cols = vte_terminal_get_column_count(vte);
        long col = (ev->x - padding.left) / vte_terminal_get_char_width(vte);
        long row = static_cast<long>(gtk_adjustment_get_value(scroll)) +
                   static_cast<long>((ev->y - padding.top) / vte_terminal_get_char_height(vte));
        // Blank space must not become a scrollback selection anchor.
        if (ev->x >= padding.left && ev->y >= padding.top && col < cols &&
            row <= last_content_row(vte, scroll, cols) && col < row_end(vte, row, cols)) {
            s->mouse_anchor = s->mouse_end = pointer_cell(t, ev->x, ev->y, true);
            s->mouse_tracking = true;
        }
        gtk_widget_grab_focus(t);
    }
    if (ev->type != GDK_BUTTON_PRESS || ev->button != 1 ||
        (ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK)))
        return FALSE;
    VteTerminal *v = VTE_TERMINAL(t);
    double cw = vte_terminal_get_char_width(v);
    double ch = vte_terminal_get_char_height(v);
    if (cw < 1 || ch < 1)
        return FALSE;
    long off = (long)gtk_adjustment_get_value(
        gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(v)));
    GtkBorder padding = terminal_padding(t);
    if (ev->x < padding.left || ev->y < padding.top)
        return FALSE;
    long col = (long)((ev->x - padding.left) / cw);
    long row = off + (long)((ev->y - padding.top) / ch);
    long ls, le;
    clickable_line_bounds(v, row, vte_terminal_get_column_count(v), &ls, &le);
    if (col < ls || col > le)
        return FALSE;                       // blank space or prompt
    glong ccol = 0, crow = 0;
    vte_terminal_get_cursor_position(v, &ccol, &crow);
    if (crow != row)
        return FALSE;                       // cursor lives on a different row
    long d = col - ccol;
    const char *seq = d > 0 ? "\e[C" : "\e[D";
    for (long i = 0; i < (d > 0 ? d : -d); i++)
        vte_terminal_feed_child(v, seq, 3);
    return FALSE;
}

// File managers provide URI lists. Insert local paths as shell arguments, never
// as commands, and use VTE's paste API so bracketed-paste mode is respected.
static gchar *file_drop_text(gchar **uris)
{
    GString *text = g_string_new(nullptr);
    for (gchar **uri = uris; uri && *uri; ++uri) {
        g_autofree gchar *host = nullptr;
        g_autofree gchar *path = g_filename_from_uri(*uri, &host, nullptr);
        if (!path || (host && *host &&
            g_ascii_strcasecmp(host, "localhost") != 0 &&
            g_ascii_strcasecmp(host, g_get_host_name()) != 0) ||
            !g_utf8_validate(path, -1, nullptr))
            continue;
        if (strchr(path, '\t') || paste_policy(path) != PastePolicy::Allow)
            continue;
        g_autofree gchar *quoted = g_shell_quote(path);
        g_string_append(text, quoted);
        g_string_append_c(text, ' ');
    }
    return g_string_free(text, FALSE);
}

static gboolean on_file_drop(GtkWidget *term, GdkDragContext *context,
                             gint, gint, guint time, gpointer)
{
    GdkAtom target = gtk_drag_dest_find_target(term, context, nullptr);
    if (target == GDK_NONE) {
        gtk_drag_finish(context, FALSE, FALSE, time);
        return TRUE;
    }
    gtk_drag_get_data(term, context, target, time);
    return TRUE;
}

static void on_file_drop_received(GtkWidget *term, GdkDragContext *context,
                                 gint, gint, GtkSelectionData *data,
                                 guint, guint time, gpointer leaf_p)
{
    g_auto(GStrv) uris = gtk_selection_data_get_uris(data);
    g_signal_stop_emission_by_name(term, "drag-data-received");
    g_autofree gchar *text = file_drop_text(uris);
    bool accepted = text && *text;
    if (accepted) {
        clear_keyboard_selection(term, sel_for(GTK_WIDGET(leaf_p)));
        vte_terminal_unselect_all(VTE_TERMINAL(term));
        gtk_widget_grab_focus(term);
        GtkWidget *window = gtk_widget_get_toplevel(term);
        if (GTK_IS_WINDOW(window))
            gtk_window_present_with_time(GTK_WINDOW(window), time);
        vte_terminal_paste_text(VTE_TERMINAL(term), text);
    }
    gtk_drag_finish(context, accepted, FALSE, time);
}

static gboolean is_modifier_key(guint kv)
{
    switch (kv) {
    case GDK_KEY_Shift_L:   case GDK_KEY_Shift_R:
    case GDK_KEY_Control_L: case GDK_KEY_Control_R:
    case GDK_KEY_Alt_L:     case GDK_KEY_Alt_R:
    case GDK_KEY_Meta_L:    case GDK_KEY_Meta_R:
    case GDK_KEY_Super_L:   case GDK_KEY_Super_R:
    case GDK_KEY_Hyper_L:   case GDK_KEY_Hyper_R:
    case GDK_KEY_ISO_Level3_Shift: case GDK_KEY_Mode_switch:
    case GDK_KEY_Caps_Lock: case GDK_KEY_Num_Lock:
    case GDK_KEY_Scroll_Lock:
        return TRUE;
    }
    return FALSE;
}

static void close_other_windows();
static void close_child_windows();
static void new_window();

// Shift+Arrow keyboard selection, handled on the VTE widget itself.
// (connected before VTE's default handler - otherwise VTE encodes the
//  arrows to the pty and our window-level handler never sees them)
static gboolean on_term_key_press(GtkWidget *term, GdkEventKey *ev, gpointer leaf_p)
{
    if (!term || !VTE_IS_TERMINAL(term) || !leaf_p)
        return FALSE;
    GtkWidget *leaf = GTK_WIDGET(leaf_p);
    VteTerminal *vte = VTE_TERMINAL(term);
    Sel *s = sel_for(leaf);

    GdkModifierType mods = static_cast<GdkModifierType>(
        ev->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK));

    if ((mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) &&
         gdk_keyval_to_upper(ev->keyval) == GDK_KEY_V) ||
        (mods == GDK_SHIFT_MASK && (ev->keyval == GDK_KEY_Insert || ev->keyval == GDK_KEY_KP_Insert))) {
        request_paste(term, GDK_SELECTION_CLIPBOARD);
        return TRUE;
    }
    // Ctrl+Shift+B closes this window's descendant terminal9 windows
    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && ev->keyval == GDK_KEY_B) {
        close_child_windows();
        return TRUE;
    }
    // Ctrl+Shift+N closes every other terminal9 window
    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && ev->keyval == GDK_KEY_N) {
        close_other_windows();
        return TRUE;
    }
    // Ctrl+Alt+N opens a new terminal9 window
    if (mods == (GDK_CONTROL_MASK | GDK_MOD1_MASK) && ev->keyval == GDK_KEY_N) {
        new_window();
        return TRUE;
    }

    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) &&
        gdk_keyval_to_upper(ev->keyval) == GDK_KEY_C) {
        if (!copy_sel_to(term, s, GDK_SELECTION_CLIPBOARD))
            vte_terminal_copy_clipboard_format(vte, VTE_FORMAT_TEXT);
        return TRUE;
    }

    if (mods == GDK_SHIFT_MASK) {
        switch (ev->keyval) {
        case GDK_KEY_Left: case GDK_KEY_Right:
        case GDK_KEY_Up:   case GDK_KEY_Down:
            if (!select_in_editor(vte, s, ev->keyval))
                extend_keyboard_selection(term, s, ev->keyval);
            return TRUE;
        }
    }

    bool dismiss = ev->keyval == GDK_KEY_Escape && s->has_range();
    if (dismiss && s->editor_selection)
        vte_terminal_feed_child(vte, "\007", 1); // ble.sh: cancel the active mark
    if (!is_modifier_key(ev->keyval))
        clear_keyboard_selection(term, s);
    return dismiss;
}

// ---------------------------------------------------------------- spawning

static void close_leaf(GtkWidget *leaf);
static GList *page_leaves(GtkWidget *page);
static void apply_appearance_to(GtkWidget *leaf);

// shell exited (`exit`/Ctrl+D) or was killed: close just that pane.
// close_leaf() handles "last pane in tab" -> close tab, and "last tab" ->
// destroy the window. leaf is passed as a weak pointer: a leaf destroyed by
// the pane-X path would otherwise leave a dangling pointer here.
static void on_child_exited(VteTerminal * /*term*/, gint status, gpointer leaf_wp)
{
    GtkWidget *leaf = leaf_wp ? *(GtkWidget **)leaf_wp : nullptr;
    g_print("terminal9: child-exited status=%d leaf=%p\n", status, (void*)leaf);
    fflush(stdout);
    if (leaf)
        close_leaf(leaf);
}

// runs in the forked child before exec: undo the SIGHUP ignore that
// terminal9 sets for itself so spawned shells behave normally (Ctrl+C works,
// hangup still kills the shell when its window closes)
static void reset_child_signals(gpointer)
{
    signal(SIGHUP, SIG_DFL);
    signal(SIGINT, SIG_DFL);
}

// Resolve the Bash startup file relative to either an installed or a build-tree binary.
static gchar *bash_startup_path()
{
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", nullptr);
    if (!exe)
        return nullptr;

    g_autofree gchar *bin_dir = g_path_get_dirname(exe);
    const char *data_dirs[] = {"../share/terminal9", "shell"};
    for (const char *data_dir : data_dirs) {
        gchar *path = g_build_filename(bin_dir, data_dir, "terminal9.bashrc", nullptr);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
            return path;
        g_free(path);
    }
    return nullptr;
}

static void on_shell_spawned(VteTerminal *, GPid, GError *error, gpointer)
{
    if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_printerr("terminal9[%ld]: failed to start shell: %s\n",
                   static_cast<long>(getpid()), error->message);
}

static GtkWidget *spawn_term(bool sandbox, const char *endpoint)
{
    GtkWidget *term = vte_terminal_new();
    VteTerminal *vte = VTE_TERMINAL(term);

    vte_terminal_set_scrollback_lines(vte, SCROLLBACK_LINES);
    vte_terminal_set_allow_hyperlink(vte, FALSE);
    vte_terminal_set_enable_sixel(vte, FALSE);
    g_signal_connect(term, "paste-clipboard", G_CALLBACK(+[](GtkWidget *t, gpointer) {
        g_signal_stop_emission_by_name(t, "paste-clipboard");
        request_paste(t, GDK_SELECTION_CLIPBOARD);
    }), nullptr);
    vte_terminal_set_scroll_on_output(vte, FALSE);
    vte_terminal_set_scroll_on_keystroke(vte, TRUE);
    vte_terminal_set_rewrap_on_resize(vte, TRUE);   // edge-wrap + reflow
    vte_terminal_set_mouse_autohide(vte, TRUE);
    vte_terminal_set_audible_bell(vte, TRUE);
    vte_terminal_set_font_scale(vte, font_scale);

    PangoFontDescription *font = pango_font_description_from_string(FONT_NAME);
    vte_terminal_set_font(vte, font);
    pango_font_description_free(font);

    vte_terminal_set_colors(vte, &g_fg, &g_bg, nullptr, 0);

    const char *shell = g_getenv("SHELL");
    if (!shell || !*shell)
        shell = "/bin/bash";

    g_autofree gchar *shell_name = g_path_get_basename(shell);
    g_autofree gchar *startup = g_str_equal(shell_name, "bash") ? bash_startup_path() : nullptr;
    g_autofree gchar *shell_arg = g_strdup(shell);
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", nullptr);
    g_autofree gchar *bin = self ? g_path_get_dirname(self) : nullptr;
    g_autofree gchar *local_launcher = bin ? g_build_filename(bin, "network", "launch.py", nullptr) : nullptr;
    const char *launcher = local_launcher && g_file_test(local_launcher, G_FILE_TEST_IS_REGULAR)
        ? local_launcher : "/usr/libexec/terminal9-network/launch";
    const char *argv[] = {"/usr/bin/python3", "-I", launcher, sandbox ? "--sandbox" : shell_arg,
                          startup ? "--rcfile" : nullptr, startup, nullptr};

    // Stamp the shell so Terminal9 can identify windows spawned from this pane.
    char **envv = g_get_environ();
    if (endpoint) envv = g_environ_setenv(envv, "TERMINAL9_PANE_SOCKET", endpoint, TRUE);
    if (startup && self)
        envv = g_environ_setenv(envv, "TERMINAL9_HISTORY_BIN", self, TRUE);
    envv = g_environ_setenv(envv, "TERM9_OWNER", g_self_id, TRUE);
    int lease[2];
    if (pipe2(lease, O_CLOEXEC) != 0) {
        vte_terminal_feed(vte, "Cannot create network policy lease; shell not started.\r\n", -1);
        g_strfreev(envv);
        return term;
    }
    g_signal_connect(term, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer fd) {
        close(GPOINTER_TO_INT(fd));
    }), GINT_TO_POINTER(lease[1]));
    const int child_fd = 3;
    vte_terminal_spawn_with_fds_async(
        vte, VTE_PTY_DEFAULT, g_get_home_dir(),
        argv, envv, &lease[0], 1, &child_fd, 1,
        G_SPAWN_DEFAULT,
        reset_child_signals, nullptr, nullptr,
        -1, nullptr, on_shell_spawned, nullptr);
    g_strfreev(envv);

    return term;
}

// ---------------------------------------------------------------- panes

// a leaf = [header: pane title + close X] over [vte + scrollbar], tagged with "term"
static void start_pane_service(GtkWidget *leaf, const char *dir, const char *path);
static GtkWidget *make_leaf(bool sandbox = false)
{
    g_autofree char *dir = g_dir_make_tmp("terminal9-pane-XXXXXX", nullptr);
    g_autofree char *path = dir ? g_build_filename(dir, "ui", nullptr) : nullptr;
    GtkWidget *term = spawn_term(sandbox, path);
    GtkWidget *leaf = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    // slim pane header with close button on the right
    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(hdr), "panehdr");
    // Terminal output is untrusted; don't copy program-supplied titles into the UI.
    GtkWidget *title = gtk_label_new(sandbox ? "terminal9 · sandbox" : "terminal9");
    g_object_set_data(G_OBJECT(leaf), "title-label", title);
    g_object_set_data(G_OBJECT(leaf), "sandbox", GINT_TO_POINTER(sandbox));
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(hdr), title, TRUE, TRUE, 4);
    GtkWidget *x = gtk_button_new_from_icon_name("window-close-symbolic",
                                               GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(x), GTK_RELIEF_NONE);
    gtk_widget_set_can_focus(x, FALSE);
    gtk_widget_set_tooltip_text(x, "Close pane");
    gtk_box_pack_end(GTK_BOX(hdr), x, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(leaf), hdr, FALSE, FALSE, 0);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

    // overlay: background picture underneath, terminal on top
    GtkWidget *ovl = gtk_overlay_new();
    GtkWidget *bgda = gtk_drawing_area_new();
    gtk_container_add(GTK_CONTAINER(ovl), bgda);
    g_signal_connect(bgda, "draw", G_CALLBACK(draw_pane_bg), nullptr);
    gtk_widget_set_halign(term, GTK_ALIGN_FILL);
    gtk_widget_set_valign(term, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(term, TRUE);
    gtk_widget_set_vexpand(term, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(ovl), term);

    GtkWidget *scroll = gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL,
        gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term)));
    gtk_box_pack_start(GTK_BOX(body), ovl, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(body), scroll, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(leaf), body, TRUE, TRUE, 0);

    g_object_set_data(G_OBJECT(leaf), "term", term);
    g_object_set_data(G_OBJECT(leaf), "bgda", bgda);
    g_signal_connect_after(term, "draw", G_CALLBACK(draw_sel_highlight), leaf);
    g_signal_connect(term, "button-press-event",
                     G_CALLBACK(on_term_click), leaf);
    g_signal_connect(term, "button-release-event",
                     G_CALLBACK(on_term_release), leaf);
    g_signal_connect_swapped(gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term)),
                             "value-changed", G_CALLBACK(gtk_widget_queue_draw), term);
    g_signal_connect(term, "key-press-event", G_CALLBACK(on_term_key_press), leaf);
    g_signal_connect(term, "cursor-moved", G_CALLBACK(editor_cursor_moved), leaf);
    if (selection_debug_enabled())
        g_signal_connect(term, "termprop-changed::vte.ext.terminal9.editor",
                         G_CALLBACK(editor_property_changed), nullptr);
    GtkTargetEntry file_targets[] = {
        {const_cast<gchar *>("text/uri-list"), 0, 0}
    };
    gtk_drag_dest_set(term, static_cast<GtkDestDefaults>(
        GTK_DEST_DEFAULT_MOTION | GTK_DEST_DEFAULT_HIGHLIGHT),
        file_targets, G_N_ELEMENTS(file_targets), GDK_ACTION_COPY);
    g_signal_connect(term, "drag-drop", G_CALLBACK(on_file_drop), nullptr);
    g_signal_connect(term, "drag-data-received", G_CALLBACK(on_file_drop_received), leaf);
    // weak-ref the leaf for child-exited: it auto-NULLs when the leaf is
    // destroyed, so a late signal can't reach dead memory. (never freed -
    // freeing it here would itself be a use-after-free for late signals)
    GtkWidget **leaf_wp = g_new0(GtkWidget *, 1);
    *leaf_wp = leaf;
    g_object_add_weak_pointer(G_OBJECT(leaf), (gpointer *)leaf_wp);
    g_signal_connect(term, "child-exited", G_CALLBACK(on_child_exited), leaf_wp);
    g_signal_connect_swapped(x, "clicked", G_CALLBACK(close_leaf), leaf);
    apply_appearance_to(leaf);
    if (path) start_pane_service(leaf, dir, path);
    return leaf;
}

static GtkWidget *current_page()
{
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);
    return gtk_notebook_get_nth_page(nb, gtk_notebook_get_current_page(nb));
}

// climb from the focused widget to its leaf (the box carrying "term")
static GtkWidget *focused_leaf()
{
    if (!app.window || !GTK_IS_WINDOW(app.window))
        return nullptr;
    GtkWidget *w = gtk_window_get_focus(GTK_WINDOW(app.window));
    while (w && GTK_IS_WIDGET(w) && !g_object_get_data(G_OBJECT(w), "term"))
        w = gtk_widget_get_parent(w);
    return (w && GTK_IS_WIDGET(w)) ? w : nullptr;
}

static void collect_cb(GtkWidget *w, gpointer data)
{
    GList **out = static_cast<GList **>(data);
    if (g_object_get_data(G_OBJECT(w), "term")) {
        *out = g_list_append(*out, w);
        return;
    }
    if (GTK_IS_CONTAINER(w))
        gtk_container_foreach(GTK_CONTAINER(w), collect_cb, out);
}

static GList *page_leaves(GtkWidget *page)
{
    GList *l = nullptr;
    if (page && GTK_IS_CONTAINER(page))
        gtk_container_foreach(GTK_CONTAINER(page), collect_cb, &l);
    return l;
}

static GtkWidget *leaf_term(GtkWidget *leaf)
{
    return leaf ? GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "term")) : nullptr;
}

// ----------------------------------------------------------- appearance

static gchar *appearance_path(const char *name)
{
    return g_build_filename(g_get_user_config_dir(), "terminal9", name, nullptr);
}

static gchar *read_appearance(const char *name)
{
    g_autofree gchar *path = appearance_path(name);
    gchar *value = nullptr;
    g_file_get_contents(path, &value, nullptr, nullptr);
    return value;
}

static void load_appearance()
{
    auto load_color = [](const char *name, GdkRGBA &color) {
        g_autofree gchar *value = read_appearance(name);
        GdkRGBA parsed;
        if (value && gdk_rgba_parse(&parsed, value))
            color = parsed;
    };
    load_color("text-color", g_fg);
    load_color("background-color", g_bg);
    g_bgimg = read_appearance("background-picture");
    if (g_bgimg && !*g_bgimg)
        g_clear_pointer(&g_bgimg, g_free);
}

// Separate files let independent windows change different settings safely.
static void save_appearance(const char *name, const char *value)
{
    g_autofree gchar *path = appearance_path(name);
    g_autofree gchar *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) < 0) {
        g_warning("terminal9: cannot create %s: %s", dir, g_strerror(errno));
        return;
    }
    g_autoptr(GError) error = nullptr;
    if (!g_file_set_contents_full(path, value, -1, GFileSetContentsFlags(
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE), 0600, &error))
        g_warning("terminal9: cannot save %s: %s", name, error->message);
}

static void apply_appearance_to(GtkWidget *leaf)
{
    GtkWidget *term = leaf_term(leaf);
    if (!term)
        return;
    VteTerminal *vte = VTE_TERMINAL(term);
    GtkWidget *da = GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "bgda"));

    if (g_bgimg && *g_bgimg && da) {
        GError *err = nullptr;
        GdkPixbuf *pb = gdk_pixbuf_new_from_file(g_bgimg, &err);
        if (pb) {
            cairo_surface_t *s = gdk_cairo_surface_create_from_pixbuf(pb, 1, nullptr);
            g_object_unref(pb);
            g_object_set_data_full(G_OBJECT(da), "img", s,
                                   (GDestroyNotify)cairo_surface_destroy);
            GdkRGBA tbg = g_bg;
            tbg.alpha = 0.0;                       // let the picture show through
            vte_terminal_set_colors(vte, &g_fg, &tbg, nullptr, 0);
            vte_terminal_set_clear_background(vte, FALSE);
            gtk_widget_queue_draw(da);
            return;
        }
        g_warning("terminal9: cannot load background image '%s': %s",
                  g_bgimg, err ? err->message : "unknown error");
        if (err)
            g_error_free(err);
    }
    if (da) {
        g_object_set_data(G_OBJECT(da), "img", nullptr);
        gtk_widget_queue_draw(da);
    }
    vte_terminal_set_clear_background(vte, TRUE);
    vte_terminal_set_colors(vte, &g_fg, &g_bg, nullptr, 0);
}

static void apply_appearance_all()
{
    if (!app.notebook)
        return;
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);
    gint n = gtk_notebook_get_n_pages(nb);
    for (gint i = 0; i < n; i++) {
        GList *l = page_leaves(gtk_notebook_get_nth_page(nb, i));
        for (GList *p = l; p; p = p->next)
            apply_appearance_to(GTK_WIDGET(p->data));
        g_list_free(l);
    }
}

// ------------------------------------------------------------ prefs win

static GtkWidget *prefs_win = nullptr;

static void set_background_picture(GtkWidget *clear, gchar *path)
{
    g_free(g_bgimg);
    g_bgimg = path;
    auto *name = GTK_LABEL(g_object_get_data(G_OBJECT(clear), "picture-name"));
    g_autofree gchar *base = path ? g_path_get_basename(path) : nullptr;
    gtk_label_set_text(name, base ? base : "None");
    gtk_widget_set_visible(clear, path != nullptr);
    save_appearance("background-picture", path ? path : "");
    apply_appearance_all();
}

static void show_prefs()
{
    if (prefs_win) {
        gtk_window_present(GTK_WINDOW(prefs_win));
        return;
    }

    prefs_win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(prefs_win), "terminal9 Preferences");
    gtk_window_set_transient_for(GTK_WINDOW(prefs_win), GTK_WINDOW(app.window));
    gtk_window_set_default_size(GTK_WINDOW(prefs_win), 420, -1);
    gtk_container_set_border_width(GTK_CONTAINER(prefs_win), 12);
    g_signal_connect(prefs_win, "delete-event",
                     G_CALLBACK(+[](GtkWidget *w, GdkEvent *, gpointer) -> gboolean {
                         gtk_widget_hide(w);
                         return TRUE;
                     }), nullptr);
    g_signal_connect(prefs_win, "destroy",
                     G_CALLBACK(+[](GtkWidget *, gpointer) {
                         prefs_win = nullptr;
                     }), nullptr);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_container_add(GTK_CONTAINER(prefs_win), grid);

    // text color
    GtkWidget *l1 = gtk_label_new("Text color");
    gtk_widget_set_halign(l1, GTK_ALIGN_START);
    GtkWidget *fgb = gtk_color_button_new_with_rgba(&g_fg);
    gtk_widget_set_hexpand(fgb, TRUE);
    gtk_grid_attach(GTK_GRID(grid), l1,  0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), fgb, 1, 0, 2, 1);
    g_signal_connect(fgb, "color-set",
                     G_CALLBACK(+[](GtkColorButton *b, gpointer) {
                         gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(b), &g_fg);
                         g_autofree gchar *value = gdk_rgba_to_string(&g_fg);
                         save_appearance("text-color", value);
                         apply_appearance_all();
                     }), nullptr);

    // background color (alpha allowed for translucency)
    GtkWidget *l2 = gtk_label_new("Background color");
    gtk_widget_set_halign(l2, GTK_ALIGN_START);
    GtkWidget *bgb = gtk_color_button_new_with_rgba(&g_bg);
    gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(bgb), TRUE);
    gtk_grid_attach(GTK_GRID(grid), l2,  0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), bgb, 1, 1, 2, 1);
    g_signal_connect(bgb, "color-set",
                     G_CALLBACK(+[](GtkColorButton *b, gpointer) {
                         gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(b), &g_bg);
                         g_autofree gchar *value = gdk_rgba_to_string(&g_bg);
                         save_appearance("background-color", value);
                         apply_appearance_all();
                     }), nullptr);

    // background picture: "Choose picture..." opens a dialog with a
    // dedicated "No picture" button; current filename shown beside it
    GtkWidget *l3 = gtk_label_new("Background picture");
    gtk_widget_set_halign(l3, GTK_ALIGN_START);
    GtkWidget *picbtn = gtk_button_new_with_label("Choose picture…");
    GtkWidget *pname = gtk_label_new("None");
    gtk_label_set_ellipsize(GTK_LABEL(pname), PANGO_ELLIPSIZE_START);
    gtk_widget_set_halign(pname, GTK_ALIGN_START);
    gtk_widget_set_hexpand(pname, TRUE);
    if (g_bgimg) {
        g_autofree gchar *base = g_path_get_basename(g_bgimg);
        gtk_label_set_text(GTK_LABEL(pname), base);
    }
    gtk_grid_attach(GTK_GRID(grid), l3,     0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), picbtn, 1, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), pname,  2, 2, 1, 1);
    GtkWidget *clear = gtk_button_new_with_label("No picture");
    gtk_grid_attach(GTK_GRID(grid), clear, 1, 3, 1, 1);
    gtk_widget_set_no_show_all(clear, TRUE);
    gtk_widget_set_visible(clear, g_bgimg != nullptr);
    g_object_set_data(G_OBJECT(clear), "picture-name", pname);
    g_signal_connect(clear, "clicked", G_CALLBACK(+[](GtkWidget *btn, gpointer) {
        set_background_picture(btn, nullptr);
    }), nullptr);

    enum { RESP_NO_PIC = 1 };
    g_signal_connect(picbtn, "clicked",
                     G_CALLBACK(+[](GtkButton *, gpointer clear_button) {
                         GtkWidget *d = gtk_file_chooser_dialog_new(
                             "Background picture",
                             prefs_win ? GTK_WINDOW(prefs_win) : nullptr,
                             GTK_FILE_CHOOSER_ACTION_OPEN,
                             "_No picture", RESP_NO_PIC,
                             "_Cancel",     GTK_RESPONSE_CANCEL,
                             "_Open",       GTK_RESPONSE_ACCEPT,
                             nullptr);
                         GtkFileFilter *flt = gtk_file_filter_new();
                         gtk_file_filter_add_mime_type(flt, "image/*");
                         gtk_file_filter_set_name(flt, "Images");
                         gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), flt);
                         if (g_bgimg)
                             gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(d), g_bgimg);
                         g_signal_connect(d, "response",
                             G_CALLBACK(+[](GtkDialog *dlg, gint resp, gpointer clear) {
                                 if (resp == GTK_RESPONSE_ACCEPT)
                                     set_background_picture(GTK_WIDGET(clear),
                                         gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg)));
                                 else if (resp == RESP_NO_PIC)
                                     set_background_picture(GTK_WIDGET(clear), nullptr);
                                 gtk_widget_destroy(GTK_WIDGET(dlg));
                             }), clear_button);
                         gtk_widget_show_all(d);
                     }), clear);

    gtk_widget_show_all(prefs_win);
}

// replace CHILD inside its parent container with REPL, preserving position
// (ref the child while it's unparented - gtk_container_remove would destroy it)
// returns FALSE (leaving the tree untouched) if the swap isn't possible
static gboolean replace_child(GtkWidget *parent, GtkWidget *child, GtkWidget *repl)
{
    if (!parent || !GTK_IS_CONTAINER(parent) ||
        !child  || !GTK_IS_WIDGET(child)     ||
        !repl   || !GTK_IS_WIDGET(repl)) {
        g_warning("terminal9: split failed - invalid widget tree (parent=%p child=%p repl=%p)",
                  (void *)parent, (void *)child, (void *)repl);
        return FALSE;
    }
    if (gtk_widget_get_parent(child) != parent) {
        g_warning("terminal9: split failed - pane is not a child of its container");
        return FALSE;
    }

    g_object_ref(child);
    g_object_ref(repl);
    if (GTK_IS_PANED(parent)) {
        gboolean first = gtk_paned_get_child1(GTK_PANED(parent)) == child;
        gtk_container_remove(GTK_CONTAINER(parent), child);
        if (first) gtk_paned_pack1(GTK_PANED(parent), repl, TRUE, TRUE);
        else       gtk_paned_pack2(GTK_PANED(parent), repl, TRUE, TRUE);
    } else if (GTK_IS_BOX(parent)) {
        gtk_container_remove(GTK_CONTAINER(parent), child);
        gtk_box_pack_start(GTK_BOX(parent), repl, TRUE, TRUE, 0);
    } else {
        g_object_unref(child);
        g_object_unref(repl);
        g_warning("terminal9: split failed - unsupported parent type %s",
                  G_OBJECT_TYPE_NAME(parent));
        return FALSE;
    }
    g_object_unref(child);
    g_object_unref(repl);
    gtk_widget_show_all(repl);
    return TRUE;
}

static bool pane_confirm(GtkWidget *leaf, const char *question, const char *detail)
{
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(leaf)),
        GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT), GTK_MESSAGE_WARNING,
        GTK_BUTTONS_NONE, "%s", question);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s", detail);
    gtk_dialog_add_buttons(GTK_DIALOG(dlg), "_Cancel", GTK_RESPONSE_CANCEL, "_Continue", GTK_RESPONSE_OK, nullptr);
    gtk_window_set_title(GTK_WINDOW(dlg), question);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_CANCEL);
    g_object_ref_sink(dlg);
    int result = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg); g_object_unref(dlg);
    return result == GTK_RESPONSE_OK && gtk_widget_get_realized(leaf);
}

static const char *pane_action(GtkWidget *leaf, char op)
{
    GtkWidget *term = leaf_term(leaf);
    bool sandbox = g_object_get_data(G_OBJECT(leaf), "sandbox");
    bool privacy = g_object_get_data(G_OBJECT(leaf), "private");
    if (op == '?') return privacy ? "Private output: on" : "Private output: off";
    if (op == 'C') {
        clear_keyboard_selection(term, sel_for(leaf));
        vte_terminal_reset(VTE_TERMINAL(term), FALSE, TRUE);
        return "Screen and scrollback cleared";
    }
    if (op == 'P' || op == 'p') {
        bool on = op == 'P';
        if (on && !privacy) {
            auto *adj = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term));
            if (gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj) >
                gtk_adjustment_get_page_size(adj)+0.5 &&
                !pane_confirm(leaf, "Enable private output?",
                    "Existing off-screen scrollback will be discarded. The visible screen stays.")) return "Canceled";
        }
        vte_terminal_set_scrollback_lines(VTE_TERMINAL(term), on ? 0 : SCROLLBACK_LINES);
        g_object_set_data(G_OBJECT(leaf), "private", GINT_TO_POINTER(on));
        auto *label = GTK_LABEL(g_object_get_data(G_OBJECT(leaf),"title-label"));
        gtk_label_set_text(label, sandbox ? (on ? "terminal9 · sandbox · private" : "terminal9 · sandbox")
                                          : (on ? "terminal9 · private" : "terminal9"));
        return on ? "Private output: on" : "Private output: off";
    }
    if (op == 'S' && !sandbox &&
        pane_confirm(leaf, "Replace this pane with a sandbox?",
            "This closes the current shell and discards its screen. Existing detached jobs are not moved. "
            "The sandbox starts offline with a temporary workspace; exiting closes the pane.")) {
        GtkWidget *next = make_leaf(true);
        if (!replace_child(gtk_widget_get_parent(leaf), leaf, next)) {
            gtk_widget_destroy(next);
            return "Could not replace pane";
        }
        gtk_widget_destroy(leaf);
        gtk_widget_grab_focus(leaf_term(next));
        return "Sandbox started";
    }
    return "No change";
}

struct PaneRequest { GWeakRef leaf; GSocketConnection *conn; GSocketService *service; guint timeout; };
static void start_pane_service(GtkWidget *leaf, const char *dir, const char *path)
{
    GSocketService *svc = g_socket_service_new();
    g_autoptr(GSocketAddress) addr = g_unix_socket_address_new(path);
    if (!g_socket_listener_add_address(G_SOCKET_LISTENER(svc), addr, G_SOCKET_TYPE_STREAM,
                                       G_SOCKET_PROTOCOL_DEFAULT, nullptr, nullptr, nullptr)) {
        g_object_unref(svc); rmdir(dir); return;
    }
    g_object_set_data_full(G_OBJECT(svc),"dir",g_strdup(dir),g_free);
    g_object_set_data_full(G_OBJECT(svc),"path",g_strdup(path),g_free);
    g_signal_connect(svc,"incoming",G_CALLBACK(+[](GSocketService *service, GSocketConnection *c,
                                                    GObject *, gpointer l)->gboolean {
        auto *req = new PaneRequest;
        g_weak_ref_init(&req->leaf,l);
        req->conn = G_SOCKET_CONNECTION(g_object_ref(c));
        req->service = G_SOCKET_SERVICE(g_object_ref(service));
        g_socket_service_stop(service); // one bounded request per pane
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        req->timeout = g_timeout_add_full(G_PRIORITY_DEFAULT, 2000, +[](gpointer data)->gboolean {
            g_cancellable_cancel(G_CANCELLABLE(data));
            return G_SOURCE_CONTINUE;
        },g_object_ref(cancel),g_object_unref);
        auto *input = g_io_stream_get_input_stream(G_IO_STREAM(c));
        g_input_stream_read_bytes_async(input,1,G_PRIORITY_DEFAULT,cancel,
            +[](GObject *stream,GAsyncResult *result,gpointer data){
                auto *r=static_cast<PaneRequest*>(data);
                g_source_remove(r->timeout);
                g_autoptr(GBytes) b=g_input_stream_read_bytes_finish(G_INPUT_STREAM(stream),result,nullptr);
                g_autoptr(GtkWidget) leaf=GTK_WIDGET(g_weak_ref_get(&r->leaf));
                if (leaf && gtk_widget_get_realized(leaf) && b && g_bytes_get_size(b)==1 &&
                    !g_object_get_data(G_OBJECT(leaf),"pane-busy")) {
                    g_object_set_data(G_OBJECT(leaf),"pane-busy",GINT_TO_POINTER(1));
                    auto reply=pane_action(leaf,*static_cast<const char*>(g_bytes_get_data(b,nullptr)));
                    g_object_set_data(G_OBJECT(leaf),"pane-busy",nullptr);
                    g_socket_send(g_socket_connection_get_socket(r->conn),reply,strlen(reply),nullptr,nullptr);
                }
                if (leaf && gtk_widget_get_realized(leaf)) g_socket_service_start(r->service);
                g_weak_ref_clear(&r->leaf); g_object_unref(r->conn); g_object_unref(r->service); delete r;
            },req);
        return TRUE;
    }),leaf);
    g_signal_connect(leaf,"destroy",G_CALLBACK(+[](GtkWidget *,gpointer data){
        auto *s=G_SOCKET_SERVICE(data);
        g_socket_service_stop(s); g_socket_listener_close(G_SOCKET_LISTENER(s));
        unlink(static_cast<const char*>(g_object_get_data(G_OBJECT(s),"path")));
        rmdir(static_cast<const char*>(g_object_get_data(G_OBJECT(s),"dir")));
        g_object_unref(s);
    }),svc);
}

// split the focused leaf: HORIZONTAL = side by side, VERTICAL = stacked
static void split_leaf(GtkOrientation orient)
{
    GtkWidget *leaf = focused_leaf();
    if (!leaf) {
        GList *l = page_leaves(current_page());
        leaf = l ? GTK_WIDGET(l->data) : nullptr;
        g_list_free(l);
    }
    if (!leaf || !leaf_term(leaf)) {
        g_warning("terminal9: split failed - no active terminal pane");
        return;
    }

    GtkWidget *parent = gtk_widget_get_parent(leaf);
    if (!parent || !GTK_IS_CONTAINER(parent)) {
        g_warning("terminal9: split failed - pane has no valid container");
        return;
    }

    // keep the leaf alive across the whole operation
    g_object_ref(leaf);

    GtkWidget *newleaf = make_leaf();
    if (!newleaf || !leaf_term(newleaf)) {
        g_warning("terminal9: split failed - could not create terminal");
        g_object_unref(leaf);
        return;
    }

    GtkWidget *paned = gtk_paned_new(orient);
    gtk_paned_set_wide_handle(GTK_PANED(paned), FALSE);

    if (!replace_child(parent, leaf, paned)) {
        gtk_widget_destroy(newleaf);
        g_object_unref(leaf);
        return;
    }
    gtk_paned_pack1(GTK_PANED(paned), leaf, TRUE, TRUE);
    gtk_paned_pack2(GTK_PANED(paned), newleaf, TRUE, TRUE);
    gtk_widget_show_all(paned);

    gtk_widget_grab_focus(leaf_term(newleaf));
    g_object_unref(leaf);
}

// close a leaf; collapse its parent GtkPaned; close the tab if it was the
// page's last pane; destroy the window when the last tab goes away.
//
// Re-entrancy: destroying a leaf tears down its VTE, which can emit
// child-exited -> close_leaf() again on a half-destroyed tree. The "closing"
// tag on the leaf plus the notebook/window validity checks make re-entry a
// no-op.
static void close_leaf(GtkWidget *leaf)
{
    if (!leaf || !GTK_IS_WIDGET(leaf)) {
        g_warning("terminal9: close_leaf on stale leaf %p", (void*)leaf);
        return;
    }
    if (g_object_get_data(G_OBJECT(leaf), "closing"))
        return;                                   // already closing
    g_object_set_data(G_OBJECT(leaf), "closing", GINT_TO_POINTER(1));

    if (!app.notebook || !GTK_IS_NOTEBOOK(app.notebook) ||
        !app.window   || !GTK_IS_WINDOW(app.window)) {
        g_warning("terminal9: close_leaf during window teardown - quitting");
        gtk_main_quit();
        return;
    }
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);

    // climb until the parent is the notebook - that widget IS the page.
    // (get_ancestor(leaf, GTK_TYPE_BOX) wrongly returns the leaf itself,
    // since a leaf is a GtkBox)
    GtkWidget *page = leaf;
    while (page && gtk_widget_get_parent(page) != GTK_WIDGET(nb))
        page = gtk_widget_get_parent(page);
    GtkWidget *parent = gtk_widget_get_parent(leaf);
    gint page_num = page ? gtk_notebook_page_num(nb, page) : -1;

    g_print("terminal9: close leaf=%p parent=%s page_idx=%d n_pages=%d\n",
            (void*)leaf, parent ? G_OBJECT_TYPE_NAME(parent) : "none",
            page_num, gtk_notebook_get_n_pages(nb));
    fflush(stdout);

    gtk_widget_destroy(leaf);

    if (parent && GTK_IS_PANED(parent)) {
        // one child remains in parent - hoist it into parent's slot
        GtkWidget *other = gtk_paned_get_child1(GTK_PANED(parent));
        if (!other)
            other = gtk_paned_get_child2(GTK_PANED(parent));
        GtkWidget *gp = gtk_widget_get_parent(parent);
        gboolean hoisted = FALSE;
        if (other && gp && GTK_IS_CONTAINER(gp)) {
            // ref the paned: replace_child() removes it from gp, and that
            // final unref would destroy it before our gtk_widget_destroy()
            g_object_ref(other);
            g_object_ref(parent);
            gtk_container_remove(GTK_CONTAINER(parent), other);
            hoisted = replace_child(gp, parent, other);
            g_object_unref(other);
            gtk_widget_destroy(parent);
            g_object_unref(parent);
        } else {
            g_warning("terminal9: pane collapse failed - leaving empty paned");
            gtk_widget_destroy(parent);
        }
    } else if (page_num >= 0) {
        // leaf was the page's only terminal -> close just this tab
        gtk_notebook_remove_page(nb, page_num);
        if (gtk_notebook_get_n_pages(nb) == 0) {
            gtk_widget_destroy(app.window);   // last tab gone -> close window
            app.window = nullptr;
            app.notebook = nullptr;
            return;
        }
    } else {
        g_warning("terminal9: leaf %p not inside a notebook page - ignoring",
                  (void*)leaf);
        return;
    }

    // move focus to some remaining terminal
    GList *l = page_leaves(current_page());
    if (l)
        gtk_widget_grab_focus(leaf_term(GTK_WIDGET(l->data)));
    g_list_free(l);
}

static void close_current_pane()
{
    GtkWidget *leaf = focused_leaf();
    if (leaf)
        close_leaf(leaf);
}

static void focus_pane(int dir)
{
    GList *l = page_leaves(current_page());
    GtkWidget *leaf = focused_leaf();
    if (l && leaf) {
        gint n = g_list_length(l);
        gint i = g_list_index(l, leaf);
        GtkWidget *target = GTK_WIDGET(g_list_nth_data(l, (i + dir + n) % n));
        if (target)
            gtk_widget_grab_focus(leaf_term(target));
    }
    g_list_free(l);
}

// ---------------------------------------------------------------- tabs

static GtkWidget *active_term()
{
    return leaf_term(focused_leaf());
}

static void new_tab()
{
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data(G_OBJECT(page), "is-page", GINT_TO_POINTER(1));

    GtkWidget *leaf = make_leaf();
    gtk_box_pack_start(GTK_BOX(page), leaf, TRUE, TRUE, 0);

    GtkWidget *label = gtk_label_new("terminal9");

    gint n = gtk_notebook_append_page(GTK_NOTEBOOK(app.notebook), page, label);
    gtk_widget_show_all(page);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app.notebook), n);
    gtk_widget_grab_focus(leaf_term(leaf));
}

// ---------------------------------------------------------------- actions

static void zoom_in()    { font_scale *= 1.1; if (GtkWidget *t = active_term()) vte_terminal_set_font_scale(VTE_TERMINAL(t), font_scale); }
static void zoom_out()   { font_scale /= 1.1; if (GtkWidget *t = active_term()) vte_terminal_set_font_scale(VTE_TERMINAL(t), font_scale); }
static void zoom_reset() { font_scale  = 1.0; if (GtkWidget *t = active_term()) vte_terminal_set_font_scale(VTE_TERMINAL(t), font_scale); }

static void do_copy()
{
    GtkWidget *leaf = focused_leaf();
    GtkWidget *t = leaf_term(leaf);
    if (!t)
        return;
    Sel *s = sel_for(leaf);
    if (!copy_sel_to(t, s, GDK_SELECTION_CLIPBOARD))
        vte_terminal_copy_clipboard_format(VTE_TERMINAL(t), VTE_FORMAT_TEXT);
}
static void do_paste()      { if (GtkWidget *t = active_term()) request_paste(t, GDK_SELECTION_CLIPBOARD); }
static void do_select_all() { if (GtkWidget *t = active_term()) vte_terminal_select_all(VTE_TERMINAL(t)); }
// Ctrl+Shift+N: close every OTHER terminal9 window (separate processes),
// keeping only the window this key was pressed in
static void close_other_windows()
{
    pid_t me = getpid();
    DIR *d = opendir("/proc");
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *n = de->d_name;
        if (n[0] < '0' || n[0] > '9')
            continue;
        pid_t pid = (pid_t)atoi(n);
        if (pid <= 1 || pid == me)
            continue;
        char path[64], name[64] = {0};
        snprintf(path, sizeof path, "/proc/%d/comm", pid);
        FILE *f = fopen(path, "re");
        if (!f)
            continue;
        gboolean ours = fgets(name, sizeof name, f) &&
                        strncmp(name, "terminal9", 9) == 0;
        fclose(f);
        if (ours)
            kill(pid, SIGTERM);
    }
    closedir(d);
}

// Ctrl+Shift+B: close every terminal9 window spawned from THIS window,
// directly or transitively. Descendants are identified by the TERM9_OWNER
// env var each window stamps on the shells it spawns; the var survives the
// daemonizing fork/setsid, so the chain works even though children get
// reparented to init.
static void close_child_windows()
{
    pid_t me = getpid();
    DIR *d = opendir("/proc");
    if (!d)
        return;

    // map: live terminal9 window pid -> owner window pid
    GHashTable *owner = g_hash_table_new(g_direct_hash, g_direct_equal);
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *n = de->d_name;
        if (n[0] < '0' || n[0] > '9')
            continue;
        pid_t pid = (pid_t)atoi(n);
        if (pid <= 1 || pid == me)
            continue;
        char path[64], name[64] = {0};
        snprintf(path, sizeof path, "/proc/%d/comm", pid);
        FILE *f = fopen(path, "re");
        if (!f)
            continue;
        gboolean ours = fgets(name, sizeof name, f) &&
                        strncmp(name, "terminal9", 9) == 0;
        fclose(f);
        if (!ours)
            continue;

        snprintf(path, sizeof path, "/proc/%d/environ", pid);
        gchar *env = nullptr;
        gsize len = 0;
        pid_t opid = 0;
        if (g_file_get_contents(path, &env, &len, nullptr)) {
            for (gsize i = 0; i < len; ) {
                const char *s = env + i;
                gsize slen = strnlen(s, len - i);
                if (slen > 12 && strncmp(s, "TERM9_OWNER=", 12) == 0)
                    opid = (pid_t)atoi(s + 12);
                i += slen + 1;
            }
            g_free(env);
        }
        g_hash_table_insert(owner, GINT_TO_POINTER(pid), GINT_TO_POINTER(opid));
    }
    closedir(d);

    // a window is our descendant if walking its owner chain reaches our pid
    GHashTableIter it;
    gpointer k;
    g_hash_table_iter_init(&it, owner);
    while (g_hash_table_iter_next(&it, &k, nullptr)) {
        long cur = GPOINTER_TO_INT(k);
        GHashTable *seen = g_hash_table_new(g_direct_hash, g_direct_equal);
        gboolean descendant = FALSE;
        while (cur > 1 && !g_hash_table_contains(seen, GINT_TO_POINTER(cur))) {
            g_hash_table_add(seen, GINT_TO_POINTER(cur));
            if (cur == (long)me) { descendant = TRUE; break; }
            cur = GPOINTER_TO_INT(g_hash_table_lookup(owner, GINT_TO_POINTER(cur)));
        }
        g_hash_table_destroy(seen);
        if (descendant)
            kill((pid_t)GPOINTER_TO_INT(k), SIGTERM);
    }
    g_hash_table_destroy(owner);
}
static void do_reset(gboolean clear) { if (GtkWidget *t = active_term()) vte_terminal_reset(VTE_TERMINAL(t), TRUE, clear); }

static void split_h() { split_leaf(GTK_ORIENTATION_HORIZONTAL); }
static void split_v() { split_leaf(GTK_ORIENTATION_VERTICAL); }

static void toggle_fullscreen()
{
    if (gdk_window_get_state(gtk_widget_get_window(app.window)) & GDK_WINDOW_STATE_FULLSCREEN)
        gtk_window_unfullscreen(GTK_WINDOW(app.window));
    else
        gtk_window_fullscreen(GTK_WINDOW(app.window));
}

static void toggle_rollup()
{
    static GdkWindowState state;
    static GWeakRef focus;
    static gulong handler;
    GtkWindow *window = GTK_WINDOW(app.window);
    GtkWidget *content = gtk_bin_get_child(GTK_BIN(window));
    if (handler) {
        g_signal_handler_disconnect(window, handler);
        handler = 0;
    }
    if (gtk_widget_get_visible(content)) {
        gint width, height;
        gtk_window_get_size(window, &width, &height);
        state = gdk_window_get_state(gtk_widget_get_window(app.window));
        g_weak_ref_init(&focus, gtk_window_get_focus(window));
        if (state & GDK_WINDOW_STATE_FULLSCREEN) gtk_window_unfullscreen(window);
        if (state & GDK_WINDOW_STATE_MAXIMIZED) gtk_window_unmaximize(window);
        gtk_widget_hide(content);
        if (state & (GDK_WINDOW_STATE_FULLSCREEN | GDK_WINDOW_STATE_MAXIMIZED)) {
            // Let GTK restore normal decorations before shrinking the content.
            handler = g_signal_connect(window, "window-state-event", G_CALLBACK(+[](
                GtkWidget *w, GdkEventWindowState *event, gpointer data) -> gboolean {
                if (!(event->new_window_state & (GDK_WINDOW_STATE_FULLSCREEN | GDK_WINDOW_STATE_MAXIMIZED))) {
                    g_signal_handler_disconnect(w, handler);
                    handler = 0;
                    if (!gtk_widget_get_visible(gtk_bin_get_child(GTK_BIN(w))))
                        gtk_window_resize(GTK_WINDOW(w), GPOINTER_TO_INT(data), 1);
                }
                return FALSE;
            }), GINT_TO_POINTER(width));
        } else {
            gtk_window_resize(window, width, 1);
        }
    } else {
        gtk_widget_show(content);
        gtk_window_resize(window, normal_width, normal_height);
        if (state & (GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN)) {
            // Let the WM acknowledge the restored normal size before it saves
            // that geometry for the next unmaximize or unfullscreen.
            handler = g_signal_connect(window, "configure-event", G_CALLBACK(+[](
                GtkWidget *w, GdkEventConfigure *, gpointer) -> gboolean {
                g_signal_handler_disconnect(w, handler);
                handler = 0;
                if (state & GDK_WINDOW_STATE_MAXIMIZED) gtk_window_maximize(GTK_WINDOW(w));
                if (state & GDK_WINDOW_STATE_FULLSCREEN) gtk_window_fullscreen(GTK_WINDOW(w));
                return FALSE;
            }), nullptr);
        }
        auto *widget = GTK_WIDGET(g_weak_ref_get(&focus));
        if (widget) {
            gtk_widget_grab_focus(widget);
            g_object_unref(widget);
        }
        g_weak_ref_clear(&focus);
    }
}

static void new_window()
{
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", nullptr);
    if (exe)
        g_spawn_command_line_async(exe, nullptr);
}

static void about_dialog()
{
    gtk_show_about_dialog(GTK_WINDOW(app.window),
                          "program-name", "terminal9",
                          "version", "2.2",
                          "comments", "A VTE-based terminal emulator",
                          nullptr);
}

// Help -> Shortcuts: window listing every key binding
static void shortcuts_dialog()
{
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "Keyboard Shortcuts", GTK_WINDOW(app.window),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Close", GTK_RESPONSE_CLOSE, nullptr);

    static const char *rows[][2] = {
        {"Ctrl+Shift+T",     "New tab"},
        {"Ctrl+Alt+N",       "New window"},
        {"Ctrl+Shift+W",     "Close pane / tab"},
        {"Ctrl+Shift+Q",     "Quit window"},
        {"Ctrl+Shift+O",     "Split horizontally (side by side)"},
        {"Ctrl+Shift+E",     "Split vertically (top / bottom)"},
        {"Alt+Arrow",        "Move focus between panes"},
        {"Ctrl+Shift+C",     "Copy selection"},
        {"Ctrl+Shift+V",     "Paste"},
        {"Ctrl+Shift+B",     "Close windows spawned from this window"},
        {"Ctrl+Shift+N",     "Close all other windows"},
        {"Shift+Arrow",      "Select text (arrows wrap across lines)"},
        {"Right Arrow",     "Accept one suggested history character in Bash"},
        {"Ctrl+plus",        "Zoom in"},
        {"Ctrl+minus",       "Zoom out"},
        {"Ctrl+0",           "Reset zoom"},
        {"Ctrl+Shift+P",     "Preferences"},
        {"F11",              "Fullscreen"},
        {"F12",              "Roll up to titlebar / restore"},
        {"exit",             "Close pane / tab / window"},
    };

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 24);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 16);
    for (int i = 0; i < (int)G_N_ELEMENTS(rows); i++) {
        GtkWidget *k = gtk_label_new(nullptr);
        gtk_label_set_markup(GTK_LABEL(k), nullptr);
        gchar *mk = g_markup_printf_escaped("<b><tt>%s</tt></b>", rows[i][0]);
        gtk_label_set_markup(GTK_LABEL(k), mk);
        g_free(mk);
        gtk_widget_set_halign(k, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), k, 0, i, 1, 1);

        GtkWidget *d = gtk_label_new(rows[i][1]);
        gtk_widget_set_halign(d, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), d, 1, i, 1, 1);
    }

    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_box_pack_start(GTK_BOX(area), grid, TRUE, TRUE, 0);
    gtk_widget_show_all(dlg);
    g_signal_connect(dlg, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
}

// ---------------------------------------------------------------- menus

static GtkWidget *menu_item(const char *label, GCallback cb)
{
    GtkWidget *i = gtk_menu_item_new_with_mnemonic(label);
    g_signal_connect_swapped(i, "activate", cb, nullptr);
    return i;
}

static GtkWidget *submenu(GtkWidget *bar, const char *label)
{
    GtkWidget *top = gtk_menu_item_new_with_mnemonic(label);
    GtkWidget *menu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(top), menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(bar), top);
    return menu;
}

static GtkWidget *build_menubar()
{
    GtkWidget *bar = gtk_menu_bar_new();
    GtkWidget *m;

    m = submenu(bar, "_File");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_New Tab",     G_CALLBACK(new_tab)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("New _Window",  G_CALLBACK(new_window)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Split _Horizontally", G_CALLBACK(split_h)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Split _Vertically",   G_CALLBACK(split_v)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Close Pane",  G_CALLBACK(close_current_pane)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Quit",        G_CALLBACK(gtk_main_quit)));

    m = submenu(bar, "_Edit");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Copy",       G_CALLBACK(do_copy)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Paste",      G_CALLBACK(do_paste)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Select _All", G_CALLBACK(do_select_all)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Pre_ferences", G_CALLBACK(show_prefs)));

    m = submenu(bar, "_View");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Zoom _In",        G_CALLBACK(zoom_in)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Zoom _Out",       G_CALLBACK(zoom_out)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Normal Size",    G_CALLBACK(zoom_reset)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Fullscreen",     G_CALLBACK(toggle_fullscreen)));

    m = submenu(bar, "_Terminal");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Reset",          G_CALLBACK(+[] { do_reset(FALSE); })));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Reset and _Clear", G_CALLBACK(+[] { do_reset(TRUE); })));

    m = submenu(bar, "_Help");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Shortcuts", G_CALLBACK(shortcuts_dialog)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_About", G_CALLBACK(about_dialog)));

    return bar;
}

// ---------------------------------------------------------------- context menu

static gboolean on_button_press(GtkWidget * /*w*/, GdkEventButton *ev, gpointer /*d*/)
{
    if (ev->type != GDK_BUTTON_PRESS || ev->button != GDK_BUTTON_SECONDARY)
        return FALSE;
    if (!active_term())
        return FALSE;

    GtkWidget *menu = gtk_menu_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Copy",              G_CALLBACK(do_copy)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Paste",             G_CALLBACK(do_paste)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Toggle Private Output", G_CALLBACK(+[](){
        if (auto *leaf=focused_leaf()) pane_action(leaf,g_object_get_data(G_OBJECT(leaf),"private")?'p':'P');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Clear Screen and Scrollback", G_CALLBACK(+[](){
        if (auto *leaf=focused_leaf()) pane_action(leaf,'C');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Split Horizontally", G_CALLBACK(split_h)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Split Vertically",   G_CALLBACK(split_v)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("New Tab",   G_CALLBACK(new_tab)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Quit",      G_CALLBACK(gtk_main_quit)));

    gtk_widget_show_all(menu);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), reinterpret_cast<GdkEvent *>(ev));
    return TRUE;
}

// ---------------------------------------------------------------- keys

static gboolean on_key_press(GtkWidget * /*w*/, GdkEventKey *ev, gpointer /*d*/)
{
    GdkModifierType mods = static_cast<GdkModifierType>(
        ev->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK));

    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
        switch (ev->keyval) {
        case GDK_KEY_T: new_tab();           return TRUE;
        case GDK_KEY_W: close_current_pane(); return TRUE;
        case GDK_KEY_Q: gtk_main_quit();     return TRUE;
        case GDK_KEY_C: do_copy();           return TRUE;
        case GDK_KEY_V: do_paste();          return TRUE;
        case GDK_KEY_B: close_child_windows(); return TRUE; // close spawned windows
        case GDK_KEY_N: close_other_windows(); return TRUE;
        case GDK_KEY_O: split_h();           return TRUE;
        case GDK_KEY_E: split_v();           return TRUE;
        case GDK_KEY_P: show_prefs();        return TRUE;
        }
    }
    if (mods == (GDK_CONTROL_MASK | GDK_MOD1_MASK)) {
        switch (ev->keyval) {
        case GDK_KEY_N: new_window();          return TRUE; // Ctrl+Alt+N new window
        }
    }
    if (mods == GDK_CONTROL_MASK) {
        switch (ev->keyval) {
        case GDK_KEY_plus: case GDK_KEY_equal: zoom_in();    return TRUE;
        case GDK_KEY_minus:                    zoom_out();   return TRUE;
        case GDK_KEY_0:                        zoom_reset(); return TRUE;
        }
    }
    if (mods == GDK_MOD1_MASK) {           // Alt+Arrow: move focus between panes
        switch (ev->keyval) {
        case GDK_KEY_Right: case GDK_KEY_Down: focus_pane(+1); return TRUE;
        case GDK_KEY_Left:  case GDK_KEY_Up:   focus_pane(-1); return TRUE;
        }
    }
    // (Shift+Arrow selection is handled per-terminal in on_term_key_press,
    //  before VTE can consume the keys)

    if (mods == 0 && ev->keyval == GDK_KEY_F12) {
        toggle_rollup();
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_F11) {
        toggle_fullscreen();
        return TRUE;
    }
    return FALSE;
}

// ---------------------------------------------------------------- main

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--history-session"))
        return history_store::session();
    // detach into the background: running `terminal9` opens a window and
    // immediately returns the caller's prompt. The detached child lives in
    // its own session, so the controlling terminal's signals (SIGHUP when
    // the window closes, SIGINT from Ctrl+C) can never reach it.
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid > 0) _exit(0);
    setsid();

    signal(SIGHUP, SIG_IGN);
    snprintf(g_self_id, sizeof g_self_id, "%ld", (long)getpid());

    gtk_init(&argc, &argv);
    load_appearance();
    register_editor_property();

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "terminal9");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 900, 550);
    g_signal_connect(app.window, "size-allocate", G_CALLBACK(+[](GtkWidget *w, GtkAllocation *, gpointer) {
        if (!gtk_widget_get_realized(w)) return;
        auto state = gdk_window_get_state(gtk_widget_get_window(w));
        if (!(state & (GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN))
            && gtk_widget_get_visible(gtk_bin_get_child(GTK_BIN(w))))
            gtk_window_get_size(GTK_WINDOW(w), &normal_width, &normal_height);
    }), nullptr);
    g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);
    g_signal_connect(app.window, "key-press-event", G_CALLBACK(on_key_press), nullptr);
    g_signal_connect(app.window, "button-press-event", G_CALLBACK(on_button_press), nullptr);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app.window), vbox);

    gtk_box_pack_start(GTK_BOX(vbox), build_menubar(), FALSE, FALSE, 0);

    app.notebook = gtk_notebook_new();
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(app.notebook), TRUE);
    gtk_notebook_set_show_border(GTK_NOTEBOOK(app.notebook), FALSE);
    gtk_box_pack_start(GTK_BOX(vbox), app.notebook, TRUE, TRUE, 0);

    // client-side title bar so we can style it (the WM bar follows the theme)
    GtkWidget *hb = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(hb), "terminal9");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(hb), TRUE);
    gtk_widget_set_name(hb, "t9title");
    gtk_window_set_titlebar(GTK_WINDOW(app.window), hb);

    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css,
        ".panehdr { min-height: 0; padding: 0; background: #2e3a4a; color: #ffffff; "
        "           border-bottom: 1px solid #232b38; }\n"
        ".panehdr label { padding: 0 2px; color: #ffffff; }\n"
        ".panehdr button { min-height: 0; min-width: 0; padding: 0 4px; margin: 0; "
        "                  color: #ffffff; background: transparent; }\n"
        ".panehdr button:hover { background: rgba(255,255,255,0.12); }\n"
        "headerbar#t9title { background: #2e3a4a; color: #ffffff; }\n"
        "headerbar#t9title button { color: #ffffff; background: transparent; }\n"
        "headerbar#t9title button:hover { background: rgba(255,255,255,0.12); }\n"
        "decoration { border: 2px solid #2e3a4a; }\n",
        -1, nullptr);
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    new_tab();
    gtk_notebook_set_show_tabs(GTK_NOTEBOOK(app.notebook), FALSE);
    auto update_tabs = +[](GtkNotebook *nb, GtkWidget*, guint, gpointer) {
        gtk_notebook_set_show_tabs(nb, gtk_notebook_get_n_pages(nb) > 1);
    };
    g_signal_connect(app.notebook, "page-added", G_CALLBACK(update_tabs), nullptr);
    g_signal_connect(app.notebook, "page-removed", G_CALLBACK(update_tabs), nullptr);

    gtk_widget_show_all(app.window);
    gtk_main();
    return 0;
}
