/* The H573I-DK's LCD: operations log or console mirror. See h573_screen.c. */
#ifndef H573_SCREEN_H
#define H573_SCREEN_H

#include <stddef.h>

void h573_screen_init(void); /* before deck_init(); a dead panel is not fatal */
void h573_screen_write(const char *s, size_t len); /* console output, for the mirror */
void h573_screen_poll(void); /* every loop pass: draws at most one row */

#endif /* H573_SCREEN_H */
