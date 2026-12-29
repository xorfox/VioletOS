// A raw fastboot client over libusb, for a bootloader the stock CLI cannot
// reach. `fastboot devices` only proves the phone enumerates; a bootloader
// wedged inside a handler (an abandoned `fastboot fetch`, for one) still
// enumerates and answers no command. This client shows that state, drains the
// replies the CLI left unread, and clears endpoint halts.
//
//   cc -arch x86_64 -O2 -Wall -Wextra -Werror targets/pixel-9/fastboot_raw.c \
//      $(pkg-config --cflags --libs libusb-1.0) -o build/tokay/fastboot-raw
//
// (-arch x86_64 when the installed libusb is x86_64, as the tokay-host build
// notes say.) Usage:
//   fastboot-raw list
//   fastboot-raw drain [outfile]        finish a transfer the CLI abandoned
//   fastboot-raw clear                  clear a stalled endpoint
//   fastboot-raw reset                  USB device reset (not a SoC reset)
//   fastboot-raw sendzeros N            is the OUT endpoint accepting data?
//   fastboot-raw cmd <command> [outfile]
#include <libusb-1.0/libusb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static libusb_device_handle *handle;
static unsigned char ep_in, ep_out;

static int open_device(void) {
    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) < 0) { fprintf(stderr, "libusb_init failed\n"); return 0; }
    libusb_device **list;
    ssize_t n = libusb_get_device_list(ctx, &list);
    if (n < 0) { fprintf(stderr, "no device list\n"); return 0; }
    libusb_device *chosen = NULL;
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) < 0) continue;
        if (d.idVendor == 0x18d1 && (d.idProduct == 0x4ee0 || d.idProduct == 0x4ee1)) { chosen = list[i]; break; }
    }
    if (!chosen) { fprintf(stderr, "no fastboot device (18d1:4ee0)\n"); libusb_free_device_list(list, 1); return 0; }
    if (libusb_open(chosen, &handle) < 0) { fprintf(stderr, "libusb_open failed\n"); libusb_free_device_list(list, 1); return 0; }
    libusb_free_device_list(list, 1);
    struct libusb_config_descriptor *cfg;
    if (libusb_get_active_config_descriptor(chosen, &cfg) < 0) { fprintf(stderr, "no active config\n"); return 0; }
    int iface = -1;
    for (int i = 0; i < cfg->bNumInterfaces && iface < 0; i++)
        for (int a = 0; a < cfg->interface[i].num_altsetting && iface < 0; a++) {
            const struct libusb_interface_descriptor *alt = &cfg->interface[i].altsetting[a];
            unsigned char in = 0, out = 0;
            for (int e = 0; e < alt->bNumEndpoints; e++) {
                unsigned char addr = alt->endpoint[e].bEndpointAddress;
                if ((alt->endpoint[e].bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_BULK) continue;
                if (addr & 0x80) in = addr; else out = addr;
            }
            if (in && out) { ep_in = in; ep_out = out; iface = alt->bInterfaceNumber; }
        }
    if (iface < 0) { fprintf(stderr, "no bulk pair\n"); return 0; }
    libusb_free_config_descriptor(cfg);
    libusb_set_auto_detach_kernel_driver(handle, 1);
    if (libusb_claim_interface(handle, iface) < 0) { fprintf(stderr, "claim interface %d failed\n", iface); return 0; }
    fprintf(stderr, "claimed interface %d, in 0x%02x out 0x%02x\n", iface, ep_in, ep_out);
    return 1;
}

static int read_some(unsigned char *buf, int max, int timeout, int *got) {
    int r = libusb_bulk_transfer(handle, ep_in, buf, max, got, timeout);
    return r;
}

// Read one reply: a 4-byte status, then a message (OKAY/FAIL/INFO) or an
// 8-byte little-endian size (DATA). Returns 1 on success.
static int read_reply(char status[5], unsigned char *msg, int msg_max, int *msg_len, unsigned long long *size) {
    int got = 0;
    if (read_some((unsigned char *)status, 4, 2000, &got) != 0 || got != 4) return 0;
    status[4] = 0;
    *msg_len = 0;
    *size = 0;
    if (!memcmp(status, "DATA", 4)) {
        unsigned char s[8];
        if (read_some(s, 8, 2000, &got) != 0 || got != 8) return 0;
        for (int i = 7; i >= 0; i--) *size = (*size << 8) | s[i];
        return 1;
    }
    got = 0;
    read_some(msg, msg_max - 1, 500, &got);
    msg[got] = 0;
    *msg_len = got;
    return 1;
}

static int send(const char *command) {
    int sent = 0;
    int r = libusb_bulk_transfer(handle, ep_out, (unsigned char *)command, (int)strlen(command), &sent, 2000);
    if (r != 0) { fprintf(stderr, "send failed: %s\n", libusb_error_name(r)); return 0; }
    return sent == (int)strlen(command);
}

static int read_data(unsigned long long size, const char *outfile) {
    FILE *f = outfile ? fopen(outfile, "wb") : NULL;
    if (outfile && !f) { fprintf(stderr, "cannot open %s\n", outfile); return 0; }
    unsigned char *buf = malloc(1 << 20);
    unsigned long long done = 0;
    while (done < size) {
        int want = (int)((size - done) > (1 << 20) ? (1 << 20) : (size - done));
        int got = 0;
        int r = libusb_bulk_transfer(handle, ep_in, buf, want, &got, 15000);
        if (r != 0 || got <= 0) { fprintf(stderr, "data read stopped at %llu of %llu: %s\n", done, size, libusb_error_name(r)); break; }
        if (f) fwrite(buf, 1, (size_t)got, f); else fwrite(buf, 1, (size_t)got, stdout);
        done += (unsigned long long)got;
    }
    if (f) fclose(f);
    free(buf);
    fprintf(stderr, "read %llu of %llu bytes%s%s\n", done, size, outfile ? " into " : "", outfile ? outfile : "");
    return done == size;
}

