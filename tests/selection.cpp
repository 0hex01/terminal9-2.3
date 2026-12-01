#define main terminal9_application_main
#include "../terminal9.cpp"
#undef main

#include <cstring>

struct Fixture {
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *leaf = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *term = vte_terminal_new();
    VteTerminal *vte = VTE_TERMINAL(term);

    Fixture()
    {
        gtk_container_add(GTK_CONTAINER(window), leaf);
        gtk_box_pack_start(GTK_BOX(leaf), term, TRUE, TRUE, 0);
        vte_terminal_set_size(vte, 20, 8);
        gtk_widget_show_all(window);
        pump();
    }

    ~Fixture()
    {
        gtk_widget_destroy(window);
        pump();
    }

    static void pump()
    {
        gint64 until = g_get_monotonic_time() + 80000;
        do {
            while (gtk_events_pending())
                gtk_main_iteration();
            g_usleep(1000);
        } while (g_get_monotonic_time() < until);
    }

    void feed(const char *text)
    {
        vte_terminal_feed(vte, text, -1);
        pump();
    }

    void key(guint key, guint state = GDK_SHIFT_MASK)
    {
        GdkEventKey event{};
        event.keyval = key;
        event.state = state;
        on_term_key_press(term, &event, leaf);
        pump();
    }

    void click(long col, long row, guint button = 1)
    {
        GtkBorder padding = terminal_padding(term);
        GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term));
        GdkEventButton event{};
        event.type = GDK_BUTTON_PRESS;
        event.button = button;
        event.x = padding.left + (col + 0.2) * vte_terminal_get_char_width(vte);
        event.y = padding.top + (row - gtk_adjustment_get_value(scroll) + 0.2) *
            vte_terminal_get_char_height(vte);
        on_term_click(term, &event, leaf);
        event.type = GDK_BUTTON_RELEASE;
        on_term_release(term, &event, leaf);
    }

    void selected(const char *expected)
    {
        Sel *s = sel_for(leaf);
        if (!*expected) {
            g_assert_false(s->has_range());
            return;
        }
        g_assert_true(copy_sel_to(term, s, GDK_SELECTION_CLIPBOARD));
        g_autofree gchar *actual = gtk_clipboard_wait_for_text(
            gtk_widget_get_clipboard(term, GDK_SELECTION_CLIPBOARD));
        g_assert_cmpstr(actual, ==, expected);
    }
};

static void private_output()
{
    Fixture f;
    g_object_set_data(G_OBJECT(f.leaf),"term",f.term);
    GtkWidget *label=gtk_label_new("terminal9");
    gtk_box_pack_start(GTK_BOX(f.leaf),label,FALSE,FALSE,0);
    g_object_set_data(G_OBJECT(f.leaf),"title-label",label);
    g_assert_cmpstr(pane_action(f.leaf,'P'),==,"Private output: on");
    g_assert_nonnull(strstr(gtk_label_get_text(GTK_LABEL(label)),"private"));
    auto *adj=gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(f.term));
    std::string lines;
    for(int i=0;i<200;i++) lines+="private-test\r\n";
    f.feed(lines.c_str());
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj),<=,
                      gtk_adjustment_get_page_size(adj)+1);
    pane_action(f.leaf,'p');
    f.feed(lines.c_str());
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj),>,
                      gtk_adjustment_get_page_size(adj)+50);
    pane_action(f.leaf,'C'); Fixture::pump();
    g_autofree char *visible=vte_terminal_get_text(f.vte,nullptr,nullptr,nullptr);
    g_assert_null(strstr(visible,"private-test"));
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj),<=,
                      gtk_adjustment_get_page_size(adj)+1);
}

static void horizontal()
{
    Fixture f;
    f.feed("abcdef");
    f.key(GDK_KEY_Left);
    f.key(GDK_KEY_Left);
    f.key(GDK_KEY_Left);
    f.selected("def");
    f.key(GDK_KEY_Right);
    f.selected("ef");
    f.key(GDK_KEY_Right);
    f.key(GDK_KEY_Right);
    f.selected("");
    f.key(GDK_KEY_Left);
    f.selected("f");
    f.key(GDK_KEY_Escape, 0);
    f.selected("");
}

static void clicked_output()
{
    Fixture f;
    f.feed("abcdef\r\nshell$ ");
    f.click(2, 0);
    f.key(GDK_KEY_Right);
    f.selected("c");
    f.key(GDK_KEY_Right);
    f.selected("cd");
    f.key(GDK_KEY_Left);
    f.selected("c");
    f.key(GDK_KEY_x, 0);
    f.key(GDK_KEY_Left);
    f.selected(" ");
}

