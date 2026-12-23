#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_DEVINFO_PATH "/dev/disk/by-partlabel/devinfo"
#define DEFAULT_GATE_PATH    "/etc/nura/allow-mark-boot-successful"
#define CMDLINE_PATH         "/proc/cmdline"
#define BOOTCONFIG_PATH      "/proc/bootconfig"

#define DEVINFO_MAGIC        0x49564544U /* "DEVI" in little-endian */
#define DEVINFO_HEADER_SIZE  128U
#define DEVINFO_SLOTS_OFFSET 48U
#define DEVINFO_SLOT_STRIDE  4U
#define DEVINFO_SLOT_COUNT   2U
#define SLOT_FLAG_SUCCESSFUL (1U << 1) /* 0x02 */

struct options {
    const char *dev_path;
    const char *backup_path;
    const char *gate_path;
    int slot;          /* -1 = auto, 0 = _a, 1 = _b */
    int apply;         /* 0 = dry-run/backup only, 1 = write */
    int ignore_gate;   /* 0 = require gate file */
};

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static int parse_suffix_token(const char *p, int *out_slot) {
    /* Accepts _a / "_a" or _b / "_b" */
    if (*p == '"') {
        p++;
    }
    if (p[0] == '_' && (p[1] == 'a' || p[1] == 'A')) {
        *out_slot = 0;
        return 0;
    }
    if (p[0] == '_' && (p[1] == 'b' || p[1] == 'B')) {
        *out_slot = 1;
        return 0;
    }
    return -1;
}

static int scan_slot_in_file(const char *path, int *out_slot) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    size_t cap = 8192;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(fd);
        return -1;
    }

    for (;;) {
        if (len + 1024 >= cap) {
            size_t next_cap = cap * 2;
            char *tmp = realloc(buf, next_cap);
            if (!tmp) {
                free(buf);
                close(fd);
                return -1;
            }
            buf = tmp;
            cap = next_cap;
        }
        ssize_t n = read(fd, buf + len, cap - len - 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';

    static const char *const keys[] = {
        "androidboot.slot_suffix=",
        "androidboot.slot_suffix =",
        "slot_suffix=",
        "slot_suffix ="
    };

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *hit = strstr(buf, keys[i]);
        while (hit != NULL) {
            const char *val = hit + strlen(keys[i]);
            while (*val == ' ' || *val == '\t') {
                val++;
            }
            if (parse_suffix_token(val, out_slot) == 0) {
                free(buf);
                return 0;
            }
            hit = strstr(val, keys[i]);
        }
    }

    free(buf);
    return -1;
}

static int detect_slot(int *out_slot) {
    if (scan_slot_in_file(CMDLINE_PATH, out_slot) == 0) {
        return 0;
    }
    if (scan_slot_in_file(BOOTCONFIG_PATH, out_slot) == 0) {
        return 0;
    }
    return -1;
}

static int write_backup(const char *dev_path, const char *backup_path) {
    int src = open(dev_path, O_RDONLY);
    if (src < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", dev_path, strerror(errno));
        return -1;
    }

    int dst = open(backup_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (dst < 0) {
        fprintf(stderr, "open backup(%s) failed: %s\n", backup_path, strerror(errno));
        close(src);
        return -1;
    }

    uint8_t buf[4096];
    size_t total = 0;
    const size_t max_bytes = 8192; /* matches sdd1 size; stops at EOF if shorter */

    while (total < max_bytes) {
        size_t to_read = max_bytes - total;
        if (to_read > sizeof(buf)) {
            to_read = sizeof(buf);
        }
        ssize_t r = pread(src, buf, to_read, (off_t)total);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "pread(%s) failed: %s\n", dev_path, strerror(errno));
            close(dst);
            close(src);
            return -1;
        }
        if (r == 0) {
            break;
        }

        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(dst, buf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "write backup(%s) failed: %s\n", backup_path, strerror(errno));
                close(dst);
                close(src);
                return -1;
            }
            off += (size_t)w;
        }
        total += (size_t)r;
    }

    if (fsync(dst) != 0) {
        fprintf(stderr, "fsync backup(%s) failed: %s\n", backup_path, strerror(errno));
        close(dst);
        close(src);
        return -1;
    }

    close(dst);
    close(src);
    fprintf(stderr, "Backed up %zu bytes from %s to %s\n", total, dev_path, backup_path);
    return 0;
}

