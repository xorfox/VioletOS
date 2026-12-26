/* Host USB diagnostics for VioletOS on Pixel 9 (tokay, 1209:0002).
 * Build: cc -O2 targets/pixel-9/tokay_host.c $(pkg-config --cflags --libs libusb-1.0) -o tokay-host
 *
 * With no command, reads the early probe's log as before. `list`, `status`,
 * `log`, `all`, `touch`, `screenshot`, `reboot` and `reboot-bootloader` share
 * the Fogona implementation; the full-system USB endpoint is package 5.2.
 */
#define VIOLET_HOST_TOKAY 1
#include "../moto-g-play-2024/fogona_host.c"
