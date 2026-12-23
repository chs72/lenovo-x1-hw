/*
 * Lenovo CloudStorage X1 (L-NAS201) Hardware Control Daemon & fnOS Gateway Server
 * Pure C (POSIX + Linux kernel headers), zero external library dependencies.
 *
 * Hardware interfaces (verified on fnOS 1.2.1202 / Linux 6.18):
 *   - Panel LEDs:    /dev/gpiochip0 (INT3453:00) lines 21,22,23,26,29,30,31,32,33,34,39,40,41
 *                    ITE IT8613E SuperIO 0x2E/0x2F LDN 7 (STATUS white solid/off/blink/breath)
 *   - Dual PWM Fans: ITE IT8613E EC 0x0A35/0x0A36 Bank 0
 *                    PWM regs: 0x6B (Fan1), 0x73 (Fan2), 0xA3 (Fan3)
 *                    RPM regs: 0x19:0x0E, 0x1A:0x0F, 0x83:0x82 -> RPM = 1350000 / (cnt * 2)
 *   - Buzzer:        PC Speaker /dev/input/event* (EV_SND / SND_TONE)
 *   - AC Power Loss: Intel Gemini Lake PMC 0xFE043020 bit0 (AFTERG3_EN, 1-byte safe R/W)
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define LED_COUNT 13
#define MAX_CURVE_POINTS 5
#define MAX_IFACES 8

static const uint32_t LED_LINES[LED_COUNT] = {
    21, 22, 23, 26, 29, /* 0..4:  DISK1..DISK5 White */
    30, 31, 32, 33, 34, /* 5..9:  DISK1..DISK5 Orange */
    39,                 /* 10:    STATUS Orange */
    40,                 /* 11:    LAN White */
    41                  /* 12:    LAN Blue */
};

#define IDX_DISK_W(s) (s)         /* s in 0..4 */
#define IDX_DISK_O(s) (5 + (s))   /* s in 0..4 */
#define IDX_SYS_O     10
#define IDX_LAN_W     11
#define IDX_LAN_B     12

typedef enum {
    SYS_WHITE_UNKNOWN = -1,
    SYS_WHITE_OFF = 0,
    SYS_WHITE_ON = 1,
    SYS_WHITE_BLINK = 2,
    SYS_WHITE_BREATH = 3
} sys_white_mode_t;

typedef struct {
    int cpu;
    int hdd;
    int pwm;
} curve_point_t;

typedef struct {
    /* Fan */
    char fan_mode[16];     /* "auto" | "manual" */
    char fan_preset[16];   /* "silent" | "balanced" | "cooling" | "custom" */
    int manual_pwm;
    bool allow_stop;
    int hysteresis;
    int alarm_cpu;
    int alarm_hdd;
    int curve_len;
    curve_point_t curve[MAX_CURVE_POINTS];

    /* LED */
    bool led_enabled;
    char sys_mode[16];     /* "auto" | "solid" | "breath" | "off" */
    bool night_enabled;
    char night_start[8];   /* "HH:MM" */
    char night_end[8];     /* "HH:MM" */

    /* Buzzer */
    bool buzzer_enabled;
    bool alarm_overheat;
    bool startup_beep;

    /* AC Power Loss */
    bool sync_on_boot;
    bool restore_on_ac;
} app_config_t;

typedef struct {
    int slot;
    bool present;
    char device[32];
    char model[64];
    double size_gb;
    bool is_ssd;
    bool standby;
    bool has_temp;
    double temp;
    bool error;
} disk_info_t;

typedef struct {
    char name[32];
    bool up;
    int speed;
} iface_info_t;

typedef struct {
    bool has_cpu_temp;
    double cpu_temp;
    bool has_hdd_max;
    double hdd_max;
    disk_info_t disks[5];
    int fan_rpm[3];
    int fan_pwm[3];
    int target_pwm;
    bool lan_online;
    int iface_count;
    iface_info_t ifaces[MAX_IFACES];
    bool night_active;
    char sys_led_state[24];
    bool pl_supported;
    bool pl_restore_on_ac;
    int pl_raw_byte;
    bool overheat;
    long updated_at;

    /* Detailed hardware sensors */
    bool has_pkg_temp;
    double pkg_temp;
    bool has_core0_temp;
    double core0_temp;
    bool has_core1_temp;
    double core1_temp;
    bool has_gpu_temp;
    double gpu_temp;
    bool has_acpi_temp;
    double acpi_temp;
    double cpu_crit_temp;

    int cpu_freq_mhz[2];
    int gpu_freq_mhz;
    int gpu_min_freq_mhz;
    int gpu_max_freq_mhz;

    bool rapl_supported;
    double rapl_pkg_w;
    double rapl_core_w;
    double rapl_uncore_w;
    double rapl_dram_w;

    bool volt_supported;
    double volt_avcc3;
    double volt_3vsb;
    double volt_vbat;

    /* BIOS Setup state via pre-boot x1_bios_cfg.efi */
    bool bios_has_state;
    char bios_result[32];
    int bios_emmc;          /* 0/1/-1 (0x153) */
    int bios_wol;           /* 0/1/-1 (0x620) */
    int bios_wol_misc;      /* 0/1/-1 (0x151) */
    int bios_power_loss;    /* 0=off,1=on,3=last,-1 (0x61F) */
    int bios_g3_state;      /* 0=S0,1=S5,2=Last,-1 (0x14F) */
    bool bios_has_pending;
    int bios_pend_emmc;
    int bios_pend_wol;
    int bios_pend_power_loss;
    bool bios_pend_readonly;
    bool bios_bootnext_armed;
    bool bios_emmc_live;
    bool bios_emmc_holds_os;
    int it8613_f2;
    int it8613_f4;
} telemetry_t;

typedef struct {
    int freq;
    int duration_ms;
    int repeat;
    int gap_ms;
} beep_req_t;

typedef struct {
    char sys_vendor[64];
    char product_name[96];
    char product_version[32];
    char serial[64];
    char board_vendor[64];
    char board_name[64];
    char board_version[32];
    char bios_vendor[64];
    char bios_version[32];
    char bios_date[32];
    char cpu_model[96];
    bool model_verified;
    bool bios_ami;
    bool sio_verified;
    uint16_t sio_chip_id;
} device_info_t;

static device_info_t g_dev;

/* Global paths & state */
static char g_gateway_prefix[128] = "/app/lenovo_x1_hw";
static char g_socket_path[PATH_MAX] = "/tmp/lenovo_x1_hw.sock";
static char g_config_path[PATH_MAX] = "/tmp/lenovo_x1_hw_config.json";
static char g_static_dir[PATH_MAX] = "./static";
static char g_app_version[32] = "1.0.0";

static volatile sig_atomic_t g_running = 1;
static int g_server_fd = -1;

static pthread_mutex_t g_hw_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;

static int g_gpio_fd = -1;
static uint8_t g_gpio_vals[LED_COUNT];
static bool g_gpio_init_done = false;
static int g_port_fd = -1;
static sys_white_mode_t g_sys_white_mode = SYS_WHITE_UNKNOWN;
static int g_last_pwm = -1;

static app_config_t g_cfg;
static telemetry_t g_tel;

static time_t g_led_override_until = 0;
static bool g_blink_phase = false;
static time_t g_last_alarm_ts = 0;
static int g_current_tier_pwm = 100;

/* ---------------------------------------------------------------------------
 * Presets & Defaults
 * --------------------------------------------------------------------------- */

static void apply_preset_to_cfg(app_config_t *c, const char *preset) {
    if (strcmp(preset, "silent") == 0) {
        snprintf(c->fan_preset, sizeof(c->fan_preset), "silent");
        c->allow_stop = true;
        c->hysteresis = 3;
        c->alarm_cpu = 90;
        c->alarm_hdd = 58;
        c->curve_len = 5;
        c->curve[0] = (curve_point_t){48, 38, 0};
        c->curve[1] = (curve_point_t){56, 43, 40};
        c->curve[2] = (curve_point_t){66, 48, 85};
        c->curve[3] = (curve_point_t){76, 53, 150};
        c->curve[4] = (curve_point_t){85, 57, 255};
    } else if (strcmp(preset, "cooling") == 0) {
        snprintf(c->fan_preset, sizeof(c->fan_preset), "cooling");
        c->allow_stop = false;
        c->hysteresis = 2;
        c->alarm_cpu = 85;
        c->alarm_hdd = 54;
        c->curve_len = 5;
        c->curve[0] = (curve_point_t){40, 33, 80};
        c->curve[1] = (curve_point_t){50, 39, 120};
        c->curve[2] = (curve_point_t){60, 44, 165};
        c->curve[3] = (curve_point_t){70, 49, 215};
        c->curve[4] = (curve_point_t){80, 53, 255};
    } else {
        snprintf(c->fan_preset, sizeof(c->fan_preset), "balanced");
        c->allow_stop = false;
        c->hysteresis = 2;
        c->alarm_cpu = 88;
        c->alarm_hdd = 56;
        c->curve_len = 5;
        c->curve[0] = (curve_point_t){45, 36, 40};
        c->curve[1] = (curve_point_t){55, 42, 75};
        c->curve[2] = (curve_point_t){65, 47, 120};
        c->curve[3] = (curve_point_t){75, 52, 180};
        c->curve[4] = (curve_point_t){84, 56, 255};
    }
}

static void init_default_config(app_config_t *c) {
    memset(c, 0, sizeof(*c));
    snprintf(c->fan_mode, sizeof(c->fan_mode), "auto");
    c->manual_pwm = 100;
    apply_preset_to_cfg(c, "balanced");

    c->led_enabled = true;
    snprintf(c->sys_mode, sizeof(c->sys_mode), "auto");
    c->night_enabled = false;
    snprintf(c->night_start, sizeof(c->night_start), "23:00");
    snprintf(c->night_end, sizeof(c->night_end), "07:00");

    c->buzzer_enabled = true;
    c->alarm_overheat = true;
    c->startup_beep = false;

    c->sync_on_boot = false;
    c->restore_on_ac = false;
}

/* ---------------------------------------------------------------------------
 * Hardware Layer: GPIO, /dev/port SuperIO & EC, Buzzer, PMC AC Power Loss
 * --------------------------------------------------------------------------- */

static void hw_init(void) {
    pthread_mutex_lock(&g_hw_lock);

    /* Open /dev/gpiochip0 and request all 13 LED lines */
    int cfd = open("/dev/gpiochip0", O_RDONLY | O_CLOEXEC);
    if (cfd >= 0) {
        struct gpiohandle_request req;
        memset(&req, 0, sizeof(req));
        for (int i = 0; i < LED_COUNT; i++) {
            req.lineoffsets[i] = LED_LINES[i];
            req.default_values[i] = 0;
        }
        req.flags = GPIOHANDLE_REQUEST_OUTPUT;
        req.lines = LED_COUNT;
        snprintf(req.consumer_label, sizeof(req.consumer_label), "lenovo_x1_hw");
        if (ioctl(cfd, GPIO_GET_LINEHANDLE_IOCTL, &req) == 0) {
            g_gpio_fd = req.fd;
            memset(g_gpio_vals, 0, sizeof(g_gpio_vals));
            g_gpio_init_done = true;
        } else {
            fprintf(stderr, "[WARN] GPIO_GET_LINEHANDLE_IOCTL failed: %s\n", strerror(errno));
        }
        close(cfd);
    } else {
        fprintf(stderr, "[WARN] open /dev/gpiochip0 failed: %s\n", strerror(errno));
    }

    g_port_fd = open("/dev/port", O_RDWR | O_CLOEXEC);
    if (g_port_fd < 0) {
        fprintf(stderr, "[WARN] open /dev/port failed: %s\n", strerror(errno));
    } else {
        /* Verify SuperIO chip ID == 0x8613 (ITE IT8613E) before touching any EC/LED register */
        uint8_t seq[4] = {0x87, 0x01, 0x55, 0x55};
        for (int i = 0; i < 4; i++) (void)pwrite(g_port_fd, &seq[i], 1, 0x2E);
        uint8_t r20 = 0x20, r21 = 0x21, id_hi = 0xFF, id_lo = 0xFF, r02 = 0x02;
        (void)pwrite(g_port_fd, &r20, 1, 0x2E);
        (void)pread(g_port_fd, &id_hi, 1, 0x2F);
        (void)pwrite(g_port_fd, &r21, 1, 0x2E);
        (void)pread(g_port_fd, &id_lo, 1, 0x2F);
        (void)pwrite(g_port_fd, &r02, 1, 0x2E);
        (void)pwrite(g_port_fd, &r02, 1, 0x2F);

        uint16_t cid = ((uint16_t)id_hi << 8) | (uint16_t)id_lo;
        g_dev.sio_chip_id = cid;
        if (cid == 0x8613) {
            g_dev.sio_verified = true;
        } else {
            fprintf(stderr, "[WARN] SuperIO chip ID mismatch: 0x%04X (expected 0x8613), disabling /dev/port access\n", cid);
            g_dev.sio_verified = false;
            close(g_port_fd);
            g_port_fd = -1;
        }
    }

    pthread_mutex_unlock(&g_hw_lock);
}

static void hw_close(void) {
    pthread_mutex_lock(&g_hw_lock);
    if (g_gpio_fd >= 0) {
        struct gpiohandle_data d;
        memset(&d, 0, sizeof(d));
        (void)ioctl(g_gpio_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &d);
        close(g_gpio_fd);
        g_gpio_fd = -1;
    }
    if (g_port_fd >= 0) {
        close(g_port_fd);
        g_port_fd = -1;
    }
    pthread_mutex_unlock(&g_hw_lock);
}