static void usage(const char *argv0) {
    fprintf(stderr,
            "Usage: %s --backup <path> [options]\n"
            "  --path <dev>          devinfo path (default: %s)\n"
            "  --backup <path>        exclusive pre-write backup file (required)\n"
            "  --gate <path>          gate sentinel path (default: %s)\n"
            "  --slot <0|1>           explicit slot index (0=_a, 1=_b)\n"
            "  --slot-from-cmdline    detect from /proc/cmdline, then /proc/bootconfig\n"
            "  --apply                perform read-modify-write (default: dry-run)\n"
            "  --ignore-gate          skip gate file check (manual debugging only)\n",
            argv0, DEFAULT_DEVINFO_PATH, DEFAULT_GATE_PATH);
}

int main(int argc, char **argv) {
    struct options opt = {
        .dev_path = DEFAULT_DEVINFO_PATH,
        .backup_path = NULL,
        .gate_path = DEFAULT_GATE_PATH,
        .slot = -1,
        .apply = 0,
        .ignore_gate = 0,
    };

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--path") == 0 && i + 1 < argc) {
            opt.dev_path = argv[++i];
        } else if (strcmp(argv[i], "--backup") == 0 && i + 1 < argc) {
            opt.backup_path = argv[++i];
        } else if (strcmp(argv[i], "--gate") == 0 && i + 1 < argc) {
            opt.gate_path = argv[++i];
        } else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) {
            opt.slot = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--slot-from-cmdline") == 0) {
            opt.slot = -1;
        } else if (strcmp(argv[i], "--apply") == 0) {
            opt.apply = 1;
        } else if (strcmp(argv[i], "--ignore-gate") == 0) {
            opt.ignore_gate = 1;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (!opt.backup_path) {
        usage(argv[0]);
        return 2;
    }

    if (!opt.ignore_gate && access(opt.gate_path, F_OK) != 0) {
        fprintf(stderr, "Gate missing (%s); refusing to run.\n", opt.gate_path);
        return 3;
    }

    if (opt.slot < 0) {
        if (detect_slot(&opt.slot) != 0) {
            fprintf(stderr, "Could not detect slot from %s or %s; pass --slot 0|1.\n",
                    CMDLINE_PATH, BOOTCONFIG_PATH);
            return 4;
        }
    }

    if (opt.slot != 0 && opt.slot != 1) {
        fprintf(stderr, "Invalid slot %d (expected 0 or 1).\n", opt.slot);
        return 2;
    }

    if (write_backup(opt.dev_path, opt.backup_path) != 0) {
        return 5;
    }

    int fd = open(opt.dev_path, opt.apply ? (O_RDWR | O_DSYNC) : O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", opt.dev_path, strerror(errno));
        return 6;
    }

    uint8_t hdr[DEVINFO_HEADER_SIZE];
    ssize_t n = pread(fd, hdr, sizeof(hdr), 0);
    if (n != (ssize_t)sizeof(hdr)) {
        fprintf(stderr, "Short/failed read of devinfo header (%zd bytes)\n", n);
        close(fd);
        return 7;
    }

    uint32_t magic = read_le32(hdr + 0);
    uint16_t ver_major = read_le16(hdr + 4);
    uint16_t ver_minor = read_le16(hdr + 6);
    uint32_t version = ((uint32_t)ver_major << 16) | (uint32_t)ver_minor;

    if (magic != DEVINFO_MAGIC || version < 0x00030003U) {
        fprintf(stderr,
                "Refusing write: unexpected devinfo header magic=0x%08x ver=%u.%u\n",
                magic, ver_major, ver_minor);
        close(fd);
        return 8;
    }

    size_t flag_offset = DEVINFO_SLOTS_OFFSET +
                         ((size_t)opt.slot * DEVINFO_SLOT_STRIDE) + 1U;
    uint8_t old_flags = hdr[flag_offset];
    uint8_t new_flags = (uint8_t)(old_flags | SLOT_FLAG_SUCCESSFUL);

    fprintf(stderr,
            "devinfo v%u.%u slot=%d offset=%zu flags: 0x%02x -> 0x%02x (%s)\n",
            ver_major, ver_minor, opt.slot, flag_offset, old_flags, new_flags,
            opt.apply ? "APPLY" : "DRY-RUN");

    if (!opt.apply) {
        close(fd);
        return 0;
    }

    if (new_flags != old_flags) {
        ssize_t w = pwrite(fd, &new_flags, 1, (off_t)flag_offset);
        if (w != 1) {
            fprintf(stderr, "pwrite at offset %zu failed: %s\n", flag_offset, strerror(errno));
            close(fd);
            return 9;
        }
        if (fsync(fd) != 0) {
            fprintf(stderr, "fsync(%s) failed: %s\n", opt.dev_path, strerror(errno));
            close(fd);
            return 10;
        }
    }

    close(fd);
    return 0;
}