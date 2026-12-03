#include "dslab.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EXIT_USAGE 2
#define EXIT_HW 3

static void usage(void) {
    fprintf(stderr,
        "dslab - DSLogic Plus command line capture\n\n"
        "Usage:\n"
        "  dslab doctor [--json]\n"
        "  dslab devices [--json]\n"
        "  dslab capabilities [--json]\n"
        "  dslab capture once --channels D0[,D1...] [options] [--json]\n"
        "  dslab convert --raw PATH --dsl PATH --channels D0,D1 --rate 10M [--json]\n"
        "  dslab firmware status [--json]\n"
        "  dslab firmware install --file PATH --pid 0020 [--json]\n\n"
        "Capture options:\n"
        "  --rate RATE          sample rate, e.g. 1M, 10MHz, 1000000\n"
        "  --duration TIME      capture duration, e.g. 10ms, 1s\n"
        "  --samples N          explicit sample limit (overrides duration)\n"
        "  --operation MODE     buffer (default), stream, or internal self-test\n"
        "  --stream             stream mode instead of buffer mode\n"
        "  --mode N             channel mode id; list them with 'dslab capabilities'\n"
        "                       (stream 0..3, buffer 20..22 on DSLogic Plus)\n"
        "  --channel-mode SPEC  channel mode by id or capacity: 4ch, 8ch, 16ch,\n"
        "                       D0-D3. See 'dslab capabilities' channel_modes\n"
        "  --trigger SPEC       e.g. D0=R  or  D0=R,D3=1\n"
        "  --trigger-pos PCT    trigger position in percent (default 0)\n"
        "  --vth VOLTS          threshold voltage, e.g. 1.8\n"
        "  --check-freq SPEC    measure frequency and compare with expected,\n"
        "                       e.g. D0=2880000 or D0=2.88M,D1=44100\n"
        "  --freq-tol PCT       tolerance for --check-freq (default 5)\n"
        "  --format WHAT        output files: vcd (default), dsl (DSView project),\n"
        "                       or all; the raw dump is always written\n"
        "  --decoder SPEC       attach a protocol decoder to the DSL, repeatable:\n"
        "                       'i2s:sck=D0,ws=D2,sd=D1' or 'uart:rx=D1,baudrate=115200'\n"
        "                       (id must be a DSView decoder directory name)\n"
        "  --out DIR            output directory (default runs/<timestamp>)\n"
        "  --res DIR            DSView resource directory with firmware\n"
        "  --timeout MS         hard process timeout in milliseconds\n"
        "  --json               machine readable output on stdout\n"
        "  --verbose            show DSView driver diagnostics on stderr\n");
}

static const char *arg_value(int argc, char **argv, const char *name) {
    for (int i = 0; i < argc - 1; i++)
        if (!strcmp(argv[i], name)) return argv[i + 1];
    return NULL;
}
static int has_flag(int argc, char **argv, const char *name) {
    for (int i = 0; i < argc; i++) if (!strcmp(argv[i], name)) return 1;
    return 0;
}

/* --decoder id[:key=value][,key=value]...  key 的值写成 D0..D15 就是绑探针，
 * 其余当作解码器选项（纯整数当数值，否则当字符串）。绑定值不写裸数字，否则
 * 和整数选项分不开。 */
static int parse_decoder_spec(const char *spec, dslab_decoder_spec *out,
                              char *err, size_t errlen) {
    memset(out, 0, sizeof(*out));
    if (!spec || !*spec) {
        snprintf(err, errlen, "--decoder wants id[:key=value,...]");
        return -1;
    }
    char buf[256];
    if (strlen(spec) >= sizeof(buf)) {
        snprintf(err, errlen, "decoder spec '%.32s...' is too long", spec);
        return -1;
    }
    snprintf(buf, sizeof(buf), "%s", spec);
    char *opts = NULL;
    char *colon = strchr(buf, ':');
    if (colon) {
        *colon = 0;
        opts = colon + 1;
    }
    if (!buf[0] || strlen(buf) >= sizeof(out->id)) {
        snprintf(err, errlen, "decoder spec needs an id such as i2s or uart");
        return -1;
    }
    snprintf(out->id, sizeof(out->id), "%s", buf);
    if (!opts || !*opts) return 0;

    for (char *tok = strtok(opts, ","); tok; tok = strtok(NULL, ",")) {
        char *eq = strchr(tok, '=');
        if (!eq) {
            snprintf(err, errlen, "decoder %s expects key=value, got '%s'", out->id, tok);
            return -1;
        }
        *eq = 0;
        const char *key = tok, *val = eq + 1;
        if (!*key || !*val) {
            snprintf(err, errlen, "decoder %s has an empty key or value in '%s=%s'",
                     out->id, key, val);
            return -1;
        }
        if (val[0] == 'd' || val[0] == 'D') {
            char *end = NULL;
            long n = strtol(val + 1, &end, 10);
            if (end && !*end && n >= 0 && n < DSLAB_MAX_CHANNELS) {
                if (out->nbinds >= DSLAB_MAX_DECODER_BINDS) {
                    snprintf(err, errlen, "decoder %s binds more than %d channels",
                             out->id, DSLAB_MAX_DECODER_BINDS);
                    return -1;
                }
                snprintf(out->binds[out->nbinds].name,
                         sizeof(out->binds[0].name), "%s", key);
                out->binds[out->nbinds].probe = (int)n;
                out->nbinds++;
                continue;
            }
        }
        if (out->noptions >= DSLAB_MAX_DECODER_OPTIONS) {
            snprintf(err, errlen, "decoder %s sets more than %d options",
                     out->id, DSLAB_MAX_DECODER_OPTIONS);
            return -1;
        }
        dslab_decoder_option *o = &out->options[out->noptions++];
        snprintf(o->name, sizeof(o->name), "%s", key);
        char *end = NULL;
        long long num = strtoll(val, &end, 10);
        if (end && !*end) {
            o->numeric = true;
            o->number = num;
        } else {
            snprintf(o->value, sizeof(o->value), "%s", val);
        }
    }
    return 0;
}

static int collect_decoders(int argc, char **argv, dslab_decoder_spec *decs,
                            char *err, size_t errlen) {
    int n = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--decoder")) continue;
        if (i + 1 >= argc) {
            snprintf(err, errlen, "--decoder needs a value");
            return -1;
        }
        if (n >= DSLAB_MAX_DECODERS) {
            snprintf(err, errlen, "at most %d --decoder specs", DSLAB_MAX_DECODERS);
            return -1;
        }
        if (parse_decoder_spec(argv[i + 1], &decs[n], err, errlen) != 0) return -1;
        n++;
    }
    return n;
}

