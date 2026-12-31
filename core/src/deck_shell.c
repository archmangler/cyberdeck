#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"

static char line[DECK_SHELL_LINE_LEN];
static size_t line_len;
static bool last_was_cr;

/* ------------------------------------------------------------ commands */

static void cmd_help(int argc, char **argv);

static void cmd_apps(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const deck_app_t *cur = deck_app_current();
    for (size_t i = 0; i < deck_app_count(); i++) {
        const deck_app_t *a = deck_app_at(i);
        deck_printf(" %c %-10s %s\r\n", a == cur ? '*' : ' ', a->name, a->summary);
    }
}

static void cmd_run(int argc, char **argv)
{
    if (argc < 2) {
        deck_puts("usage: run <app>\r\n");
        return;
    }
    if (deck_app_switch(argv[1]) != 0) {
        deck_printf("no such app: %s (try 'apps')\r\n", argv[1]);
    }
}

static void cmd_home(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    deck_app_home();
}

static void cmd_led(int argc, char **argv)
{
    unsigned n = deck_port_led_count();
    if (argc == 1) {
        for (unsigned i = 0; i < n; i++) {
            deck_printf(" led%u %s\r\n", i, deck_port_led_get(i) ? "on" : "off");
        }
        return;
    }
    if (argc != 3) {
        deck_puts("usage: led [<n> on|off|toggle]\r\n");
        return;
    }
    char *end;
    unsigned long idx = strtoul(argv[1], &end, 10);
    if (*end != '\0' || idx >= n) {
        deck_printf("led index must be 0..%u\r\n", n - 1u);
        return;
    }
    if (strcmp(argv[2], "on") == 0) {
        deck_port_led_set((unsigned)idx, true);
    } else if (strcmp(argv[2], "off") == 0) {
        deck_port_led_set((unsigned)idx, false);
    } else if (strcmp(argv[2], "toggle") == 0) {
        deck_port_led_set((unsigned)idx, !deck_port_led_get((unsigned)idx));
    } else {
        deck_puts("usage: led [<n> on|off|toggle]\r\n");
        return;
    }
    deck_log(DECK_LOG_INFO, "LED", "led%lu %s", idx, deck_port_led_get((unsigned)idx) ? "on" : "off");
}

static void cmd_btn(int argc, char **argv)
{
    bool is_long = argc > 1 && strcmp(argv[1], "long") == 0;
    deck_event_post(is_long ? DECK_EV_BUTTON_LONG : DECK_EV_BUTTON, 0, 0);
}

static void cmd_stats(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    uint32_t up = deck_port_millis() / 1000u;
    deck_printf(" uptime        %lu:%02lu:%02lu\r\n", (unsigned long)(up / 3600u),
                (unsigned long)(up / 60u % 60u), (unsigned long)(up % 60u));
    deck_printf(" loops/s       %lu\r\n", (unsigned long)deck_stats.loops_per_sec);
    deck_printf(" max tick      %lu us\r\n", (unsigned long)deck_stats.max_tick_us);
    deck_printf(" events        %lu posted, %lu dropped\r\n",
                (unsigned long)deck_stats.events_posted, (unsigned long)deck_stats.events_dropped);
    deck_printf(" app switches  %lu\r\n", (unsigned long)deck_stats.app_switches);
    const deck_app_t *cur = deck_app_current();
    deck_printf(" foreground    %s\r\n", cur != NULL ? cur->name : "-");
}

static void cmd_version(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    deck_printf("DeckOS %s, %s @ %lu MHz, built %s %s\r\n", DECK_VERSION, deck_port_board_name(),
                (unsigned long)(deck_port_cpu_hz() / 1000000u), __DATE__, __TIME__);
}

static void cmd_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    deck_puts("rebooting...\r\n");
    deck_port_reboot();
}

static const deck_cmd_t commands[] = {
    {"help", "list commands", cmd_help},
    {"apps", "list apps (* = in front)", cmd_apps},
    {"run", "run <app>: bring an app to the front", cmd_run},
    {"home", "back to the launcher", cmd_home},
    {"led", "led [<n> on|off|toggle]", cmd_led},
    {"btn", "btn [long]: simulate the user button", cmd_btn},
    {"stats", "uptime, loop rate, events, foreground app", cmd_stats},
    {"version", "firmware and board", cmd_version},
    {"reboot", "restart the board", cmd_reboot},
};

typedef struct {
    const deck_cmd_t *cmds;
    size_t count;
} cmd_table_t;