static inline void port_outb(uint16_t port, uint8_t val) {
    if (g_port_fd >= 0) {
        (void)pwrite(g_port_fd, &val, 1, (off_t)port);
    }
}

static inline uint8_t port_inb(uint16_t port) {
    uint8_t val = 0xFF;
    if (g_port_fd >= 0) {
        (void)pread(g_port_fd, &val, 1, (off_t)port);
    }
    return val;
}

static void sio_enter(void) {
    port_outb(0x2E, 0x87);
    port_outb(0x2E, 0x01);
    port_outb(0x2E, 0x55);
    port_outb(0x2E, 0x55);
}

static void sio_exit(void) {
    port_outb(0x2E, 0x02);
    port_outb(0x2F, 0x02);
}

static uint8_t sio_read(uint8_t reg) {
    port_outb(0x2E, reg);
    return port_inb(0x2F);
}

static void sio_write(uint8_t reg, uint8_t val) {
    port_outb(0x2E, reg);
    port_outb(0x2F, val);
}

static void sio_andor(uint8_t reg, uint8_t mask, uint8_t orv) {
    uint8_t v = sio_read(reg);
    sio_write(reg, (uint8_t)((v & mask) | orv));
}

static void hw_set_sys_white(sys_white_mode_t mode) {
    pthread_mutex_lock(&g_hw_lock);
    if (g_port_fd < 0 || mode == g_sys_white_mode) {
        pthread_mutex_unlock(&g_hw_lock);
        return;
    }
    sio_enter();
    sio_write(0x07, 0x07); /* LDN 7 */
    sio_andor(0x25, 0xFE, 0x01);
    sio_andor(0xC0, 0xFE, 0x00);
    if (mode == SYS_WHITE_ON) {
        sio_write(0xF8, 0x00);
        sio_andor(0xB0, 0xFE, 0x00);
        sio_write(0xDB, 0x00);
    } else if (mode == SYS_WHITE_OFF) {
        sio_write(0xF8, 0x00);
        sio_andor(0xB0, 0xFE, 0x01);
        sio_write(0xDB, 0x00);
    } else if (mode == SYS_WHITE_BLINK) {
        sio_write(0xDB, 0x00);
        sio_write(0xF8, 0x08);
        sio_write(0xF9, 0x08);
    } else if (mode == SYS_WHITE_BREATH) {
        sio_write(0xF8, 0x08);
        sio_write(0xDB, 0xC4);
    }
    sio_exit();
    g_sys_white_mode = mode;
    pthread_mutex_unlock(&g_hw_lock);
}

static void hw_apply_gpio_leds(const uint8_t vals[LED_COUNT]) {
    pthread_mutex_lock(&g_hw_lock);
    if (g_gpio_fd < 0) {
        pthread_mutex_unlock(&g_hw_lock);
        return;
    }
    if (g_gpio_init_done && memcmp(vals, g_gpio_vals, LED_COUNT) == 0) {
        pthread_mutex_unlock(&g_hw_lock);
        return;
    }
    struct gpiohandle_data d;
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < LED_COUNT; i++) {
        d.values[i] = vals[i] ? 1 : 0;
    }
    if (ioctl(g_gpio_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &d) == 0) {
        memcpy(g_gpio_vals, vals, LED_COUNT);
    }
    pthread_mutex_unlock(&g_hw_lock);
}

static uint8_t ec_read_locked(uint8_t reg, uint8_t old_4e) {
    port_outb(0x0A35, 0x4E);
    port_outb(0x0A36, (uint8_t)(old_4e & 0xF8));
    port_outb(0x0A35, reg);
    return port_inb(0x0A36);
}

static void ec_write_locked(uint8_t reg, uint8_t val, uint8_t old_4e) {
    port_outb(0x0A35, 0x4E);
    port_outb(0x0A36, (uint8_t)(old_4e & 0xF8));
    port_outb(0x0A35, reg);
    port_outb(0x0A36, val);
}

static void hw_read_fans(int rpm[3], int pwm[3]) {
    for (int i = 0; i < 3; i++) {
        rpm[i] = 0;
        pwm[i] = 0;
    }
    pthread_mutex_lock(&g_hw_lock);
    if (g_port_fd < 0) {
        pthread_mutex_unlock(&g_hw_lock);
        return;
    }
    port_outb(0x0A35, 0x4E);
    uint8_t old_4e = port_inb(0x0A36);

    static const uint8_t msb_regs[3] = {0x19, 0x1A, 0x83};
    static const uint8_t lsb_regs[3] = {0x0E, 0x0F, 0x82};
    for (int i = 0; i < 3; i++) {
        uint16_t cnt = ((uint16_t)ec_read_locked(msb_regs[i], old_4e) << 8) |
                        (uint16_t)ec_read_locked(lsb_regs[i], old_4e);
        if (cnt == 0 || cnt == 0xFFFF) {
            rpm[i] = 0;
        } else {
            rpm[i] = 1350000 / ((int)cnt * 2);
        }
    }
    pwm[0] = ec_read_locked(0x6B, old_4e);
    pwm[1] = ec_read_locked(0x73, old_4e);
    pwm[2] = ec_read_locked(0xA3, old_4e);

    port_outb(0x0A35, 0x4E);
    port_outb(0x0A36, old_4e);
    pthread_mutex_unlock(&g_hw_lock);
}

static void hw_read_voltages(bool *supported, double *avcc3, double *vsb3, double *vbat) {
    *supported = false;
    *avcc3 = 0.0;
    *vsb3 = 0.0;
    *vbat = 0.0;
    pthread_mutex_lock(&g_hw_lock);
    if (g_port_fd < 0) {
        pthread_mutex_unlock(&g_hw_lock);
        return;
    }
    port_outb(0x0A35, 0x4E);
    uint8_t old_4e = port_inb(0x0A36);

    /* IT8613E internal 2x scaled channels, LSB = 11 mV -> raw * 0.022 V */
    uint8_t r_vsb3 = ec_read_locked(0x27, old_4e);
    uint8_t r_vbat = ec_read_locked(0x28, old_4e);
    uint8_t r_avcc3 = ec_read_locked(0x2F, old_4e);

    port_outb(0x0A35, 0x4E);
    port_outb(0x0A36, old_4e);
    pthread_mutex_unlock(&g_hw_lock);

    if (r_avcc3 != 0xFF && r_vsb3 != 0xFF && r_vbat != 0xFF) {
        *supported = true;
        *vsb3 = r_vsb3 * 0.022;
        *vbat = r_vbat * 0.022;
        *avcc3 = r_avcc3 * 0.022;
    }
}

static void hw_write_fan_pwm_raw(int pwm_val) {
    pthread_mutex_lock(&g_hw_lock);
    if (g_port_fd >= 0) {
        port_outb(0x0A35, 0x4E);
        uint8_t old_4e = port_inb(0x0A36);
        ec_write_locked(0x16, 0x00, old_4e);
        ec_write_locked(0x17, 0x00, old_4e);
        ec_write_locked(0x1F, 0x00, old_4e);
        ec_write_locked(0x6B, (uint8_t)pwm_val, old_4e);
        ec_write_locked(0x73, (uint8_t)pwm_val, old_4e);
        ec_write_locked(0xA3, (uint8_t)pwm_val, old_4e);
        port_outb(0x0A35, 0x4E);
        port_outb(0x0A36, old_4e);
        g_last_pwm = pwm_val;
    }
    pthread_mutex_unlock(&g_hw_lock);
}

static void hw_set_fan_pwm(int pwm_val, bool kickstart) {
    if (pwm_val < 0) pwm_val = 0;
    if (pwm_val > 255) pwm_val = 255;

    bool need_kick = false;
    if (kickstart && pwm_val > 0 && pwm_val < 65) {
        int r[3], p[3];
        hw_read_fans(r, p);
        if (r[0] == 0 || r[1] == 0) {
            need_kick = true;
        }
    }
    if (need_kick) {
        hw_write_fan_pwm_raw(75);
        usleep(1500000);
    }
    hw_write_fan_pwm_raw(pwm_val);
}

/* --- Buzzer --- */
static bool find_pcspkr_dev(char *out, size_t out_sz) {
    DIR *d = opendir("/sys/class/input");
    if (!d) return false;
    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        char npath[PATH_MAX];
        snprintf(npath, sizeof(npath), "/sys/class/input/%s/device/name", ent->d_name);
        FILE *f = fopen(npath, "r");
        if (!f) continue;
        char buf[128] = {0};
        if (fgets(buf, sizeof(buf), f)) {
            if (strstr(buf, "PC Speaker") != NULL) {
                snprintf(out, out_sz, "/dev/input/%s", ent->d_name);
                found = true;
            }
        }
        fclose(f);
        if (found) break;
    }
    closedir(d);
    return found;
}

static bool hw_beep_sync(int freq, int duration_ms, int repeat, int gap_ms, char *err_buf, size_t err_sz) {
    char dev[64] = {0};
    if (!find_pcspkr_dev(dev, sizeof(dev))) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "PC Speaker 设备未找到");
        return false;
    }
    if (freq < 100) freq = 100;
    if (freq > 8000) freq = 8000;
    if (duration_ms < 20) duration_ms = 20;
    if (duration_ms > 2000) duration_ms = 2000;
    if (repeat < 1) repeat = 1;
    if (repeat > 8) repeat = 8;
    if (gap_ms < 20) gap_ms = 20;
    if (gap_ms > 1000) gap_ms = 1000;

    int fd = open(dev, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "打开 %s 失败: %s", dev, strerror(errno));
        return false;
    }
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_SND;
    ev.code = SND_TONE;
    for (int i = 0; i < repeat; i++) {
        ev.value = freq;
        (void)write(fd, &ev, sizeof(ev));
        usleep((useconds_t)duration_ms * 1000);
        ev.value = 0;
        (void)write(fd, &ev, sizeof(ev));
        if (i + 1 < repeat) {
            usleep((useconds_t)gap_ms * 1000);
        }
    }
    close(fd);
    if (err_buf && err_sz) snprintf(err_buf, err_sz, "%s", dev);
    return true;
}

static void *beep_thread_fn(void *arg) {
    beep_req_t *r = (beep_req_t *)arg;
    hw_beep_sync(r->freq, r->duration_ms, r->repeat, r->gap_ms, NULL, 0);
    free(r);
    return NULL;
}

static void hw_beep_async(int freq, int duration_ms, int repeat, int gap_ms) {
    beep_req_t *r = (beep_req_t *)malloc(sizeof(beep_req_t));
    if (!r) return;
    r->freq = freq;
    r->duration_ms = duration_ms;
    r->repeat = repeat;
    r->gap_ms = gap_ms;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, beep_thread_fn, r) != 0) {
        free(r);
    }
    pthread_attr_destroy(&attr);
}

/* --- AC Power Loss (Intel PMC 0xFE043020 bit0 AFTERG3_EN, 1-byte safe) --- */
static bool hw_get_power_loss(bool *restore_on_ac, int *raw_byte) {
    pthread_mutex_lock(&g_hw_lock);
    int fd = open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC);
    if (fd < 0) {
        pthread_mutex_unlock(&g_hw_lock);
        return false;
    }
    void *base = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0xFE043000);
    close(fd);
    if (base == MAP_FAILED) {
        pthread_mutex_unlock(&g_hw_lock);
        return false;
    }
    volatile uint8_t *reg = (volatile uint8_t *)base + 0x20;
    uint8_t b = *reg;
    munmap(base, 4096);
    pthread_mutex_unlock(&g_hw_lock);
    if (restore_on_ac) *restore_on_ac = ((b & 1) == 0);
    if (raw_byte) *raw_byte = (int)b;
    return true;
}

static bool hw_set_power_loss(bool restore_on_ac, int *raw_byte_out) {
    pthread_mutex_lock(&g_hw_lock);
    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) {
        pthread_mutex_unlock(&g_hw_lock);
        return false;
    }
    void *base = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0xFE043000);
    close(fd);
    if (base == MAP_FAILED) {
        pthread_mutex_unlock(&g_hw_lock);
        return false;
    }
    volatile uint8_t *reg = (volatile uint8_t *)base + 0x20;
    uint8_t orig = *reg;
    uint8_t nv = (uint8_t)((orig & 0xFE) | (restore_on_ac ? 0 : 1));
    *reg = nv;
    uint8_t verify = *reg;
    munmap(base, 4096);
    pthread_mutex_unlock(&g_hw_lock);
    if (raw_byte_out) *raw_byte_out = (int)verify;
    return (((verify & 1) == 0) == restore_on_ac);
}

/* --- IT8613E LDN 4 Hardware Power Loss Registers (0xF2 / 0xF4, from JWSmi 0x3cc) --- */
static void hw_read_it8613_power_loss(int *out_f2, int *out_f4) {
    *out_f2 = -1;
    *out_f4 = -1;
    pthread_mutex_lock(&g_hw_lock);
    if (g_port_fd >= 0) {
        sio_enter();
        sio_write(0x07, 0x04);
        *out_f2 = (int)sio_read(0xF2);
        *out_f4 = (int)sio_read(0xF4);
        sio_exit();
    }
    pthread_mutex_unlock(&g_hw_lock);
}

