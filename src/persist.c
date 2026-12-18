#define _POSIX_C_SOURCE 200809L

#include "sio/persist.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SIO_CHECKPOINT_MAGIC "SIOC"
#define SIO_WAL_MAGIC "SIOW"
#define SIO_FRAME_HDR_SIZE 16U
#define SIO_MAX_RECORD_BYTES (4U * 1024U * 1024U)

struct sio_wal {
    int fd;
    char *path;
    bool fsync_on_append;
};

static uint32_t crc32_ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static void encode_u32_le(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)(v & 0xFFU);
    out[1] = (uint8_t)((v >> 8) & 0xFFU);
    out[2] = (uint8_t)((v >> 16) & 0xFFU);
    out[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t decode_u32_le(const uint8_t in[4]) {
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

static sio_status_t write_all_fd(int fd, const uint8_t *buf, size_t len, sio_error_t *err) {
    size_t written = 0;
    while (written < len) {
        const ssize_t n = write(fd, buf + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            sio_error_set(err, SIO_ERR_INVALID_ARG, "write() failed: %s", strerror(errno));
            return SIO_ERR_INVALID_ARG;
        }
        written += (size_t)n;
    }
    return SIO_OK;
}

/* Returns exact bytes read (< len only at EOF). */
static sio_status_t read_exact_or_eof(int fd, uint8_t *buf, size_t len, size_t *out_read, sio_error_t *err) {
    size_t got = 0;
    while (got < len) {
        const ssize_t n = read(fd, buf + got, len - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            sio_error_set(err, SIO_ERR_INVALID_ARG, "read() failed: %s", strerror(errno));
            return SIO_ERR_INVALID_ARG;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
    }
    *out_read = got;
    return SIO_OK;
}

static void fsync_parent_dir(const char *file_path) {
    const char *slash = strrchr(file_path, '/');
    char *dir = slash ? (slash == file_path ? sio_strdup("/") : sio_strndup(file_path, (size_t)(slash - file_path)))
                      : sio_strdup(".");
    if (!dir) {
        return;
    }
    const int dfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
    free(dir);
}

sio_status_t sio_persist_save_snapshot(
    const char *checkpoint_path,
    const sio_snapshot_t *snap,
    sio_error_t *err) {
    sio_error_clear(err);
    if (!checkpoint_path || checkpoint_path[0] == '\0' || !snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments in sio_persist_save_snapshot");
        return SIO_ERR_INVALID_ARG;
    }

    char *json = sio_snapshot_to_json_string(snap, false, err);
    if (!json) {
        return err ? err->code : SIO_ERR_OOM;
    }
    const size_t json_len = strlen(json);
    if (json_len > SIO_MAX_RECORD_BYTES) {
        sio_free_string(json);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Snapshot exceeds persistence limit");
        return SIO_ERR_JSON_PARSE;
    }

    const size_t tmp_cap = strlen(checkpoint_path) + 16U;
    char *tmp_path = (char *)malloc(tmp_cap);
    if (!tmp_path) {
        sio_free_string(json);
        return SIO_ERR_OOM;
    }
    snprintf(tmp_path, tmp_cap, "%s.tmp", checkpoint_path);

    const int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Cannot open temp checkpoint '%s': %s", tmp_path, strerror(errno));
        free(tmp_path);
        sio_free_string(json);
        return SIO_ERR_INVALID_ARG;
    }

    uint8_t hdr[SIO_FRAME_HDR_SIZE];
    memcpy(hdr, SIO_CHECKPOINT_MAGIC, 4);
    encode_u32_le(hdr + 4, 1U);
    encode_u32_le(hdr + 8, (uint32_t)json_len);
    encode_u32_le(hdr + 12, crc32_ieee((const uint8_t *)json, json_len));

    sio_status_t st = write_all_fd(fd, hdr, sizeof(hdr), err);
    if (st == SIO_OK) {
        st = write_all_fd(fd, (const uint8_t *)json, json_len, err);
    }
    sio_free_string(json);

    if (st == SIO_OK && fsync(fd) != 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "fsync() checkpoint failed: %s", strerror(errno));
        st = SIO_ERR_INVALID_ARG;
    }
    close(fd);

    if (st == SIO_OK && rename(tmp_path, checkpoint_path) != 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "rename() checkpoint failed: %s", strerror(errno));
        st = SIO_ERR_INVALID_ARG;
    }
    if (st != SIO_OK) {
        (void)unlink(tmp_path);
        free(tmp_path);
        return st;
    }
    free(tmp_path);
    fsync_parent_dir(checkpoint_path);
    return SIO_OK;
}

