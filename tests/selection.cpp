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
    return g_test_run();
}
