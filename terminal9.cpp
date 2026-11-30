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
//        F11 fullscreen

#include <gtk/gtk.h>
#include <vte/vte.h>
#include <signal.h>
#include <dirent.h>
#include <unistd.h>
#include <stdio.h>

static const char *FONT_NAME = "Monospace 10";
static const gint SCROLLBACK_LINES = 10000;

struct App {
    GtkWidget *window;
    GtkWidget *notebook;
};

static App app;
static double font_scale = 1.0;

// appearance (shared by every pane)
static GdkRGBA g_fg = {1, 1, 1, 1};
static GdkRGBA g_bg = {0, 0, 0, 1};
static char   *g_bgimg = nullptr;   // path to background picture, or nullptr
static char    g_self_id[32] = "";  // this window's pid, stamped on spawned shells

// keyboard-selection state stored per terminal leaf via g_object data.
// Coords are BUFFER coords (same space as vte_terminal_get_cursor_position
// and vte_terminal_get_text_range_format): row 0 = first scrollback line.
// This VTE has no programmatic selection API, so we own the whole layer:
// track bounds ourselves, paint the highlight ourselves, copy via get_text.
struct Sel {
    long lo_col, lo_row;           // anchor end
    long hi_col, hi_row;           // moving end
    long anchor_col, anchor_row;   // collapse point after a plain arrow
    gboolean anchor_valid;
    gboolean active;               // highlight currently shown
    gboolean extend;               // a Shift+Arrow session is in progress
    int mode;                      // 0=chars 1=extending up 2=extending down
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

// content bounds of a buffer row: *start = first content column (past any
// shell prompt), *end = last real character column. Prompts are detected by
// a trailing "$ ", "# ", "% " or "> " marker so they are never treated as
// selectable text. NB: end_col is EXCLUSIVE in same-row ranges, so we
// extract to `cols` to actually see the last cell.
static void line_bounds(VteTerminal *vte, long row, long cols,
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

// endpoints in reading order (selection can grow in either direction)
static void sel_order(Sel *s, long *sc, long *sr, long *ec, long *er)
{
    if (s->lo_row < s->hi_row ||
        (s->lo_row == s->hi_row && s->lo_col <= s->hi_col)) {
        *sc = s->lo_col; *sr = s->lo_row;
        *ec = s->hi_col; *er = s->hi_row;
    } else {
        *sc = s->hi_col; *sr = s->hi_row;
        *ec = s->lo_col; *er = s->lo_row;
    }
}

// draw the highlight ourselves after VTE paints (connect_after "draw")
static gboolean draw_sel_highlight(GtkWidget *term, cairo_t *cr, gpointer leaf_p)
{
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    if (!s->active)
        return FALSE;
    VteTerminal *vte = VTE_TERMINAL(term);
    double cw = vte_terminal_get_char_width(vte);
    double ch = vte_terminal_get_char_height(vte);
    if (cw < 1 || ch < 1)
        return FALSE;
    long off = (long)gtk_adjustment_get_value(
        gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte)));
    long rows = vte_terminal_get_row_count(vte);
    long cols = vte_terminal_get_column_count(vte);
    long sc, sr, ec, er;
    sel_order(s, &sc, &sr, &ec, &er);
    if (sc == ec && sr == er)
        return FALSE;                          // collapsed point - nothing to show
    long r1 = sr - off, r2 = er - off;         // buffer rows -> screen rows

    cairo_set_source_rgba(cr, 0.35, 0.6, 1.0, 0.35);
    for (long r = r1 > 0 ? r1 : 0; r <= r2 && r <= rows - 1; r++) {
        long ls, le;
        line_bounds(vte, r + off, cols, &ls, &le);
        double x0 = (r == r1) ? (sc > ls ? sc : ls) * cw : ls * cw;
        double x1 = (r == r2) ? (ec + 1) * cw : (le + 1) * cw;
        if (x1 <= x0)
            continue;                    // nothing real on this row
        cairo_rectangle(cr, x0, r * ch, x1 - x0, ch);
    }
    cairo_fill(cr);
    return FALSE;
}

