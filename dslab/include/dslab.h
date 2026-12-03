#ifndef DSLAB_H
#define DSLAB_H

#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>

#include <glib.h>
#include "libsigrok.h"

#define DSLAB_MAX_CHANNELS 32

/* Channel mode families the DSLogic Plus profile offers, with the samplerate
 * ceiling each one carries (libsigrok4DSL dsl.h: channel_modes[]). Modes below
 * 20 are stream, 20 and up are buffer; the driver filters its channel-mode list
 * by the stream flag, so both halves only coexist in this table. */
typedef struct {
    int id;
    int channels;
    uint64_t ceiling;
    bool stream; /* false: buffer mode */
} dslab_mode_table_entry;

#define DSLAB_MODE_TABLE(_)                     \
    _(3, 3, 100000000ULL, true)                 \
    _(2, 6, 50000000ULL, true)                  \
    _(1, 12, 25000000ULL, true)                 \
    _(0, 16, 20000000ULL, true)                 \
    _(22, 4, 400000000ULL, false)               \
    _(21, 8, 200000000ULL, false)               \
    _(20, 16, 100000000ULL, false)


typedef struct {
    char path[900];
    uint64_t size;
    uint16_t vid;
    uint16_t pid;
    uint64_t descriptor_offset;
    bool is_dslogic_plus;
} dslab_firmware_info;

typedef struct {
    bool plus_present;
    bool boot_present;
    int boot_bus;
    int boot_address;
    int boot_interfaces;
    int boot_config_value;
    int boot_interface_class;
    char boot_product[128];
    int boot_endpoints;
    int boot_bulk_in;
    int boot_bulk_out;
} dslab_firmware_status;

typedef struct {
    uint16_t file_vid;
    uint16_t file_pid;
    uint64_t file_size;
    bool already_running;
    bool uploaded;
    uint64_t uploaded_bytes;
    bool reenumerated;
} dslab_firmware_install_result;

int dslab_firmware_probe(const char *path, dslab_firmware_info *info,
                         char *err, size_t errlen);
int dslab_firmware_usb_status(dslab_firmware_status *st, char *err, size_t errlen);
int dslab_firmware_install(const char *path, uint16_t expect_pid,
                           dslab_firmware_install_result *out,
                           char *err, size_t errlen);
const char *dslab_find_firmware(const char *explicit_path, uint16_t pid,
                                char *buf, size_t len);

typedef struct {
    uint64_t handle;
    char name[160];
    char driver[32];
    int dev_type;
    bool is_usb;
} dslab_device;

typedef struct {
    char model[160];
    char driver[32];
    char firmware[64];
    int total_channels;
    int channel_mode;
    bool stream;
    uint64_t sample_rate;
    uint64_t sample_limit;
    uint64_t hw_depth;
    double vth;
    int threshold;
} dslab_caps;

typedef struct {
    bool enabled;
    int index;
    char name[32];
} dslab_channel;

#define DSLAB_MAX_CHANNEL_MODES 32

typedef struct {
    int id;
    char name[96];
    /* Rate window the library advertises for the mode that was in force when
     * the list was built. Re-query after switching modes. */
    uint64_t min_rate;
    uint64_t max_rate;
    int rate_count;
} dslab_channel_mode;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} dslab_buf;

void json_init(dslab_buf *b);
void json_free(dslab_buf *b);
void json_raw(dslab_buf *b, const char *s);
void json_str(dslab_buf *b, const char *s);
void json_kv_str(dslab_buf *b, const char *k, const char *v);
void json_kv_u64(dslab_buf *b, const char *k, uint64_t v);
void json_kv_i64(dslab_buf *b, const char *k, int64_t v);
void json_kv_bool(dslab_buf *b, const char *k, bool v);
void json_kv_double(dslab_buf *b, const char *k, double v);

int dslab_lib_init(const char *res_dir, const char *user_dir, char *err, size_t errlen);
void dslab_lib_exit(void);
int dslab_scan(dslab_device **out, int *count, char *err, size_t errlen);
int dslab_open(int index, dslab_device *dev, char *err, size_t errlen);
int dslab_caps_get(dslab_caps *caps, char *err, size_t errlen);
int dslab_channels_get(dslab_channel **out, int *count, char *err, size_t errlen);
int dslab_rates_get(uint64_t **out, int *count, char *err, size_t errlen);
/* Channel modes the current operation mode offers, each with the samplerate
 * window libsigrok4DSL reports for it. */
int dslab_channel_modes_get(dslab_channel_mode **out, int *count,
                           char *err, size_t errlen);
/* Resolve a user supplied channel spec ("#21", "id 21", "8ch", "ch8", "D0-D3",
 * "D0,D1,D3") against the offered modes. A bare number is a mode id first and
 * falls back to a channel count. Returns the mode id, or -1. */