static void context_copy()
{
    Fixture f;
    f.feed("abcdef");
    f.key(GDK_KEY_Left);
    f.click(2, 0, GDK_BUTTON_SECONDARY);
    f.selected("f");
}

static void vertical_and_breaks()
{
    Fixture f;
    f.feed("abcdef\r\nxy\r\n123456\r\n\x1b[1;6H");
    f.key(GDK_KEY_Down);
    f.selected("f\nxy");
    f.key(GDK_KEY_Down);
    f.selected("f\nxy\n12345");
    f.key(GDK_KEY_Up);
    f.selected("f\nxy");
    f.key(GDK_KEY_Up);
    f.selected("");
}

static void unicode_and_wrap()
{
    Fixture f;
    f.feed("a界e\u0301");
    f.key(GDK_KEY_Left);
    f.selected("e\u0301");
    f.key(GDK_KEY_Left);
    f.selected("界e\u0301");
    f.key(GDK_KEY_Right);
    f.selected("e\u0301");
    f.key(GDK_KEY_Escape, 0);
    f.feed("\r\n");
    long cols = vte_terminal_get_column_count(f.vte);
    g_autofree gchar *line = g_strnfill(cols + 2, 'x');
    f.feed(line);
    for (long i = 0; i < 4; ++i)
        f.key(GDK_KEY_Left);
    f.selected("xxxx");
    for (long i = 0; i < 4; ++i)
        f.key(GDK_KEY_Right);
    f.selected("");
}

static void scrollback()
{
    Fixture f;
    vte_terminal_set_scrollback_lines(f.vte, 100);
    for (int i = 0; i < 20; ++i)
        f.feed("abcdefgh\r\n");
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(f.term));
    gtk_adjustment_set_value(scroll, gtk_adjustment_get_lower(scroll));
    f.pump();
    long top = static_cast<long>(gtk_adjustment_get_value(scroll));
    f.click(2, top);
    f.key(GDK_KEY_Right);
    f.selected("c");
}

static void drop_paths()
{
    gchar *uris[] = {
        const_cast<gchar *>("file:///tmp/a%20b.txt"),
        const_cast<gchar *>("file:///tmp/it%27s%24%28echo%20bad%29.txt"),
        const_cast<gchar *>("file://localhost/tmp/%E7%95%8C"),
        const_cast<gchar *>("https://example.com/no"),
        const_cast<gchar *>("file://remote.invalid/tmp/no"),
        const_cast<gchar *>("file:///tmp/no%0Acommand"),
        const_cast<gchar *>("file:///tmp/no%C2%9Bcontrol"),
        const_cast<gchar *>("file:///tmp/no%E2%80%AEoverride"),
        nullptr
    };
    g_autofree gchar *text = file_drop_text(uris);
    gint argc = 0;
    g_auto(GStrv) argv = nullptr;
    g_assert_true(g_shell_parse_argv(text, &argc, &argv, nullptr));
    g_assert_cmpint(argc, ==, 3);
    g_assert_cmpstr(argv[0], ==, "/tmp/a b.txt");
    g_assert_cmpstr(argv[1], ==, "/tmp/it's$(echo bad).txt");
    g_assert_cmpstr(argv[2], ==, "/tmp/界");
    g_assert_cmpint(text[strlen(text) - 1], ==, ' ');
    g_autofree gchar *empty = file_drop_text(nullptr);
    g_assert_cmpstr(empty, ==, "");
}

static void clipboard_policy()
{
    for (auto text : {"plain shell input", "tab\there", "café 界", "العربية", "👩‍💻"})
        g_assert_true(paste_policy(text) == PastePolicy::Allow);
    for (auto text : {"one\ntwo", "trailing\n", "line\u2028break", "line\u2029break"})
        g_assert_true(paste_policy(text) == PastePolicy::Confirm);
    for (auto text : {"text\033", "\ntext\033", "text\007", "text\r", "text\177",
                      "text\u009b", "text\u202e", "\xff"})
        g_assert_true(paste_policy(text) == PastePolicy::Reject);
}

