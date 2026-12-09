// xenia-controld.c - daemon unico de XENIA Control (XENIA 15G, Tongfang/Clevo).
// Ventiladores + perfil de firmware (GPU TGP) + CPU, en un solo bucle sin procesos hijos.
//
// Acceso al hardware solo a traves del kernel y del firmware (nada de puertos crudos):
//   lecturas del EC  : ec_sys (debugfs, solo lectura, con el candado del kernel)
//   escrituras       : metodos ACPI del fabricante via /proc/acpi/call (acpi_call)
//     \_SB.WMI.SCMD 0 0x68 <duty x4>    fija los ventiladores (1 byte por canal)
//     \_SB.WMI.SCMD 0 0x69 0xF          devuelve los ventiladores al auto del BIOS
//     \_SB.WMI.SCMD 0 0x79 0x190000NN   perfil de firmware (NN: 0 quiet .. 3 entertainment)
//     \_SB.WMI.GCMD 0 0x60 0            PSF4 (bit 0x04 = el firmware admite perfiles)
//     \_SB.PC00.LPCB.EC.CPCM            perfil de firmware activo
//
// Control (escribible por root y el grupo "xenia"; persiste entre reinicios):
//   /var/lib/xenia/fan      auto | bios | 0-100
//   /var/lib/xenia/profile  auto | performance | entertainment | saving | quiet
// Estado (lectura para todos): /run/xenia/status
// Config: /etc/xenia-control.conf  (ac_profile=..., bat_profile=...)
//
// Uso:  xenia-controld            daemon (lo arranca systemd)
//       xenia-controld status     muestra el estado
//       xenia-controld selftest   prueba la logica sin tocar hardware
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define RUN_DIR       "/run/xenia"         // estado (se recrea en cada arranque)
#define STATE_DIR     "/var/lib/xenia"     // elecciones del usuario (persisten)
#define STATUS_PATH   RUN_DIR "/status"
#define FAN_CTL       STATE_DIR "/fan"
#define PROF_CTL      STATE_DIR "/profile"
#define CONF_PATH     "/etc/xenia-control.conf"
#define OLD_CONF_PATH "/etc/clevo-profile.conf"
#define EC_IO         "/sys/kernel/debug/ec/ec0/io"
#define ACPI_CALL     "/proc/acpi/call"
#define NO_TURBO      "/sys/devices/system/cpu/intel_pstate/no_turbo"
#define CPU_DIR       "/sys/devices/system/cpu"
#define BOARD_PATH    "/sys/class/dmi/id/board_name"
#define BOARD_NAME    "XENIA 15G"
#define CTL_GROUP     "xenia"

#define REG_CPU  0x07
#define REG_GPU  0xCD
#define REG_RPM  0xD0          // 4 bytes: fan1 hi, fan1 lo, fan2 hi, fan2 lo

#define TICK_S        2
#define VERIFY_TICKS  15       // ~30 s: re-afirmar ventiladores y revisar perfil real
#define T_HOT         85       // manual: desde aqui 100%...
#define T_COOL        78       // ...hasta bajar de aqui
#define FAIL_MAX      3        // lecturas/escrituras fallidas seguidas antes de actuar

#define EXIT_BOARD    2        // placa no soportada (systemd no reinicia)
#define EXIT_NOACPI   3        // sin acpi_call (systemd no reinicia)

// ------------------------------------------------------------------ datos
// Curva XENIA: puntos (temperatura -> %), con interpolacion lineal entre ellos.
// Piso 25% en reposo (medido: ~2200 rpm, CPU 53-56 C).
typedef struct { int t, duty; } point_t;
static const point_t CURVE[] = {
    { 57,  25 },
    { 62,  40 },
    { 67,  55 },
    { 73,  65 },
    { 79,  78 },
    { 85,  90 },
    { 90, 100 },
};
#define NCURVE ((int)(sizeof CURVE / sizeof CURVE[0]))
#define HYST_C     4       // para bajar, la temperatura debe caer 4 C bajo la referencia...
#define DECAY_TICKS 5      // ...o quedarse estable: la referencia baja 1 C cada 10 s hasta alcanzarla
#define RAMP_UP    6       // subida maxima por tick: 3 %/s (25 -> 100 en ~25 s)
#define RAMP_DOWN  2       // bajada maxima por tick: 1 %/s (mas lenta: menos vaiven)