sio_status_t sio_persist_load_snapshot(
    const char *checkpoint_path,
    const sio_snapshot_t **out_snap,
    sio_error_t *err) {
    sio_error_clear(err);
    if (!checkpoint_path || !out_snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments in sio_persist_load_snapshot");
        return SIO_ERR_INVALID_ARG;
    }
    *out_snap = NULL;

    const int fd = open(checkpoint_path, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            sio_error_set(err, SIO_ERR_NOT_FOUND, "Checkpoint not found: %s", checkpoint_path);
            return SIO_ERR_NOT_FOUND;
        }
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Cannot open checkpoint '%s': %s", checkpoint_path, strerror(errno));
        return SIO_ERR_INVALID_ARG;
    }

    uint8_t hdr[SIO_FRAME_HDR_SIZE];
    size_t got = 0;
    sio_status_t st = read_exact_or_eof(fd, hdr, sizeof(hdr), &got, err);
    if (st != SIO_OK || got != sizeof(hdr) || memcmp(hdr, SIO_CHECKPOINT_MAGIC, 4) != 0) {
        close(fd);
        if (st == SIO_OK) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Corrupted checkpoint header");
            st = SIO_ERR_JSON_PARSE;
        }
        return st;
    }

    const uint32_t fmt_ver = decode_u32_le(hdr + 4);
    const uint32_t len = decode_u32_le(hdr + 8);
    const uint32_t expected_crc = decode_u32_le(hdr + 12);
    if (fmt_ver != 1U || len == 0 || len > SIO_MAX_RECORD_BYTES) {
        close(fd);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid checkpoint framing");
        return SIO_ERR_JSON_PARSE;
    }

    char *buf = (char *)malloc((size_t)len + 1U);
    if (!buf) {
        close(fd);
        return SIO_ERR_OOM;
    }
    st = read_exact_or_eof(fd, (uint8_t *)buf, len, &got, err);
    close(fd);
    if (st != SIO_OK || got != len) {
        free(buf);
        if (st == SIO_OK) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Truncated checkpoint payload");
            st = SIO_ERR_JSON_PARSE;
        }
        return st;
    }
    buf[len] = '\0';

    if (crc32_ieee((const uint8_t *)buf, len) != expected_crc) {
        free(buf);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Checkpoint CRC32 mismatch");
        return SIO_ERR_JSON_PARSE;
    }

    st = sio_snapshot_from_json_string(buf, out_snap, err);
    free(buf);
    return st;
}

sio_status_t sio_wal_open(
    const char *wal_path,
    bool fsync_on_append,
    sio_wal_t **out_wal,
    sio_error_t *err) {
    sio_error_clear(err);
    if (!wal_path || wal_path[0] == '\0' || !out_wal) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments in sio_wal_open");
        return SIO_ERR_INVALID_ARG;
    }
    *out_wal = NULL;

    const int fd = open(wal_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Cannot open WAL '%s': %s", wal_path, strerror(errno));
        return SIO_ERR_INVALID_ARG;
    }

    sio_wal_t *wal = (sio_wal_t *)calloc(1, sizeof(sio_wal_t));
    if (!wal) {
        close(fd);
        return SIO_ERR_OOM;
    }
    wal->fd = fd;
    wal->path = sio_strdup(wal_path);
    wal->fsync_on_append = fsync_on_append;
    if (!wal->path) {
        close(fd);
        free(wal);
        return SIO_ERR_OOM;
    }
    *out_wal = wal;
    return SIO_OK;
}

