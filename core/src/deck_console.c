#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"

static void (*tee)(const char *s, size_t len);

void deck_console_set_tee(void (*fn)(const char *s, size_t len)) { tee = fn; }

static void out(const char *s, size_t len)
{
    deck_port_write(s, len);
    if (tee != NULL) {
        tee(s, len);
    }
}

void deck_puts(const char *s)
{
    out(s, strlen(s));
}

void deck_printf(const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof buf) {
        n = (int)sizeof buf - 1;
    }
    out(buf, (size_t)n);
}
