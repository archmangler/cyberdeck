/*
 * DeckOS port layer: everything the core needs from a board.
 * Implemented in ports/<board>/. Keep this list short.
 */
#ifndef DECK_PORT_H
#define DECK_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

const char *deck_port_board_name(void);
uint32_t deck_port_cpu_hz(void);
uint32_t deck_port_millis(void);
uint32_t deck_port_micros(void); /* may wrap; 0 if the board cannot time */

void deck_port_write(const char *s, size_t len); /* console out, blocking */
int deck_port_getc(void);                        /* console in, -1 if none */

unsigned deck_port_led_count(void);
void deck_port_led_set(unsigned index, bool on);
bool deck_port_led_get(unsigned index);

/* Called every loop pass: debounce buttons, post their events. */
void deck_port_poll(void);
void deck_port_idle(void); /* nothing to do: may sleep until an interrupt */
void deck_port_reboot(void);

/* The deck link's shared key, kept through resets. Load returns false if none
 * is stored; saving NULL erases it. */
bool deck_port_key_load(uint8_t key[32]);
bool deck_port_key_save(const uint8_t *key);
/* Fills buf with bytes that never repeat. Returns true only if they are also
 * unpredictable enough to make a key from (a running hardware generator). */
bool deck_port_random(uint8_t *buf, size_t len);
/* True if whoever types and reads the console has the board in hand (USB),
 * not a network login. */
bool deck_port_console_local(void);

#endif /* DECK_PORT_H */
