// seL4 console in the Pixel 9's Linux ramoops zone. Continue after the probe
// loader's log instead of replacing it, using the same code as the host test.
#include <config.h>
#include <stdint.h>
#include <util.h>
#include <machine/io.h>
#include <plat/machine/devices_gen.h>
#include <tokay-plog.h>

#ifdef CONFIG_PRINTING
static struct plog kernel_log;
static int log_ready;

void uart_drv_putchar(unsigned char c)
{
    if (!log_ready) {
        log_ready = 1;
        (void)plog_continue(&kernel_log, (volatile uint8_t *)UART_PPTR, 0x200000u);
    }
    plog_char(&kernel_log, (char)c);
    __asm__ volatile("dmb ishst" ::: "memory");
}
#endif

#ifdef CONFIG_DEBUG_BUILD
unsigned char uart_drv_getchar(void)
{
    return 0;
}
#endif
