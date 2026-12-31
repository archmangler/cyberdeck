#ifndef H573_POWER_H
#define H573_POWER_H
#include <stdbool.h>
void h573_power_init(void);
bool h573_power_woke(void); /* this start is a wake-up; true once */
#endif
