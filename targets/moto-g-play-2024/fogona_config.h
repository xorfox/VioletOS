#pragma once
/* Early board constants and hooks for supervisor.c and memory.h. The larger
 * device wiring remains in fogona_supervisor.h, included after the shared
 * process types are defined. */
#define VIOLET_BOARD_HOOKS 1
#define BOARD_NET_EXTENT 0xa43000u
#define BOARD_OPEN_TIMER_IRQ 18
#define BOARD_TOUCH_GIC_IRQ 259
#define BOARD_TOUCH_RING_VA 0x0e07c000u
#define board_on_stop fogona_on_stop