sio_status_t sio_wal_append(sio_wal_t *wal, const sio_input_t *input, sio_error_t *err) {
    sio_error_clear(err);
    if (!wal || !input) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments in sio_wal_append");
        return SIO_ERR_INVALID_ARG;
    }
    char *json = sio_input_to_json_string(input, false, err);
    if (!json) {
        return err ? err->code : SIO_ERR_OOM;
    }
    const size_t len = strlen(json);
    if (len > SIO_MAX_RECORD_BYTES) {
        sio_free_string(json);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WAL input exceeds record size limit");
        return SIO_ERR_JSON_PARSE;
    }

    uint8_t hdr[SIO_FRAME_HDR_SIZE];
    memcpy(hdr, SIO_WAL_MAGIC, 4);
    encode_u32_le(hdr + 4, 1U);
    encode_u32_le(hdr + 8, (uint32_t)len);
    encode_u32_le(hdr + 12, crc32_ieee((const uint8_t *)json, len));

    sio_status_t st = write_all_fd(wal->fd, hdr, sizeof(hdr), err);
    if (st == SIO_OK) {
        st = write_all_fd(wal->fd, (const uint8_t *)json, len, err);
    }
    sio_free_string(json);
    if (st == SIO_OK && wal->fsync_on_append && fsync(wal->fd) != 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "fsync() WAL failed: %s", strerror(errno));
        st = SIO_ERR_INVALID_ARG;
    }
    return st;
}