// put the selected text on a clipboard target (CLIPBOARD or PRIMARY).
// Extracted per row so prompt prefixes and blank remainders are skipped;
// rows joined with newlines except across soft-wrapped (full-width) rows.
static void copy_sel_to(GtkWidget *term, Sel *s, GdkAtom which)
{
    VteTerminal *vte = VTE_TERMINAL(term);
    long cols = vte_terminal_get_column_count(vte);
    long sc, sr, ec, er;
    sel_order(s, &sc, &sr, &ec, &er);
    if (sc == ec && sr == er)
        return;                         // collapsed point - nothing selected
    GString *out = g_string_new(NULL);
    for (long r = sr; r <= er; r++) {
        long ls, le;
        line_bounds(vte, r, cols, &ls, &le);
        long a = (r == sr) ? sc : ls;
        if (a < ls) a = ls;             // never include a prompt
        long b = (r == er) ? (ec < le ? ec : le) : le;   // never copy blank tail
        if (b >= a) {
            long bnd = b + 1;
            if (bnd > cols) bnd = cols;   // same-row end_col is exclusive
            gsize n = 0;
            gchar *t = vte_terminal_get_text_range_format(
                vte, VTE_FORMAT_TEXT, r, a, r, bnd, &n);
            if (t) {
                g_string_append_len(out, t, (gssize)n);
                g_free(t);
            }
        }
        if (r < er && le < cols - 1)
            g_string_append_c(out, '\n');   // no break across soft-wraps
    }
    if (out->len)
        gtk_clipboard_set_text(gtk_clipboard_get(which), out->str,
                               (gint)out->len);
    g_string_free(out, TRUE);
}