static void hw_write_it8613_power_loss(int mode) {
    /* mode: 0=Off, 1=On, 3=Last State */
    pthread_mutex_lock(&g_hw_lock);
    if (g_port_fd >= 0) {
        sio_enter();
        sio_write(0x07, 0x04);
        uint8_t f2 = sio_read(0xF2);
        sio_write(0xF2, (uint8_t)(f2 & 0xDF));
        uint8_t f4 = sio_read(0xF4);
        if (mode == 0) {
            sio_write(0xF4, (uint8_t)(f4 | 0x70));
        } else {
            sio_write(0xF4, (uint8_t)((f4 & 0xBF) | 0x30));
        }
        sio_exit();
    }
    pthread_mutex_unlock(&g_hw_lock);
}

/* --- BIOS Setup Pre-Boot UEFI Tool Integration (/boot/efi/EFI/lenovo_x1/) --- */
#define EFI_DIR_PATH     "/boot/efi/EFI/lenovo_x1"
#define EFI_BIN_PATH     "/boot/efi/EFI/lenovo_x1/x1_bios_cfg.efi"
#define EFI_STATE_PATH   "/boot/efi/EFI/lenovo_x1/state.cfg"
#define EFI_PENDING_PATH "/boot/efi/EFI/lenovo_x1/pending.cfg"

static bool check_emmc_holds_os(void) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return false;
    char line[512];
    bool holds = false;
    while (fgets(line, sizeof(line), f)) {
        char dev[128] = {0}, mnt[128] = {0};
        if (sscanf(line, "%127s %127s", dev, mnt) == 2) {
            if (strstr(dev, "mmcblk0") != NULL &&
                (strcmp(mnt, "/") == 0 || strcmp(mnt, "/boot") == 0 || strcmp(mnt, "/boot/efi") == 0)) {
                holds = true;
                break;
            }
        }
    }
    fclose(f);
    return holds;
}

static bool bios_find_boot_entry(char *entry_out, size_t entry_sz, bool *bootnext_armed) {
    if (entry_out && entry_sz > 0) entry_out[0] = '\0';
    if (bootnext_armed) *bootnext_armed = false;

    FILE *fp = popen("efibootmgr 2>/dev/null", "r");
    if (!fp) return false;
    char line[512];
    char bootnext[16] = {0};
    char found[16] = {0};
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "BootNext:", 9) == 0) {
            sscanf(line + 9, " %15s", bootnext);
        } else if (strstr(line, "LenovoX1-BIOS-Cfg") != NULL && strncmp(line, "Boot", 4) == 0) {
            if (isxdigit((unsigned char)line[4]) && isxdigit((unsigned char)line[5]) &&
                isxdigit((unsigned char)line[6]) && isxdigit((unsigned char)line[7])) {
                memcpy(found, line + 4, 4);
                found[4] = '\0';
            }
        }
    }
    pclose(fp);

    if (found[0]) {
        if (entry_out && entry_sz > 0) snprintf(entry_out, entry_sz, "%s", found);
        if (bootnext_armed && bootnext[0] && strcasecmp(bootnext, found) == 0) *bootnext_armed = true;
        return true;
    }
    return false;
}

static void parse_hex_kv_file(const char *path, void (*cb)(const char *k, const char *v, void *ctx), void *ctx) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        while (*k && isspace((unsigned char)*k)) k++;
        size_t vl = strlen(v);
        while (vl > 0 && isspace((unsigned char)v[vl - 1])) v[--vl] = '\0';
        cb(k, v, ctx);
    }
    fclose(f);
}

static void state_kv_cb(const char *k, const char *v, void *ctx) {
    telemetry_t *t = (telemetry_t *)ctx;
    if (strcmp(k, "RESULT") == 0) {
        snprintf(t->bios_result, sizeof(t->bios_result), "%s", v);
        t->bios_has_state = true;
    } else if (strcmp(k, "0153") == 0) {
        t->bios_emmc = (int)strtol(v, NULL, 16);
    } else if (strcmp(k, "0620") == 0) {
        t->bios_wol = (int)strtol(v, NULL, 16);
    } else if (strcmp(k, "0151") == 0) {
        t->bios_wol_misc = (int)strtol(v, NULL, 16);
    } else if (strcmp(k, "061F") == 0) {
        t->bios_power_loss = (int)strtol(v, NULL, 16);
    } else if (strcmp(k, "014F") == 0) {
        t->bios_g3_state = (int)strtol(v, NULL, 16);
    }
}

static void pending_kv_cb(const char *k, const char *v, void *ctx) {
    telemetry_t *t = (telemetry_t *)ctx;
    t->bios_has_pending = true;
    if (strcmp(k, "READONLY") == 0) {
        t->bios_pend_readonly = true;
    } else if (strcmp(k, "0153") == 0) {
        t->bios_pend_emmc = (int)strtol(v, NULL, 16);
    } else if (strcmp(k, "0620") == 0) {
        t->bios_pend_wol = (int)strtol(v, NULL, 16);
    } else if (strcmp(k, "061F") == 0) {
        t->bios_pend_power_loss = (int)strtol(v, NULL, 16);
    }
}

static void read_bios_telemetry(telemetry_t *dst) {
    dst->bios_has_state = false;
    dst->bios_result[0] = '\0';
    dst->bios_emmc = -1;
    dst->bios_wol = -1;
    dst->bios_wol_misc = -1;
    dst->bios_power_loss = -1;
    dst->bios_g3_state = -1;
    dst->bios_has_pending = false;
    dst->bios_pend_emmc = -1;
    dst->bios_pend_wol = -1;
    dst->bios_pend_power_loss = -1;
    dst->bios_pend_readonly = false;
    dst->bios_bootnext_armed = false;
    dst->bios_emmc_live = (access("/dev/mmcblk0", F_OK) == 0);
    dst->bios_emmc_holds_os = check_emmc_holds_os();

    hw_read_it8613_power_loss(&dst->it8613_f2, &dst->it8613_f4);
    parse_hex_kv_file(EFI_STATE_PATH, state_kv_cb, dst);
    parse_hex_kv_file(EFI_PENDING_PATH, pending_kv_cb, dst);
    bios_find_boot_entry(NULL, 0, &dst->bios_bootnext_armed);
}

static bool bios_ensure_efi_ready(char *entry_out, size_t entry_sz, char *err_msg, size_t err_sz) {
    /* Sync bundled x1_bios_cfg.efi into /boot/efi/EFI/lenovo_x1/ if needed */
    mkdir(EFI_DIR_PATH, 0700);
    char src_path[PATH_MAX];
    snprintf(src_path, sizeof(src_path), "%s/../x1_bios_cfg.efi", g_static_dir);
    struct stat st_src, st_dst;
    if (stat(src_path, &st_src) == 0 && st_src.st_size > 1024) {
        if (stat(EFI_BIN_PATH, &st_dst) != 0 || st_dst.st_size != st_src.st_size) {
            FILE *fi = fopen(src_path, "rb");
            FILE *fo = fopen(EFI_BIN_PATH, "wb");
            if (fi && fo) {
                char cpbuf[4096];
                size_t rd;
                while ((rd = fread(cpbuf, 1, sizeof(cpbuf), fi)) > 0) fwrite(cpbuf, 1, rd, fo);
                fflush(fo);
            }
            if (fi) fclose(fi);
            if (fo) fclose(fo);
        }
    }
    if (access(EFI_BIN_PATH, F_OK) != 0) {
        snprintf(err_msg, err_sz, "未找到 %s", EFI_BIN_PATH);
        return false;
    }

    if (bios_find_boot_entry(entry_out, entry_sz, NULL)) {
        return true;
    }

    /* Register entry dynamically from /boot/efi mount while preserving original BootOrder */
    int rc = system(
        "SRC=$(findmnt -n -o SOURCE /boot/efi 2>/dev/null | head -n 1); "
        "[ -n \"$SRC\" ] || exit 1; "
        "BASE=$(basename \"$SRC\"); "
        "PK=$(lsblk -n -o PKNAME \"$SRC\" 2>/dev/null | head -n 1); "
        "PART=$(cat \"/sys/class/block/$BASE/partition\" 2>/dev/null); "
        "[ -n \"$PK\" ] && [ -n \"$PART\" ] || exit 1; "
        "ORIG=$(efibootmgr | awk '/^BootOrder:/ {print $2}'); "
        "efibootmgr -c -d \"/dev/$PK\" -p \"$PART\" -L 'LenovoX1-BIOS-Cfg' -l '\\EFI\\lenovo_x1\\x1_bios_cfg.efi' >/dev/null 2>&1 && "
        "[ -n \"$ORIG\" ] && efibootmgr -o \"$ORIG\" >/dev/null 2>&1"
    );
    (void)rc;
    if (!bios_find_boot_entry(entry_out, entry_sz, NULL)) {
        snprintf(err_msg, err_sz, "注册启动项失败，请确认系统为 UEFI 引导且已挂载 /boot/efi");
        return false;
    }
    return true;
}

static bool bios_cancel_pending(void) {
    unlink(EFI_PENDING_PATH);
    int rc = system(
        "efibootmgr -N >/dev/null 2>&1 || ("
        "chattr -i /sys/firmware/efi/efivars/BootNext-8be4df61-93ca-11d2-aa0d-00e098032b8c 2>/dev/null; "
        "rm -f /sys/firmware/efi/efivars/BootNext-8be4df61-93ca-11d2-aa0d-00e098032b8c)"
    );
    (void)rc;
    sync();
    return true;
}

static bool bios_queue_update(bool has_emmc, int emmc_val,
                              bool has_wol, int wol_val,
                              bool has_pl, int pl_val,
                              bool readonly_only,
                              bool *armed_out, char *msg_out, size_t msg_sz) {
    *armed_out = false;
    if (!g_dev.model_verified || !g_dev.bios_ami) {
        snprintf(msg_out, msg_sz, "机型或 BIOS 厂商校验未通过，已禁止修改固件设置");
        return false;
    }
    telemetry_t cur;
    memset(&cur, 0, sizeof(cur));
    read_bios_telemetry(&cur);

    if (has_emmc && emmc_val == 0 && cur.bios_emmc_holds_os) {
        snprintf(msg_out, msg_sz, "检测到当前系统运行在 eMMC 上，已拦截关闭操作");
        return false;
    }

    /* Merge with existing pending items if any */
    int target_emmc = cur.bios_pend_emmc;
    int target_wol  = cur.bios_pend_wol;
    int target_pl   = cur.bios_pend_power_loss;

    if (has_emmc) target_emmc = emmc_val;
    if (has_wol)  target_wol  = wol_val;
    if (has_pl)   target_pl   = pl_val;

    /* Drop items that already match confirmed BIOS state */
    if (cur.bios_has_state) {
        if (target_emmc >= 0 && cur.bios_emmc == target_emmc) target_emmc = -1;
        if (target_wol  >= 0 && cur.bios_wol  == target_wol && cur.bios_wol_misc == target_wol) target_wol = -1;
        if (target_pl   >= 0 && cur.bios_power_loss == target_pl) target_pl = -1;
    }

    /* Also immediately sync IT8613E + PMC hardware state for Power Loss */
    if (has_pl) {
        hw_write_it8613_power_loss(pl_val);
        (void)hw_set_power_loss(pl_val != 0, NULL);
    }

    if (!readonly_only && target_emmc < 0 && target_wol < 0 && target_pl < 0) {
        bios_cancel_pending();
        snprintf(msg_out, msg_sz, "已与当前 BIOS 设置一致，无需重启");
        return true;
    }

    char entry[16] = {0};
    if (!bios_ensure_efi_ready(entry, sizeof(entry), msg_out, msg_sz)) {
        return false;
    }

    FILE *f = fopen(EFI_PENDING_PATH, "w");
    if (!f) {
        snprintf(msg_out, msg_sz, "写入 %s 失败: %s", EFI_PENDING_PATH, strerror(errno));
        return false;
    }
    if (readonly_only) {
        fprintf(f, "READONLY=1\n");
    } else {
        if (target_emmc >= 0) {
            fprintf(f, "0153=%02X\n", target_emmc & 0xFF);
        }
        if (target_wol >= 0) {
            fprintf(f, "0620=%02X\n", target_wol & 0xFF);
            fprintf(f, "0151=%02X\n", target_wol & 0xFF);
        }
        if (target_pl >= 0) {
            int g3 = (target_pl == 0) ? 1 : ((target_pl == 1) ? 0 : 2);
            fprintf(f, "061F=%02X\n", target_pl & 0xFF);
            fprintf(f, "014F=%02X\n", g3 & 0xFF);
        }
    }
    fflush(f);
    fclose(f);
    sync();

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "efibootmgr -n %s >/dev/null 2>&1", entry);
    if (system(cmd) != 0) {
        snprintf(msg_out, msg_sz, "设置 efibootmgr BootNext 失败");
        return false;
    }
    *armed_out = true;
    snprintf(msg_out, msg_sz, readonly_only ? "已预约下次重启同步 BIOS 快照" : "已写入待生效队列，重启后自动应用到 BIOS");
    return true;
}

/* ---------------------------------------------------------------------------
 * System Telemetry (CPU, SATA Disks w/o waking standby, Network)
 * --------------------------------------------------------------------------- */

static bool read_file_str(const char *path, char *buf, size_t sz) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        buf[--n] = '\0';
    }
    return true;
}

static void read_dmi_field(const char *name, char *dst, size_t sz) {
    char p[128];
    snprintf(p, sizeof(p), "/sys/class/dmi/id/%s", name);
    dst[0] = '\0';
    (void)read_file_str(p, dst, sz);
}

