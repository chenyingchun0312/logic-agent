/* DSView 工程文件 (.dsl) 写出器。
 *
 * .dsl 就是一个 zip，格式依据 .deps/dsview：
 *   DSView/pv/storesession.cpp   meta_gen()      -> header 段（GKeyFile 文本）
 *   DSView/pv/mainwindow.cpp     gen_config_json -> session JSON
 *   DSView/pv/ZipMaker.cpp       zipOpen64 + zipOpenNewFileInZip(Z_DEFLATED)
 *   libsigrok4DSL/session_driver.c receive_data_logic_dso_v2()
 *       每块每通道一个 "L-<slot>/<block>" 条目，各条目等长且 %8==0，
 *       内容为每 64 样点 8 字节（bit0 最早）的通道连续串。
 */
#include "dslab.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "zip.h"

#define DSL_LEAF_BLOCK_SAMPLES (1ull << 24) /* DSView logicsnapshot.h LeafBlockSamples */
#define DSL_GROUP_SAMPLES 64ull             /* DSLOGIC_ATOMIC_SAMPLES */
#define DSL_GROUP_BYTES 8ull                /* DSLOGIC_ATOMIC_SIZE */

static void dsl_err(char *err, size_t errlen, const char *fmt, ...) {
    if (!err || !errlen) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

/* 每个块每通道写一个 chunk，内容从 raw 里按组解交织出来（raw 是
 * [ch0 8B][ch1 8B]...[chN 8B] 的组内布局）。 */
static int write_chunk(zipFile zf, const zip_fileinfo *zi, const char *name,
                       const uint8_t *raw, size_t raw_stride, int en_n,
                       size_t groups, uint8_t *chunk, int slot) {
    if (zipOpenNewFileInZip(zf, name, (zip_fileinfo *)zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK)
        return -1;
    const uint8_t *src = raw + (size_t)slot * DSL_GROUP_BYTES;
    for (size_t g = 0; g < groups; g++)
        memcpy(chunk + g * DSL_GROUP_BYTES, src + g * raw_stride, DSL_GROUP_BYTES);
    if (zipWriteInFileInZip(zf, chunk, (unsigned int)(groups * DSL_GROUP_BYTES)) != ZIP_OK) {
        zipCloseFileInZip(zf);
        return -1;
    }
    return zipCloseFileInZip(zf) == ZIP_OK ? 0 : -1;
}

int dslab_write_dsl(const char *raw_path, const char *dsl_path,
                    const dslab_channel *channels, int total_channels,
                    uint64_t sample_rate, uint64_t sample_count,
                    uint64_t trigger_pos, char *err, size_t errlen) {
    const dslab_channel *en_ch[DSLAB_MAX_CHANNELS];
    int en_n = 0;
    for (int i = 0; i < total_channels; i++)
        if (channels[i].enabled && en_n < DSLAB_MAX_CHANNELS) en_ch[en_n++] = &channels[i];
    if (en_n <= 0) {
        dsl_err(err, errlen, "no enabled channels for DSL");
        return -1;
    }

    FILE *rf = fopen(raw_path, "rb");
    if (!rf) {
        dsl_err(err, errlen, "cannot open raw '%s'", raw_path);
        return -1;
    }
    if (fseek(rf, 0, SEEK_END) != 0) {
        dsl_err(err, errlen, "cannot seek raw '%s'", raw_path);
        fclose(rf);
        return -1;
    }
    long raw_len = ftell(rf);
    fseek(rf, 0, SEEK_SET);
    if (raw_len <= 0) {
        dsl_err(err, errlen, "raw '%s' is empty", raw_path);
        fclose(rf);
        return -1;
    }

    /* 只保留整组样点，末组丢弃：DSView 的块必须是 8 字节的整数倍。 */
    uint64_t groups_total = (uint64_t)raw_len / ((uint64_t)en_n * DSL_GROUP_BYTES);
    uint64_t samples = groups_total * DSL_GROUP_SAMPLES;
    if (sample_count < samples) samples = sample_count / DSL_GROUP_SAMPLES * DSL_GROUP_SAMPLES;
    if (samples == 0) {
        dsl_err(err, errlen, "raw '%s' holds less than one 64-sample group", raw_path);
        fclose(rf);
        return -1;
    }
    uint64_t blocks = (samples + DSL_LEAF_BLOCK_SAMPLES - 1) / DSL_LEAF_BLOCK_SAMPLES;

    /* libsigrok 给的通道名是 "0".."15"，DSView 里习惯是 "D0".."D15"。 */
    char uname[DSLAB_MAX_CHANNELS][16];
    for (int c = 0; c < en_n; c++)
        snprintf(uname[c], sizeof(uname[c]), "D%d", en_ch[c]->index);

    char header[2048];
    int n = snprintf(header, sizeof(header),
                     "[version]\n"
                     "version = 3\n"
                     "[header]\n"
                     "driver = virtual-session\n"
                     "device mode = 0\n"
                     "capturefile = data\n"
                     "total samples = %llu\n"
                     "total probes = %d\n"
                     "total blocks = %llu\n"
                     "samplerate = %llu Hz\n"
                     "trigger time = %llu\n"
                     "trigger pos = %llu\n",
                     (unsigned long long)samples, en_n, (unsigned long long)blocks,
                     (unsigned long long)sample_rate,
                     (unsigned long long)((uint64_t)time(NULL) * 1000ull),
                     (unsigned long long)trigger_pos);
    if (n < 0 || (size_t)n >= sizeof(header)) {
        dsl_err(err, errlen, "header does not fit");
        fclose(rf);
        return -1;
    }
    for (int c = 0; c < en_n; c++) {
        int used = (int)strlen(header);
        snprintf(header + used, sizeof(header) - used, "probe%d = %s\n", c, uname[c]);
    }

    static const char *const palette[] = {"#C83232", "#1E68BA", "#1A844A",
                                          "#B4761E", "#7A3FA0", "#0F8C8C"};
    char session[4096];
    int off = snprintf(session, sizeof(session),
                       "{\"Version\":3,\"Device\":\"virtual-session\",\"DeviceMode\":0,"
                       "\"Language\":0,\"Title\":\"dslab\",\"channel\":[");
    for (int c = 0; c < en_n && off > 0 && (size_t)off < sizeof(session); c++)
        off += snprintf(session + off, sizeof(session) - (size_t)off,
                        "%s{\"index\":%d,\"view_index\":%d,\"type\":10000,\"enabled\":true,"
                        "\"name\":\"%s\",\"colour\":\"%s\",\"strigger\":0,\"vdiv\":1,"
                        "\"coupling\":0,\"vfactor\":0,\"trigValue\":0,\"mapUnit\":\"\","
                        "\"mapMin\":0,\"mapMax\":0,\"mapDefault\":true}",
                        c ? "," : "", c, c, uname[c], palette[c % 6]);
    if (off < 0 || (size_t)off + 12 >= sizeof(session)) {
        dsl_err(err, errlen, "session json does not fit");
        fclose(rf);
        return -1;
    }
    snprintf(session + off, sizeof(session) - (size_t)off, "],\"decoder\":[]}");

    zipFile zf = zipOpen64(dsl_path, APPEND_STATUS_CREATE);
    if (!zf) {
        dsl_err(err, errlen, "cannot create DSL '%s'", dsl_path);
        fclose(rf);
        return -1;
    }

    zip_fileinfo zi;
    memset(&zi, 0, sizeof(zi));
    time_t now = time(NULL);
    struct tm tmv;
    localtime_s(&tmv, &now);
    zi.tmz_date.tm_year = tmv.tm_year;
    zi.tmz_date.tm_mon = tmv.tm_mon;
    zi.tmz_date.tm_mday = tmv.tm_mday;
    zi.tmz_date.tm_hour = tmv.tm_hour;
    zi.tmz_date.tm_min = tmv.tm_min;
    zi.tmz_date.tm_sec = tmv.tm_sec;

    int rc = -1;
    uint8_t *blk = NULL;
    uint8_t *chunk = NULL;
    char name[48];
    const char *stage = "header";
    size_t block_bytes = 0;

    if (zipOpenNewFileInZip(zf, "header", &zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK) goto done;
    if (zipWriteInFileInZip(zf, header, (unsigned int)strlen(header)) != ZIP_OK) goto done;
    if (zipCloseFileInZip(zf) != ZIP_OK) goto done;

    stage = "session";
    if (zipOpenNewFileInZip(zf, "session", &zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK) goto done;
    if (zipWriteInFileInZip(zf, session, (unsigned int)strlen(session)) != ZIP_OK) goto done;
    if (zipCloseFileInZip(zf) != ZIP_OK) goto done;

    stage = "decoders";
    if (zipOpenNewFileInZip(zf, "decoders", &zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK) goto done;
    if (zipWriteInFileInZip(zf, "[]", 2) != ZIP_OK) goto done;
    if (zipCloseFileInZip(zf) != ZIP_OK) goto done;

    stage = "data";
    uint64_t left = samples;
    for (uint64_t b = 0; b < blocks; b++) {
        uint64_t block_samples = left > DSL_LEAF_BLOCK_SAMPLES ? DSL_LEAF_BLOCK_SAMPLES : left;
        block_bytes = (size_t)(block_samples / DSL_GROUP_SAMPLES * DSL_GROUP_BYTES);
        size_t want = block_bytes * (size_t)en_n;
        free(blk);
        free(chunk);
        blk = (uint8_t *)malloc(want);
        chunk = (uint8_t *)malloc(block_bytes);
        if (!blk || !chunk) {
            dsl_err(err, errlen, "out of memory for a %zu byte block", want);
            goto done;
        }
        if (fread(blk, 1, want, rf) != want) {
            dsl_err(err, errlen, "short read on raw '%s' (block %llu)", raw_path,
                    (unsigned long long)b);
            goto done;
        }
        for (int c = 0; c < en_n; c++) {
            snprintf(name, sizeof(name), "L-%d/%llu", c, (unsigned long long)b);
            if (write_chunk(zf, &zi, name, blk, (size_t)en_n * DSL_GROUP_BYTES, en_n,
                            block_bytes / DSL_GROUP_BYTES, chunk, c) != 0) {
                dsl_err(err, errlen, "cannot write chunk '%s'", name);
                goto done;
            }
        }
        left -= block_samples;
    }
    rc = 0;

done:
    if (rc != 0) dsl_err(err, errlen, "%s: %s", stage, err && *err ? err : "zip write failed");
    free(blk);
    free(chunk);
    if (zipClose(zf, NULL) != ZIP_OK && rc == 0) {
        dsl_err(err, errlen, "cannot finalise DSL '%s'", dsl_path);
        rc = -1;
    }
    fclose(rf);
    return rc;
}