static void emit_error(bool json, const char *code, const char *msg) {
    if (json) {
        dslab_buf b;
        json_init(&b);
        json_raw(&b, "{\"ok\":false,");
        json_kv_str(&b, "error", code);
        json_raw(&b, ",");
        json_kv_str(&b, "message", msg);
        json_raw(&b, "}\r\n");
        fwrite(b.data, 1, b.len, stdout);
        fflush(stdout);
        json_free(&b);
    } else {
        fprintf(stderr, "dslab: %s\n", msg);
    }
}

static int option_takes_value(const char *name) {
    static const char *const valued[] = {
        "--res", "--channels", "--rate", "--duration", "--samples",
        "--operation", "--mode", "--channel-mode", "--ch-mode",
        "--trigger", "--trigger-pos", "--vth",
        "--check-freq", "--freq-tol",
        "--limit", "--out", "--timeout", "--file", "--format",
        "--raw", "--dsl", "--decoder",
    };
    for (size_t i = 0; i < sizeof(valued) / sizeof(valued[0]); i++)
        if (!strcmp(name, valued[i])) return 1;
    return 0;
}

static int option_known(const char *name) {
    static const char *const flags[] = {"--json", "--verbose", "--stream", "--help"};
    for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++)
        if (!strcmp(name, flags[i])) return 1;
    return option_takes_value(name);
}

static int validate_options(int argc, char **argv, bool json) {
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--", 2) != 0) continue;
        if (!option_known(argv[i])) {
            char msg[256];
            snprintf(msg, sizeof(msg), "unknown option '%s' (use --rate for sample rate)", argv[i]);
            emit_error(json, "usage", msg);
            return -1;
        }
        if (option_takes_value(argv[i])) {
            if (i + 1 >= argc || !strncmp(argv[i + 1], "--", 2)) {
                char msg[256];
                snprintf(msg, sizeof(msg), "option '%s' needs a value", argv[i]);
                emit_error(json, "usage", msg);
                return -1;
            }
            i++;
        }
    }
    return 0;
}

static int boot_context(int argc, char **argv, bool json, char *err, size_t errlen) {
    static char res[900];
    const char *p = arg_value(argc, argv, "--res");
    if (p && *p) snprintf(res, sizeof(res), "%s", p);
    else dslab_res_dir(res, sizeof(res));
    if (!res[0]) {
        snprintf(err, errlen, "DSView resource directory not found; pass --res or set DSLAB_RES_DIR");
        return -1;
    }
    if (dslab_lib_init(res, NULL, err, errlen) != 0) return -1;
    return 0;
}

static int cmd_doctor(int argc, char **argv, bool json) {
    char err[512] = {0};
    static char res[900];
    const char *p = arg_value(argc, argv, "--res");
    if (p && *p) snprintf(res, sizeof(res), "%s", p);
    else dslab_res_dir(res, sizeof(res));

    dslab_buf b;
    json_init(&b);
    json_raw(&b, "{");
    if (!res[0]) {
        json_kv_bool(&b, "ok", false);
        json_raw(&b, ",");
        json_kv_str(&b, "error", "res_dir_not_found");
        json_raw(&b, "}\r\n");
        if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
        else fprintf(stderr, "dslab: DSView resource dir not found\n");
        json_free(&b);
        return EXIT_HW;
    }
    bool inited = dslab_lib_init(res, NULL, err, sizeof(err)) == 0;
    json_kv_bool(&b, "lib_init", inited);
    json_raw(&b, ",");
    json_kv_str(&b, "resource_dir", res);
    int ndev = 0;
    dslab_device *devs = NULL;
    bool scanned = false;
    if (inited) {
        scanned = dslab_scan(&devs, &ndev, err, sizeof(err)) == 0;
        json_raw(&b, ",");
        json_kv_bool(&b, "device_scan", scanned);
        json_raw(&b, ",");
        json_kv_i64(&b, "device_count", ndev);
    }
    dslab_caps caps;
    bool have_caps = false;
    if (ndev > 0 && dslab_open(-1, NULL, err, sizeof(err)) == 0) {
        if (dslab_caps_get(&caps, err, sizeof(err)) == 0) {
            have_caps = true;
            json_raw(&b, ",");
            json_kv_str(&b, "model", caps.model);
            json_raw(&b, ",");
            json_kv_str(&b, "driver", caps.driver);
            json_raw(&b, ",");
            json_kv_i64(&b, "total_channels", caps.total_channels);
            json_raw(&b, ",");
            json_kv_u64(&b, "hw_depth", caps.hw_depth);
        }
    }
    bool ok = inited && scanned && ndev > 0 && have_caps;
    json_raw(&b, ",");
    json_kv_bool(&b, "ok", ok);
    if (err[0]) { json_raw(&b, ","); json_kv_str(&b, "message", err); }
    json_raw(&b, "}\r\n");
    if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
    else {
        printf("resource_dir : %s\n", res);
        printf("lib_init     : %s\n", inited ? "ok" : "failed");
        printf("device_scan  : %s\n", scanned ? "ok" : "failed");
        printf("device_count : %d\n", ndev);
        if (have_caps) {
            printf("model        : %s\n", caps.model);
            printf("channels     : %d\n", caps.total_channels);
        }
        if (err[0]) printf("message      : %s\n", err);
    }
    json_free(&b);
    free(devs);
    return ok ? 0 : EXIT_HW;
}

static int cmd_devices(int argc, char **argv, bool json) {
    char err[512] = {0};
    if (boot_context(argc, argv, json, err, sizeof(err)) != 0) {
        emit_error(json, "init_failed", err);
        return EXIT_HW;
    }
    dslab_device *devs = NULL;
    int n = 0;
    if (dslab_scan(&devs, &n, err, sizeof(err)) != 0) {
        emit_error(json, "scan_failed", err);
        return EXIT_HW;
    }
    dslab_buf b;
    json_init(&b);
    json_raw(&b, "{\"ok\":true,\"devices\":[");
    for (int i = 0; i < n; i++) {
        if (i) json_raw(&b, ",");
        json_raw(&b, "{");
        json_kv_i64(&b, "index", i);
        json_raw(&b, ",");
        json_kv_str(&b, "name", devs[i].name);
        json_raw(&b, ",");
        json_kv_u64(&b, "handle", devs[i].handle);
        json_raw(&b, "}");
    }
    json_raw(&b, "]}\r\n");
    if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
    else {
        printf("%d device(s)\n", n);
        for (int i = 0; i < n; i++) printf("  [%d] %s\n", i, devs[i].name);
    }
    json_free(&b);
    free(devs);
    return n > 0 ? 0 : EXIT_HW;
}