static void read_cpu_model_name(char *dst, size_t sz) {
    dst[0] = '\0';
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "model name", 10) == 0) {
            char *col = strchr(line, ':');
            if (col) {
                col++;
                while (*col == ' ' || *col == '\t') col++;
                size_t i = 0;
                while (*col && *col != '\n' && *col != '\r' && i + 1 < sz) {
                    if (strncmp(col, "(R)", 3) == 0) { col += 3; continue; }
                    if (strncmp(col, "(TM)", 4) == 0) { col += 4; continue; }
                    if (*col == ' ' && i > 0 && dst[i - 1] == ' ') { col++; continue; }
                    dst[i++] = *col++;
                }
                while (i > 0 && dst[i - 1] == ' ') i--;
                dst[i] = '\0';
            }
            break;
        }
    }
    fclose(f);
}

static bool load_and_verify_device(device_info_t *d) {
    memset(d, 0, sizeof(*d));
    read_dmi_field("sys_vendor", d->sys_vendor, sizeof(d->sys_vendor));
    read_dmi_field("product_name", d->product_name, sizeof(d->product_name));
    read_dmi_field("product_version", d->product_version, sizeof(d->product_version));
    read_dmi_field("product_serial", d->serial, sizeof(d->serial));
    read_dmi_field("board_vendor", d->board_vendor, sizeof(d->board_vendor));
    read_dmi_field("board_name", d->board_name, sizeof(d->board_name));
    read_dmi_field("board_version", d->board_version, sizeof(d->board_version));
    if (!d->serial[0]) {
        read_dmi_field("board_serial", d->serial, sizeof(d->serial));
    }
    read_dmi_field("bios_vendor", d->bios_vendor, sizeof(d->bios_vendor));
    read_dmi_field("bios_version", d->bios_version, sizeof(d->bios_version));
    read_dmi_field("bios_date", d->bios_date, sizeof(d->bios_date));
    read_cpu_model_name(d->cpu_model, sizeof(d->cpu_model));

    bool is_lenovo = (strcasestr(d->sys_vendor, "lenovo") != NULL) ||
                     (strcasestr(d->board_vendor, "lenovo") != NULL);
    bool is_x1 = (strcasestr(d->product_name, "CloudStorage X1") != NULL);
    if (!is_x1 && strcasecmp(d->board_name, "X1") == 0) {
        if (!strcasestr(d->product_name, "ThinkPad") &&
            !strcasestr(d->product_name, "Yoga") &&
            !strcasestr(d->product_name, "Legion") &&
            !strcasestr(d->product_name, "IdeaPad")) {
            is_x1 = true;
        }
    }
    d->bios_ami = (strcasestr(d->bios_vendor, "American Megatrends") != NULL);
    d->model_verified = (is_lenovo && is_x1 && d->bios_ami);
    return d->model_verified;
}

static bool read_cpu_temp(double *out_temp) {
    DIR *d = opendir("/sys/class/hwmon");
    double best = -100.0;
    bool ok = false;
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strncmp(ent->d_name, "hwmon", 5) != 0) continue;
            char p[PATH_MAX], name[64];
            snprintf(p, sizeof(p), "/sys/class/hwmon/%s/name", ent->d_name);
            if (!read_file_str(p, name, sizeof(name)) || strcmp(name, "coretemp") != 0) continue;
            for (int i = 1; i <= 8; i++) {
                char tp[PATH_MAX], tb[32];
                snprintf(tp, sizeof(tp), "/sys/class/hwmon/%s/temp%d_input", ent->d_name, i);
                if (read_file_str(tp, tb, sizeof(tb))) {
                    long v = strtol(tb, NULL, 10);
                    if (v > 0 && v < 130000) {
                        double t = v / 1000.0;
                        if (!ok || t > best) {
                            best = t;
                            ok = true;
                        }
                    }
                }
            }
        }
        closedir(d);
    }
    if (ok) {
        *out_temp = best;
        return true;
    }
    const char *zones[2] = {"/sys/class/thermal/thermal_zone1/temp", "/sys/class/thermal/thermal_zone0/temp"};
    for (int i = 0; i < 2; i++) {
        char tb[32];
        if (read_file_str(zones[i], tb, sizeof(tb))) {
            long v = strtol(tb, NULL, 10);
            if (v > 0 && v < 130000) {
                *out_temp = v / 1000.0;
                return true;
            }
        }
    }
    return false;
}

static void read_detailed_temps_and_freqs(telemetry_t *dst) {
    dst->has_pkg_temp = false;
    dst->has_core0_temp = false;
    dst->has_core1_temp = false;
    dst->has_gpu_temp = false;
    dst->has_acpi_temp = false;
    dst->cpu_crit_temp = 105.0;
    dst->cpu_freq_mhz[0] = -1;
    dst->cpu_freq_mhz[1] = -1;
    dst->gpu_freq_mhz = -1;
    dst->gpu_min_freq_mhz = 100;
    dst->gpu_max_freq_mhz = 650;

    DIR *d = opendir("/sys/class/hwmon");
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strncmp(ent->d_name, "hwmon", 5) != 0) continue;
            char p[PATH_MAX], name[64], tb[64];
            snprintf(p, sizeof(p), "/sys/class/hwmon/%s/name", ent->d_name);
            if (!read_file_str(p, name, sizeof(name))) continue;

            if (strcmp(name, "coretemp") == 0) {
                snprintf(p, sizeof(p), "/sys/class/hwmon/%s/temp1_input", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) {
                    long v = strtol(tb, NULL, 10);
                    if (v > 0 && v < 130000) { dst->pkg_temp = v / 1000.0; dst->has_pkg_temp = true; }
                }
                snprintf(p, sizeof(p), "/sys/class/hwmon/%s/temp2_input", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) {
                    long v = strtol(tb, NULL, 10);
                    if (v > 0 && v < 130000) { dst->core0_temp = v / 1000.0; dst->has_core0_temp = true; }
                }
                snprintf(p, sizeof(p), "/sys/class/hwmon/%s/temp3_input", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) {
                    long v = strtol(tb, NULL, 10);
                    if (v > 0 && v < 130000) { dst->core1_temp = v / 1000.0; dst->has_core1_temp = true; }
                }
                snprintf(p, sizeof(p), "/sys/class/hwmon/%s/temp1_crit", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) {
                    long v = strtol(tb, NULL, 10);
                    if (v > 50000 && v < 130000) dst->cpu_crit_temp = v / 1000.0;
                }
            } else if (strcmp(name, "i915") == 0) {
                snprintf(p, sizeof(p), "/sys/class/hwmon/%s/temp1_input", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) {
                    long v = strtol(tb, NULL, 10);
                    if (v > 0 && v < 130000) { dst->gpu_temp = v / 1000.0; dst->has_gpu_temp = true; }
                }
            } else if (strcmp(name, "acpitz") == 0) {
                snprintf(p, sizeof(p), "/sys/class/hwmon/%s/temp1_input", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) {
                    long v = strtol(tb, NULL, 10);
                    if (v > 0 && v < 130000) { dst->acpi_temp = v / 1000.0; dst->has_acpi_temp = true; }
                }
            }
        }
        closedir(d);
    }

    for (int i = 0; i < 2; i++) {
        char p[PATH_MAX], tb[32];
        snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", i);
        if (read_file_str(p, tb, sizeof(tb))) {
            long khz = strtol(tb, NULL, 10);
            if (khz > 0) dst->cpu_freq_mhz[i] = (int)(khz / 1000);
        }
    }

    DIR *drm = opendir("/sys/class/drm");
    if (drm) {
        struct dirent *ent;
        while ((ent = readdir(drm)) != NULL) {
            if (strncmp(ent->d_name, "card", 4) != 0 || strchr(ent->d_name, '-') != NULL) continue;
            char p[PATH_MAX], tb[32];
            snprintf(p, sizeof(p), "/sys/class/drm/%s/gt_cur_freq_mhz", ent->d_name);
            if (read_file_str(p, tb, sizeof(tb))) {
                dst->gpu_freq_mhz = atoi(tb);
                snprintf(p, sizeof(p), "/sys/class/drm/%s/gt_min_freq_mhz", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) dst->gpu_min_freq_mhz = atoi(tb);
                snprintf(p, sizeof(p), "/sys/class/drm/%s/gt_max_freq_mhz", ent->d_name);
                if (read_file_str(p, tb, sizeof(tb))) dst->gpu_max_freq_mhz = atoi(tb);
                break;
            }
        }
        closedir(drm);
    }
}

static double monotonic_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool read_rapl_uj(const char *path, unsigned long long *out) {
    char buf[64];
    if (!read_file_str(path, buf, sizeof(buf))) return false;
    *out = strtoull(buf, NULL, 10);
    return true;
}

static void sample_rapl_power(bool *supported, double *pkg_w, double *core_w, double *uncore_w, double *dram_w) {
    static const char *paths[4] = {
        "/sys/class/powercap/intel-rapl:0/energy_uj",
        "/sys/class/powercap/intel-rapl:0:0/energy_uj",
        "/sys/class/powercap/intel-rapl:0:1/energy_uj",
        "/sys/class/powercap/intel-rapl:0:2/energy_uj"
    };
    static const char *max_paths[4] = {
        "/sys/class/powercap/intel-rapl:0/max_energy_range_uj",
        "/sys/class/powercap/intel-rapl:0:0/max_energy_range_uj",
        "/sys/class/powercap/intel-rapl:0:1/max_energy_range_uj",
        "/sys/class/powercap/intel-rapl:0:2/max_energy_range_uj"
    };
    static bool inited = false;
    static double prev_t = 0.0;
    static unsigned long long prev_e[4] = {0, 0, 0, 0};
    static unsigned long long max_e[4] = {0, 0, 0, 0};
    static double last_w[4] = {0.0, 0.0, 0.0, 0.0};

    unsigned long long cur_e[4] = {0, 0, 0, 0};
    bool ok0 = read_rapl_uj(paths[0], &cur_e[0]);
    if (!ok0) {
        *supported = false;
        return;
    }
    for (int i = 1; i < 4; i++) (void)read_rapl_uj(paths[i], &cur_e[i]);
    double now_t = monotonic_sec();

    if (!inited) {
        for (int i = 0; i < 4; i++) {
            prev_e[i] = cur_e[i];
            if (!read_rapl_uj(max_paths[i], &max_e[i]) || max_e[i] == 0) max_e[i] = 262143328850ULL;
        }
        prev_t = now_t;
        inited = true;
        usleep(250000);
        now_t = monotonic_sec();
        for (int i = 0; i < 4; i++) (void)read_rapl_uj(paths[i], &cur_e[i]);
    }

    double dt = now_t - prev_t;
    if (dt >= 0.15) {
        for (int i = 0; i < 4; i++) {
            unsigned long long diff = (cur_e[i] >= prev_e[i])
                ? (cur_e[i] - prev_e[i])
                : (max_e[i] - prev_e[i] + cur_e[i]);
            double w = (double)diff / 1e6 / dt;
            if (w >= 0.0 && w < 200.0) last_w[i] = w;
            prev_e[i] = cur_e[i];
        }
        prev_t = now_t;
    }

    *supported = true;
    *pkg_w = last_w[0];
    *core_w = last_w[1];
    *uncore_w = last_w[2];
    *dram_w = last_w[3];
}

typedef struct {
    char dev_real[PATH_MAX];
    char temp_path[PATH_MAX];
} drivetemp_entry_t;

static int load_drivetemp_map(drivetemp_entry_t *arr, int max_n) {
    int count = 0;
    DIR *d = opendir("/sys/class/hwmon");
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max_n) {
        if (strncmp(ent->d_name, "hwmon", 5) != 0) continue;
        char p[PATH_MAX], name[64];
        snprintf(p, sizeof(p), "/sys/class/hwmon/%s/name", ent->d_name);
        if (!read_file_str(p, name, sizeof(name)) || strcmp(name, "drivetemp") != 0) continue;
        char dlink[PATH_MAX], tpath[PATH_MAX];
        snprintf(dlink, sizeof(dlink), "/sys/class/hwmon/%s/device", ent->d_name);
        snprintf(tpath, sizeof(tpath), "/sys/class/hwmon/%s/temp1_input", ent->d_name);
        if (access(tpath, R_OK) == 0 && realpath(dlink, arr[count].dev_real) != NULL) {
            snprintf(arr[count].temp_path, sizeof(arr[count].temp_path), "%s", tpath);
            count++;
        }
    }
    closedir(d);
    return count;
}

static bool check_disk_standby(const char *dev_name) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "hdparm -C /dev/%s 2>/dev/null", dev_name);
    FILE *fp = popen(cmd, "r");
    if (!fp) return false;
    char line[256];
    bool standby = false;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "standby") || strstr(line, "sleeping")) {
            standby = true;
            break;
        }
    }
    pclose(fp);
    return standby;
}

