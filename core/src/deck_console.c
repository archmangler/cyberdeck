#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"

void deck_puts(const char *s)
{
    deck_port_write(s, strlen(s));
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
    deck_port_write(buf, (size_t)n);
}
