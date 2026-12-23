#pragma once
/* Early board constants and hooks for supervisor.c and memory.h. */
#define VIOLET_BOARD_HOOKS 1
#define BOARD_NET_EXTENT 0xd0000u
#define BOARD_OPEN_TIMER_IRQ 30
#define BOARD_TOUCH_GIC_IRQ 32  /* gpn0-0: stock pinctrl GIC SPI 0 */
#define BOARD_TOUCH_RING_VA 0x0e000000u
#define board_on_stop tokay_on_stop