static void scan_sata_disks(disk_info_t disks[5]) {
    for (int i = 0; i < 5; i++) {
        memset(&disks[i], 0, sizeof(disk_info_t));
        disks[i].slot = i + 1;
    }

    drivetemp_entry_t dtmap[16];
    int dt_cnt = load_drivetemp_map(dtmap, 16);

    DIR *d = opendir("/sys/block");
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "sd", 2) != 0) continue;
        char dlink[PATH_MAX], realp[PATH_MAX];
        snprintf(dlink, sizeof(dlink), "/sys/block/%s/device", ent->d_name);
        if (!realpath(dlink, realp)) continue;

        /* Find /ataX/hostY/ */
        const char *ata = strstr(realp, "/ata");
        if (!ata) continue;
        const char *hst = strstr(ata, "/host");
        if (!hst) continue;
        int host_num = atoi(hst + 5);
        int slot = (host_num <= 1) ? 5 : (host_num - 1);
        if (slot < 1 || slot > 5) continue;

        disk_info_t *di = &disks[slot - 1];
        di->slot = slot;
        di->present = true;
        snprintf(di->device, sizeof(di->device), "/dev/%s", ent->d_name);

        char path[PATH_MAX], buf[128];
        snprintf(path, sizeof(path), "/sys/block/%s/device/model", ent->d_name);
        if (read_file_str(path, buf, sizeof(buf))) {
            snprintf(di->model, sizeof(di->model), "%s", buf);
        }

        snprintf(path, sizeof(path), "/sys/block/%s/size", ent->d_name);
        if (read_file_str(path, buf, sizeof(buf))) {
            unsigned long long secs = strtoull(buf, NULL, 10);
            di->size_gb = (double)secs * 512.0 / 1e9;
        }

        snprintf(path, sizeof(path), "/sys/block/%s/queue/rotational", ent->d_name);
        if (read_file_str(path, buf, sizeof(buf))) {
            di->is_ssd = (strcmp(buf, "0") == 0);
        }

        di->standby = di->is_ssd ? false : check_disk_standby(ent->d_name);

        di->has_temp = false;
        if (!di->standby) {
            for (int k = 0; k < dt_cnt; k++) {
                if (strcmp(dtmap[k].dev_real, realp) == 0) {
                    if (read_file_str(dtmap[k].temp_path, buf, sizeof(buf))) {
                        long v = strtol(buf, NULL, 10);
                        if (v > 0 && v < 120000) {
                            di->temp = v / 1000.0;
                            di->has_temp = true;
                        }
                    }
                    break;
                }
            }
        }

        snprintf(path, sizeof(path), "/sys/block/%s/device/state", ent->d_name);
        di->error = false;
        if (read_file_str(path, buf, sizeof(buf))) {
            if (strcmp(buf, "running") != 0 && strcmp(buf, "live") != 0) {
                di->error = true;
            }
        }
    }
    closedir(d);
}

static bool scan_lan(iface_info_t ifaces[MAX_IFACES], int *out_cnt) {
    int cnt = 0;
    bool any_up = false;
    DIR *d = opendir("/sys/class/net");
    if (!d) {
        *out_cnt = 0;
        return false;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && cnt < MAX_IFACES) {
        if (ent->d_name[0] == '.' || strcmp(ent->d_name, "lo") == 0) continue;
        char dpath[PATH_MAX];
        snprintf(dpath, sizeof(dpath), "/sys/class/net/%s/device", ent->d_name);
        if (access(dpath, F_OK) != 0) continue;

        iface_info_t *inf = &ifaces[cnt++];
        memset(inf, 0, sizeof(*inf));
        snprintf(inf->name, sizeof(inf->name), "%s", ent->d_name);
        inf->speed = -1;

        char p[PATH_MAX], buf[64];
        bool up = false;
        snprintf(p, sizeof(p), "/sys/class/net/%s/carrier", ent->d_name);
        if (read_file_str(p, buf, sizeof(buf)) && atoi(buf) == 1) up = true;
        snprintf(p, sizeof(p), "/sys/class/net/%s/operstate", ent->d_name);
        if (read_file_str(p, buf, sizeof(buf)) && strcmp(buf, "up") == 0) up = true;
        snprintf(p, sizeof(p), "/sys/class/net/%s/speed", ent->d_name);
        if (read_file_str(p, buf, sizeof(buf))) {
            int sp = atoi(buf);
            if (sp > 0) inf->speed = sp;
        }
        inf->up = up;
        if (up) any_up = true;
    }
    closedir(d);
    *out_cnt = cnt;
    return any_up;
}

/* ---------------------------------------------------------------------------
 * Minimal Safe JSON Helpers (Config Load / Save & API Payload Parsing)
 * --------------------------------------------------------------------------- */

static const char *json_find_key(const char *json, const char *key) {
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == ':') {
            p++;
            while (*p && isspace((unsigned char)*p)) p++;
            return p;
        }
    }
    return NULL;
}

/* Find key inside a specific top-level object section, fallback to whole json if section==NULL */
static const char *json_find_section(const char *json, const char *section, size_t *sec_len) {
    if (!section) {
        *sec_len = strlen(json);
        return json;
    }
    const char *p = json_find_key(json, section);
    if (!p || *p != '{') return NULL;
    int depth = 0;
    bool in_str = false;
    const char *s = p;
    while (*p) {
        if (*p == '"' && (p == s || *(p - 1) != '\\')) in_str = !in_str;
        else if (!in_str) {
            if (*p == '{') depth++;
            else if (*p == '}') {
                depth--;
                if (depth == 0) {
                    *sec_len = (size_t)(p - s + 1);
                    return s;
                }
            }
        }
        p++;
    }
    return NULL;
}

static bool json_get_int_in(const char *buf, size_t len, const char *key, int *out) {
    char *tmp = strndup(buf, len);
    if (!tmp) return false;
    const char *v = json_find_key(tmp, key);
    bool ok = false;
    if (v && (isdigit((unsigned char)*v) || *v == '-')) {
        *out = atoi(v);
        ok = true;
    }
    free(tmp);
    return ok;
}

static bool json_get_bool_in(const char *buf, size_t len, const char *key, bool *out) {
    char *tmp = strndup(buf, len);
    if (!tmp) return false;
    const char *v = json_find_key(tmp, key);
    bool ok = false;
    if (v) {
        if (strncmp(v, "true", 4) == 0) { *out = true; ok = true; }
        else if (strncmp(v, "false", 5) == 0) { *out = false; ok = true; }
    }
    free(tmp);
    return ok;
}

static bool json_get_str_in(const char *buf, size_t len, const char *key, char *out, size_t out_sz) {
    char *tmp = strndup(buf, len);
    if (!tmp) return false;
    const char *v = json_find_key(tmp, key);
    bool ok = false;
    if (v && *v == '"') {
        v++;
        size_t i = 0;
        while (*v && *v != '"' && i + 1 < out_sz) {
            if (*v == '\\' && *(v + 1)) v++;
            out[i++] = *v++;
        }
        out[i] = '\0';
        ok = true;
    }
    free(tmp);
    return ok;
}

static bool json_parse_curve_in(const char *buf, size_t len, curve_point_t out[MAX_CURVE_POINTS], int *out_len) {
    char *tmp = strndup(buf, len);
    if (!tmp) return false;
    const char *p = json_find_key(tmp, "curve");
    if (!p || *p != '[') {
        free(tmp);
        return false;
    }
    int n = 0;
    while (*p && *p != ']' && n < MAX_CURVE_POINTS) {
        const char *ob = strchr(p, '{');
        if (!ob) break;
        const char *cb = strchr(ob, '}');
        if (!cb) break;
        int cpu = 50, hdd = 40, pwm = 100;
        size_t blen = (size_t)(cb - ob + 1);
        if (json_get_int_in(ob, blen, "cpu", &cpu) &&
            json_get_int_in(ob, blen, "hdd", &hdd) &&
            json_get_int_in(ob, blen, "pwm", &pwm)) {
            if (pwm < 0) pwm = 0;
            if (pwm > 255) pwm = 255;
            out[n++] = (curve_point_t){cpu, hdd, pwm};
        }
        p = cb + 1;
    }
    free(tmp);
    if (n > 0) {
        *out_len = n;
        return true;
    }
    return false;
}

static void apply_json_to_config(app_config_t *c, const char *json) {
    size_t slen = 0;
    const char *sec = json_find_section(json, "fan", &slen);
    if (sec) {
        char preset[16] = {0};
        bool has_curve = (json_find_key(sec, "curve") != NULL);
        if (json_get_str_in(sec, slen, "preset", preset, sizeof(preset))) {
            if (!has_curve && (strcmp(preset, "silent") == 0 || strcmp(preset, "balanced") == 0 || strcmp(preset, "cooling") == 0)) {
                apply_preset_to_cfg(c, preset);
            } else {
                snprintf(c->fan_preset, sizeof(c->fan_preset), "%s", preset);
            }
        }
        json_get_str_in(sec, slen, "mode", c->fan_mode, sizeof(c->fan_mode));
        if (json_get_int_in(sec, slen, "manual_pwm", &c->manual_pwm)) {
            if (c->manual_pwm < 0) c->manual_pwm = 0;
            if (c->manual_pwm > 255) c->manual_pwm = 255;
        }
        json_get_bool_in(sec, slen, "allow_stop", &c->allow_stop);
        json_get_int_in(sec, slen, "hysteresis", &c->hysteresis);
        json_get_int_in(sec, slen, "alarm_cpu", &c->alarm_cpu);
        json_get_int_in(sec, slen, "alarm_hdd", &c->alarm_hdd);
        json_parse_curve_in(sec, slen, c->curve, &c->curve_len);
    }

    sec = json_find_section(json, "led", &slen);
    if (sec) {
        json_get_bool_in(sec, slen, "enabled", &c->led_enabled);
        json_get_str_in(sec, slen, "sys_mode", c->sys_mode, sizeof(c->sys_mode));
        json_get_bool_in(sec, slen, "night_enabled", &c->night_enabled);
        json_get_str_in(sec, slen, "night_start", c->night_start, sizeof(c->night_start));
        json_get_str_in(sec, slen, "night_end", c->night_end, sizeof(c->night_end));
    }

    sec = json_find_section(json, "buzzer", &slen);
    if (sec) {
        json_get_bool_in(sec, slen, "enabled", &c->buzzer_enabled);
        json_get_bool_in(sec, slen, "alarm_overheat", &c->alarm_overheat);
        json_get_bool_in(sec, slen, "startup_beep", &c->startup_beep);
    }

    sec = json_find_section(json, "power_loss", &slen);
    if (sec) {
        json_get_bool_in(sec, slen, "sync_on_boot", &c->sync_on_boot);
        json_get_bool_in(sec, slen, "restore_on_ac", &c->restore_on_ac);
    }
}

static int format_config_json(const app_config_t *c, char *buf, size_t sz) {
    int n = 0;
    n += snprintf(buf + n, sz - n,
        "{"
        "\"fan\":{\"mode\":\"%s\",\"preset\":\"%s\",\"manual_pwm\":%d,"
        "\"allow_stop\":%s,\"hysteresis\":%d,\"alarm_cpu\":%d,\"alarm_hdd\":%d,\"curve\":[",
        c->fan_mode, c->fan_preset, c->manual_pwm,
        c->allow_stop ? "true" : "false", c->hysteresis, c->alarm_cpu, c->alarm_hdd);
    for (int i = 0; i < c->curve_len; i++) {
        n += snprintf(buf + n, sz - n, "%s{\"cpu\":%d,\"hdd\":%d,\"pwm\":%d}",
            i ? "," : "", c->curve[i].cpu, c->curve[i].hdd, c->curve[i].pwm);
    }
    n += snprintf(buf + n, sz - n,
        "]},"
        "\"led\":{\"enabled\":%s,\"sys_mode\":\"%s\",\"night_enabled\":%s,\"night_start\":\"%s\",\"night_end\":\"%s\"},"
        "\"buzzer\":{\"enabled\":%s,\"alarm_overheat\":%s,\"startup_beep\":%s},"
        "\"power_loss\":{\"sync_on_boot\":%s,\"restore_on_ac\":%s}"
        "}",
        c->led_enabled ? "true" : "false", c->sys_mode,
        c->night_enabled ? "true" : "false", c->night_start, c->night_end,
        c->buzzer_enabled ? "true" : "false",
        c->alarm_overheat ? "true" : "false",
        c->startup_beep ? "true" : "false",
        c->sync_on_boot ? "true" : "false",
        c->restore_on_ac ? "true" : "false");
    return n;
}

static void save_config_locked(void) {
    char buf[4096];
    int len = format_config_json(&g_cfg, buf, sizeof(buf));
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_config_path);
    FILE *f = fopen(tmp, "w");
    if (f) {
        fwrite(buf, 1, (size_t)len, f);
        fclose(f);
        rename(tmp, g_config_path);
    }
}

static void load_config(void) {
    init_default_config(&g_cfg);
    FILE *f = fopen(g_config_path, "r");
    if (!f) return;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    apply_json_to_config(&g_cfg, buf);
}

/* ---------------------------------------------------------------------------
 * Core Control Logic (Night Mode, Auto Fan Curve, LED State Machine)
 * --------------------------------------------------------------------------- */

static bool is_night_now(const app_config_t *c) {
    if (!c->night_enabled) return false;
    int sh = 23, sm = 0, eh = 7, em = 0;
    if (sscanf(c->night_start, "%d:%d", &sh, &sm) != 2) return false;
    if (sscanf(c->night_end, "%d:%d", &eh, &em) != 2) return false;
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int cur = lt.tm_hour * 60 + lt.tm_min;
    int s = sh * 60 + sm;
    int e = eh * 60 + em;
    if (s == e) return false;
    return (s < e) ? (cur >= s && cur < e) : (cur >= s || cur < e);
}

