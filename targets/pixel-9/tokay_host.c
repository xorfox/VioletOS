/* Read the Pixel 9 probe log over its read-only USB vendor request.
 * Build: cc -O2 tokay_host.c $(pkg-config --cflags --libs libusb-1.0) -o tokay-host
 * Usage: tokay-host > tokay-probe.txt
 * Exit 0 after a log transfer, 2 if no 1209:0002 probe appears within 60 s.
 */
#include <libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static unsigned char text[50176 + 1];

static libusb_device_handle *find_probe(void) {
    libusb_device **list = NULL;
    ssize_t count = libusb_get_device_list(NULL, &list);
    if (count < 0) return NULL;
    libusb_device_handle *handle = NULL;
    for (ssize_t i = 0; i < count && !handle; i++) {
        struct libusb_device_descriptor descriptor;
        if (libusb_get_device_descriptor(list[i], &descriptor) != 0) continue;
        if (descriptor.idVendor == 0x1209 && descriptor.idProduct == 0x0002)
            (void)libusb_open(list[i], &handle);
    }
    libusb_free_device_list(list, 1);
    return handle;
}

int main(void) {
    if (libusb_init(NULL) < 0) {
        fputs("libusb_init failed\n", stderr);
        return 1;
    }
    libusb_device_handle *handle = NULL;
    for (unsigned attempt = 0; attempt < 240 && !handle; attempt++) {
        handle = find_probe();
        if (!handle) usleep(250000);
    }
    if (!handle) {
        fputs("No VioletOS Tokay Probe (1209:0002) appeared\n", stderr);
        libusb_exit(NULL);
        return 2;
    }

    size_t used = 0;
    int result = 0;
    for (uint16_t chunk = 0; chunk < 256; chunk += 14) {
        result = libusb_control_transfer(handle, 0xc0, 0x52, chunk, 0,
                                         text + used, 3584, 1000);
        if (result < 0) {
            fprintf(stderr, "USB log request failed: %s\n", libusb_error_name(result));
            break;
        }
        used += (size_t)result;
        if (result < 3584) break;
    }
    text[used] = 0;
    if (used) fwrite(text, 1, used, stdout);
    libusb_close(handle);
    libusb_exit(NULL);
    return result < 0 ? 1 : 0;
}