sio_status_t sio_wal_truncate(sio_wal_t *wal, sio_error_t *err) {
    sio_error_clear(err);
    if (!wal) {
        return SIO_ERR_INVALID_ARG;
    }
    close(wal->fd);
    wal->fd = open(wal->path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    if (wal->fd < 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Failed truncating WAL: %s", strerror(errno));
        return SIO_ERR_INVALID_ARG;
    }
    if (wal->fsync_on_append) {
        (void)fsync(wal->fd);
    }
    return SIO_OK;
}

void sio_wal_close(sio_wal_t *wal) {
    if (!wal) {
        return;
    }
    if (wal->fd >= 0) {
        close(wal->fd);
    }
    free(wal->path);
    free(wal);
}

sio_status_t sio_persist_recover_engine(
    const sio_world_config_t *config,
    const sio_snapshot_t *default_initial_or_null,
    const char *checkpoint_path_or_null,
    const char *wal_path_or_null,
    sio_engine_t **out_engine,
    size_t *out_replayed_count,
    bool *out_truncated_tail_ignored,
    sio_error_t *err) {
    sio_error_clear(err);
    if (!out_engine) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "out_engine is NULL");
        return SIO_ERR_INVALID_ARG;
    }
    *out_engine = NULL;
    if (out_replayed_count) *out_replayed_count = 0;
    if (out_truncated_tail_ignored) *out_truncated_tail_ignored = false;

    const sio_snapshot_t *base = NULL;
    if (checkpoint_path_or_null) {
        sio_error_t load_err = {0};
        const sio_status_t lst = sio_persist_load_snapshot(checkpoint_path_or_null, &base, &load_err);
        if (lst != SIO_OK && lst != SIO_ERR_NOT_FOUND) {
            if (err) *err = load_err;
            return lst;
        }
    }
    if (!base && default_initial_or_null) {
        base = sio_snapshot_retain(default_initial_or_null);
    }

    sio_engine_t *eng = sio_engine_create(base, config, err);
    sio_snapshot_release(base);
    if (!eng) {
        return err ? err->code : SIO_ERR_OOM;
    }

    if (!wal_path_or_null) {
        *out_engine = eng;
        return SIO_OK;
    }

    const int fd = open(wal_path_or_null, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            *out_engine = eng;
            return SIO_OK;
        }
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Cannot open WAL '%s': %s", wal_path_or_null, strerror(errno));
        sio_engine_destroy(eng);
        return SIO_ERR_INVALID_ARG;
    }

    struct stat st_buf;
    if (fstat(fd, &st_buf) != 0) {
        close(fd);
        sio_engine_destroy(eng);
        return SIO_ERR_INVALID_ARG;
    }
    const off_t file_size = st_buf.st_size;
    off_t offset = 0;
    size_t replayed = 0;

    while (offset < file_size) {
        uint8_t hdr[SIO_FRAME_HDR_SIZE];
        size_t got = 0;
        if (read_exact_or_eof(fd, hdr, sizeof(hdr), &got, err) != SIO_OK) {
            close(fd);
            sio_engine_destroy(eng);
            return err ? err->code : SIO_ERR_INVALID_ARG;
        }
        if (got == 0) {
            break;
        }
        if (got < sizeof(hdr)) {
            if (out_truncated_tail_ignored) *out_truncated_tail_ignored = true;
            break;
        }

        if (memcmp(hdr, SIO_WAL_MAGIC, 4) != 0 || decode_u32_le(hdr + 4) != 1U) {
            close(fd);
            sio_engine_destroy(eng);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Corrupted WAL record header at offset %lld", (long long)offset);
            return SIO_ERR_JSON_PARSE;
        }
        const uint32_t len = decode_u32_le(hdr + 8);
        const uint32_t expected_crc = decode_u32_le(hdr + 12);
        if (len == 0 || len > SIO_MAX_RECORD_BYTES) {
            close(fd);
            sio_engine_destroy(eng);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WAL record length at offset %lld", (long long)offset);
            return SIO_ERR_JSON_PARSE;
        }

        char *buf = (char *)malloc((size_t)len + 1U);
        if (!buf) {
            close(fd);
            sio_engine_destroy(eng);
            return SIO_ERR_OOM;
        }
        if (read_exact_or_eof(fd, (uint8_t *)buf, len, &got, err) != SIO_OK) {
            free(buf);
            close(fd);
            sio_engine_destroy(eng);
            return err ? err->code : SIO_ERR_INVALID_ARG;
        }
        if (got < len) {
            /* Mid-write power loss truncated the final WAL record: ignore safely. */
            free(buf);
            if (out_truncated_tail_ignored) *out_truncated_tail_ignored = true;
            break;
        }
        buf[len] = '\0';

        const off_t record_end = offset + (off_t)sizeof(hdr) + (off_t)len;
        if (crc32_ieee((const uint8_t *)buf, len) != expected_crc) {
            free(buf);
            if (record_end == file_size) {
                /* Trailing corrupted tail at EOF (e.g., partial flash page) */
                if (out_truncated_tail_ignored) *out_truncated_tail_ignored = true;
                break;
            }
            close(fd);
            sio_engine_destroy(eng);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Mid-file WAL CRC32 corruption at offset %lld", (long long)offset);
            return SIO_ERR_JSON_PARSE;
        }

        sio_input_t in;
        const sio_status_t ist = sio_input_from_json_string(buf, &in, err);
        free(buf);
        if (ist != SIO_OK) {
            close(fd);
            sio_engine_destroy(eng);
            return ist;
        }

        sio_evolution_result_t ev_res;
        (void)sio_engine_evolve(eng, &in, &ev_res);
        sio_evolution_result_free(&ev_res);
        sio_input_free(&in);
        replayed++;
        offset = record_end;
    }

    close(fd);
    if (out_replayed_count) *out_replayed_count = replayed;
    *out_engine = eng;
    return SIO_OK;
}