typedef struct { const char *name; int id; int no_turbo; const char *ppd; } profile_t;
static const profile_t PROFILES[] = {
    { "quiet",         0, 1, "power-saver" },
    { "saving",        1, 0, "balanced"    },
    { "performance",   2, 0, "performance" },
    { "entertainment", 3, 0, "balanced"    },
};
#define NPROFILES ((int)(sizeof PROFILES / sizeof PROFILES[0]))

enum { FAN_AUTO, FAN_BIOS, FAN_MANUAL };
static const char *FAN_MODE_NAME[] = { "auto", "bios", "manual" };

// ------------------------------------------------------------------ utilidades
static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
}

static int read_text(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    return 0;
}
static int write_text(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, s, strlen(s));
    close(fd);
    return n < 0 ? -1 : 0;
}
static void trim(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static const profile_t *profile_by_name(const char *n) {
    for (int i = 0; i < NPROFILES; i++) if (!strcmp(PROFILES[i].name, n)) return &PROFILES[i];
    return NULL;
}
static const profile_t *profile_by_id(long long id) {
    for (int i = 0; i < NPROFILES; i++) if (PROFILES[i].id == id) return &PROFILES[i];
    return NULL;
}
// Perfil interno que debe existir en la tabla. Si un cambio futuro lo rompe, mejor detenerse
// con un mensaje claro que seguir con un puntero nulo.
static const profile_t *profile_required(const char *n) {
    const profile_t *p = profile_by_name(n);
    if (!p) { fprintf(stderr, "error interno: falta el perfil '%s' en la tabla\n", n); abort(); }
    return p;
}

static int curve_interp(int t) {
    if (t <= CURVE[0].t) return CURVE[0].duty;
    for (int i = 1; i < NCURVE; i++)
        if (t < CURVE[i].t) {
            const point_t *a = &CURVE[i - 1], *b = &CURVE[i];
            int dt = b->t - a->t;
            return a->duty + ((b->duty - a->duty) * (t - a->t) + dt / 2) / dt;
        }
    return CURVE[NCURVE - 1].duty;
}
// Histeresis: la referencia sube con la temperatura al instante; baja de inmediato solo si la
// temperatura cae mas de HYST_C grados (y la sigue a esa distancia). Si la temperatura queda estable
// dentro del margen, la referencia baja 1 C cada DECAY_TICKS hasta alcanzarla (vuelve al piso en reposo).
typedef struct { int ref, hold; } curve_state_t;       // ref < 0 = sin referencia
static int curve_duty(curve_state_t *c, int t) {
    if (c->ref < 0 || t >= c->ref) { c->ref = t; c->hold = 0; }
    else if (t < c->ref - HYST_C) { c->ref = t + HYST_C; c->hold = 0; }
    else if (++c->hold >= DECAY_TICKS) { c->ref--; c->hold = 0; }
    return curve_interp(c->ref);
}
// Rampa: limita cuanto cambia la velocidad por tick. 'urgent' (calor) salta directo.
static int ramp(int cur, int target, int urgent) {
    if (cur < 0 || urgent) return target;
    if (target > cur) return target - cur > RAMP_UP ? cur + RAMP_UP : target;
    if (target < cur) return cur - target > RAMP_DOWN ? cur - RAMP_DOWN : target;
    return cur;
}

static int temp_ok(int t) { return t > 0 && t < 120; }

// "auto" | "bios" | 0-100  ->  modo y duty. Devuelve -1 si el texto no es valido.
static int parse_fan_ctl(const char *s, int *mode, int *duty) {
    char b[32]; snprintf(b, sizeof b, "%s", s); trim(b);
    if (!strcmp(b, "auto")) { *mode = FAN_AUTO; return 0; }
    if (!strcmp(b, "bios")) { *mode = FAN_BIOS; return 0; }
    char *end; errno = 0;
    long v = strtol(b, &end, 10);
    if (end == b || *end || errno || v < 0 || v > 100) return -1;
    *mode = FAN_MANUAL; *duty = (int)v;
    return 0;
}

// Resultado de /proc/acpi/call: "0x68", "123" o "Error: ...". Cortado en el primer NUL.
static int parse_acpi_int(const char *s, unsigned long long *v) {
    char b[64]; snprintf(b, sizeof b, "%s", s); trim(b);
    if (!b[0] || !(isdigit((unsigned char)b[0]))) return -1;
    char *end; errno = 0;
    unsigned long long x = strtoull(b, &end, 0);
    if (errno || end == b || *end) return -1;
    *v = x;
    return 0;
}

// ------------------------------------------------------------------ hardware
static int ec_fd = -1;    // ec_sys (solo lectura)
static int ac_fd = -1;    // sysfs del cargador

static int acpi_call(const char *expr, unsigned long long *out) {
    int fd = open(ACPI_CALL, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, expr, strlen(expr));
    close(fd);
    if (n < 0) return -1;
    char buf[128] = {0};
    fd = open(ACPI_CALL, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    unsigned long long v;
    if (parse_acpi_int(buf, &v)) return -1;
    if (out) *out = v;
    return 0;
}

static int ec_byte(int reg) {
    if (ec_fd < 0) return -1;
    unsigned char b;
    return pread(ec_fd, &b, 1, reg) == 1 ? b : -1;
}
static void read_rpm(int *r1, int *r2) {
    unsigned char b[4];
    *r1 = *r2 = -1;
    if (ec_fd < 0 || pread(ec_fd, b, 4, REG_RPM) != 4) return;
    int raw1 = (b[0] << 8) | b[1], raw2 = (b[2] << 8) | b[3];
    *r1 = raw1 ? 2156220 / raw1 : 0;
    *r2 = raw2 ? 2156220 / raw2 : 0;
}
// Temperaturas: EC via ec_sys; si no hay ec_sys, byte alto de GCMD 0x63 / 0x64.
static void read_temps(int *cpu, int *gpu) {
    *cpu = ec_byte(REG_CPU);
    *gpu = ec_byte(REG_GPU);
    if (ec_fd < 0) {
        unsigned long long v;
        *cpu = acpi_call("\\_SB.WMI.GCMD 0 0x63 0", &v) ? -1 : (int)((v >> 16) & 0xFF);
        *gpu = acpi_call("\\_SB.WMI.GCMD 0 0x64 0", &v) ? -1 : (int)((v >> 16) & 0xFF);
    }
}
static int read_ac(void) {
    char b[8] = {0};
    if (ac_fd < 0 || pread(ac_fd, b, sizeof b - 1, 0) <= 0) return 1;   // sin dato: asume enchufado
    return b[0] == '1';
}

static int fans_set(int pct) {
    unsigned b = (unsigned)(pct * 255 / 100) & 0xFF;
    char e[64];
    snprintf(e, sizeof e, "\\_SB.WMI.SCMD 0 0x68 0x%08X", b | b << 8 | b << 16 | b << 24);
    unsigned long long v;
    return (acpi_call(e, &v) == 0 && v == 0x68) ? 0 : -1;
}
static int fans_bios(void) {
    unsigned long long v;
    return (acpi_call("\\_SB.WMI.SCMD 0 0x69 0xF", &v) == 0 && v == 0x69) ? 0 : -1;
}
static int profile_supported(void) {
    unsigned long long v;
    return acpi_call("\\_SB.WMI.GCMD 0 0x60 0", &v) == 0 && (v & 0x04);
}
static int profile_read(void) {
    unsigned long long v;
    if (acpi_call("\\_SB.PC00.LPCB.EC.CPCM", &v)) return -1;
    return profile_by_id((long long)v) ? (int)v : -1;
}
static void profile_firmware_set(const profile_t *p) {
    char e[64];
    snprintf(e, sizeof e, "\\_SB.WMI.SCMD 0 0x79 0x%X", (0x19u << 24) | (unsigned)p->id);
    acpi_call(e, NULL);
}

static int no_turbo_read(void) {
    char b[8];
    return read_text(NO_TURBO, b, sizeof b) ? -1 : atoi(b);
}
static int cpu_max_mhz(void) {
    char b[32];
    return read_text(CPU_DIR "/cpu0/cpufreq/scaling_max_freq", b, sizeof b) ? -1 : atoi(b) / 1000;
}
// Nucleos con scaling_max_freq por debajo de cpuinfo_max_freq. Otro programa (p.ej.
// nvidia-powerd) puede bajar el limite y no devolverlo. Guarda el menor limite en *min_mhz.
static int cpu_capped_cores(int *min_mhz) {
    int capped = 0;
    *min_mhz = 0;
    DIR *d = opendir(CPU_DIR);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "cpu", 3) || !isdigit((unsigned char)e->d_name[3])) continue;
        char p[320], b[32];
        snprintf(p, sizeof p, CPU_DIR "/%s/cpufreq/scaling_max_freq", e->d_name);
        if (read_text(p, b, sizeof b)) continue;
        long cur = atol(b);
        snprintf(p, sizeof p, CPU_DIR "/%s/cpufreq/cpuinfo_max_freq", e->d_name);
        if (read_text(p, b, sizeof b)) continue;
        if (cur > 0 && cur < atol(b)) {
            capped++;
            if (!*min_mhz || cur / 1000 < *min_mhz) *min_mhz = (int)(cur / 1000);
        }
    }
    closedir(d);
    return capped;
}

