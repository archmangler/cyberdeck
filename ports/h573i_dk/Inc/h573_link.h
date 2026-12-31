/* The deck link's wire on the H573I-DK: USART3 on the Arduino header. */
#ifndef H573_LINK_H
#define H573_LINK_H

void h573_link_init(void); /* before deck_init() */
void h573_link_poll(void); /* every loop pass */

#endif /* H573_LINK_H */
