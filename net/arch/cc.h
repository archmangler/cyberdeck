/* lwIP's view of the compiler and the board, for the H573I-DK and the host. */
#ifndef DECK_LWIP_CC_H
#define DECK_LWIP_CC_H

#include <stdint.h>

uint32_t deck_net_rand(void);
void deck_net_assert(const char *msg);

#define LWIP_RAND() deck_net_rand()
#define LWIP_PLATFORM_DIAG(x) do { } while (0)
#define LWIP_PLATFORM_ASSERT(x) deck_net_assert(x)

#endif /* DECK_LWIP_CC_H */
