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

/* session JSON：channel[] 必须列出要显示的通道（load_config_from_json 会把
 * 没列出的探针禁用），decoder[] 里每项由 load_decoders() 逐个绑定。 */
static void build_session(dslab_buf *sb, const dslab_channel *const *en_ch,
                          char uname[][16], int en_n,
                          const dslab_decoder_spec *decs, int ndecs) {
    static const char *const palette[] = {"#C83232", "#1E68BA", "#1A844A",
                                          "#B4761E", "#7A3FA0", "#0F8C8C"};
    json_raw(sb, "{\"Version\":3,\"Device\":\"virtual-session\",\"DeviceMode\":0,"
                 "\"Language\":0,\"Title\":\"dslab\",\"channel\":[");
    for (int c = 0; c < en_n; c++) {
        if (c) json_raw(sb, ",");
        json_raw(sb, "{");
        json_kv_u64(sb, "index", (uint64_t)c);
        json_raw(sb, ",");
        json_kv_u64(sb, "view_index", (uint64_t)c);
        json_raw(sb, ",");
        json_kv_u64(sb, "type", 10000u);
        json_raw(sb, ",");
        json_kv_bool(sb, "enabled", true);
        json_raw(sb, ",");
        json_kv_str(sb, "name", uname[c]);
        json_raw(sb, ",");
        json_kv_str(sb, "colour", palette[c % 6]);
        json_raw(sb, ",\"strigger\":0,\"vdiv\":1,\"coupling\":0,\"vfactor\":0,"
                     "\"trigValue\":0,\"mapUnit\":\"\",\"mapMin\":0,\"mapMax\":0}");
    }
    json_raw(sb, "],\"decoder\":[");
    for (int d = 0; d < ndecs; d++) {
        const dslab_decoder_spec *dec = &decs[d];
        if (d) json_raw(sb, ",");
        json_raw(sb, "{\"id\":");
        json_str(sb, dec->id);
        json_raw(sb, ",\"channel\":[");
        for (int b = 0; b < dec->nbinds; b++) {
            if (b) json_raw(sb, ",");
            char num[16];
            json_raw(sb, "{");
            json_str(sb, dec->binds[b].name);
            json_raw(sb, ":");
            snprintf(num, sizeof(num), "%d", dec->binds[b].probe);
            json_raw(sb, num);
            json_raw(sb, "}");
        }
        json_raw(sb, "],\"options\":{");
        for (int o = 0; o < dec->noptions; o++) {
            if (o) json_raw(sb, ",");
            json_str(sb, dec->options[o].name);
            json_raw(sb, ":");
            if (dec->options[o].numeric) {
                char num[32];
                snprintf(num, sizeof(num), "%lld", dec->options[o].number);
                json_raw(sb, num);
            } else {
                json_str(sb, dec->options[o].value);
            }
        }
        char view[16];
        json_raw(sb, "},\"version\":2,\"label\":");
        json_str(sb, dec->id);
        json_raw(sb, ",\"stacked decoders\":[],\"view_index\":");
        snprintf(view, sizeof(view), "%d", en_n + d);
        json_raw(sb, view);
        json_raw(sb, ",\"show\":{}}");
    }
    json_raw(sb, "]}");
}

/* 每个块每通道写一个 chunk，内容从 raw 里按组解交织出来（raw 是
 * [ch0 8B][ch1 8B]...[chN 8B] 的组内布局）。 */