static int compute_auto_pwm(const app_config_t *c, bool has_cpu, double cpu_t, bool has_hdd, double hdd_t) {
    if (c->curve_len <= 0) return 100;
    int hyst = c->hysteresis;
    if (hyst < 0) hyst = 0;
    if (hyst > 10) hyst = 10;

    /* Copy and sort curve ascending by pwm */
    curve_point_t pts[MAX_CURVE_POINTS];
    int n = c->curve_len;
    memcpy(pts, c->curve, (size_t)n * sizeof(curve_point_t));
    for (int i = 0; i < n - 1; i++) {
        for (int j = i + 1; j < n; j++) {
            if (pts[j].pwm < pts[i].pwm) {
                curve_point_t t = pts[i]; pts[i] = pts[j]; pts[j] = t;
            }
        }
    }

    int desired = pts[0].pwm;
    for (int i = 0; i < n; i++) {
        int eff_c = (g_current_tier_pwm >= pts[i].pwm) ? (pts[i].cpu - hyst) : pts[i].cpu;
        int eff_h = (g_current_tier_pwm >= pts[i].pwm) ? (pts[i].hdd - hyst) : pts[i].hdd;
        bool hit_c = has_cpu && (cpu_t >= (double)eff_c);
        bool hit_h = has_hdd && (hdd_t >= (double)eff_h);
        if (hit_c || hit_h) {
            if (pts[i].pwm > desired) desired = pts[i].pwm;
        }
    }
    if (!c->allow_stop && desired < 25) desired = 25;
    else if (desired > 0 && desired < 20) desired = 20;

    g_current_tier_pwm = desired;
    return desired;
}

static void update_leds_tick(void) {
    time_t now = time(NULL);
    pthread_mutex_lock(&g_state_lock);
    if (now < g_led_override_until) {
        pthread_mutex_unlock(&g_state_lock);
        return;
    }
    g_blink_phase = !g_blink_phase;
    app_config_t c = g_cfg;
    telemetry_t t = g_tel;
    bool blink = g_blink_phase;
    pthread_mutex_unlock(&g_state_lock);

    bool night = is_night_now(&c);
    uint8_t gpio[LED_COUNT];
    memset(gpio, 0, sizeof(gpio));
    const char *sys_state = "on";

    if (!c.led_enabled || night) {
        hw_set_sys_white(SYS_WHITE_OFF);
        hw_apply_gpio_leds(gpio);
        sys_state = "off";
    } else {
        bool any_hdd = false;
        bool all_hdd_standby = true;
        for (int i = 0; i < 5; i++) {
            if (t.disks[i].present) {
                if (!t.disks[i].is_ssd) {
                    any_hdd = true;
                    if (!t.disks[i].standby) all_hdd_standby = false;
                }
                if (t.disks[i].error) {
                    gpio[IDX_DISK_O(i)] = blink ? 1 : 0;
                } else {
                    gpio[IDX_DISK_W(i)] = 1;
                }
            }
        }

        if (t.lan_online) {
            gpio[IDX_LAN_W] = 1;
        } else {
            gpio[IDX_LAN_B] = blink ? 1 : 0;
        }

        if (t.overheat) {
            hw_set_sys_white(SYS_WHITE_OFF);
            gpio[IDX_SYS_O] = blink ? 1 : 0;
            sys_state = "overheat_orange";
        } else if (strcmp(c.sys_mode, "off") == 0) {
            hw_set_sys_white(SYS_WHITE_OFF);
            sys_state = "off";
        } else if (strcmp(c.sys_mode, "breath") == 0) {
            hw_set_sys_white(SYS_WHITE_BREATH);
            sys_state = "breath";
        } else if (strcmp(c.sys_mode, "solid") == 0) {
            hw_set_sys_white(SYS_WHITE_ON);
            sys_state = "on";
        } else {
            if (any_hdd && all_hdd_standby) {
                hw_set_sys_white(SYS_WHITE_BREATH);
                sys_state = "breath";
            } else {
                hw_set_sys_white(SYS_WHITE_ON);
                sys_state = "on";
            }
        }
        hw_apply_gpio_leds(gpio);
    }

    pthread_mutex_lock(&g_state_lock);
    g_tel.night_active = night;
    snprintf(g_tel.sys_led_state, sizeof(g_tel.sys_led_state), "%s", sys_state);
    pthread_mutex_unlock(&g_state_lock);
}

static bool trigger_led_test(const char *target, int duration_s) {
    if (duration_s < 1) duration_s = 1;
    if (duration_s > 15) duration_s = 15;

    uint8_t gpio[LED_COUNT];
    memset(gpio, 0, sizeof(gpio));
    sys_white_mode_t sw = SYS_WHITE_OFF;

    if (strcmp(target, "all_off") == 0) {
        /* all zero */
    } else if (strcmp(target, "sys_white") == 0) {
        sw = SYS_WHITE_ON;
    } else if (strcmp(target, "sys_breath") == 0) {
        sw = SYS_WHITE_BREATH;
    } else if (strcmp(target, "sys_blink") == 0) {
        sw = SYS_WHITE_BLINK;
    } else if (strcmp(target, "sys_orange") == 0) {
        gpio[IDX_SYS_O] = 1;
    } else if (strcmp(target, "lan_white") == 0) {
        gpio[IDX_LAN_W] = 1;
    } else if (strcmp(target, "lan_blue") == 0) {
        gpio[IDX_LAN_B] = 1;
    } else if (strcmp(target, "all_disk_white") == 0) {
        for (int i = 0; i < 5; i++) gpio[IDX_DISK_W(i)] = 1;
    } else if (strcmp(target, "all_disk_orange") == 0) {
        for (int i = 0; i < 5; i++) gpio[IDX_DISK_O(i)] = 1;
    } else if (strncmp(target, "disk", 4) == 0 && target[4] >= '1' && target[4] <= '5') {
        int s = target[4] - '1';
        if (strcmp(target + 5, "_white") == 0) gpio[IDX_DISK_W(s)] = 1;
        else if (strcmp(target + 5, "_orange") == 0) gpio[IDX_DISK_O(s)] = 1;
        else return false;
    } else {
        return false;
    }

    pthread_mutex_lock(&g_state_lock);
    g_led_override_until = time(NULL) + duration_s;
    pthread_mutex_unlock(&g_state_lock);

    hw_set_sys_white(sw);
    hw_apply_gpio_leds(gpio);
    return true;
}

static void *control_loop_fn(void *arg) {
    (void)arg;
    /* Boot sync */
    pthread_mutex_lock(&g_state_lock);
    app_config_t boot_cfg = g_cfg;
    pthread_mutex_unlock(&g_state_lock);

    if (boot_cfg.sync_on_boot) {
        hw_set_power_loss(boot_cfg.restore_on_ac, NULL);
    }
    if (boot_cfg.startup_beep) {
        hw_beep_async(1046, 120, 1, 100);
    }

    time_t last_fast = 0;
    time_t last_slow = 0;
    disk_info_t disks[5];
    memset(disks, 0, sizeof(disks));
    for (int i = 0; i < 5; i++) disks[i].slot = i + 1;
    iface_info_t ifaces[MAX_IFACES];
    int iface_cnt = 0;
    bool lan_up = false;

    while (g_running) {
        time_t now = time(NULL);
        bool do_slow = (now - last_slow >= 6);
        bool do_fast = (now - last_fast >= 2);
        if (do_slow || do_fast) {
            last_fast = now;

            double cpu_t = 0.0;
            bool has_cpu = read_cpu_temp(&cpu_t);

            telemetry_t sens;
            memset(&sens, 0, sizeof(sens));
            read_detailed_temps_and_freqs(&sens);
            sample_rapl_power(&sens.rapl_supported, &sens.rapl_pkg_w, &sens.rapl_core_w, &sens.rapl_uncore_w, &sens.rapl_dram_w);
            hw_read_voltages(&sens.volt_supported, &sens.volt_avcc3, &sens.volt_3vsb, &sens.volt_vbat);

            if (do_slow) {
                last_slow = now;
                scan_sata_disks(disks);
                lan_up = scan_lan(ifaces, &iface_cnt);
                read_bios_telemetry(&sens);
            }

            bool has_hdd = false;
            double hdd_max = -100.0;
            bool has_ssd_t = false;
            double ssd_max = -100.0;
            for (int i = 0; i < 5; i++) {
                if (disks[i].present && disks[i].has_temp) {
                    if (!disks[i].is_ssd) {
                        if (!has_hdd || disks[i].temp > hdd_max) { hdd_max = disks[i].temp; has_hdd = true; }
                    } else {
                        if (!has_ssd_t || disks[i].temp > ssd_max) { ssd_max = disks[i].temp; has_ssd_t = true; }
                    }
                }
            }
            if (!has_hdd && has_ssd_t) {
                has_hdd = true;
                hdd_max = ssd_max;
            }

            bool pl_rest = false;
            int pl_raw = 0;
            bool pl_sup = hw_get_power_loss(&pl_rest, &pl_raw);

            pthread_mutex_lock(&g_state_lock);
            app_config_t c = g_cfg;
            pthread_mutex_unlock(&g_state_lock);

            bool overheat = (has_cpu && cpu_t >= (double)c.alarm_cpu) ||
                            (has_hdd && hdd_max >= (double)c.alarm_hdd);

            int target_pwm = 100;
            if (overheat) {
                target_pwm = 255;
            } else if (strcmp(c.fan_mode, "manual") == 0) {
                target_pwm = c.manual_pwm;
            } else {
                target_pwm = compute_auto_pwm(&c, has_cpu, cpu_t, has_hdd, hdd_max);
            }

            if (g_last_pwm != target_pwm) {
                hw_set_fan_pwm(target_pwm, true);
            }

            int rpm[3], pwm[3];
            hw_read_fans(rpm, pwm);

            if (overheat && c.alarm_overheat) {
                if (now - g_last_alarm_ts >= 60) {
                    g_last_alarm_ts = now;
                    hw_beep_async(1200, 180, 3, 180);
                }
            }

            pthread_mutex_lock(&g_state_lock);
            g_tel.has_cpu_temp = has_cpu;
            g_tel.cpu_temp = cpu_t;
            g_tel.has_hdd_max = has_hdd;
            g_tel.hdd_max = hdd_max;
            memcpy(g_tel.disks, disks, sizeof(disks));
            memcpy(g_tel.fan_rpm, rpm, sizeof(rpm));
            memcpy(g_tel.fan_pwm, pwm, sizeof(pwm));
            g_tel.target_pwm = target_pwm;
            g_tel.lan_online = lan_up;
            g_tel.iface_count = iface_cnt;
            memcpy(g_tel.ifaces, ifaces, sizeof(ifaces));
            g_tel.pl_supported = pl_sup;
            g_tel.pl_restore_on_ac = pl_rest;
            g_tel.pl_raw_byte = pl_raw;
            g_tel.overheat = overheat;
            g_tel.updated_at = (long)now;

            g_tel.has_pkg_temp = sens.has_pkg_temp;
            g_tel.pkg_temp = sens.pkg_temp;
            g_tel.has_core0_temp = sens.has_core0_temp;
            g_tel.core0_temp = sens.core0_temp;
            g_tel.has_core1_temp = sens.has_core1_temp;
            g_tel.core1_temp = sens.core1_temp;
            g_tel.has_gpu_temp = sens.has_gpu_temp;
            g_tel.gpu_temp = sens.gpu_temp;
            g_tel.has_acpi_temp = sens.has_acpi_temp;
            g_tel.acpi_temp = sens.acpi_temp;
            g_tel.cpu_crit_temp = sens.cpu_crit_temp;
            g_tel.cpu_freq_mhz[0] = sens.cpu_freq_mhz[0];
            g_tel.cpu_freq_mhz[1] = sens.cpu_freq_mhz[1];
            g_tel.gpu_freq_mhz = sens.gpu_freq_mhz;
            g_tel.gpu_min_freq_mhz = sens.gpu_min_freq_mhz;
            g_tel.gpu_max_freq_mhz = sens.gpu_max_freq_mhz;
            g_tel.rapl_supported = sens.rapl_supported;
            g_tel.rapl_pkg_w = sens.rapl_pkg_w;
            g_tel.rapl_core_w = sens.rapl_core_w;
            g_tel.rapl_uncore_w = sens.rapl_uncore_w;
            g_tel.rapl_dram_w = sens.rapl_dram_w;
            g_tel.volt_supported = sens.volt_supported;
            g_tel.volt_avcc3 = sens.volt_avcc3;
            g_tel.volt_3vsb = sens.volt_3vsb;
            g_tel.volt_vbat = sens.volt_vbat;
            if (do_slow) {
                g_tel.bios_has_state = sens.bios_has_state;
                snprintf(g_tel.bios_result, sizeof(g_tel.bios_result), "%s", sens.bios_result);
                g_tel.bios_emmc = sens.bios_emmc;
                g_tel.bios_wol = sens.bios_wol;
                g_tel.bios_wol_misc = sens.bios_wol_misc;
                g_tel.bios_power_loss = sens.bios_power_loss;
                g_tel.bios_g3_state = sens.bios_g3_state;
                g_tel.bios_has_pending = sens.bios_has_pending;
                g_tel.bios_pend_emmc = sens.bios_pend_emmc;
                g_tel.bios_pend_wol = sens.bios_pend_wol;
                g_tel.bios_pend_power_loss = sens.bios_pend_power_loss;
                g_tel.bios_pend_readonly = sens.bios_pend_readonly;
                g_tel.bios_bootnext_armed = sens.bios_bootnext_armed;
                g_tel.bios_emmc_live = sens.bios_emmc_live;
                g_tel.bios_emmc_holds_os = sens.bios_emmc_holds_os;
                g_tel.it8613_f2 = sens.it8613_f2;
                g_tel.it8613_f4 = sens.it8613_f4;
            }
            pthread_mutex_unlock(&g_state_lock);
        }

        update_leds_tick();
        usleep(500000);
    }
    return NULL;
}

