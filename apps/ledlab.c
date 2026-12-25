/* ledlab: drives the board LEDs with a few patterns. The button cycles the
 * pattern. A tiny app, but it exercises the whole lifecycle: enter grabs the
 * LEDs, tick animates them, exit hands them back dark. */
#include "deck.h"
#include "deck_port.h"

typedef enum { PAT_CHASE, PAT_BOUNCE, PAT_COUNT, PAT_BLINK, PAT_N } pattern_t;

static const char *const names[PAT_N] = {"chase", "bounce", "binary counter", "blink all"};
static pattern_t pattern;
static uint32_t step, last_ms;

static void all(bool on)
{
    for (unsigned i = 0; i < deck_port_led_count(); i++) {
        deck_port_led_set(i, on);
    }
}

static void draw(void)
{
    unsigned n = deck_port_led_count();
    if (n == 0) {
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        bool on = false;
        switch (pattern) {
        case PAT_CHASE:
            on = (step % n) == i;
            break;
        case PAT_BOUNCE: {
            unsigned span = n > 1 ? 2u * (n - 1u) : 1u;
            unsigned pos = step % span;
            on = (pos < n ? pos : span - pos) == i;
            break;
        }
        case PAT_COUNT:
            on = ((step >> i) & 1u) != 0;
            break;
        case PAT_BLINK:
            on = (step & 1u) != 0;
            break;
        default:
            break;
        }
        deck_port_led_set(i, on);
    }
}

static void enter(void)
{
    step = 0;
    last_ms = deck_port_millis();
    deck_printf("\r\n-- ledlab -- pattern: %s (button: next pattern, long press: home)\r\n",
                names[pattern]);
}

static void tick(uint32_t now_ms)
{
    if (now_ms - last_ms >= 120u) {
        last_ms = now_ms;
        step++;
        draw();
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type == DECK_EV_BUTTON) {
        pattern = (pattern_t)((pattern + 1) % PAT_N);
        step = 0;
        deck_printf("\r\n[ledlab] pattern: %s\r\n", names[pattern]);
        deck_shell_prompt();
    }
}

static void exit_app(void)
{
    all(false);
}

const deck_app_t ledlab_app = {
    .name = "ledlab",
    .summary = "LED patterns (button cycles)",
    .enter = enter,
    .tick = tick,
    .event = event,
    .exit = exit_app,
};