int dslab_resolve_channel_mode(const char *spec, const dslab_channel_mode *modes,
                               int nmodes, char *err, size_t errlen);
/* "Use Channels 0~15 (Max 100MHz)" -> 16; 0 when the name has no channel count. */
int dslab_mode_channel_count(const char *name);
int dslab_set_samplerate(uint64_t rate, char *err, size_t errlen);
int dslab_set_limit(uint64_t samples, char *err, size_t errlen);
int dslab_set_device_mode(int mode, char *err, size_t errlen);
int dslab_set_operation_mode(int mode, char *err, size_t errlen);
int dslab_set_channel_mode(int mode, char *err, size_t errlen);
int dslab_enable_channel(int index, bool enable, char *err, size_t errlen);
int dslab_set_vth(double vth, char *err, size_t errlen);
int dslab_set_threshold(int level, char *err, size_t errlen);
int dslab_set_trigger(const char *spec, int position_pct, char *err, size_t errlen);

typedef struct {
    uint64_t sample_rate;
    uint64_t sample_limit;
    uint64_t raw_bytes;
    uint64_t sample_count;
    int enabled_channels;
    int total_channels;
    bool triggered;
    bool complete;
    bool overflow;
    bool timed_out;
    uint32_t trigger_real_pos;
    uint64_t trigger_sample;
    char trigger_spec[128];
} dslab_capture_result;

int dslab_capture(dslab_capture_result *res, const char *raw_path,
                  char *err, size_t errlen);

int dslab_write_vcd(const char *raw_path, const char *vcd_path,
                    const dslab_channel *channels, int total_channels,
                    uint64_t sample_rate, uint64_t sample_count,
                    char *err, size_t errlen);

/* dsl.c: DSView 工程文件 (.dsl)。zip 内含 header 段、session JSON 和每块每通道的
 * "L-<slot>/<block>" 数据块，可直接在 DSView 里打开看波形。 */
/* 带协议解码器：DSView 打开工程时按 session JSON 的 decoder[] 自动挂上
 * 解码器并绑定探针，例如 i2s 的 sck/ws/sd。id 必须与 DSView 里解码器目录名一致
 * （libsigrokdecode4DSL/decoders/<id>），绑定值写探针序号（0 起）。 */
#define DSLAB_MAX_DECODERS 4
#define DSLAB_MAX_DECODER_BINDS 8
#define DSLAB_MAX_DECODER_OPTIONS 6

typedef struct {
    char name[32];
    int probe;
} dslab_decoder_bind;

typedef struct {
    char name[32];
    char value[48];
    bool numeric;
    long long number;
} dslab_decoder_option;

typedef struct {
    char id[48];
    dslab_decoder_bind binds[DSLAB_MAX_DECODER_BINDS];
    int nbinds;
    dslab_decoder_option options[DSLAB_MAX_DECODER_OPTIONS];
    int noptions;
} dslab_decoder_spec;

int dslab_write_dsl_ext(const char *raw_path, const char *dsl_path,
                        const dslab_channel *channels, int total_channels,
                        uint64_t sample_rate, uint64_t sample_count,
                        uint64_t trigger_pos,
                        const dslab_decoder_spec *decoders, int ndecoders,
                        char *err, size_t errlen);

int dslab_write_dsl(const char *raw_path, const char *dsl_path,
                    const dslab_channel *channels, int total_channels,
                    uint64_t sample_rate, uint64_t sample_count,
                    uint64_t trigger_pos, char *err, size_t errlen);

/* freq.c */
#define DSLAB_MAX_FREQ_CHECKS 8

typedef struct {
    char channel[32];
    double expect_hz;
} dslab_freq_request;

typedef struct {
    int channel;
    uint64_t sample_count;
    uint64_t edges;
    double duty;
    uint64_t min_gap;
    uint64_t max_gap;
    uint64_t median_gap;
    uint64_t period_samples;
    uint64_t asymmetry;
    double freq_hz;
    /* filled by the caller after matching the request */
    double expect_hz;
    double dev_pct;
} dslab_freq_measure;

int dslab_parse_freq_spec(const char *spec, dslab_freq_request *out, int max,
                          char *err, size_t errlen);
int dslab_measure_freq(const uint8_t *raw, uint64_t raw_len, int channels, int chan,
                       uint64_t sample_rate, dslab_freq_measure *out,
                       char *err, size_t errlen);

/* config.c */
int dslab_parse_rate(const char *s, uint64_t *out);
int dslab_parse_duration(const char *s, uint64_t *out_ms);
int dslab_parse_channels(const char *s, int *indices, int *count,
                         char *err, size_t errlen);
const char *dslab_res_dir(char *buf, size_t len);
char *dslab_make_run_dir(const char *out, char *buf, size_t len);

#endif