static int cmd_capabilities(int argc, char **argv, bool json) {
    char err[512] = {0};
    if (boot_context(argc, argv, json, err, sizeof(err)) != 0) {
        emit_error(json, "init_failed", err);
        return EXIT_HW;
    }
    dslab_device *devs = NULL;
    int n = 0;
    if (dslab_scan(&devs, &n, err, sizeof(err)) != 0 || n == 0) {
        emit_error(json, "no_device", err[0] ? err : "no DSLogic device found");
        return EXIT_HW;
    }
    free(devs);
    if (dslab_open(-1, NULL, err, sizeof(err)) != 0) {
        emit_error(json, "open_failed", err);
        return EXIT_HW;
    }
    /* The library filters the channel-mode list by the active operation mode,
     * so "--operation buffer" is the only way to see the buffer family
     * (the driver defaults to stream). */
    const char *operation_s = arg_value(argc, argv, "--operation");
    if (operation_s) {
        int operation;
        if (!strcmp(operation_s, "buffer")) operation = LO_OP_BUFFER;
        else if (!strcmp(operation_s, "stream")) operation = LO_OP_STREAM;
        else if (!strcmp(operation_s, "internal")) operation = LO_OP_INTEST;
        else {
            emit_error(json, "usage", "--operation must be buffer, stream, or internal");
            return EXIT_USAGE;
        }
        if (dslab_set_device_mode(LOGIC, err, sizeof(err)) != 0 ||
            dslab_set_operation_mode(operation, err, sizeof(err)) != 0) {
            emit_error(json, "config_failed", err);
            return EXIT_HW;
        }
    }
    dslab_caps caps;
    if (dslab_caps_get(&caps, err, sizeof(err)) != 0) {
        emit_error(json, "caps_failed", err);
        return EXIT_HW;
    }
    dslab_channel *chs = NULL;
    int nch = 0;
    dslab_channels_get(&chs, &nch, err, sizeof(err));
    dslab_channel_mode *modes = NULL;
    int nmodes = 0;
    dslab_channel_modes_get(&modes, &nmodes, err, sizeof(err));

    dslab_buf b;
    json_init(&b);
    json_raw(&b, "{");
    json_kv_str(&b, "model", caps.model);
    json_raw(&b, ",");
    json_kv_str(&b, "driver", caps.driver);
    json_raw(&b, ",");
    json_kv_i64(&b, "total_channels", caps.total_channels);
    json_raw(&b, ",");
    json_kv_u64(&b, "hw_depth_bytes", caps.hw_depth);
    json_raw(&b, ",");
    json_kv_u64(&b, "current_sample_rate", caps.sample_rate);
    json_raw(&b, ",");
    json_kv_u64(&b, "current_sample_limit", caps.sample_limit);
    json_raw(&b, ",");
    json_kv_bool(&b, "stream", caps.stream);
    json_raw(&b, ",");
    json_kv_double(&b, "vth", caps.vth);
    json_raw(&b, ",\"channels\":[");
    for (int i = 0; i < nch; i++) {
        if (i) json_raw(&b, ",");
        json_raw(&b, "{");
        json_kv_i64(&b, "index", chs[i].index);
        json_raw(&b, ",");
        json_kv_str(&b, "name", chs[i].name);
        json_raw(&b, ",");
        json_kv_bool(&b, "enabled", chs[i].enabled);
        json_raw(&b, "}");
    }
    json_raw(&b, "],\"channel_modes\":[");
    for (int i = 0; i < nmodes; i++) {
        if (i) json_raw(&b, ",");
        json_raw(&b, "{");
        json_kv_i64(&b, "id", modes[i].id);
        json_raw(&b, ",");
        json_kv_str(&b, "name", modes[i].name);
        json_raw(&b, ",");
        json_kv_i64(&b, "channels", dslab_mode_channel_count(modes[i].name));
        json_raw(&b, ",");
        json_kv_u64(&b, "min_rate", modes[i].min_rate);
        json_raw(&b, ",");
        json_kv_u64(&b, "max_rate", modes[i].max_rate);
        json_raw(&b, ",");
        json_kv_i64(&b, "rate_count", modes[i].rate_count);
        json_raw(&b, "}");
    }
    json_raw(&b, "],\"samplerates\":[");
    uint64_t *rates = NULL;
    int nrates = 0;
    dslab_rates_get(&rates, &nrates, err, sizeof(err));
    for (int i = 0; i < nrates; i++) {
        if (i) json_raw(&b, ",");
        char tmp[32]; snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)rates[i]);
        json_raw(&b, tmp);
    }
    json_raw(&b, "]}\r\n");
    if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
    else {
        printf("model         : %s\n", caps.model);
        printf("channels      : %d\n", caps.total_channels);
        printf("channel mode  : %d\n", caps.channel_mode);
        printf("sample rate   : %llu\n", (unsigned long long)caps.sample_rate);
        printf("sample limit  : %llu\n", (unsigned long long)caps.sample_limit);
        printf("hw depth      : %llu bytes\n", (unsigned long long)caps.hw_depth);
        printf("channel modes : %d\n", nmodes);
        for (int i = 0; i < nmodes; i++)
            printf("  id=%-3d ch=%-2d %llu..%llu Hz (%d rates)  %s\n",
                   modes[i].id, dslab_mode_channel_count(modes[i].name),
                   (unsigned long long)modes[i].min_rate,
                   (unsigned long long)modes[i].max_rate, modes[i].rate_count,
                   modes[i].name);
    }
    json_free(&b);
    free(chs);
    free(modes);
    free(rates);
    return 0;
}

/* -2: the device offered no modes (hardware error), -1: bad spec (usage). */
static int resolve_channel_mode(const char *spec, bool want_stream,
                                char *err, size_t errlen) {
    dslab_channel_mode *modes = NULL;
    int nmodes = 0;
    if (dslab_channel_modes_get(&modes, &nmodes, err, errlen) != 0 || nmodes == 0) {
        if (!err[0]) snprintf(err, errlen, "device offered no channel modes");
        return -2;
    }
    int id = dslab_resolve_channel_mode(spec, modes, nmodes, err, errlen);
    if (id >= 0) {
        /* "4ch" is ambiguous when both families are listed. The library names
         * buffer modes "Use Channels 0~3" and stream modes "Use 3 Channels",
         * so prefer the family that matches the operation mode. */
        for (int i = 0; i < nmodes; i++) {
            if (modes[i].id != id) continue;
            int is_buffer = strstr(modes[i].name, "Channels 0~") != NULL;
            if (is_buffer == !want_stream) break;
            for (int j = 0; j < nmodes; j++) {
                if (modes[j].id == id) continue;
                if ((strstr(modes[j].name, "Channels 0~") != NULL) != !want_stream) continue;
                if (dslab_mode_channel_count(modes[j].name) !=
                    dslab_mode_channel_count(modes[i].name)) continue;
                id = modes[j].id;
                break;
            }
            break;
        }
    }
    free(modes);
    return id;
}

