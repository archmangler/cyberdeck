#include "deck.h"

volatile deck_stats_t deck_stats;

static uint32_t window_start_ms;
static uint32_t window_start_loops;

void deck_telemetry_tick(uint32_t now_ms)
{
    deck_stats.loops++;
    if (now_ms - window_start_ms >= 1000u) {
        deck_stats.loops_per_sec = deck_stats.loops - window_start_loops;
        window_start_loops = deck_stats.loops;
        window_start_ms = now_ms;
    }
}
