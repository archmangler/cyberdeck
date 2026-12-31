#ifndef H573_MIC_H
#define H573_MIC_H
#include <stdbool.h>
void h573_mic_init(void); /* registers `listen`; the microphone stays off */
bool h573_mic_live(void); /* true whenever the microphone has its clock */
#endif