// Turbo segun perfil y scaling_max_freq = cpuinfo_max_freq en cada nucleo.
static void cpu_apply(const profile_t *p) {
    write_text(NO_TURBO, p->no_turbo ? "1" : "0");
    DIR *d = opendir(CPU_DIR);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "cpu", 3) || !isdigit((unsigned char)e->d_name[3])) continue;
        char src[320], dst[320], b[32];
        snprintf(src, sizeof src, CPU_DIR "/%s/cpufreq/cpuinfo_max_freq", e->d_name);
        snprintf(dst, sizeof dst, CPU_DIR "/%s/cpufreq/scaling_max_freq", e->d_name);
        if (read_text(src, b, sizeof b) == 0) { trim(b); write_text(dst, b); }
    }
    closedir(d);
}
// Perfil de energia de GNOME (power-profiles-daemon), solo al cambiar de perfil.
static void ppd_set(const char *ppd) {
    char *argv[] = { "busctl", "set-property", "org.freedesktop.UPower.PowerProfiles",
                     "/org/freedesktop/UPower/PowerProfiles",
                     "org.freedesktop.UPower.PowerProfiles", "ActiveProfile", "s",
                     (char *)ppd, NULL };
    pid_t pid;
    if (posix_spawn(&pid, "/usr/bin/busctl", NULL, NULL, argv, environ) == 0)
        waitpid(pid, NULL, 0);
}