/* ---------------------------------------------------------------------------
 * HTTP Server over Unix Domain Socket (fnOS Unified Gateway)
 * --------------------------------------------------------------------------- */

static void send_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
        if (w <= 0) break;
        p += w;
        len -= (size_t)w;
    }
}

static void send_http_resp_ex(int fd, int code, const char *status_text, const char *ctype, const char *cache_ctrl, const void *body, size_t len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: %s\r\n"
        "Connection: close\r\n\r\n",
        code, status_text, ctype, len, cache_ctrl ? cache_ctrl : "no-store");
    send_all(fd, hdr, (size_t)hlen);
    if (body && len > 0) send_all(fd, body, len);
}

static void send_http_resp(int fd, int code, const char *status_text, const char *ctype, const void *body, size_t len) {
    send_http_resp_ex(fd, code, status_text, ctype, "no-store", body, len);
}

static void send_static_file(int cfd, const char *filename, const char *ctype, const char *cache_ctrl) {
    char fpath[PATH_MAX];
    snprintf(fpath, sizeof(fpath), "%s/%s", g_static_dir, filename);
    FILE *f = fopen(fpath, "rb");
    if (!f) {
        send_http_resp(cfd, 404, "Not Found", "application/json; charset=utf-8",
                       "{\"ok\":false,\"error\":\"static asset missing\"}", 44);
        return;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz > 0 && fsz < 4 * 1024 * 1024) {
        char *fbuf = (char *)malloc((size_t)fsz);
        if (fbuf) {
            size_t rd = fread(fbuf, 1, (size_t)fsz, f);
            send_http_resp_ex(cfd, 200, "OK", ctype, cache_ctrl, fbuf, rd);
            free(fbuf);
        }
    }
    fclose(f);
}

static void send_json(int fd, int code, const char *json) {
    const char *st = (code == 200) ? "OK" : (code == 403 ? "Forbidden" : (code == 404 ? "Not Found" : "Bad Request"));
    send_http_resp(fd, code, st, "application/json; charset=utf-8", json, strlen(json));
}

static void escape_json_str(const char *src, char *dst, size_t sz) {
    size_t i = 0;
    while (*src && i + 2 < sz) {
        if (*src == '"' || *src == '\\') dst[i++] = '\\';
        if ((unsigned char)*src >= 0x20) dst[i++] = *src;
        src++;
    }
    dst[i] = '\0';
}

static void build_status_json(const char *username, bool is_admin, char *buf, size_t sz) {
    pthread_mutex_lock(&g_state_lock);
    telemetry_t t = g_tel;
    app_config_t c = g_cfg;
    pthread_mutex_unlock(&g_state_lock);

    char cfg_json[4096];
    format_config_json(&c, cfg_json, sizeof(cfg_json));

    char uesc[64];
    escape_json_str(username, uesc, sizeof(uesc));
    char d_ven[64], d_mod[96], d_ver[32], d_sn[64], d_brd[96], d_bver[32], d_bdt[32], d_cpu[96];
    char brd_full[96];
    snprintf(brd_full, sizeof(brd_full), "%s%s%s", g_dev.board_name, g_dev.board_version[0] ? " " : "", g_dev.board_version);
    escape_json_str(g_dev.sys_vendor, d_ven, sizeof(d_ven));
    escape_json_str(g_dev.product_name, d_mod, sizeof(d_mod));
    escape_json_str(g_dev.product_version, d_ver, sizeof(d_ver));
    escape_json_str(g_dev.serial, d_sn, sizeof(d_sn));
    escape_json_str(brd_full, d_brd, sizeof(d_brd));
    escape_json_str(g_dev.bios_version, d_bver, sizeof(d_bver));
    escape_json_str(g_dev.bios_date, d_bdt, sizeof(d_bdt));
    escape_json_str(g_dev.cpu_model, d_cpu, sizeof(d_cpu));

    int n = 0;
    n += snprintf(buf + n, sz - n,
        "{\"ok\":true,\"version\":\"%s\",\"backend\":\"C (native static)\","
        "\"user\":{\"username\":\"%s\",\"is_admin\":%s},"
        "\"device\":{\"vendor\":\"%s\",\"model\":\"%s\",\"version\":\"%s\","
        "\"serial\":\"%s\",\"board\":\"%s\",\"bios_version\":\"%s\",\"bios_date\":\"%s\","
        "\"cpu\":\"%s\",\"verified\":%s,\"sio_verified\":%s},\"telemetry\":{",
        g_app_version, uesc, is_admin ? "true" : "false",
        d_ven, d_mod, d_ver, d_sn, d_brd, d_bver, d_bdt, d_cpu,
        g_dev.model_verified ? "true" : "false",
        g_dev.sio_verified ? "true" : "false");

    if (t.has_cpu_temp) n += snprintf(buf + n, sz - n, "\"cpu_temp\":%.1f,", t.cpu_temp);
    else n += snprintf(buf + n, sz - n, "\"cpu_temp\":null,");

    if (t.has_hdd_max) n += snprintf(buf + n, sz - n, "\"hdd_max_temp\":%.1f,", t.hdd_max);
    else n += snprintf(buf + n, sz - n, "\"hdd_max_temp\":null,");

    n += snprintf(buf + n, sz - n, "\"disks\":[");
    for (int i = 0; i < 5; i++) {
        char mesc[128];
        escape_json_str(t.disks[i].model, mesc, sizeof(mesc));
        n += snprintf(buf + n, sz - n,
            "%s{\"slot\":%d,\"present\":%s,\"device\":\"%s\",\"model\":\"%s\",\"size_gb\":%.1f,"
            "\"is_ssd\":%s,\"standby\":%s,\"temp\":",
            i ? "," : "", t.disks[i].slot, t.disks[i].present ? "true" : "false",
            t.disks[i].device, mesc, t.disks[i].size_gb,
            t.disks[i].is_ssd ? "true" : "false", t.disks[i].standby ? "true" : "false");
        if (t.disks[i].has_temp) n += snprintf(buf + n, sz - n, "%.1f", t.disks[i].temp);
        else n += snprintf(buf + n, sz - n, "null");
        n += snprintf(buf + n, sz - n, ",\"error\":%s}", t.disks[i].error ? "true" : "false");
    }

    n += snprintf(buf + n, sz - n,
        "],\"fans\":{\"rpm\":[%d,%d,%d],\"pwm\":[%d,%d,%d]},\"target_pwm\":%d,"
        "\"lan_online\":%s,\"ifaces\":[",
        t.fan_rpm[0], t.fan_rpm[1], t.fan_rpm[2],
        t.fan_pwm[0], t.fan_pwm[1], t.fan_pwm[2],
        t.target_pwm, t.lan_online ? "true" : "false");
    for (int i = 0; i < t.iface_count; i++) {
        n += snprintf(buf + n, sz - n, "%s{\"name\":\"%s\",\"up\":%s,\"speed\":%d}",
            i ? "," : "", t.ifaces[i].name, t.ifaces[i].up ? "true" : "false", t.ifaces[i].speed);
    }
    n += snprintf(buf + n, sz - n,
        "],\"night_active\":%s,\"sys_led_state\":\"%s\","
        "\"power_loss\":{\"supported\":%s,\"restore_on_ac\":%s,\"raw_byte\":%d},"
        "\"sensors\":{\"temps\":{",
        t.night_active ? "true" : "false", t.sys_led_state,
        t.pl_supported ? "true" : "false", t.pl_restore_on_ac ? "true" : "false", t.pl_raw_byte);

    if (t.has_pkg_temp) n += snprintf(buf + n, sz - n, "\"pkg\":%.1f,", t.pkg_temp);
    else n += snprintf(buf + n, sz - n, "\"pkg\":null,");
    if (t.has_core0_temp) n += snprintf(buf + n, sz - n, "\"core0\":%.1f,", t.core0_temp);
    else n += snprintf(buf + n, sz - n, "\"core0\":null,");
    if (t.has_core1_temp) n += snprintf(buf + n, sz - n, "\"core1\":%.1f,", t.core1_temp);
    else n += snprintf(buf + n, sz - n, "\"core1\":null,");
    if (t.has_gpu_temp) n += snprintf(buf + n, sz - n, "\"gpu\":%.1f,", t.gpu_temp);
    else n += snprintf(buf + n, sz - n, "\"gpu\":null,");
    if (t.has_acpi_temp) n += snprintf(buf + n, sz - n, "\"acpi\":%.1f,", t.acpi_temp);
    else n += snprintf(buf + n, sz - n, "\"acpi\":null,");
    n += snprintf(buf + n, sz - n, "\"cpu_crit\":%.1f},", t.cpu_crit_temp > 0 ? t.cpu_crit_temp : 105.0);

    n += snprintf(buf + n, sz - n,
        "\"freqs\":{\"cpu_mhz\":[%d,%d],\"gpu_mhz\":%d,\"gpu_min_mhz\":%d,\"gpu_max_mhz\":%d},"
        "\"power\":{\"supported\":%s,\"package_w\":%.2f,\"core_w\":%.2f,\"uncore_w\":%.2f,\"dram_w\":%.2f},"
        "\"voltages\":{\"supported\":%s,\"avcc3_v\":%.3f,\"vsb3_v\":%.3f,\"vbat_v\":%.3f}},"
        "\"bios\":{\"has_state\":%s,\"result\":\"%s\","
        "\"emmc\":%d,\"wol\":%d,\"wol_misc\":%d,\"power_loss\":%d,\"g3_state\":%d,"
        "\"has_pending\":%s,\"pend_emmc\":%d,\"pend_wol\":%d,\"pend_power_loss\":%d,"
        "\"pend_readonly\":%s,\"bootnext_armed\":%s,"
        "\"emmc_live\":%s,\"emmc_holds_os\":%s,\"it8613_f2\":%d,\"it8613_f4\":%d},"
        "\"overheat\":%s,\"updated_at\":%ld},\"config\":%s}",
        t.cpu_freq_mhz[0], t.cpu_freq_mhz[1], t.gpu_freq_mhz, t.gpu_min_freq_mhz, t.gpu_max_freq_mhz,
        t.rapl_supported ? "true" : "false", t.rapl_pkg_w, t.rapl_core_w, t.rapl_uncore_w, t.rapl_dram_w,
        t.volt_supported ? "true" : "false", t.volt_avcc3, t.volt_3vsb, t.volt_vbat,
        t.bios_has_state ? "true" : "false", t.bios_result,
        t.bios_emmc, t.bios_wol, t.bios_wol_misc, t.bios_power_loss, t.bios_g3_state,
        t.bios_has_pending ? "true" : "false", t.bios_pend_emmc, t.bios_pend_wol, t.bios_pend_power_loss,
        t.bios_pend_readonly ? "true" : "false", t.bios_bootnext_armed ? "true" : "false",
        t.bios_emmc_live ? "true" : "false", t.bios_emmc_holds_os ? "true" : "false",
        t.it8613_f2, t.it8613_f4,
        t.overheat ? "true" : "false", t.updated_at, cfg_json);
}

static bool get_header_val(const char *req, const char *hdr_name, char *out, size_t sz) {
    size_t hlen = strlen(hdr_name);
    const char *p = req;
    while ((p = strcasestr(p, hdr_name)) != NULL) {
        if (p == req || *(p - 1) == '\n') {
            p += hlen;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == ':') {
                p++;
                while (*p == ' ' || *p == '\t') p++;
                size_t i = 0;
                while (*p && *p != '\r' && *p != '\n' && i + 1 < sz) out[i++] = *p++;
                out[i] = '\0';
                return true;
            }
        } else {
            p += hlen;
        }
    }
    return false;
}

