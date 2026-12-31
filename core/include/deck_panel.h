/* The deck status panel: the linked board's sensors and the link's health as a
 * few lines of text, for any screen at least DECK_PANEL_COLS wide. */
#ifndef DECK_PANEL_H
#define DECK_PANEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "deck_link.h"

#define DECK_PANEL_COLS 30
#define DECK_PANEL_ROWS 5 /* row 0 is the heading */
#define DECK_PANEL_STALE_MS 15000u /* three missed reports */

typedef struct {
    char text[DECK_PANEL_COLS + 1];
    bool warn;
} deck_panel_line_t;

void deck_panel_build(const deck_link_status_t *st, uint32_t now_ms, deck_panel_line_t out[DECK_PANEL_ROWS]);

/* Copies the value of key from "key=value key=value" text. False if absent. */
bool deck_telem_get(const char *telem, const char *key, char *out, size_t len);

#endif /* DECK_PANEL_H */