static int write_chunk(zipFile zf, const zip_fileinfo *zi, const char *name,
                       const uint8_t *raw, size_t raw_stride,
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

int dslab_write_dsl_ext(const char *raw_path, const char *dsl_path,
                        const dslab_channel *channels, int total_channels,
                        uint64_t sample_rate, uint64_t sample_count,
                        uint64_t trigger_pos,
                        const dslab_decoder_spec *decoders, int ndecoders,
                        char *err, size_t errlen) {
    const dslab_channel *en_ch[DSLAB_MAX_CHANNELS];
    int en_n = 0;
    for (int i = 0; i < total_channels; i++)
        if (channels[i].enabled && en_n < DSLAB_MAX_CHANNELS) en_ch[en_n++] = &channels[i];
    if (en_n <= 0) {
        dsl_err(err, errlen, "no enabled channels for DSL");
        return -1;
    }

    /* 解码器绑的值是通道序号（D3 -> 3），但要写进 session 的是**槽位**
     * （第几个被使能的通道），两者只在连续使能时相等。 */
    dslab_decoder_spec resolved[DSLAB_MAX_DECODERS];
    int nres = ndecoders < DSLAB_MAX_DECODERS ? ndecoders : DSLAB_MAX_DECODERS;
    int slot_of[DSLAB_MAX_CHANNELS];
    for (int i = 0; i < DSLAB_MAX_CHANNELS; i++) slot_of[i] = -1;
    for (int c = 0; c < en_n; c++) slot_of[en_ch[c]->index] = c;
    for (int d = 0; d < nres; d++) {
        resolved[d] = decoders[d];
        for (int b = 0; b < resolved[d].nbinds; b++) {
            int ch = resolved[d].binds[b].probe;
            if (ch < 0 || ch >= DSLAB_MAX_CHANNELS || slot_of[ch] < 0) {
                dsl_err(err, errlen,
                        "decoder %s binds %s to channel D%d, which is not enabled",
                        resolved[d].id, resolved[d].binds[b].name, ch);
                return -1;
            }
            resolved[d].binds[b].probe = slot_of[ch];
        }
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
        snprintf(header + used, sizeof(header) - (size_t)used, "probe%d = %s\n", c, uname[c]);
    }

    dslab_buf session;
    json_init(&session);
    build_session(&session, en_ch, uname, en_n, resolved, nres);

    zipFile zf = zipOpen64(dsl_path, APPEND_STATUS_CREATE);
    if (!zf) {
        dsl_err(err, errlen, "cannot create DSL '%s'", dsl_path);
        json_free(&session);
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

    if (zipOpenNewFileInZip(zf, "header", &zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK) goto done;
    if (zipWriteInFileInZip(zf, header, (unsigned int)strlen(header)) != ZIP_OK) goto done;
    if (zipCloseFileInZip(zf) != ZIP_OK) goto done;

    stage = "session";
    if (zipOpenNewFileInZip(zf, "session", &zi, NULL, 0, NULL, 0, NULL,
                            Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK) goto done;
    if (zipWriteInFileInZip(zf, session.data, (unsigned int)session.len) != ZIP_OK) goto done;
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
        size_t block_bytes = (size_t)(block_samples / DSL_GROUP_SAMPLES * DSL_GROUP_BYTES);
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
            if (write_chunk(zf, &zi, name, blk, (size_t)en_n * DSL_GROUP_BYTES,
                            block_bytes / DSL_GROUP_BYTES, chunk, c) != 0) {
                dsl_err(err, errlen, "cannot write chunk '%s'", name);
                goto done;
            }
        }
        left -= block_samples;
    }
    rc = 0;

done:
    free(blk);
    free(chunk);
    if (zipClose(zf, NULL) != ZIP_OK && rc == 0) {
        dsl_err(err, errlen, "cannot finalise DSL '%s'", dsl_path);
        rc = -1;
    }
    json_free(&session);
    fclose(rf);
    if (rc != 0 && err && errlen && !err[0]) dsl_err(err, errlen, "%s: zip write failed", stage);
    return rc;
}

int dslab_write_dsl(const char *raw_path, const char *dsl_path,
                    const dslab_channel *channels, int total_channels,
                    uint64_t sample_rate, uint64_t sample_count,
                    uint64_t trigger_pos, char *err, size_t errlen) {
    return dslab_write_dsl_ext(raw_path, dsl_path, channels, total_channels,
                               sample_rate, sample_count, trigger_pos,
                               NULL, 0, err, errlen);
}