static void *client_thread_fn(void *arg) {
    int cfd = *(int *)arg;
    free(arg);

    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[16384];
    ssize_t total = 0;
    char *hdr_end = NULL;
    while (total < (ssize_t)sizeof(req) - 1) {
        ssize_t r = recv(cfd, req + total, sizeof(req) - 1 - (size_t)total, 0);
        if (r <= 0) break;
        total += r;
        req[total] = '\0';
        hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) {
            char cl_str[32] = {0};
            int cl = 0;
            if (get_header_val(req, "Content-Length", cl_str, sizeof(cl_str))) {
                cl = atoi(cl_str);
            }
            size_t body_got = (size_t)(total - (hdr_end + 4 - req));
            if (cl <= 0 || body_got >= (size_t)cl) break;
        }
    }
    if (total <= 0 || !hdr_end) {
        close(cfd);
        return NULL;
    }

    char method[16] = {0}, raw_path[256] = {0};
    if (sscanf(req, "%15s %255s", method, raw_path) != 2) {
        close(cfd);
        return NULL;
    }
    char *q = strchr(raw_path, '?');
    if (q) *q = '\0';

    /* Strip gateway prefix */
    const char *path = raw_path;
    size_t plen = strlen(g_gateway_prefix);
    if (plen > 0 && strncmp(path, g_gateway_prefix, plen) == 0) {
        path += plen;
        if (*path == '\0') path = "/";
    }

    char username[64] = "admin";
    char isadmin_str[16] = {0};
    bool is_admin = true;
    get_header_val(req, "X-Trim-Username", username, sizeof(username));
    if (get_header_val(req, "X-Trim-Isadmin", isadmin_str, sizeof(isadmin_str))) {
        is_admin = (strcasecmp(isadmin_str, "true") == 0);
    }

    const char *body = hdr_end + 4;

    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
            send_static_file(cfd, "index.html", "text/html; charset=utf-8", "no-store");
        } else if (strcmp(path, "/chassis.webp") == 0) {
            send_static_file(cfd, "chassis.webp", "image/webp", "public, max-age=86400");
        } else if (strcmp(path, "/api/status") == 0) {
            char *resp = (char *)malloc(16384);
            if (resp) {
                build_status_json(username, is_admin, resp, 16384);
                send_json(cfd, 200, resp);
                free(resp);
            }
        } else {
            send_json(cfd, 404, "{\"ok\":false,\"error\":\"Not found\"}");
        }
    } else if (strcmp(method, "POST") == 0) {
        if (!is_admin) {
            send_json(cfd, 403, "{\"ok\":false,\"error\":\"仅限管理员操作\"}");
        } else if (strcmp(path, "/api/config") == 0) {
            pthread_mutex_lock(&g_state_lock);
            apply_json_to_config(&g_cfg, body);
            save_config_locked();
            app_config_t c = g_cfg;
            bool has_cpu = g_tel.has_cpu_temp;
            double cpu_t = g_tel.cpu_temp;
            bool has_hdd = g_tel.has_hdd_max;
            double hdd_t = g_tel.hdd_max;
            pthread_mutex_unlock(&g_state_lock);

            int pwm = (strcmp(c.fan_mode, "manual") == 0)
                ? c.manual_pwm
                : compute_auto_pwm(&c, has_cpu, cpu_t, has_hdd, hdd_t);
            hw_set_fan_pwm(pwm, true);
            update_leds_tick();

            char resp[4600], cfg_j[4096];
            format_config_json(&c, cfg_j, sizeof(cfg_j));
            snprintf(resp, sizeof(resp), "{\"ok\":true,\"config\":%s}", cfg_j);
            send_json(cfd, 200, resp);
        } else if (strcmp(path, "/api/fan/manual") == 0) {
            int pwm = 100;
            json_get_int_in(body, strlen(body), "pwm", &pwm);
            if (pwm < 0) pwm = 0;
            if (pwm > 255) pwm = 255;

            pthread_mutex_lock(&g_state_lock);
            snprintf(g_cfg.fan_mode, sizeof(g_cfg.fan_mode), "manual");
            g_cfg.manual_pwm = pwm;
            save_config_locked();
            pthread_mutex_unlock(&g_state_lock);

            hw_set_fan_pwm(pwm, true);
            int rpm[3], pwms[3];
            hw_read_fans(rpm, pwms);

            pthread_mutex_lock(&g_state_lock);
            memcpy(g_tel.fan_rpm, rpm, sizeof(rpm));
            memcpy(g_tel.fan_pwm, pwms, sizeof(pwms));
            g_tel.target_pwm = pwm;
            pthread_mutex_unlock(&g_state_lock);

            char resp[256];
            snprintf(resp, sizeof(resp),
                "{\"ok\":true,\"pwm\":%d,\"fans\":{\"rpm\":[%d,%d,%d],\"pwm\":[%d,%d,%d]}}",
                pwm, rpm[0], rpm[1], rpm[2], pwms[0], pwms[1], pwms[2]);
            send_json(cfd, 200, resp);
        } else if (strcmp(path, "/api/led/test") == 0) {
            char target[32] = {0};
            int dur = 5;
            json_get_str_in(body, strlen(body), "target", target, sizeof(target));
            json_get_int_in(body, strlen(body), "duration", &dur);
            if (trigger_led_test(target, dur)) {
                char resp[160];
                snprintf(resp, sizeof(resp), "{\"ok\":true,\"message\":\"已触发 %s 持续 %d 秒\"}", target, dur);
                send_json(cfd, 200, resp);
            } else {
                send_json(cfd, 400, "{\"ok\":false,\"error\":\"未知灯位\"}");
            }
        } else if (strcmp(path, "/api/buzzer/beep") == 0) {
            int freq = 954, dur = 150, rep = 1, gap = 120;
            json_get_int_in(body, strlen(body), "freq", &freq);
            json_get_int_in(body, strlen(body), "duration_ms", &dur);
            json_get_int_in(body, strlen(body), "repeat", &rep);
            json_get_int_in(body, strlen(body), "gap_ms", &gap);
            char msg[128] = {0};
            if (hw_beep_sync(freq, dur, rep, gap, msg, sizeof(msg))) {
                char resp[256];
                snprintf(resp, sizeof(resp), "{\"ok\":true,\"message\":\"已发声 (%s)\"}", msg);
                send_json(cfd, 200, resp);
            } else {
                char resp[256];
                snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", msg);
                send_json(cfd, 500, resp);
            }
        } else if (strcmp(path, "/api/power_loss") == 0) {
            bool restore = false;
            bool has_sync = false;
            bool sync_boot = false;
            json_get_bool_in(body, strlen(body), "restore_on_ac", &restore);
            has_sync = json_get_bool_in(body, strlen(body), "sync_on_boot", &sync_boot);
            int raw_b = 0;
            if (hw_set_power_loss(restore, &raw_b)) {
                pthread_mutex_lock(&g_state_lock);
                g_cfg.restore_on_ac = restore;
                if (has_sync) g_cfg.sync_on_boot = sync_boot;
                save_config_locked();
                g_tel.pl_supported = true;
                g_tel.pl_restore_on_ac = restore;
                g_tel.pl_raw_byte = raw_b;
                pthread_mutex_unlock(&g_state_lock);

                char resp[160];
                snprintf(resp, sizeof(resp),
                    "{\"ok\":true,\"restore_on_ac\":%s,\"raw_byte\":%d}",
                    restore ? "true" : "false", raw_b);
                send_json(cfd, 200, resp);
            } else {
                send_json(cfd, 500, "{\"ok\":false,\"error\":\"写入 0xFE043020 失败\"}");
            }
        } else if (strcmp(path, "/api/bios/queue") == 0) {
            bool b_emmc = false, b_wol = false, b_ro = false;
            bool has_emmc = json_get_bool_in(body, strlen(body), "emmc", &b_emmc);
            bool has_wol  = json_get_bool_in(body, strlen(body), "wol", &b_wol);
            (void)json_get_bool_in(body, strlen(body), "readonly", &b_ro);
            char pl_str[16] = {0};
            bool has_pl = false;
            int pl_val = -1;
            if (json_get_str_in(body, strlen(body), "power_loss", pl_str, sizeof(pl_str))) {
                if (strcmp(pl_str, "off") == 0) { has_pl = true; pl_val = 0; }
                else if (strcmp(pl_str, "on") == 0) { has_pl = true; pl_val = 1; }
                else if (strcmp(pl_str, "last") == 0) { has_pl = true; pl_val = 3; }
            }

            bool armed = false;
            char msg[256] = {0};
            if (bios_queue_update(has_emmc, b_emmc ? 1 : 0, has_wol, b_wol ? 1 : 0, has_pl, pl_val, b_ro, &armed, msg, sizeof(msg))) {
                telemetry_t btmp;
                memset(&btmp, 0, sizeof(btmp));
                read_bios_telemetry(&btmp);
                pthread_mutex_lock(&g_state_lock);
                g_tel.bios_has_state = btmp.bios_has_state;
                snprintf(g_tel.bios_result, sizeof(g_tel.bios_result), "%s", btmp.bios_result);
                g_tel.bios_emmc = btmp.bios_emmc;
                g_tel.bios_wol = btmp.bios_wol;
                g_tel.bios_wol_misc = btmp.bios_wol_misc;
                g_tel.bios_power_loss = btmp.bios_power_loss;
                g_tel.bios_g3_state = btmp.bios_g3_state;
                g_tel.bios_has_pending = btmp.bios_has_pending;
                g_tel.bios_pend_emmc = btmp.bios_pend_emmc;
                g_tel.bios_pend_wol = btmp.bios_pend_wol;
                g_tel.bios_pend_power_loss = btmp.bios_pend_power_loss;
                g_tel.bios_pend_readonly = btmp.bios_pend_readonly;
                g_tel.bios_bootnext_armed = btmp.bios_bootnext_armed;
                g_tel.it8613_f2 = btmp.it8613_f2;
                g_tel.it8613_f4 = btmp.it8613_f4;
                pthread_mutex_unlock(&g_state_lock);

                char resp[384], mesc[256];
                escape_json_str(msg, mesc, sizeof(mesc));
                snprintf(resp, sizeof(resp), "{\"ok\":true,\"armed\":%s,\"message\":\"%s\"}", armed ? "true" : "false", mesc);
                send_json(cfd, 200, resp);
            } else {
                char resp[384], mesc[256];
                escape_json_str(msg, mesc, sizeof(mesc));
                snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", mesc);
                send_json(cfd, 400, resp);
            }
        } else if (strcmp(path, "/api/bios/cancel") == 0) {
            bios_cancel_pending();
            telemetry_t btmp;
            memset(&btmp, 0, sizeof(btmp));
            read_bios_telemetry(&btmp);
            pthread_mutex_lock(&g_state_lock);
            g_tel.bios_has_pending = btmp.bios_has_pending;
            g_tel.bios_pend_emmc = btmp.bios_pend_emmc;
            g_tel.bios_pend_wol = btmp.bios_pend_wol;
            g_tel.bios_pend_power_loss = btmp.bios_pend_power_loss;
            g_tel.bios_pend_readonly = btmp.bios_pend_readonly;
            g_tel.bios_bootnext_armed = btmp.bios_bootnext_armed;
            pthread_mutex_unlock(&g_state_lock);
            send_json(cfd, 200, "{\"ok\":true,\"message\":\"已撤销待生效的 BIOS 修改\"}");
        } else if (strcmp(path, "/api/bios/reboot") == 0) {
            bool confirm = false;
            json_get_bool_in(body, strlen(body), "confirm", &confirm);
            if (!confirm) {
                send_json(cfd, 400, "{\"ok\":false,\"error\":\"缺少重启确认标记\"}");
            } else {
                send_json(cfd, 200, "{\"ok\":true,\"message\":\"正在重启并自动应用 BIOS 设置，约 40 秒后恢复访问\"}");
                (void)system("nohup sh -c 'sleep 1 && sync && /sbin/reboot' >/dev/null 2>&1 &");
            }
        } else {
            send_json(cfd, 404, "{\"ok\":false,\"error\":\"Not found\"}");
        }
    } else {
        send_json(cfd, 405, "{\"ok\":false,\"error\":\"Method not allowed\"}");
    }

    close(cfd);
    return NULL;
}

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
    if (g_server_fd >= 0) {
        shutdown(g_server_fd, SHUT_RDWR);
        close(g_server_fd);
        g_server_fd = -1;
    }
}

int main(void) {
    const char *e;
    if ((e = getenv("GATEWAY_PREFIX")) && *e) snprintf(g_gateway_prefix, sizeof(g_gateway_prefix), "%s", e);
    if ((e = getenv("SOCKET_PATH")) && *e) snprintf(g_socket_path, sizeof(g_socket_path), "%s", e);
    if ((e = getenv("CONFIG_PATH")) && *e) snprintf(g_config_path, sizeof(g_config_path), "%s", e);
    if ((e = getenv("STATIC_DIR")) && *e) snprintf(g_static_dir, sizeof(g_static_dir), "%s", e);
    if ((e = getenv("TRIM_APPVER")) && *e) snprintf(g_app_version, sizeof(g_app_version), "%s", e);

    /* Strip trailing slash from gateway prefix */
    size_t pl = strlen(g_gateway_prefix);
    while (pl > 1 && g_gateway_prefix[pl - 1] == '/') g_gateway_prefix[--pl] = '\0';

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, handle_signal);
    signal(SIGINT, handle_signal);

    if (!load_and_verify_device(&g_dev)) {
        fprintf(stderr,
            "[ERR] Unsupported hardware model: vendor='%s' product='%s' board='%s' bios='%s'. "
            "This daemon only runs on Lenovo CloudStorage X1 to protect hardware and BIOS.\n",
            g_dev.sys_vendor, g_dev.product_name, g_dev.board_name, g_dev.bios_vendor);
        return 2;
    }

    load_config();
    hw_init();

    pthread_t ctrl_th;
    if (pthread_create(&ctrl_th, NULL, control_loop_fn, NULL) != 0) {
        fprintf(stderr, "[ERR] failed to create control thread\n");
        hw_close();
        return 1;
    }

    unlink(g_socket_path);
    g_server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_server_fd < 0) {
        perror("socket");
        g_running = 0;
        pthread_join(ctrl_th, NULL);
        hw_close();
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_socket_path);

    if (bind(g_server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(g_server_fd);
        g_running = 0;
        pthread_join(ctrl_th, NULL);
        hw_close();
        return 1;
    }
    chmod(g_socket_path, 0666);

    if (listen(g_server_fd, 32) < 0) {
        perror("listen");
        close(g_server_fd);
        unlink(g_socket_path);
        g_running = 0;
        pthread_join(ctrl_th, NULL);
        hw_close();
        return 1;
    }

    printf("[INFO] lenovo_x1_hwd v%s listening on %s (prefix=%s)\n", g_app_version, g_socket_path, g_gateway_prefix);
    fflush(stdout);

    while (g_running) {
        int cfd = accept(g_server_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int *pfd = (int *)malloc(sizeof(int));
        if (!pfd) {
            close(cfd);
            continue;
        }
        *pfd = cfd;
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, client_thread_fn, pfd) != 0) {
            close(cfd);
            free(pfd);
        }
        pthread_attr_destroy(&attr);
    }

    g_running = 0;
    pthread_join(ctrl_th, NULL);
    unlink(g_socket_path);
    hw_close();
    printf("[INFO] lenovo_x1_hwd exited cleanly.\n");
    return 0;
}