// ------------------------------------------------------------------ control y estado
static void ensure_ctl(const char *path, const char *def) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd >= 0) { if (write(fd, def, strlen(def)) < 0) {} close(fd); }
    struct group *g = getgrnam(CTL_GROUP);
    if (g && chown(path, 0, g->gr_gid) == 0) chmod(path, 0664);
    else chmod(path, 0644);
}

static char last_status[1024];
static void write_status(const char *s) {
    if (!strcmp(s, last_status)) return;
    int fd = open(STATUS_PATH ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t n = write(fd, s, strlen(s));
    close(fd);
    if (n < 0 || rename(STATUS_PATH ".tmp", STATUS_PATH)) return;
    snprintf(last_status, sizeof last_status, "%s", s);
}

static void load_config(const profile_t **ac, const profile_t **bat) {
    *ac = profile_required("performance");
    *bat = profile_required("quiet");
    char buf[2048];
    if (read_text(CONF_PATH, buf, sizeof buf) && read_text(OLD_CONF_PATH, buf, sizeof buf)) return;
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char k[32], v[32];
        snprintf(k, sizeof k, "%s", line); snprintf(v, sizeof v, "%s", eq + 1);
        trim(k); trim(v);
        for (char *c = k; *c; c++) *c = (char)tolower((unsigned char)*c);
        const profile_t *p = profile_by_name(v);
        if (!p) { if (!strcmp(k, "ac_profile") || !strcmp(k, "bat_profile")) logmsg("config: perfil '%s' invalido, ignorado", v); continue; }
        if (!strcmp(k, "ac_profile")) *ac = p;
        else if (!strcmp(k, "bat_profile")) *bat = p;
    }
}

