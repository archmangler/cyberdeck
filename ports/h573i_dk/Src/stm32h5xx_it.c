/* Core exception handlers. Peripheral IRQs live next to their drivers
 * (USART1_IRQHandler is in port_h573.c). */
#include "main.h"

void NMI_Handler(void) { for (;;) { } }
void HardFault_Handler(void) { Error_Handler(); }
void MemManage_Handler(void) { Error_Handler(); }
void BusFault_Handler(void) { Error_Handler(); }
void UsageFault_Handler(void) { Error_Handler(); }
void SVC_Handler(void) { }
void DebugMon_Handler(void) { }
void PendSV_Handler(void) { }
void SysTick_Handler(void) { HAL_IncTick(); }