static void appearance_restart()
{
    if (g_test_subprocess()) {
        const char *phase = g_getenv("T9_TEST_PHASE");
        const bool first = !strcmp(phase, "set");
        const bool clear = !strcmp(phase, "clear");
        load_appearance();
        show_prefs();
        auto *grid = GTK_GRID(gtk_bin_get_child(GTK_BIN(prefs_win)));
        auto button = [&](int row) { return gtk_grid_get_child_at(grid, 1, row); };
        for (int row = 0; row < 2; ++row) {
            GdkRGBA actual, expected;
            gdk_rgba_parse(&expected, row ? "rgba(16,32,48,0.5)" : "#12ab34");
            if (first) {
                gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(button(row)), &expected);
                g_signal_emit_by_name(button(row), "color-set");
            } else {
                gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(button(row)), &actual);
                g_assert_true(gdk_rgba_equal(&actual, &expected));
            }
        }
        const char *picture = g_getenv("T9_TEST_PICTURE");
        if (!first)
            g_assert_cmpstr(g_bgimg, ==, clear ? picture : nullptr);
        g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button(3))), ==, "No picture");
        g_assert_cmpint(gtk_widget_get_visible(button(3)), ==, clear);
        if (first) {
            gtk_button_clicked(GTK_BUTTON(button(2)));
            GList *windows = gtk_window_list_toplevels();
            GtkWidget *chooser = nullptr;
            for (GList *w = windows; w; w = w->next)
                if (GTK_IS_FILE_CHOOSER_DIALOG(w->data))
                    chooser = GTK_WIDGET(w->data);
            g_list_free(windows);
            g_assert_nonnull(chooser);
            g_assert_true(gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(chooser), picture));
            for (int i = 0; i < 25; ++i) {
                Fixture::pump();
                g_autofree gchar *selected = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
                if (g_strcmp0(selected, picture) == 0) break;
            }
            gtk_dialog_response(GTK_DIALOG(chooser), GTK_RESPONSE_ACCEPT);
            Fixture::pump();
            g_assert_cmpstr(g_bgimg, ==, picture);
            g_assert_true(gtk_widget_get_visible(button(3)));
        } else if (clear) {
            gtk_button_clicked(GTK_BUTTON(button(3)));
            g_assert_null(g_bgimg);
            g_assert_false(gtk_widget_get_visible(button(3)));
            g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(gtk_grid_get_child_at(grid, 2, 2))), ==, "None");
        }
        return;
    }
    g_autofree gchar *tmp = g_dir_make_tmp("terminal9-appearance-XXXXXX", nullptr);
    g_assert_nonnull(tmp);
    g_autofree gchar *picture = g_build_filename(tmp, "test picture.png", nullptr);
    g_autoptr(GdkPixbuf) pixel = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 1, 1);
    gdk_pixbuf_fill(pixel, 0xabcdefFF);
    g_assert_true(gdk_pixbuf_save(pixel, picture, "png", nullptr, nullptr));
    for (auto phase : {"set", "clear", "check"}) {
        g_auto(GStrv) env = g_get_environ();
        env = g_environ_setenv(env, "XDG_CONFIG_HOME", tmp, TRUE);
        env = g_environ_setenv(env, "T9_TEST_PICTURE", picture, TRUE);
        env = g_environ_setenv(env, "T9_TEST_PHASE", phase, TRUE);
        g_test_trap_subprocess_with_envp(nullptr, env, 10000000, G_TEST_SUBPROCESS_DEFAULT);
        g_test_trap_assert_passed();
    }
    for (auto name : {"text-color", "background-color", "background-picture"}) {
        g_autofree gchar *path = g_build_filename(tmp, "terminal9", name, nullptr);
        unlink(path);
    }
    unlink(picture);
    g_autofree gchar *dir = g_build_filename(tmp, "terminal9", nullptr);
    rmdir(dir);
    rmdir(tmp);
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    register_editor_property();
    g_test_init(&argc, &argv, nullptr);
    g_test_add_func("/selection/horizontal", horizontal);
    g_test_add_func("/selection/clicked-output", clicked_output);
    g_test_add_func("/selection/context-copy", context_copy);
    g_test_add_func("/selection/vertical-and-breaks", vertical_and_breaks);
    g_test_add_func("/selection/unicode-and-wrap", unicode_and_wrap);
    g_test_add_func("/selection/scrollback", scrollback);
    g_test_add_func("/drop/paths", drop_paths);
    g_test_add_func("/clipboard/policy", clipboard_policy);
    g_test_add_func("/privacy/scrollback-and-clear", private_output);
    g_test_add_func("/appearance/restart", appearance_restart);
    return g_test_run();
}
