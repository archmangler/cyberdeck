/* A second board for the link tests: deck_link.c compiled again under other
 * names, with its own state and key. The rest of the core is shared. */
#define deck_link_attach peer_link_attach
#define deck_link_detach peer_link_detach
#define deck_link_rx peer_link_rx
#define deck_link_tick peer_link_tick
#define deck_link_on_event peer_link_on_event
#define deck_link_init peer_link_init
#define deck_link_set_port_cmd peer_link_set_port_cmd
#define deck_link_set_telem_extra peer_link_set_telem_extra
#define deck_link_set_self_test peer_link_set_self_test
#define deck_link_send peer_link_send
#define deck_link_send_event peer_link_send_event
#define deck_link_run peer_link_run
#define deck_link_send_intent peer_link_send_intent
#define deck_link_set_intent_ack_handler peer_link_set_intent_ack_handler
#define deck_link_set_quiet_intent peer_link_set_quiet_intent
#define deck_link_set_forward peer_link_set_forward
#define deck_link_in_remote_cmd peer_link_in_remote_cmd
#define deck_link_forward peer_link_forward
#define deck_link_status peer_link_status
#define deck_link_cobs_encode peer_link_cobs_encode
#define deck_link_cobs_decode peer_link_cobs_decode
#define deck_link_crc16 peer_link_crc16
#define deck_port_key_load peer_port_key_load
#define deck_port_key_save peer_port_key_save
#include "deck.h" /* before the next line, which must not touch its prototype */
#define deck_shell_register(cmds, n) ((void)(cmds)) /* "link" stays the first board's */
#include "../core/src/deck_link.c"