// primary click: clear our highlight, and if the click lands on a real
// character of the cursor's row, move the shell cursor there by feeding
// readline arrow keys; blank cells, the prompt and other rows do nothing
static gboolean on_term_click(GtkWidget *t, GdkEventButton *ev, gpointer leaf_p)
{
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    s->anchor_valid = FALSE;
    if (s->active) {
        s->active = FALSE;
        s->extend = FALSE;
        gtk_widget_queue_draw(t);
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
    long col = (long)(ev->x / cw);
    long row = off + (long)(ev->y / ch);
    long ls, le;
    line_bounds(v, row, vte_terminal_get_column_count(v), &ls, &le);
    if (col < ls || col > le)
        return FALSE;                       // blank space or prompt
    glong ccol = 0, crow = 0;
    vte_terminal_get_cursor_position(v, &ccol, &crow);
    long buf = (crow >= off) ? crow : crow + off;
    if (buf != row)
        return FALSE;                       // cursor lives on a different row
    long d = col - ccol;
    const char *seq = d > 0 ? "\e[C" : "\e[D";
    for (long i = 0; i < (d > 0 ? d : -d); i++)
        vte_terminal_feed_child(v, seq, 3);
    return FALSE;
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

    if (mods == GDK_SHIFT_MASK) {
        gboolean arrow = FALSE;
        switch (ev->keyval) {
        case GDK_KEY_Left:  case GDK_KEY_Right:
        case GDK_KEY_Up:    case GDK_KEY_Down:
            arrow = TRUE;
            break;
        default:
            break;
        }
        if (!arrow)
            return FALSE;              // Shift+<other> -> normal handling

        glong cols = vte_terminal_get_column_count(vte);
        glong rows = vte_terminal_get_row_count(vte);
        if (cols < 1 || rows < 1)
            return FALSE;
        long off = (long)gtk_adjustment_get_value(
            gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte)));

        if (!s->extend) {
            if (s->anchor_valid) {
                // resume from where a plain arrow collapsed the selection
                s->lo_col = s->hi_col = s->anchor_col;
                s->lo_row = s->hi_row = s->anchor_row;
                s->anchor_valid = FALSE;
            } else {
                // new session: re-anchor at the CURRENT cursor position
                glong ccol = 0, crow = 0;
                vte_terminal_get_cursor_position(vte, &ccol, &crow);
                long buf = (crow >= off) ? crow : crow + off;   // -> buffer row
                if (ccol < 0) ccol = 0;
                if (ccol >= cols) ccol = cols - 1;
                if (buf < off) buf = off;
                if (buf >= off + rows) buf = off + rows - 1;
                s->lo_col = s->hi_col = ccol;
                s->lo_row = s->hi_row = buf;
            }
            s->active = TRUE;
            s->extend = TRUE;
            s->mode = 0;
        }

        switch (ev->keyval) {
        case GDK_KEY_Left: {
            long ls, le;
            line_bounds(vte, s->hi_row, cols, &ls, &le);
            if (s->hi_col > ls) {
                s->hi_col--;                   // stop at content start, never the prompt
            } else if (s->hi_row > 0) {
                // wrap to the last real char of the previous content row
                long r = s->hi_row - 1, s2 = 0, e2 = -1;
                for (; r >= 0; r--) {
                    line_bounds(vte, r, cols, &s2, &e2);
                    if (e2 >= s2 && e2 > 0) break;   // row with real content
                }
                if (r >= 0) { s->hi_row = r; s->hi_col = e2; }
            }
            s->mode = 0;
            break;
        }
        case GDK_KEY_Right: {
            long ls, le;
            line_bounds(vte, s->hi_row, cols, &ls, &le);
            if (s->hi_col < ls) {
                s->hi_col = ls;                    // inside prompt -> jump to content
                if (s->lo_row == s->hi_row && s->lo_col < ls)
                    s->lo_col = ls;                // pull the anchor out of the prompt
            } else if (s->hi_col < cols - 1) {
                s->hi_col++;                       // march right one cell per press
            } else if (s->hi_row < off + rows - 1) {
                // at the screen edge -> wrap to the next row
                s->hi_row++;
                long s2, e2;
                line_bounds(vte, s->hi_row, cols, &s2, &e2);
                s->hi_col = (e2 >= s2 && e2 > 0) ? s2 : 0;
            }
            s->mode = 0;
            break;
        }
        case GDK_KEY_Up:
            if (s->mode != 1) {
                long ls, le;
                line_bounds(vte, s->hi_row, cols, &ls, &le);
                s->hi_col = ls < s->lo_col ? ls : s->lo_col;  // left, not into the prompt
                s->mode = 1;
            } else if (s->lo_row > 0) {
                s->lo_row--;                   // then one whole line up per press
                long ls, le;
                line_bounds(vte, s->lo_row, cols, &ls, &le);
                s->lo_col = ls;
                line_bounds(vte, s->hi_row, cols, &ls, &le);
                s->hi_col = le;
            }
            break;
        case GDK_KEY_Down:
            if (s->mode != 2) {
                long ls, le;
                line_bounds(vte, s->hi_row, cols, &ls, &le);
                s->hi_col = le > s->lo_col ? le : s->lo_col;  // right, not back into the prompt
                s->mode = 2;
            } else if (s->hi_row < off + rows - 1) {
                s->hi_row++;                   // then one whole line down per press
                long ls, le;
                line_bounds(vte, s->hi_row, cols, &ls, &le);
                s->hi_col = le;
                line_bounds(vte, s->lo_row, cols, &ls, &le);
                if (s->lo_col < ls) s->lo_col = ls;  // clamp out of the prompt only
            }
            break;
        }

        gtk_widget_queue_draw(term);
        copy_sel_to(term, s, GDK_SELECTION_PRIMARY);   // like a real selection
        return TRUE;
    }

    // Escape clears our highlight; everything else passes through
    if (ev->keyval == GDK_KEY_Escape && s->active) {
        s->active = FALSE;
        s->extend = FALSE;
        gtk_widget_queue_draw(term);
        return TRUE;
    }
    // a plain arrow collapses the selection to its near/far edge (the next
    // Shift+Arrow resumes from there) - VTE still gets the key so the shell
    // cursor moves too
    switch (ev->keyval) {
    case GDK_KEY_Left:  case GDK_KEY_Right:
    case GDK_KEY_Up:    case GDK_KEY_Down:
        if (s->active) {
            long sc, sr, ec, er;
            sel_order(s, &sc, &sr, &ec, &er);
            if (ev->keyval == GDK_KEY_Left || ev->keyval == GDK_KEY_Up) {
                s->anchor_col = sc; s->anchor_row = sr;
            } else {
                s->anchor_col = ec; s->anchor_row = er;
            }
            s->anchor_valid = TRUE;
            s->active = FALSE;
            s->extend = FALSE;
            gtk_widget_queue_draw(term);
        } else {
            // no selection to collapse - the cursor moved on, so any
            // stored collapse point is stale now
            s->anchor_valid = FALSE;
        }
        break;
    default:
        // any other real key ends the session and drops the collapse anchor
        if (!is_modifier_key(ev->keyval)) {
            s->extend = FALSE;
            s->anchor_valid = FALSE;
        }
        break;
    }
    return FALSE;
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

static void on_window_title(VteTerminal *term, GtkWidget *leaf)
{
    const gchar *t = vte_terminal_get_window_title(term);
    GtkWidget *page = gtk_widget_get_ancestor(leaf, GTK_TYPE_BOX);
    if (!page)
        return;
    GtkWidget *label = GTK_WIDGET(g_object_get_data(G_OBJECT(page), "tab-label"));
    if (label)
        gtk_label_set_text(GTK_LABEL(label), t && *t ? t : "terminal9");
    GtkWidget *pt = GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "pane-title"));
    if (pt)
        gtk_label_set_text(GTK_LABEL(pt), t && *t ? t : "");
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

