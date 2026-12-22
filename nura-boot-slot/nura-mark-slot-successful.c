// nura-mark-slot-successful.c
// Build: cc -O2 -Wall -Wextra -o nura-mark-slot-successful nura-mark-slot-successful.c

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEVINFO_PATH_DEFAULT "/dev/block/by-name/devinfo"
#define SENTINEL_DEFAULT     "/etc/nura/allow-mark-boot-successful"
#define AB_ATTR_SUCCESSFUL   (1ULL << 58) /* Matches BootControl.cpp[cite: 1] */

/*
 * TODO: Populate from your target's actual DevInfo.h / GptUtils.h before --apply.
 * BootControl.cpp uses:
 *   - devinfo.magic, ver_major, ver_minor (>= 3.3)
 *   - devinfo.ab_data.slots[slot].successful
 *   - GPT entry attr bit AB_ATTR_SUCCESSFUL (1ULL << 58)[cite: 1]
 */
typedef struct {
    uint8_t raw[4096];
} devinfo_stub_t;

enum mode {
    MODE_DEVINFO,
    MODE_GPT_ATTR
};

static int copy_backup(const char *src_path, const char *dst_path, size_t max_bytes) {
    int in_fd = open(src_path, O_RDONLY);
    if (in_fd < 0) {
        fprintf(stderr, "backup: open(%s) failed: %s\n", src_path, strerror(errno));
        return -1;
    }

    int out_fd = open(dst_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (out_fd < 0) {
        fprintf(stderr, "backup: open(%s) failed: %s\n", dst_path, strerror(errno));
        close(in_fd);
        return -1;
    }

    uint8_t buf[65536];
    size_t total = 0;
    while (total < max_bytes) {
        size_t want = sizeof(buf);
        if (max_bytes - total < want) {
            want = max_bytes - total;
        }
        ssize_t n = read(in_fd, buf, want);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "backup: read failed: %s\n", strerror(errno));
            close(in_fd);
            close(out_fd);
            return -1;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(out_fd, buf + off, (size_t)n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                fprintf(stderr, "backup: write failed: %s\n", strerror(errno));
                close(in_fd);
                close(out_fd);
                return -1;
            }
            off += (size_t)w;
        }
        total += (size_t)n;
    }

    if (fsync(out_fd) != 0) {
        fprintf(stderr, "backup: fsync failed: %s\n", strerror(errno));
        close(in_fd);
        close(out_fd);
        return -1;
    }

    close(in_fd);
    close(out_fd);
    fprintf(stderr, "backup: wrote %zu bytes to %s\n", total, dst_path);
    return 0;
}

static int parse_slot_from_cmdline(int *slot_out) {
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) {
        return -1;
    }
    char line[4096];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    if (strstr(line, "androidboot.slot_suffix=_b") || strstr(line, "slot_suffix=_b")) {
        *slot_out = 1;
        return 0;
    }
    if (strstr(line, "androidboot.slot_suffix=_a") || strstr(line, "slot_suffix=_a")) {
        *slot_out = 0;
        return 0;
    }
    return -1;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--devinfo|--gpt-attr] [--path <dev>] --backup <file> "
            "[--slot 0|1|--slot-from-cmdline] [--sentinel <file>] [--apply]\n",
            prog);
}

int main(int argc, char **argv) {
    enum mode mode = MODE_DEVINFO;
    const char *dev_path = DEVINFO_PATH_DEFAULT;
    const char *backup_path = NULL;
    const char *sentinel_path = SENTINEL_DEFAULT;
    int slot = -1;
    bool slot_from_cmdline = false;
    bool apply = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--devinfo") == 0) {
            mode = MODE_DEVINFO;
        } else if (strcmp(argv[i], "--gpt-attr") == 0) {
            mode = MODE_GPT_ATTR;
        } else if (strcmp(argv[i], "--path") == 0 && i + 1 < argc) {
            dev_path = argv[++i];
        } else if (strcmp(argv[i], "--backup") == 0 && i + 1 < argc) {
            backup_path = argv[++i];
        } else if (strcmp(argv[i], "--sentinel") == 0 && i + 1 < argc) {
            sentinel_path = argv[++i];
        } else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) {
            slot = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--slot-from-cmdline") == 0) {
            slot_from_cmdline = true;
        } else if (strcmp(argv[i], "--apply") == 0) {
            apply = true;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (slot_from_cmdline && parse_slot_from_cmdline(&slot) != 0) {
        fprintf(stderr, "error: could not determine slot from /proc/cmdline\n");
        return 2;
    }
    if (slot != 0 && slot != 1) {
        fprintf(stderr, "error: invalid or missing slot (must be 0 or 1)\n");
        return 2;
    }
    if (!backup_path) {
        fprintf(stderr, "error: --backup is required before any read/write\n");
        return 2;
    }

    if (access(sentinel_path, F_OK) != 0) {
        fprintf(stderr, "refusing: sentinel missing (%s)\n", sentinel_path);
        return 3;
    }

    /* Snapshot first (capped at 1 MiB for devinfo; adjust for GPT header/entries). */
    size_t cap = (mode == MODE_DEVINFO) ? (1024 * 1024) : (64 * 1024);
    if (copy_backup(dev_path, backup_path, cap) != 0) {
        return 4;
    }

    if (mode == MODE_GPT_ATTR) {
        fprintf(stderr,
                "gpt-attr mode: would set bit 0x%llx on slot %d GPT entry (not implemented without GptUtils layout)\n",
                (unsigned long long)AB_ATTR_SUCCESSFUL, slot);
        return apply ? 5 : 0;
    }

    int fd = open(dev_path, apply ? (O_RDWR | O_DSYNC) : O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", dev_path, strerror(errno));
        return 4;
    }

    devinfo_stub_t di;
    ssize_t r = pread(fd, &di, sizeof(di), 0);
    if (r != (ssize_t)sizeof(di)) {
        fprintf(stderr, "pread devinfo header failed: %s\n", strerror(errno));
        close(fd);
        return 4;
    }

    /* Hard stop until real magic, version >= 3.3, struct offset, and CRC checks are wired. */
    fprintf(stderr,
            "dry-run/guard: slot=%d dev=%s apply=%d (wire real devinfo_t magic/v3.3/CRC before enabling write)\n",
            slot, dev_path, apply ? 1 : 0);

    if (!apply) {
        close(fd);
        return 0;
    }

    /* Intentionally disabled until real layout checks replace the stub. */
    fprintf(stderr, "refusing --apply with stub devinfo layout\n");
    close(fd);
    return 5;
}