static int board_ok(void) {
    const char *f = getenv("XENIA_FORCE");
    if (f && !strcmp(f, "1")) return 1;
    char b[64];
    if (read_text(BOARD_PATH, b, sizeof b)) return 0;
    trim(b);
    return !strcmp(b, BOARD_NAME);
}

// Segundos dormidos en suspension: crece al reanudar (BOOTTIME cuenta la suspension, MONOTONIC no).
static double suspend_offset(void) {
    struct timespec b, m;
    clock_gettime(CLOCK_BOOTTIME, &b);
    clock_gettime(CLOCK_MONOTONIC, &m);
    return (b.tv_sec - m.tv_sec) + (b.tv_nsec - m.tv_nsec) / 1e9;
}

// ------------------------------------------------------------------ daemon
static volatile sig_atomic_t running = 1;
static void on_sig(int s) { (void)s; running = 0; }

static int run_daemon(void) {
    if (!board_ok()) {
        logmsg("placa no soportada (se esperaba '%s'); no hago nada", BOARD_NAME);
        return EXIT_BOARD;
    }
    if (access(ACPI_CALL, W_OK)) {
        logmsg("%s no disponible o sin permiso (modulo acpi_call, root); no controlo el hardware", ACPI_CALL);
        return EXIT_NOACPI;
    }
    struct sigaction sa = { .sa_handler = on_sig };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    mkdir(RUN_DIR, 0755);
    mkdir(STATE_DIR, 0755);
    ensure_ctl(FAN_CTL, "auto\n");
    ensure_ctl(PROF_CTL, "auto\n");

    ec_fd = open(EC_IO, O_RDONLY | O_CLOEXEC);
    if (ec_fd < 0) logmsg("sin ec_sys: temperaturas via ACPI y sin rpm");
    const char *ac_paths[] = { "/sys/class/power_supply/AC/online",
                               "/sys/class/power_supply/ACAD/online",
                               "/sys/class/power_supply/ADP1/online", NULL };
    for (int i = 0; ac_paths[i] && ac_fd < 0; i++) ac_fd = open(ac_paths[i], O_RDONLY | O_CLOEXEC);

    const profile_t *ac_prof, *bat_prof;
    load_config(&ac_prof, &bat_prof);
    int prof_ok = profile_supported();
    if (!prof_ok) logmsg("el firmware no admite cambio de perfil (PSF4 sin bit 0x04); solo CPU");

    curve_state_t cs = { -1, 0 };
    int hot = 0, temp_fails = 0, last_t = -1, prev_duty = -1;
    int fan_fails = 0, applied_duty = -1, bios_active = 0, fan_error = 0;
    int last_fan_mode = -1, last_fan_bad = 0, last_prof_bad = 0;
    const profile_t *applied_prof = NULL;
    int actual_prof = -1;
    double susp = suspend_offset();
    logmsg("iniciado (ec_sys=%s, perfiles=%s, ac=%s, bateria=%s)",
           ec_fd >= 0 ? "si" : "no", prof_ok ? "si" : "no", ac_prof->name, bat_prof->name);

    for (unsigned tick = 0; running; tick++) {
        int verify = (tick % VERIFY_TICKS) == 0;
        double s = suspend_offset();
        if (s - susp > 5) {                 // reanudo de suspension: reaplicar todo
            logmsg("reanudado de suspension: reaplico perfil y ventiladores");
            applied_prof = NULL; applied_duty = -1; bios_active = 0; verify = 1;
        }
        susp = s;

        // ---- lecturas
        int cpu, gpu, r1, r2;
        read_temps(&cpu, &gpu);
        read_rpm(&r1, &r2);
        int ac = read_ac();
        int t;
        if (temp_ok(cpu)) {
            temp_fails = 0;
            t = (temp_ok(gpu) && gpu > cpu) ? gpu : cpu;
            last_t = t;
        } else {
            if (++temp_fails == 1) logmsg("lectura de temperatura del CPU invalida (%d)", cpu);
            t = last_t;
        }

        // ---- control de ventiladores
        char fbuf[32] = "auto";
        int fan_mode = FAN_AUTO, manual = 0;
        read_text(FAN_CTL, fbuf, sizeof fbuf);
        int bad = parse_fan_ctl(fbuf, &fan_mode, &manual) != 0;
        if (bad) fan_mode = FAN_AUTO;
        if (bad && !last_fan_bad) logmsg("control de ventilador invalido; uso auto");
        last_fan_bad = bad;

        const char *override = "none";
        int duty = -1;                      // -1 = auto del BIOS
        int target = -1;                    // a donde va la rampa (solo curva)
        if (fan_mode != FAN_AUTO) cs.ref = -1;
        if (fan_error) {
            override = "error";
        } else if (fan_mode != FAN_BIOS && (temp_fails >= FAIL_MAX || t < 0)) {
            duty = 100; override = "failsafe";
        } else if (fan_mode == FAN_AUTO) {
            target = curve_duty(&cs, t);
            duty = ramp(prev_duty, target, t >= T_HOT);
            hot = 0;
        } else if (fan_mode == FAN_MANUAL) {
            duty = manual;
            if (t >= T_HOT) hot = 1; else if (t <= T_COOL) hot = 0;
            if (hot && duty < 100) { duty = 100; override = "thermal"; }
        }
        prev_duty = duty;
        if (fan_mode != last_fan_mode) { logmsg("ventiladores: modo %s", FAN_MODE_NAME[fan_mode]); last_fan_mode = fan_mode; }

        if (!fan_error) {
            if (duty < 0) {
                if (!bios_active || verify) {
                    if (fans_bios() == 0) bios_active = 1;
                    applied_duty = -1;
                }
            } else if (duty != applied_duty || verify) {
                if (fans_set(duty) == 0) { applied_duty = duty; bios_active = 0; fan_fails = 0; }
                else if (++fan_fails >= FAIL_MAX) {
                    logmsg("el firmware rechaza SCMD 0x68 %d veces: devuelvo el control al BIOS", fan_fails);
                    fan_error = 1;
                    bios_active = fans_bios() == 0;
                }
            }
        }

        // ---- perfil (firmware + CPU)
        char pbuf[32] = "auto";
        read_text(PROF_CTL, pbuf, sizeof pbuf);
        trim(pbuf);
        int prof_auto = !strcmp(pbuf, "auto");
        const profile_t *want = prof_auto ? (ac ? ac_prof : bat_prof) : profile_by_name(pbuf);
        int pbad = !want;
        if (pbad) { prof_auto = 1; want = ac ? ac_prof : bat_prof; }
        if (pbad && !last_prof_bad) logmsg("control de perfil invalido ('%s'); uso auto", pbuf);
        last_prof_bad = pbad;

        if (want != applied_prof) {
            logmsg("perfil: %s (%s)", want->name, prof_auto ? (ac ? "auto, enchufado" : "auto, bateria") : "manual");
            if (prof_ok) profile_firmware_set(want);
            ppd_set(want->ppd);      // primero PPD, luego turbo: que PPD no pise el turbo
            cpu_apply(want);
            applied_prof = want;
            actual_prof = prof_ok ? profile_read() : -1;
        } else if (verify) {
            if (prof_ok) actual_prof = profile_read();
            int nt = no_turbo_read();
            int fw_drift = prof_ok && actual_prof >= 0 && actual_prof != want->id;
            int turbo_drift = nt >= 0 && nt != want->no_turbo;
            int min_mhz, capped = cpu_capped_cores(&min_mhz);
            if (fw_drift || turbo_drift || capped) {
                const profile_t *was = profile_by_id(actual_prof);
                if (fw_drift)
                    logmsg("el perfil de firmware cambio a %s (se esperaba %s): lo reaplico",
                           was ? was->name : "?", want->name);
                if (turbo_drift)
                    logmsg("el turbo cambio a %s (se esperaba %s): lo reaplico",
                           nt ? "off" : "on", want->no_turbo ? "off" : "on");
                if (capped)
                    logmsg("otro programa limito %d nucleos a %d MHz: devuelvo el maximo",
                           capped, min_mhz);
                if (prof_ok) profile_firmware_set(want);
                cpu_apply(want);
                if (prof_ok) actual_prof = profile_read();
            }
        }

        // ---- estado
        const profile_t *act = profile_by_id(actual_prof);
        char st[1024];
        snprintf(st, sizeof st,
                 "cpu=%d\ngpu=%d\nrpm1=%d\nrpm2=%d\nfan_mode=%s\nduty=%d\ntarget=%d\noverride=%s\n"
                 "profile_mode=%s\nprofile_target=%s\nprofile_actual=%s\nprofile_supported=%d\n"
                 "ac=%d\nturbo=%s\ncpumaxmhz=%d\n",
                 temp_ok(cpu) ? cpu : -1, temp_ok(gpu) ? gpu : -1, r1, r2,
                 FAN_MODE_NAME[fan_mode], duty, target < 0 ? duty : target, override,
                 prof_auto ? "auto" : want->name, want->name, act ? act->name : "?", prof_ok,
                 ac, no_turbo_read() == 0 ? "on" : "off", cpu_max_mhz());
        write_status(st);

        struct timespec ts = { TICK_S, 0 };
        while (running && nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
    }

    if (fans_bios() == 0) logmsg("detenido: ventiladores devueltos al auto del BIOS");
    else logmsg("detenido: no pude devolver los ventiladores al BIOS");
    return 0;
}

// ------------------------------------------------------------------ selftest (sin hardware)
static int failures = 0;
static void check(int cond, const char *what) {
    printf("  %s  %s\n", cond ? "ok  " : "FALLA", what);
    if (!cond) failures++;
}
static int run_selftest(void) {
    printf("curva:\n");
    check(curve_interp(45) == 25 && curve_interp(56) == 25, "45/56 C -> 25% (piso, reposo medido)");
    check(curve_interp(62) == 40 && curve_interp(90) == 100, "puntos exactos: 62 C 40%, 90 C 100%");
    check(curve_interp(60) == 34, "60 C -> 34% (interpolado entre 57 y 62)");
    check(curve_interp(76) == 72, "76 C -> 72% (interpolado entre 73 y 79)");
    check(curve_interp(110) == 100, "110 C -> 100% (tope)");
    int mono = 1;
    for (int t = 30; t < 110; t++) if (curve_interp(t + 1) < curve_interp(t)) mono = 0;
    check(mono, "curva monotona 30-110 C");
    for (int i = 1; i < NCURVE; i++)
        check(CURVE[i].t > CURVE[i - 1].t && CURVE[i].duty >= CURVE[i - 1].duty, "puntos ordenados");
    curve_state_t cs = { -1, 0 };
    check(curve_duty(&cs, 70) == curve_interp(70), "70 C -> curva directa");
    check(curve_duty(&cs, 67) == curve_interp(70), "baja a 67 C -> se mantiene (histeresis 4 C)");
    check(curve_duty(&cs, 64) == curve_interp(68), "baja a 64 C -> sigue 4 C atras (68 C)");
    check(curve_duty(&cs, 72) == curve_interp(72), "sube a 72 C -> sube al instante");
    cs = (curve_state_t){ -1, 0 };
    curve_duty(&cs, 62); curve_duty(&cs, 55);              // enfria: referencia en 59
    int last = 0;
    for (int i = 0; i < 40; i++) last = curve_duty(&cs, 55);
    check(cs.ref == 55 && last == 25, "estable en 55 C -> la referencia baja sola y vuelve al piso 25%");
    printf("rampa:\n");
    check(ramp(-1, 60, 0) == 60, "sin velocidad previa (BIOS) -> directo");
    check(ramp(25, 100, 0) == 31, "25 -> 100: sube 6 por tick");
    check(ramp(97, 100, 0) == 100, "97 -> 100: llega sin pasarse");
    check(ramp(100, 25, 0) == 98, "100 -> 25: baja 2 por tick");
    check(ramp(26, 25, 0) == 25, "26 -> 25: llega sin pasarse");
    check(ramp(25, 100, 1) == 100, "calor (>= 85 C): directo a 100");
    int d2 = 25, n = 0;
    while (d2 < 100 && n < 50) { d2 = ramp(d2, 100, 0); n++; }
    check(n == 13, "25 -> 100 en 13 ticks (~26 s)");

    printf("control de ventilador:\n");
    int m, d = -1;
    check(parse_fan_ctl("auto\n", &m, &d) == 0 && m == FAN_AUTO, "'auto'");
    check(parse_fan_ctl("bios", &m, &d) == 0 && m == FAN_BIOS, "'bios'");
    check(parse_fan_ctl(" 40\n", &m, &d) == 0 && m == FAN_MANUAL && d == 40, "'40'");
    check(parse_fan_ctl("101", &m, &d) == -1, "'101' rechazado");
    check(parse_fan_ctl("-5", &m, &d) == -1, "'-5' rechazado");
    check(parse_fan_ctl("40abc", &m, &d) == -1, "'40abc' rechazado");
    check(parse_fan_ctl("", &m, &d) == -1, "vacio rechazado");

    printf("resultado de acpi_call:\n");
    unsigned long long v = 0;
    check(parse_acpi_int("0x68", &v) == 0 && v == 0x68, "'0x68'");
    check(parse_acpi_int("0x121c", &v) == 0 && v == 0x121c, "'0x121c'");
    check(parse_acpi_int("3", &v) == 0 && v == 3, "'3'");
    check(parse_acpi_int("Error: AE_NOT_FOUND", &v) == -1, "error rechazado");
    check(parse_acpi_int("not called", &v) == -1, "'not called' rechazado");
    check(parse_acpi_int("", &v) == -1, "vacio rechazado");

    printf("perfiles:\n");
    check(profile_by_name("performance") && profile_by_name("performance")->id == 2, "performance = 2");
    check(profile_by_name("quiet")->no_turbo == 1, "quiet apaga el turbo");
    check(profile_by_name("rm -rf /") == NULL, "nombre arbitrario rechazado");
    check(profile_by_id(3) && !strcmp(profile_by_id(3)->name, "entertainment"), "id 3 = entertainment");
    check(profile_by_id(-1) == NULL && profile_by_id(9) == NULL, "ids fuera de rango");

    printf("duty -> byte SCMD 0x68:\n");
    check((25 * 255 / 100) == 0x3F && (100 * 255 / 100) == 0xFF && (0 * 255 / 100) == 0, "25%=0x3F 100%=0xFF 0%=0");

    printf("\n%s (%d fallas)\n", failures ? "SELFTEST FALLO" : "SELFTEST OK", failures);
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return run_daemon();
    if (!strcmp(argv[1], "selftest")) return run_selftest();
    if (!strcmp(argv[1], "status")) {
        char b[1024];
        if (read_text(STATUS_PATH, b, sizeof b)) { fprintf(stderr, "sin estado (%s)\n", STATUS_PATH); return 1; }
        fputs(b, stdout);
        return 0;
    }
    fprintf(stderr, "uso: %s [status|selftest]\n", argv[0]);
    return 1;
}