/* Real sample rate of a channel mode at a requested rate.
 *
 * The library never validates a rate: config_set() stores it verbatim and
 * dsl_fpga_arm() derives an *integer* divider from the mode, so the hardware
 * clock can only ever be base/div. Measured on a 4.000 MHz square wave
 * (mean high run x 8 MHz, tools/eff_rate.py) across every mode of this
 * profile:
 *
 *   req <= 100 MHz   fs = 100 MHz / ceil(100 MHz / req)
 *   req  > 100 MHz   only exact multiples of 100 MHz up to the mode ceiling
 *                    are real (200 MHz in the 8-channel buffer mode, 400 MHz
 *                    in the 4-channel one); anything in between silently
 *                    runs at 100 MHz, e.g. 150 MHz and 300 MHz.
 *
 * The base is the profile's hw_max_samplerate, which dsl.h sets to 100 MHz
 * for *every* LOGIC mode - not the mode's nominal max_samplerate. That is
 * why 16 MHz really samples at 14.29 MHz (div 7) and 63 MHz at 50 MHz.
 */
static uint64_t mode_ceiling(int mode_id) {
    static const dslab_mode_table_entry table[] = {
#define DSLAB_MODE_ROW(_id, _ch, _ceil, _stream) {_id, _ch, _ceil, _stream},
        DSLAB_MODE_TABLE(DSLAB_MODE_ROW)
#undef DSLAB_MODE_ROW
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (table[i].id == mode_id) return table[i].ceiling;
    return 0;
}

#define DSLAB_HW_BASE 100000000ULL

static uint64_t effective_rate(int mode_id, uint64_t rate)
{
    uint64_t ceiling = mode_ceiling(mode_id);
    if (rate == 0) return 0;
    if (rate > DSLAB_HW_BASE) {
        /* Above the base clock only the doubled (200 MHz) and quadrupled
         * (400 MHz) gears exist, and only where the mode allows them. Measured:
         * 200 MHz in both the 8-channel and 4-channel buffer modes, 400 MHz in
         * the 4-channel one; 150 MHz, 250 MHz, 300 MHz and 350 MHz all quietly
         * run at 100 MHz (a 300 MHz request reads a 4 MHz input back as
         * 12 MHz, i.e. the data really is at 100 MHz). */
        uint64_t mult = rate / DSLAB_HW_BASE;
        if (rate % DSLAB_HW_BASE == 0 && (mult == 2 || mult == 4) &&
            (!ceiling || rate <= ceiling))
            return rate;
        return DSLAB_HW_BASE;
    }
    uint64_t div = (DSLAB_HW_BASE + rate - 1) / rate;
    return DSLAB_HW_BASE / div;
}

static int cmd_capture(int argc, char **argv, bool json) {
    char err[512] = {0};
    char warn[256] = {0};
    const char *chspec = arg_value(argc, argv, "--channels");
    if (!chspec) {
        emit_error(json, "usage", "--channels is required");
        return EXIT_USAGE;
    }
    if (boot_context(argc, argv, json, err, sizeof(err)) != 0) {
        emit_error(json, "init_failed", err);
        return EXIT_HW;
    }
    dslab_device *devs = NULL;
    int n = 0;
    if (dslab_scan(&devs, &n, err, sizeof(err)) != 0) {
        emit_error(json, "scan_failed", err);
        return EXIT_HW;
    }
    free(devs);
    if (n == 0) {
        emit_error(json, "no_device", "no DSLogic device found");
        return EXIT_HW;
    }
    if (dslab_open(-1, NULL, err, sizeof(err)) != 0) {
        emit_error(json, "open_failed", err);
        return EXIT_HW;
    }

    if (dslab_set_device_mode(LOGIC, err, sizeof(err)) != 0) {
        emit_error(json, "config_failed", err);
        return EXIT_HW;
    }
    bool stream = has_flag(argc, argv, "--stream");
    const char *operation_s = arg_value(argc, argv, "--operation");
    int operation = stream ? LO_OP_STREAM : LO_OP_BUFFER;
    if (operation_s) {
        if (!strcmp(operation_s, "buffer")) operation = LO_OP_BUFFER;
        else if (!strcmp(operation_s, "stream")) operation = LO_OP_STREAM;
        else if (!strcmp(operation_s, "internal")) operation = LO_OP_INTEST;
        else {
            emit_error(json, "usage", "--operation must be buffer, stream, or internal");
            return EXIT_USAGE;
        }
    }
    if (dslab_set_operation_mode(operation, err, sizeof(err)) != 0) {
        emit_error(json, "config_failed", err);
        return EXIT_HW;
    }
    int indices[DSLAB_MAX_CHANNELS];
    int count = 0;
    if (dslab_parse_channels(chspec, indices, &count, err, sizeof(err)) != 0 || count == 0) {
        emit_error(json, "usage", err[0] ? err : "no channels selected");
        return EXIT_USAGE;
    }
    const char *mode_s = arg_value(argc, argv, "--mode");
    const char *chmode_s = arg_value(argc, argv, "--channel-mode");
    if (!chmode_s) chmode_s = arg_value(argc, argv, "--ch-mode");
    if (mode_s) {
        if (dslab_set_channel_mode(atoi(mode_s), err, sizeof(err)) != 0) {
            emit_error(json, "config_failed", err);
            return EXIT_HW;
        }
    } else if (chmode_s) {
        int id = resolve_channel_mode(chmode_s, operation == LO_OP_STREAM,
                                      err, sizeof(err));
        if (id < 0) {
            emit_error(json, id == -2 ? "caps_failed" : "usage", err);
            return EXIT_HW;
        }
        if (dslab_set_channel_mode(id, err, sizeof(err)) != 0) {
            emit_error(json, "config_failed", err);
            return EXIT_HW;
        }
    }
    const char *vth_s = arg_value(argc, argv, "--vth");
    if (vth_s) {
        if (dslab_set_vth(atof(vth_s), err, sizeof(err)) != 0) {
            emit_error(json, "config_failed", err);
            return EXIT_HW;
        }
    }

    dslab_freq_request freq_req[DSLAB_MAX_FREQ_CHECKS];
    int nfreq = 0;
    const char *freq_s = arg_value(argc, argv, "--check-freq");
    if (freq_s) {
        nfreq = dslab_parse_freq_spec(freq_s, freq_req, DSLAB_MAX_FREQ_CHECKS, err, sizeof(err));
        if (nfreq < 0) {
            emit_error(json, "usage", err);
            return EXIT_USAGE;
        }
    }
    double freq_tol = 5.0;
    const char *tol_s = arg_value(argc, argv, "--freq-tol");
    if (tol_s) {
        char *endp = NULL;
        freq_tol = strtod(tol_s, &endp);
        if (endp == tol_s || (endp && *endp) || freq_tol < 0) {
            emit_error(json, "usage", "invalid --freq-tol");
            return EXIT_USAGE;
        }
    }
    uint64_t rate = 0;
    const char *rate_s = arg_value(argc, argv, "--rate");
    if (rate_s && dslab_parse_rate(rate_s, &rate) != 0) {
        emit_error(json, "usage", "invalid --rate");
        return EXIT_USAGE;
    }
    if (rate == 0) {
        dslab_caps caps;
        if (dslab_caps_get(&caps, err, sizeof(err)) != 0) {
            emit_error(json, "caps_failed", err);
            return EXIT_HW;
        }
        rate = caps.sample_rate;
    }
    /* Auto-select the channel mode when the caller did not name one. The
     * library default is the 16-channel stream mode (20 MHz ceiling), so
     * without this a 3-channel 100 MHz request runs at 20 MHz and nothing in
     * the report says so. Never call dslab_channel_modes_get() here: it probes
     * by switching modes, and a failed probe leaves the device in a mode the
     * ceiling check below would then read. */
    if (!mode_s && !chmode_s) {
        static const dslab_mode_table_entry table[] = {
#define DSLAB_MODE_ROW(_id, _ch, _ceil, _stream) {_id, _ch, _ceil, _stream},
            DSLAB_MODE_TABLE(DSLAB_MODE_ROW)
#undef DSLAB_MODE_ROW
        };
        const int ntable = (int)(sizeof(table) / sizeof(table[0]));
        int auto_mode = -1;
        /* Straight from the table, never by querying the device: probing
         * channel modes switches them, and the probe may not restore the one it
         * started from. The row order puts the narrow, slow modes first so the
         * pick costs the least bandwidth that still reaches the rate. */
        for (int i = 0; i < ntable; i++) {
            if (table[i].stream != (operation == LO_OP_STREAM)) continue;
            if (table[i].channels < count || rate > table[i].ceiling) continue;
            if (auto_mode < 0 || table[i].ceiling < mode_ceiling(auto_mode))
                auto_mode = table[i].id;
        }
        if (auto_mode >= 0 && dslab_set_channel_mode(auto_mode, err, sizeof(err)) != 0)
            snprintf(warn, sizeof(warn),
                     "could not switch to channel mode %d: %s", auto_mode, err);
    }
    int active_mode = -1;
    uint64_t ceiling = 0;
    {
        dslab_caps caps;
        if (dslab_caps_get(&caps, err, sizeof(err)) == 0) {
            active_mode = caps.channel_mode;
            ceiling = mode_ceiling(active_mode);
        }
    }
    if (active_mode >= 0 && ceiling && rate > ceiling) {
        snprintf(err, sizeof(err),
                 "sample rate %llu Hz exceeds channel mode %d ceiling %llu Hz "
                 "(%d channels); pick a wider channel mode or a lower rate",
                 (unsigned long long)rate, active_mode, (unsigned long long)ceiling,
                 count);
        emit_error(json, "rate_exceeds_mode", err);
        return EXIT_USAGE;
    }
    /* Channel enables go last: switching the channel mode (above, including the
     * automatic pick) makes the driver re-apply its own channel list, which
     * turns every probe back on. Enabling before the switch therefore captured
     * all 16 channels even for "--channels D0" -- and, worse, the packer then
     * emitted 16-bit samples that the single-lane decoders misread. */
    dslab_channel *chs = NULL;
    int nch = 0;
    if (dslab_channels_get(&chs, &nch, err, sizeof(err)) != 0) {
        emit_error(json, "caps_failed", err);
        return EXIT_HW;
    }
    for (int i = 0; i < nch; i++) {
        bool want = false;
        for (int k = 0; k < count; k++) if (indices[k] == chs[i].index) want = true;
        if (dslab_enable_channel(chs[i].index, want, err, sizeof(err)) != 0) {
            free(chs);
            emit_error(json, "config_failed", err);
            return EXIT_HW;
        }
        chs[i].enabled = want;
    }
    if (dslab_set_samplerate(rate, err, sizeof(err)) != 0) {
        free(chs);
        emit_error(json, "config_failed", err);
        return EXIT_HW;
    }
    /* 实际采样率由分频模型推导，不再回读请求值。
     *
     * 驱动用 hw_max_samplerate（本 profile 所有 LOGIC 模式都是 100 MHz）
     * 做整数分频，所以只有 100 MHz / div 这些点可达到；requested 与 actual
     * 不一致时，时间轴必须按 sample_rate_actual 换算。 */
    uint64_t rate_actual = effective_rate(active_mode, rate);
    int rate_verified = rate_actual != 0;
    if (rate_actual == 0) {
        rate_actual = rate;
    } else if (rate_actual != rate && !warn[0]) {
        snprintf(warn, sizeof(warn),
                 "requested %llu Hz but this mode samples at %llu Hz "
                 "(integer divider of the 100 MHz base); timing has to be "
                 "scaled with sample_rate_actual, not sample_rate",
                 (unsigned long long)rate, (unsigned long long)rate_actual);
    }
    uint64_t samples = 0;
    const char *samples_s = arg_value(argc, argv, "--samples");
    const char *dur_s = arg_value(argc, argv, "--duration");
    if (samples_s) samples = strtoull(samples_s, NULL, 0);
    else if (dur_s) {
        uint64_t ms = 0;
        if (dslab_parse_duration(dur_s, &ms) != 0) {
            free(chs);
            emit_error(json, "usage", "invalid --duration");
            return EXIT_USAGE;
        }
        samples = (rate * ms) / 1000ull;
    }
    if (samples == 0) samples = rate / 1000ull;
    if (samples < 64) samples = 64;
    if (dslab_set_limit(samples, err, sizeof(err)) != 0) {
        free(chs);
        emit_error(json, "config_failed", err);
        return EXIT_HW;
    }

    const char *trig = arg_value(argc, argv, "--trigger");
    int pos = 0;
    const char *pos_s = arg_value(argc, argv, "--trigger-pos");
    if (pos_s) pos = atoi(pos_s);
    if (pos < 0) pos = 0;
    if (pos > 90) pos = 90;
    /* DSView pins the trigger position to 1% in stream mode: the hardware
     * streams live data and has no place to park a long pre-trigger buffer. */
    int pos_effective = pos;
    bool pos_overridden = false;
    if (operation == LO_OP_STREAM && pos != 1) {
        pos_effective = 1;
        pos_overridden = true;
        snprintf(warn, sizeof(warn),
                 "stream mode fixes the trigger position at 1%%; --trigger-pos %d was ignored",
                 pos);
        pos = 1;
    }
    if (dslab_set_trigger(trig, pos, err, sizeof(err)) != 0) {
        free(chs);
        emit_error(json, "config_failed", err);
        return EXIT_HW;
    }

    dslab_caps caps;
    if (dslab_caps_get(&caps, err, sizeof(err)) != 0) {
        free(chs);
        emit_error(json, "caps_failed", err);
        return EXIT_HW;
    }

    char dir[900];
    const char *out_s = arg_value(argc, argv, "--out");
    if (out_s && !*out_s) out_s = NULL;
    if (!dslab_make_run_dir(out_s, dir, sizeof(dir))) {
        free(chs);
        emit_error(json, "io_error", "cannot create output directory");
        return EXIT_HW;
    }
    const char *format = arg_value(argc, argv, "--format");
    bool want_vcd = true, want_dsl = false;
    if (format && *format) {
        if (!strcmp(format, "vcd")) {
            want_vcd = true;
        } else if (!strcmp(format, "dsl")) {
            want_vcd = false;
            want_dsl = true;
        } else if (!strcmp(format, "all")) {
            want_dsl = true;
        } else {
            free(chs);
            emit_error(json, "bad_option",
                       "--format takes vcd, dsl or all");
            return EXIT_USAGE;
        }
    }

    dslab_decoder_spec decs[DSLAB_MAX_DECODERS];
    int ndecs = collect_decoders(argc, argv, decs, err, sizeof(err));
    if (ndecs < 0) {
        free(chs);
        emit_error(json, "bad_option", err);
        return EXIT_USAGE;
    }
    if (ndecs > 0) want_dsl = true; /* 要挂解码器就必须产出 .dsl */

    char raw[1200], vcd[1200], dsl[1200], meta[1200];
    snprintf(raw, sizeof(raw), "%s/capture.raw", dir);
    snprintf(vcd, sizeof(vcd), "%s/capture.vcd", dir);
    snprintf(dsl, sizeof(dsl), "%s/capture.dsl", dir);
    snprintf(meta, sizeof(meta), "%s/meta.json", dir);

    dslab_capture_result res;
    memset(&res, 0, sizeof(res));
    /* Use the configured request, not the pre-configuration capabilities
     * default, for timeout math and metadata. The post-capture readback
     * remains authoritative for the actual device rate. */
    res.sample_rate = rate;
    res.sample_limit = samples;
    res.enabled_channels = count;
    res.total_channels = nch;
    if (trig) snprintf(res.trigger_spec, sizeof(res.trigger_spec), "%s", trig);

    struct timespec t0, t1;
    timespec_get(&t0, TIME_UTC);
    int crc = dslab_capture(&res, raw, err, sizeof(err));
    timespec_get(&t1, TIME_UTC);
    double elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;

    int vcd_rc = -1, dsl_rc = -1;
    if (res.raw_bytes > 0) {
        dslab_caps actual;
        if (dslab_caps_get(&actual, err, sizeof(err)) == 0 && actual.sample_rate > 0)
            caps = actual;
        /* The device readback repeats what we asked for, so it cannot be used
         * as the timing base: only rate_actual reflects the divider. */
        res.sample_rate = rate_actual;
        res.sample_limit = caps.sample_limit;
        if (want_vcd && vcd[0])
            vcd_rc = dslab_write_vcd(raw, vcd, chs, nch, rate_actual,
                                     res.sample_count, err, sizeof(err));
        if (want_dsl)
            dsl_rc = dslab_write_dsl_ext(raw, dsl, chs, nch, rate_actual,
                                         res.sample_count, res.trigger_sample,
                                         decs, ndecs, err, sizeof(err));
    }

    /* Frequency measurement runs on the captured bytes so the answer is what
     * the hardware actually sampled, not what we asked it to sample. */
    dslab_freq_measure freq[DSLAB_MAX_FREQ_CHECKS];
    int nfreq_ok = 0;
    bool mismatch = false;
    int freq_rc = 0;
    if (nfreq > 0 && res.raw_bytes > 0) {
        size_t raw_len = (size_t)res.raw_bytes;
        uint8_t *rawbuf = (uint8_t *)malloc(raw_len);
        FILE *rf = rawbuf ? fopen(raw, "rb") : NULL;
        if (rf) {
            if (fread(rawbuf, 1, raw_len, rf) != raw_len) raw_len = 0;
            fclose(rf);
        } else {
            raw_len = 0;
        }
        if (raw_len == 0) {
            free(rawbuf);
            freq_rc = -1;
            snprintf(err, sizeof(err), "cannot read '%s' for --check-freq", raw);
        } else {
            /* Map the enabled channels to their position in the packed stream. */
            int en_idx[DSLAB_MAX_CHANNELS];
            int en_n = 0;
            for (int i = 0; i < nch; i++)
                if (chs[i].enabled && en_n < DSLAB_MAX_CHANNELS) en_idx[en_n++] = chs[i].index;
            for (int i = 0; i < nfreq && freq_rc == 0; i++) {
                int want = -1;
                int parsed[DSLAB_MAX_CHANNELS];
                int pn = 0;
                if (dslab_parse_channels(freq_req[i].channel, parsed, &pn, NULL, 0) == 0 && pn == 1)
                    want = parsed[0];
                int slot = -1;
                for (int k = 0; k < en_n; k++) if (en_idx[k] == want) slot = k;
                if (slot < 0) {
                    freq_rc = -1;
                    snprintf(err, sizeof(err),
                             "channel %s is not in --channels %s",
                             freq_req[i].channel, chspec);
                    break;
                }
                dslab_freq_measure m;
                char ferr[256] = {0};
                if (dslab_measure_freq(rawbuf, raw_len, en_n, slot, res.sample_rate, &m,
                                       ferr, sizeof(ferr)) != 0) {
                    freq_rc = -1;
                    snprintf(err, sizeof(err), "%s", ferr);
                    break;
                }
                m.expect_hz = freq_req[i].expect_hz;
                m.dev_pct = m.freq_hz > 0
                          ? (m.freq_hz - m.expect_hz) / m.expect_hz * 100.0 : -100.0;
                m.channel = want;
                if (fabs(m.dev_pct) > freq_tol) mismatch = true;
                freq[nfreq_ok++] = m;
            }
            free(rawbuf);
        }
    }

    dslab_buf b;
    json_init(&b);
    json_raw(&b, "{");
    json_kv_bool(&b, "ok", crc == 0 && freq_rc == 0);
    json_raw(&b, ",");
    json_kv_str(&b, "run_dir", dir);
    json_raw(&b, ",");
    json_kv_str(&b, "raw_path", raw);
    json_raw(&b, ",");
    json_kv_str(&b, "vcd_path", vcd_rc == 0 ? vcd : "");
    json_raw(&b, ",");
    json_kv_str(&b, "dsl_path", dsl_rc == 0 ? dsl : "");
    json_raw(&b, ",");
    json_kv_u64(&b, "sample_rate", caps.sample_rate);
    json_raw(&b, ",");
    json_kv_u64(&b, "sample_rate_actual", rate_actual);
    json_raw(&b, ",");
    json_kv_bool(&b, "rate_verified", rate_verified == 1);
    json_raw(&b, ",");
    json_kv_u64(&b, "sample_limit", caps.sample_limit);
    json_raw(&b, ",");
    json_kv_u64(&b, "sample_count", res.sample_count);
    json_raw(&b, ",");
    json_kv_u64(&b, "raw_bytes", res.raw_bytes);
    json_raw(&b, ",");
    json_kv_i64(&b, "enabled_channels", res.enabled_channels);
    json_raw(&b, ",");
    json_kv_i64(&b, "mode", active_mode);
    json_raw(&b, ",");
    json_kv_u64(&b, "trigger_pos", (uint64_t)pos_effective);
    json_raw(&b, ",");
    json_kv_bool(&b, "trigger_pos_overridden", pos_overridden);
    json_raw(&b, ",");
    json_kv_bool(&b, "triggered", res.triggered);
    json_raw(&b, ",");
    json_kv_bool(&b, "overflow", res.overflow);
    json_raw(&b, ",");
    json_kv_bool(&b, "timed_out", res.timed_out);
    json_raw(&b, ",");
    json_kv_u64(&b, "trigger_sample", res.trigger_sample);
    json_raw(&b, ",");
    json_kv_double(&b, "elapsed_s", elapsed);
    if (nfreq > 0) {
        json_raw(&b, ",");
        json_raw(&b, "\"frequency_checks\":[");
        for (int i = 0; i < nfreq_ok; i++) {
            if (i) json_raw(&b, ",");
            json_raw(&b, "{");
            char cname[32];
            snprintf(cname, sizeof(cname), "D%d", freq[i].channel);
            json_kv_str(&b, "channel", cname);
            json_raw(&b, ",");
            json_kv_i64(&b, "index", freq[i].channel);
            json_raw(&b, ",");
            json_kv_double(&b, "expect_hz", freq[i].expect_hz);
            json_raw(&b, ",");
            json_kv_double(&b, "measured_hz", freq[i].freq_hz);
            json_raw(&b, ",");
            json_kv_double(&b, "dev_pct", freq[i].dev_pct);
            json_raw(&b, ",");
            json_kv_bool(&b, "match", fabs(freq[i].dev_pct) <= freq_tol);
            json_raw(&b, ",");
            json_kv_u64(&b, "period_samples", freq[i].period_samples);
            json_raw(&b, ",");
            json_kv_u64(&b, "edges", freq[i].edges);
            json_raw(&b, ",");
            json_kv_double(&b, "duty", freq[i].duty);
            json_raw(&b, ",");
            json_kv_u64(&b, "gap_min", freq[i].min_gap);
            json_raw(&b, ",");
            json_kv_u64(&b, "gap_median", freq[i].median_gap);
            json_raw(&b, ",");
            json_kv_u64(&b, "gap_max", freq[i].max_gap);
            json_raw(&b, ",");
            json_kv_u64(&b, "asymmetry_samples", freq[i].asymmetry);
            json_raw(&b, "}");
        }
        json_raw(&b, "],");
        json_kv_double(&b, "freq_tol_pct", freq_tol);
        json_raw(&b, ",");
        json_kv_bool(&b, "frequency_mismatch", mismatch);
    }
    if (warn[0]) { json_raw(&b, ","); json_kv_str(&b, "warning", warn); }
    /* err[] is shared with the VCD writer and the frequency check, both of
     * which record why they failed. Only report it when something actually
     * failed, otherwise a successful capture carries a stale message. A
     * frequency mismatch is a measurement verdict, not a capture failure: it
     * shows up as ok=false plus frequency_mismatch, with no message. */
    bool failed_after_capture = crc != 0 || freq_rc != 0 || dsl_rc < 0;
    if (err[0] && failed_after_capture) {
        json_raw(&b, ",");
        json_kv_str(&b, "message", err);
    }
    json_raw(&b, "}\r\n");

    FILE *mf = fopen(meta, "w");
    if (mf) { fputs(b.data, mf); fclose(mf); }

    if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
    else {
        printf("ok=%s  samples=%llu  bytes=%llu  elapsed=%.3fs\n",
               crc == 0 ? "true" : "false",
               (unsigned long long)res.sample_count,
               (unsigned long long)res.raw_bytes, elapsed);
        printf("raw=%s\n", raw);
        if (vcd_rc == 0) printf("vcd=%s\n", vcd);
        if (dsl_rc == 0) printf("dsl=%s\n", dsl);
        if (warn[0]) printf("warning=%s\n", warn);
        for (int i = 0; i < nfreq_ok; i++) {
            printf("%-4s %12.3f Hz (expect %.3f, %+.2f%%) period=%llu samples%s\n",
                   chs[freq[i].channel].name, freq[i].freq_hz, freq[i].expect_hz,
                   freq[i].dev_pct, (unsigned long long)freq[i].period_samples,
                   fabs(freq[i].dev_pct) <= freq_tol ? "" : "  MISMATCH");
        }
        if (err[0]) printf("error=%s\n", err);
    }
    json_free(&b);
    free(chs);
    return (crc == 0 && freq_rc == 0) ? 0 : EXIT_HW;
}


/* 把已有的 raw 转成 DSView 工程文件，不碰硬件：采集时忘了 --format dsl 也能补出来。 */
static int cmd_convert(int argc, char **argv, bool json) {
    const char *raw = arg_value(argc, argv, "--raw");
    const char *dsl = arg_value(argc, argv, "--dsl");
    const char *chspec = arg_value(argc, argv, "--channels");
    const char *rate_s = arg_value(argc, argv, "--rate");
    const char *samples_s = arg_value(argc, argv, "--samples");
    char err[512] = {0};

    if (!raw || !dsl || !chspec || !rate_s) {
        emit_error(json, "usage",
                   "use: dslab convert --raw PATH --dsl PATH --channels D0,D1 --rate 10M");
        return EXIT_USAGE;
    }
    uint64_t rate = 0;
    if (dslab_parse_rate(rate_s, &rate) != 0 || rate == 0) {
        emit_error(json, "bad_option", "--rate takes a rate such as 10M or 10000000");
        return EXIT_USAGE;
    }

    int idx[DSLAB_MAX_CHANNELS];
    int count = 0;
    if (dslab_parse_channels(chspec, idx, &count, err, sizeof(err)) != 0 || count <= 0) {
        emit_error(json, "bad_option", err[0] ? err : "--channels takes D0,D1,...");
        return EXIT_USAGE;
    }
    int top = 0;
    for (int i = 0; i < count; i++) if (idx[i] + 1 > top) top = idx[i] + 1;
    dslab_channel *chs = (dslab_channel *)calloc((size_t)top, sizeof(dslab_channel));
    if (!chs) {
        emit_error(json, "io_error", "out of memory");
        return EXIT_HW;
    }
    for (int i = 0; i < count; i++) {
        chs[idx[i]].enabled = true;
        chs[idx[i]].index = idx[i];
        snprintf(chs[idx[i]].name, sizeof(chs[idx[i]].name), "D%d", idx[i]);
    }

    uint64_t samples = 0;
    if (samples_s && *samples_s) samples = strtoull(samples_s, NULL, 10);
    if (samples == 0) {
        /* 不知道样点数就按 raw 大小反推：每组 en 个通道各 8 字节、64 样点。 */
        long len = 0;
        FILE *rf = fopen(raw, "rb");
        if (rf) {
            if (fseek(rf, 0, SEEK_END) == 0) len = ftell(rf);
            fclose(rf);
        }
        if (len > 0) samples = ((uint64_t)len / ((uint64_t)count * 8ull)) * 64ull;
    }

    dslab_decoder_spec decs[DSLAB_MAX_DECODERS];
    int ndecs = collect_decoders(argc, argv, decs, err, sizeof(err));
    if (ndecs < 0) {
        free(chs);
        emit_error(json, "bad_option", err);
        return EXIT_USAGE;
    }
    int rc = dslab_write_dsl_ext(raw, dsl, chs, top, rate, samples, 0,
                                 decs, ndecs, err, sizeof(err));
    free(chs);
    if (rc != 0) {
        emit_error(json, "io_error", err[0] ? err : "cannot write DSL");
        return EXIT_HW;
    }

    dslab_buf b;
    json_init(&b);
    json_raw(&b, "{");
    json_kv_bool(&b, "ok", true);
    json_raw(&b, ",");
    json_kv_str(&b, "dsl_path", dsl);
    json_raw(&b, ",");
    json_kv_u64(&b, "sample_rate", rate);
    json_raw(&b, ",");
    json_kv_i64(&b, "channels", count);
    json_raw(&b, "}\r\n");
    if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
    else printf("ok=true  dsl=%s  channels=%d  rate=%llu\n", dsl, count,
                (unsigned long long)rate);
    json_free(&b);
    return 0;
}

static int cmd_firmware_status(bool json) {
    char err[512] = {0};
    dslab_firmware_status st;
    if (dslab_firmware_usb_status(&st, err, sizeof(err)) != 0) {
        emit_error(json, "usb_error", err);
        return EXIT_HW;
    }
    dslab_buf b;
    json_init(&b);
    json_raw(&b, "{");
    json_kv_bool(&b, "ok", true);
    json_raw(&b, ",");
    json_kv_bool(&b, "plus_present", st.plus_present);
    json_raw(&b, ",");
    json_kv_bool(&b, "bootloader_present", st.boot_present);
    json_raw(&b, ",");
    json_kv_i64(&b, "bootloader_bus", st.boot_bus);
    json_raw(&b, ",");
    json_kv_i64(&b, "bootloader_address", st.boot_address);
    json_raw(&b, ",");
    json_kv_i64(&b, "bootloader_endpoints", st.boot_endpoints);
    json_raw(&b, ",");
    json_kv_i64(&b, "bootloader_interfaces", st.boot_interfaces);
    json_raw(&b, ",");
    json_kv_i64(&b, "bootloader_config", st.boot_config_value);
    json_raw(&b, ",");
    json_kv_i64(&b, "bootloader_interface_class", st.boot_interface_class);
    json_raw(&b, ",");
    json_kv_str(&b, "bootloader_product", st.boot_product);
    json_raw(&b, "}\r\n");
    if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
    else {
        printf("DSLogic Plus (2A0E:0020): %s\n", st.plus_present ? "present" : "absent");
        printf("FX3 bootloader (2A0E:0001): %s", st.boot_present ? "present" : "absent");
        if (st.boot_present)
            printf("  bus=%d address=%d endpoints=%d", st.boot_bus, st.boot_address,
                   st.boot_endpoints);
        printf("\n");
    }
    json_free(&b);
    return 0;
}

static int cmd_firmware_install(int argc, char **argv, bool json) {
    char err[512] = {0};
    const char *path = arg_value(argc, argv, "--file");
    char found[900] = {0};
    if (!dslab_find_firmware(path, 0x0020, found, sizeof(found))) {
        emit_error(json, "firmware_not_found",
                   "DSLogicPlus.fw not found; pass --file or set DSLAB_FIRMWARE");
        return EXIT_HW;
    }
    dslab_firmware_info info;
    if (dslab_firmware_probe(found, &info, err, sizeof(err)) != 0) {
        emit_error(json, "invalid_firmware", err);
        return EXIT_HW;
    }
    dslab_firmware_install_result out;
    int rc = dslab_firmware_install(found, 0x0020, &out, err, sizeof(err));
    dslab_buf b;
    json_init(&b);
    json_raw(&b, "{");
    json_kv_bool(&b, "ok", rc == 0);
    json_raw(&b, ",");
    json_kv_str(&b, "file", found);
    json_raw(&b, ",");
    json_kv_u64(&b, "file_size", info.size);
    json_raw(&b, ",");
    json_kv_str(&b, "file_target", "2A0E:0020");
    json_raw(&b, ",");
    json_kv_bool(&b, "already_running", out.already_running);
    json_raw(&b, ",");
    json_kv_bool(&b, "uploaded", out.uploaded);
    json_raw(&b, ",");
    json_kv_bool(&b, "reenumerated", out.reenumerated);
    if (rc != 0 || err[0]) {
        json_raw(&b, ",");
        json_kv_str(&b, "message", err);
    }
    json_raw(&b, "}\r\n");
    if (json) { fwrite(b.data, 1, b.len, stdout); fflush(stdout); }
    else {
        if (out.already_running) printf("already running as 2A0E:0020\n");
        else if (rc == 0) printf("firmware installed; device re-enumerated as 2A0E:0020\n");
        else fprintf(stderr, "dslab: %s\n", err);
    }
    json_free(&b);
    return rc == 0 ? 0 : EXIT_HW;
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return EXIT_USAGE; }
    bool json = has_flag(argc, argv, "--json");
    bool verbose = has_flag(argc, argv, "--verbose");
    if (validate_options(argc, argv, json) != 0) return EXIT_USAGE;
    if (has_flag(argc, argv, "--help")) { usage(); return 0; }
    if (!verbose) ds_log_level(0);
    const char *cmd = argv[1];
    int rc;
    if (!strcmp(cmd, "doctor")) rc = cmd_doctor(argc, argv, json);
    else if (!strcmp(cmd, "devices")) rc = cmd_devices(argc, argv, json);
    else if (!strcmp(cmd, "capabilities")) rc = cmd_capabilities(argc, argv, json);
    else if (!strcmp(cmd, "firmware")) {
        if (argc < 3) { emit_error(json, "usage", "use: dslab firmware status|install"); return EXIT_USAGE; }
        if (!strcmp(argv[2], "status")) rc = cmd_firmware_status(json);
        else if (!strcmp(argv[2], "install")) rc = cmd_firmware_install(argc, argv, json);
        else { emit_error(json, "usage", "use: dslab firmware status|install"); return EXIT_USAGE; }
    }
    else if (!strcmp(cmd, "capture")) {
        if (argc < 3 || strcmp(argv[2], "once")) {
            emit_error(json, "usage", "use: dslab capture once ...");
            return EXIT_USAGE;
        }
        rc = cmd_capture(argc, argv, json);
    } else if (!strcmp(cmd, "convert")) {
        rc = cmd_convert(argc, argv, json);
    } else {
        usage();
        return EXIT_USAGE;
    }
    dslab_lib_exit();
    return rc;
}