static int run_command(const char *command, const char *outfile) {
    if (!send(command)) return 0;
    for (int i = 0; i < 64; i++) {
        char status[5];
        unsigned char msg[512];
        int msg_len = 0;
        unsigned long long size = 0;
        if (!read_reply(status, msg, sizeof msg, &msg_len, &size)) { fprintf(stderr, "no reply\n"); return 0; }
        if (!memcmp(status, "INFO", 4)) { printf("INFO %.*s\n", msg_len, msg); continue; }
        if (!memcmp(status, "DATA", 4)) {
            printf("DATA %llu bytes\n", size);
            int ok = read_data(size, outfile);
            char st2[5]; unsigned char m2[512]; int l2 = 0; unsigned long long s2 = 0;
            if (read_reply(st2, m2, sizeof m2, &l2, &s2)) printf("%s %.*s\n", st2, l2, m2);
            return ok;
        }
        printf("%s %.*s\n", status, msg_len, msg);
        return !memcmp(status, "OKAY", 4);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s list|drain|cmd <command> [outfile]|raw <hex> [outfile]\n", argv[0]); return 2; }
    if (!strcmp(argv[1], "list")) {
        libusb_context *ctx = NULL;
        libusb_init(&ctx);
        libusb_device **list;
        ssize_t n = libusb_get_device_list(ctx, &list);
        for (ssize_t i = 0; i < n; i++) {
            struct libusb_device_descriptor d;
            if (libusb_get_device_descriptor(list[i], &d) == 0)
                printf("%04x:%04x\n", d.idVendor, d.idProduct);
        }
        return 0;
    }
    if (!open_device()) return 1;
    int ok = 0;
    if (!strcmp(argv[1], "drain")) {
        // Read whatever the bootloader has pending, with protocol framing: an
        // INFO line, a terminal status, or a DATA phase whose bytes go to the
        // optional outfile. This is how a transfer the stock CLI abandoned is
        // finished, and it is what unblocks the command parser afterwards.
        const char *outfile = argc >= 3 ? argv[2] : NULL;
        for (int i = 0; i < 4096; i++) {
            char status[5];
            unsigned char msg[512];
            int msg_len = 0;
            unsigned long long size = 0;
            if (!read_reply(status, msg, sizeof msg, &msg_len, &size)) { fprintf(stderr, "drain: no more replies after %d\n", i); break; }
            if (!memcmp(status, "DATA", 4)) {
                printf("DATA %llu bytes\n", size);
                if (!read_data(size, outfile)) break;
                continue;
            }
            printf("%s %.*s\n", status, msg_len, msg);
            if (memcmp(status, "INFO", 4)) break;
        }
        ok = 1;
    } else if (!strcmp(argv[1], "sendzeros") && argc >= 3) {
        long n = atol(argv[2]);
        unsigned char *buf = calloc(1, 1 << 16);
        long done = 0;
        while (done < n) {
            int want = (int)((n - done) > (1 << 16) ? (1 << 16) : (n - done));
            int sent = 0;
            int r = libusb_bulk_transfer(handle, ep_out, buf, want, &sent, 3000);
            if (r != 0 || sent <= 0) { fprintf(stderr, "write stopped at %ld of %ld: %s\n", done, n, libusb_error_name(r)); break; }
            done += sent;
        }
        fprintf(stderr, "wrote %ld of %ld bytes\n", done, n);
        ok = done == n;
    } else if (!strcmp(argv[1], "clear")) {
        // An abandoned transfer leaves the endpoint stalled; clearing the halt
        // is the USB-level recovery the host can do without touching the SoC.
        int r1 = libusb_clear_halt(handle, ep_out), r2 = libusb_clear_halt(handle, ep_in);
        fprintf(stderr, "clear_halt out=%s in=%s\n", libusb_error_name(r1), libusb_error_name(r2));
        ok = 1;
    } else if (!strcmp(argv[1], "reset")) {
        int r = libusb_reset_device(handle);
        fprintf(stderr, "reset_device=%s\n", libusb_error_name(r));
        ok = r == 0;
    } else if (!strcmp(argv[1], "cmd") && argc >= 3) {
        ok = run_command(argv[2], argc >= 4 ? argv[3] : NULL);
    } else if (!strcmp(argv[1], "raw") && argc >= 3) {
        size_t len = strlen(argv[2]) / 2;
        unsigned char *bytes = malloc(len);
        for (size_t i = 0; i < len; i++) { unsigned v; sscanf(argv[2] + 2 * i, "%2x", &v); bytes[i] = (unsigned char)v; }
        int sent = 0;
        libusb_bulk_transfer(handle, ep_out, bytes, (int)len, &sent, 2000);
        fprintf(stderr, "sent %d of %zu bytes\n", sent, len);
        ok = run_command("", argc >= 4 ? argv[3] : NULL);
    } else {
        fprintf(stderr, "unknown command\n");
    }
    libusb_release_interface(handle, 0);
    libusb_close(handle);
    return ok ? 0 : 1;
}