static cmd_table_t extra[DECK_SHELL_MAX_EXTRA];
static size_t extra_count;

int deck_shell_register(const deck_cmd_t *cmds, size_t count)
{
    if (extra_count >= DECK_SHELL_MAX_EXTRA) {
        return -1;
    }
    extra[extra_count].cmds = cmds;
    extra[extra_count].count = count;
    extra_count++;
    return 0;
}

static void cmd_help(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    for (size_t i = 0; i < sizeof commands / sizeof commands[0]; i++) {
        deck_printf(" %-8s %s\r\n", commands[i].name, commands[i].help);
    }
    for (size_t t = 0; t < extra_count; t++) {
        for (size_t i = 0; i < extra[t].count; i++) {
            deck_printf(" %-8s %s\r\n", extra[t].cmds[i].name, extra[t].cmds[i].help);
        }
    }
}

/* -------------------------------------------------------------- parsing */

/* Splits on spaces and tabs; "double quotes" group words (for Wi-Fi names). */
int deck_shell_split(char *s, char **argv, int max)
{
    int argc = 0;
    while (*s != '\0' && argc < max) {
        while (*s == ' ' || *s == '\t') {
            *s++ = '\0';
        }
        if (*s == '\0') {
            break;
        }
        if (*s == '"') {
            argv[argc++] = ++s;
            while (*s != '\0' && *s != '"') {
                s++;
            }
            if (*s == '"') {
                *s++ = '\0';
            }
            continue;
        }
        argv[argc++] = s;
        while (*s != '\0' && *s != ' ' && *s != '\t') {
            s++;
        }
    }
    return argc;
}

/* Built-in commands are logged in full. Commands that boards and apps add are
 * logged by name only: their arguments can hold secrets (a Wi-Fi password). */
static void log_builtin(int argc, char **argv)
{
    char text[sizeof((deck_log_entry_t *)0)->text];
    size_t o = 0;
    for (int i = 0; i < argc && o < sizeof text; i++) {
        o += (size_t)snprintf(text + o, sizeof text - o, i > 0 ? " %s" : "%s", argv[i]);
    }
    deck_log(DECK_LOG_INFO, "CMD", "%s", text);
}

void deck_shell_exec(char *cmdline)
{
    char *argv[DECK_SHELL_MAX_ARGS];
    int argc = deck_shell_split(cmdline, argv, DECK_SHELL_MAX_ARGS);
    if (argc == 0) {
        return;
    }
    for (size_t i = 0; i < sizeof commands / sizeof commands[0]; i++) {
        if (strcmp(argv[0], commands[i].name) == 0) {
            log_builtin(argc, argv);
            commands[i].run(argc, argv);
            return;
        }
    }
    for (size_t t = 0; t < extra_count; t++) {
        for (size_t i = 0; i < extra[t].count; i++) {
            if (strcmp(argv[0], extra[t].cmds[i].name) == 0) {
                deck_log(DECK_LOG_INFO, "CMD", "%s%s", argv[0], argc > 1 ? " ..." : "");
                extra[t].cmds[i].run(argc, argv);
                return;
            }
        }
    }
    deck_log(DECK_LOG_WARN, "CMD", "unknown command");
    deck_printf("unknown command: %s (try 'help')\r\n", argv[0]);
}

void deck_shell_prompt(void)
{
    const deck_app_t *cur = deck_app_current();
    deck_printf("deck:%s> ", cur != NULL ? cur->name : "-");
}

void deck_shell_init(void)
{
    line_len = 0;
    last_was_cr = false;
}

void deck_shell_feed(int c)
{
    if (c == '\n' && last_was_cr) { /* CR LF pair: already handled */
        last_was_cr = false;
        return;
    }
    last_was_cr = (c == '\r');

    if (c == '\r' || c == '\n') {
        deck_puts("\r\n");
        line[line_len] = '\0';
        deck_shell_exec(line);
        line_len = 0;
        deck_shell_prompt();
    } else if (c == 0x08 || c == 0x7f) { /* backspace / delete */
        if (line_len > 0) {
            line_len--;
            deck_puts("\b \b");
        }
    } else if (c == 0x03) { /* Ctrl-C: drop the line */
        line_len = 0;
        deck_puts("^C\r\n");
        deck_shell_prompt();
    } else if (c >= 0x20 && c < 0x7f && line_len < sizeof line - 1u) {
        line[line_len++] = (char)c;
        char ch = (char)c;
        deck_port_write(&ch, 1);
    }
}