static GtkWidget *spawn_term()
{
    GtkWidget *term = vte_terminal_new();
    VteTerminal *vte = VTE_TERMINAL(term);

    vte_terminal_set_scrollback_lines(vte, SCROLLBACK_LINES);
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
    char rc_option[] = "--rcfile";
    char *argv[] = {shell_arg, startup ? rc_option : nullptr, startup, nullptr};

    // Stamp the shell so Terminal9 can identify windows spawned from this pane.
    char **envv = g_get_environ();
    envv = g_environ_setenv(envv, "TERM9_OWNER", g_self_id, TRUE);
    vte_terminal_spawn_async(
        vte, VTE_PTY_DEFAULT, g_get_home_dir(),
        argv, envv,
        G_SPAWN_DEFAULT,
        reset_child_signals, nullptr, nullptr,
        -1, nullptr, nullptr, nullptr);
    g_strfreev(envv);

    return term;
}

// ---------------------------------------------------------------- panes

// a leaf = [header: pane title + close X] over [vte + scrollbar], tagged with "term"
static GtkWidget *make_leaf()
{
    GtkWidget *term = spawn_term();
    GtkWidget *leaf = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    // slim pane header with close button on the right
    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(hdr), "panehdr");
    GtkWidget *title = gtk_label_new("");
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
    g_object_set_data(G_OBJECT(leaf), "pane-title", title);
    g_signal_connect_after(term, "draw", G_CALLBACK(draw_sel_highlight), leaf);
    g_signal_connect(term, "button-press-event",
                     G_CALLBACK(on_term_click), leaf);
    g_signal_connect_swapped(gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term)),
                             "value-changed", G_CALLBACK(gtk_widget_queue_draw), term);
    g_signal_connect(term, "key-press-event", G_CALLBACK(on_term_key_press), leaf);
    // weak-ref the leaf for child-exited: it auto-NULLs when the leaf is
    // destroyed, so a late signal can't reach dead memory. (never freed -
    // freeing it here would itself be a use-after-free for late signals)
    GtkWidget **leaf_wp = g_new0(GtkWidget *, 1);
    *leaf_wp = leaf;
    g_object_add_weak_pointer(G_OBJECT(leaf), (gpointer *)leaf_wp);
    g_signal_connect(term, "child-exited", G_CALLBACK(on_child_exited), leaf_wp);
    g_signal_connect(term, "window-title-changed", G_CALLBACK(on_window_title), leaf);
    g_signal_connect_swapped(x, "clicked", G_CALLBACK(close_leaf), leaf);
    apply_appearance_to(leaf);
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

    enum { RESP_NO_PIC = 1 };
    g_signal_connect(picbtn, "clicked",
                     G_CALLBACK(+[](GtkButton *, gpointer pname_w) {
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
                             G_CALLBACK(+[](GtkDialog *dlg, gint resp, gpointer pw) {
                                 if (resp == GTK_RESPONSE_ACCEPT) {
                                     g_free(g_bgimg);
                                     g_bgimg = gtk_file_chooser_get_filename(
                                         GTK_FILE_CHOOSER(dlg));
                                 } else if (resp == RESP_NO_PIC) {
                                     g_free(g_bgimg);
                                     g_bgimg = nullptr;
                                 } else {
                                     gtk_widget_destroy(GTK_WIDGET(dlg));
                                     return;
                                 }
                                 g_autofree gchar *base =
                                     g_bgimg ? g_path_get_basename(g_bgimg) : nullptr;
                                 gtk_label_set_text(GTK_LABEL(pw),
                                                    base ? base : "None");
                                 apply_appearance_all();
                                 gtk_widget_destroy(GTK_WIDGET(dlg));
                             }), pname_w);
                         gtk_widget_show_all(d);
                     }), pname);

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
    g_object_set_data(G_OBJECT(page), "tab-label", label);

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
    if (s->active)
        copy_sel_to(t, s, GDK_SELECTION_CLIPBOARD);
    else
        vte_terminal_copy_clipboard_format(VTE_TERMINAL(t), VTE_FORMAT_TEXT);
}
static void do_paste()      { if (GtkWidget *t = active_term()) vte_terminal_paste_clipboard(VTE_TERMINAL(t)); }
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
    static bool fullscreen = false;
    fullscreen = !fullscreen;
    if (fullscreen) gtk_window_fullscreen(GTK_WINDOW(app.window));
    else            gtk_window_unfullscreen(GTK_WINDOW(app.window));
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
                          "version", "2.0",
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

    if (ev->keyval == GDK_KEY_F11) {
        toggle_fullscreen();
        return TRUE;
    }
    return FALSE;
}

// ---------------------------------------------------------------- main

int main(int argc, char **argv)
{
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

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "terminal9");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 900, 550);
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
